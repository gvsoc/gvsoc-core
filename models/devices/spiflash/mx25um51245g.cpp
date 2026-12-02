// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

// MX25UM51245G octal SPI NOR flash, driven edge by edge through the hyper
// interface: cs_sync at each chip select change, then one sync_cycle per CK
// edge, the rising one first. The data byte holds the 8 lines; in single-line
// SPI only line 0 (SI) is used, and line 1 (SO) for the answers.
//
// Behaviour of the flash (MX25UM51245G datasheet):
//   - it comes up in single-line SPI, and ignores the chip select for tVSL
//     after power-up; the configuration register 2 at 0 switches it to octal
//     STR (SOPI) or DTR (DOPI), at 0x300 sets the dummy cycles of the reads;
//   - SPI and SOPI sample the inputs on the rising edges, DOPI on both. In
//     octal the opcode is followed by its inverse, else the command is ignored
//     until the chip select goes high;
//   - the commands without data (write enable, erases, reset) and the register
//     writes are executed when the chip select goes high after exactly their
//     bits, ignored otherwise;
//   - DOPI moves 16-bit words, the byte of the odd address first: the reads
//     and programs ignore the address bit 0, a program must start at an even
//     address;
//   - octal reads: the data start after the dummy cycles (20 to 6, from the
//     configuration register 2); the status and configuration reads have 4
//     dummy cycles in octal, their byte coming on both edges in DOPI;
//   - programs and erases need a write enable, are executed at the end of the
//     command and make the flash busy for the time they take, during which it
//     ignores the other commands but the status reads; the write enable latch
//     is cleared at the end of the operation.

#include <vp/vp.hpp>
#include <vp/itf/hyper.hpp>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <devices/spiflash/mx25um51245g/mx25um51245g_config.hpp>


#define OP_WRITE_ENABLE      0x06
#define OP_WRITE_DISABLE     0x04
#define OP_READ_STATUS       0x05
#define OP_READ_CR2          0x71
#define OP_WRITE_CR2         0x72
#define OP_READ_ID           0x9F
#define OP_FAST_READ4        0x0C
#define OP_READ_STR          0xEC
#define OP_READ_DTR          0xEE
#define OP_PROGRAM4          0x12
#define OP_ERASE_4K          0x21
#define OP_ERASE_64K         0xDC
#define OP_ERASE_CHIP        0x60
#define OP_ERASE_CHIP_ALT    0xC7
#define OP_RESET_ENABLE      0x66
#define OP_RESET             0x99

#define STATUS_WIP           (1 << 0)
#define STATUS_WEL           (1 << 1)

#define CR2_MODE_SOPI        (1 << 0)
#define CR2_MODE_DOPI        (1 << 1)

#define PAGE_SIZE            256

// Manufacturer, memory type and density
static const uint8_t mx25_id[] = { 0xC2, 0x80, 0x3A };

// Dummy cycles of the array reads, from the configuration register 2 at 0x300
static const int mx25_dummy_cycles[] = { 20, 18, 16, 14, 12, 10, 8, 6 };


class Mx25um51245g : public vp::Component
{
public:
    Mx25um51245g(vp::ComponentConf &config);
    void reset(bool active) override;

private:
    enum class Read { NONE, ARRAY, STATUS, CR2, ID };

    static void cs_stub(vp::Block *__this, int cs, int active);
    static void edge_stub(vp::Block *__this, int data);
    void edge(int data);
    void byte_in(uint8_t byte);
    void command_start();
    void command_end();
    uint8_t byte_out();
    uint8_t cr2_read(uint32_t addr);
    void cr2_write(uint32_t addr, uint8_t value);
    bool busy() { return this->time.get_time() < this->busy_end; }
    void start_busy(int64_t duration_ns) { this->busy_end = this->time.get_time() + duration_ns * 1000; }
    void update();
    bool write_allowed();
    void erase(uint32_t addr, uint32_t size, int64_t duration_ns);
    void program(uint32_t addr, int size);
    int64_t program_time(int size);
    bool octal() { return this->mode & (CR2_MODE_SOPI | CR2_MODE_DOPI); }

    Mx25um51245gConfig cfg;
    vp::Trace trace;
    vp::HyperSlave in;
    std::vector<uint8_t> array;

    // Registers
    bool wel;
    uint8_t mode;             // configuration register 2 at 0
    uint8_t cr2_dqs;          // at 0x200
    uint8_t cr2_dummy;        // at 0x300
    bool reset_enabled;
    // The write enable latch is cleared at the end of the running operation
    bool wel_clear;
    int64_t busy_end;
    // The chip select is ignored until then (power-up, software reset)
    int64_t ready_time;

    // Current command
    bool selected = false;
    bool ignored;             // power-up, reset recovery: the flash sees nothing
    bool dtr;                 // DOPI, for the whole command
    int edge_idx;
    int bit_count;
    uint8_t shift;
    std::vector<uint8_t> bytes;
    int cmd_bytes;            // 1 in SPI, 2 in octal
    uint8_t opcode;
    bool opcode_done;
    bool bad;                 // command rejected, ignored until the chip select rises
    int addr_size;
    uint32_t addr;
    Read read;
    int dummy;
    int data_edge;            // first edge of the read data, -1 until known
    int out_bit;
    uint8_t out_byte;
    int id_index;
};


Mx25um51245g::Mx25um51245g(vp::ComponentConf &config)
    : vp::Component(config, this->cfg)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->in.set_cs_sync_meth(&Mx25um51245g::cs_stub);
    this->in.set_sync_cycle_meth(&Mx25um51245g::edge_stub);
    this->new_slave_port("input", &this->in);

    // An erased NOR array reads as all ones
    this->array.resize(this->cfg.size, 0xFF);

    if (this->cfg.image != nullptr && this->cfg.image[0] != 0)
    {
        FILE *file = fopen(this->cfg.image, "rb");
        if (file == NULL)
        {
            this->trace.fatal("Unable to open flash image: %s, %s\n", this->cfg.image,
                strerror(errno));
            return;
        }
        size_t len = fread(this->array.data(), 1, this->cfg.size, file);
        fclose(file);
        this->trace.msg(vp::Trace::LEVEL_INFO, "Preloaded %ld bytes from %s\n", len,
            this->cfg.image);
    }

    // Power-up, at the start of the simulation
    this->ready_time = (int64_t)this->cfg.power_up_ns * 1000;
}


void Mx25um51245g::reset(bool active)
{
    if (active)
    {
        this->wel = false;
        this->mode = 0;
        this->cr2_dqs = 0;
        this->cr2_dummy = 0;
        this->reset_enabled = false;
        this->wel_clear = false;
        this->busy_end = 0;
        this->selected = false;
    }
}


void Mx25um51245g::update()
{
    if (this->wel_clear && !this->busy())
    {
        this->wel_clear = false;
        this->wel = false;
    }
}


uint8_t Mx25um51245g::cr2_read(uint32_t addr)
{
    switch (addr)
    {
        case 0x000: return this->mode;
        case 0x200: return this->cr2_dqs;
        case 0x300: return this->cr2_dummy;
        // Default STR, single line: the factory setting
        case 0x40000000: return 0xFF;
        default: return 0;
    }
}


void Mx25um51245g::cr2_write(uint32_t addr, uint8_t value)
{
    switch (addr)
    {
        case 0x000:
            if ((value & 3) == 3)
            {
                this->trace.force_warning("SOPI and DOPI can't be enabled together\n");
            }
            else
            {
                this->mode = value & 3;
            }
            break;
        case 0x200: this->cr2_dqs = value & 3; break;
        case 0x300: this->cr2_dummy = value & 7; break;
        default:
            this->trace.msg(vp::Trace::LEVEL_DEBUG, "Write to unsupported configuration register "
                "(addr: 0x%x, value: 0x%x)\n", addr, value);
            break;
    }
    this->wel = false;
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Configuration register 2 written (addr: 0x%x, "
        "value: 0x%x, mode: %d, dummy: %d)\n", addr, value, this->mode, this->cr2_dummy);
}


bool Mx25um51245g::write_allowed()
{
    if (this->busy())
    {
        this->trace.force_warning("Command ignored, flash busy (opcode: 0x%x)\n", this->opcode);
        return false;
    }
    if (!this->wel)
    {
        this->trace.force_warning("Command ignored, no write enable (opcode: 0x%x)\n",
            this->opcode);
        return false;
    }
    return true;
}


void Mx25um51245g::erase(uint32_t addr, uint32_t size, int64_t duration_ns)
{
    addr &= ~(size - 1);
    if ((uint64_t)addr + size <= this->cfg.size)
    {
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Erase (addr: 0x%x, size: 0x%x)\n", addr, size);
        memset(&this->array[addr], 0xFF, size);
    }
    this->wel_clear = true;
    this->start_busy(duration_ns);
}


int64_t Mx25um51245g::program_time(int size)
{
    if (size == 1)
    {
        return this->cfg.program_byte_ns;
    }
    int64_t time = this->cfg.program_base_ns + (int64_t)((size + 15) / 16) * this->cfg.program_chunk_ns;
    if (size >= PAGE_SIZE || time > this->cfg.program_page_ns)
    {
        time = this->cfg.program_page_ns;
    }
    return time;
}


// Page program: a NOR cell only goes from 1 to 0, the address wraps in the
// page
void Mx25um51245g::program(uint32_t addr, int size)
{
    const uint8_t *data = &this->bytes[this->addr_size];
    if (addr >= this->cfg.size)
    {
        this->trace.force_warning("Program out of the flash (addr: 0x%x)\n", addr);
        return;
    }
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Program (addr: 0x%x, size: %d)\n", addr, size);

    uint32_t page = addr & ~(PAGE_SIZE - 1);
    for (int i = 0; i < size; i++)
    {
        uint32_t offset = (addr + i) & (PAGE_SIZE - 1);
        // DOPI: the odd byte of each word comes first
        if (this->dtr) offset ^= 1;
        this->array[page + offset] &= data[i];
    }
    this->wel_clear = true;
    this->start_busy(this->program_time(size));
}


void Mx25um51245g::command_start()
{
    this->opcode_done = true;
    this->addr_size = 0;
    this->read = Read::NONE;
    this->dummy = 0;
    bool octal = this->octal();

    switch (this->opcode)
    {
        case OP_READ_STATUS:
            this->read = Read::STATUS;
            this->addr_size = octal ? 4 : 0;
            this->dummy = octal ? 4 : 0;
            break;
        case OP_READ_CR2:
            this->read = Read::CR2;
            this->addr_size = 4;
            this->dummy = octal ? 4 : 0;
            break;
        case OP_READ_ID:
            this->read = Read::ID;
            this->addr_size = octal ? 4 : 0;
            this->dummy = octal ? 4 : 0;
            break;
        case OP_FAST_READ4:
            if (octal) this->bad = true;
            this->read = Read::ARRAY;
            this->addr_size = 4;
            this->dummy = 8;
            break;
        case OP_READ_STR:
        case OP_READ_DTR:
            if (!(this->mode & (this->opcode == OP_READ_DTR ? CR2_MODE_DOPI : CR2_MODE_SOPI)))
            {
                this->bad = true;
            }
            this->read = Read::ARRAY;
            this->addr_size = 4;
            this->dummy = mx25_dummy_cycles[this->cr2_dummy & 7];
            break;
        case OP_PROGRAM4:
        case OP_ERASE_4K:
        case OP_ERASE_64K:
        case OP_WRITE_CR2:
            this->addr_size = 4;
            break;
        case OP_WRITE_ENABLE:
        case OP_WRITE_DISABLE:
        case OP_ERASE_CHIP:
        case OP_ERASE_CHIP_ALT:
        case OP_RESET_ENABLE:
        case OP_RESET:
            break;
        default:
            this->trace.msg(vp::Trace::LEVEL_DEBUG, "Unknown command (opcode: 0x%x)\n",
                this->opcode);
            this->bad = true;
            break;
    }

    // Only the status reads are accepted while busy
    if (this->busy() && this->read != Read::NONE && this->read != Read::STATUS)
    {
        this->trace.force_warning("Read ignored, flash busy (opcode: 0x%x)\n", this->opcode);
        this->bad = true;
    }
    if (this->bad)
    {
        this->read = Read::NONE;
    }
}


// One byte of the command, sampled from the lines
void Mx25um51245g::byte_in(uint8_t byte)
{
    if (this->bad)
    {
        return;
    }

    this->bytes.push_back(byte);

    if (!this->opcode_done)
    {
        if ((int)this->bytes.size() < this->cmd_bytes)
        {
            return;
        }
        this->opcode = this->bytes[0];
        if (this->cmd_bytes == 2 && this->bytes[1] != (uint8_t)~this->bytes[0])
        {
            this->trace.force_warning("Bad command, inverse opcode mismatch (bytes: 0x%x 0x%x)\n",
                this->bytes[0], this->bytes[1]);
            this->bad = true;
            return;
        }
        this->bytes.clear();
        this->command_start();
        if (this->read == Read::NONE || this->addr_size != 0)
        {
            return;
        }
    }

    if (this->read != Read::NONE && this->data_edge == -1 &&
        (int)this->bytes.size() == this->addr_size)
    {
        this->addr = 0;
        for (uint8_t b: this->bytes)
        {
            this->addr = (this->addr << 8) | b;
        }
        // The data come on the clock following the dummy ones (SPI: on the
        // falling edge of the last address clock when there is no dummy)
        int next_clock = (this->edge_idx - 1) / 2 + 1;
        if (this->octal())
        {
            this->data_edge = (next_clock + this->dummy) * 2;
        }
        else
        {
            this->data_edge = (next_clock + this->dummy) * 2 - 1;
        }
        this->out_bit = 8;
        if (this->dtr && this->read == Read::ARRAY)
        {
            this->addr &= ~1;
        }
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Read (opcode: 0x%x, addr: 0x%x)\n",
            this->opcode, this->addr);
    }
}


uint8_t Mx25um51245g::byte_out()
{
    this->update();
    switch (this->read)
    {
        case Read::ARRAY:
        {
            uint32_t addr = this->addr++;
            // DOPI: the odd byte of each word comes first
            if (this->dtr) addr ^= 1;
            return this->array[addr % this->cfg.size];
        }
        case Read::ID:
        {
            int index = this->id_index++;
            return index < (int)sizeof(mx25_id) ? mx25_id[index] : 0;
        }
        case Read::CR2:
            return this->cr2_read(this->addr);
        default:
            return (this->wel ? STATUS_WEL : 0) | (this->busy() ? STATUS_WIP : 0);
    }
}


void Mx25um51245g::edge(int data)
{
    if (!this->selected || this->ignored)
    {
        return;
    }

    int idx = this->edge_idx++;
    bool rising = !(idx & 1);

    if (this->read != Read::NONE && this->data_edge != -1)
    {
        if (idx < this->data_edge)
        {
            return;
        }
        if (this->octal())
        {
            if (this->dtr && this->read == Read::ARRAY)
            {
                this->in.sync_cycle(this->byte_out());
            }
            else if (rising)
            {
                this->out_byte = this->byte_out();
                this->in.sync_cycle(this->out_byte);
            }
            else if (this->dtr)
            {
                // Registers in DOPI: the byte stays for the whole clock
                this->in.sync_cycle(this->out_byte);
            }
        }
        else if (!rising)
        {
            // SPI: the answer shifted out on line 1 on the falling edges
            if (this->out_bit == 8)
            {
                this->out_byte = this->byte_out();
                this->out_bit = 0;
            }
            this->in.sync_cycle(((this->out_byte >> (7 - this->out_bit++)) & 1) << 1);
        }
        return;
    }

    if (this->octal())
    {
        if (this->dtr || rising)
        {
            this->byte_in(data);
        }
    }
    else if (rising)
    {
        this->shift = (this->shift << 1) | (data & 1);
        if (++this->bit_count == 8)
        {
            this->bit_count = 0;
            this->byte_in(this->shift);
        }
    }
}


// The chip select goes high: execute the writing commands, if they got exactly
// their bits
void Mx25um51245g::command_end()
{
    if (!this->opcode_done || this->bad || this->read != Read::NONE)
    {
        return;
    }

    int nb_bytes = this->bytes.size();
    // Bits after the last whole byte
    bool partial = this->octal() ? (this->dtr && (this->edge_idx & 1)) : this->bit_count != 0;
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Command (opcode: 0x%x, bytes: %d)\n", this->opcode,
        nb_bytes);

    int expected = -1;
    switch (this->opcode)
    {
        case OP_WRITE_ENABLE:
        case OP_WRITE_DISABLE:
        case OP_ERASE_CHIP:
        case OP_ERASE_CHIP_ALT:
        case OP_RESET_ENABLE:
        case OP_RESET:
            expected = 0;
            break;
        case OP_ERASE_4K:
        case OP_ERASE_64K:
            expected = 4;
            break;
        case OP_WRITE_CR2:
            // DOPI: the data byte takes a whole clock
            expected = this->dtr ? 6 : 5;
            break;
        case OP_PROGRAM4:
            break;
    }

    if (partial || (expected != -1 && nb_bytes != expected))
    {
        this->trace.force_warning("Command ignored, wrong length (opcode: 0x%x, bytes: %d)\n",
            this->opcode, nb_bytes);
        if (this->opcode != OP_RESET) this->reset_enabled = false;
        return;
    }

    bool reset_enabled = this->reset_enabled;
    this->reset_enabled = false;

    switch (this->opcode)
    {
        case OP_WRITE_ENABLE:
        case OP_WRITE_DISABLE:
            if (!this->busy())
            {
                this->wel = this->opcode == OP_WRITE_ENABLE;
            }
            return;

        case OP_RESET_ENABLE:
            this->reset_enabled = true;
            return;

        case OP_RESET:
            if (reset_enabled)
            {
                this->trace.msg(vp::Trace::LEVEL_DEBUG, "Software reset\n");
                int64_t busy_end = this->busy_end;
                this->reset(true);
                this->busy_end = std::min(busy_end, this->time.get_time());
                this->ready_time = this->time.get_time() + (int64_t)this->cfg.reset_ns * 1000;
            }
            return;

        case OP_ERASE_CHIP:
        case OP_ERASE_CHIP_ALT:
            if (this->write_allowed())
            {
                this->erase(0, this->cfg.size, this->cfg.erase_chip_ns);
            }
            return;
    }

    if (nb_bytes < 4 || !this->write_allowed())
    {
        return;
    }

    uint32_t addr = (this->bytes[0] << 24) | (this->bytes[1] << 16) | (this->bytes[2] << 8) |
        this->bytes[3];

    switch (this->opcode)
    {
        case OP_WRITE_CR2:
            this->cr2_write(addr, this->bytes[4]);
            return;
        case OP_ERASE_4K:
            this->erase(addr, 4 * 1024, this->cfg.erase_4k_ns);
            return;
        case OP_ERASE_64K:
            this->erase(addr, 64 * 1024, this->cfg.erase_64k_ns);
            return;
    }

    int size = nb_bytes - 4;
    if (size == 0 || (this->dtr && ((addr & 1) || size < 2)))
    {
        this->trace.force_warning("Program ignored (addr: 0x%x, size: %d)\n", addr, size);
        return;
    }
    this->program(addr, size);
}


void Mx25um51245g::cs_stub(vp::Block *__this, int cs, int active)
{
    Mx25um51245g *_this = (Mx25um51245g *)__this;

    if (active)
    {
        _this->update();
        _this->selected = true;
        _this->ignored = _this->time.get_time() < _this->ready_time;
        if (_this->ignored)
        {
            _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Chip select ignored (power-up or reset)\n");
        }
        _this->dtr = (_this->mode & CR2_MODE_DOPI) != 0;
        _this->cmd_bytes = _this->octal() ? 2 : 1;
        _this->edge_idx = 0;
        _this->bit_count = 0;
        _this->shift = 0;
        _this->bytes.clear();
        _this->opcode_done = false;
        _this->bad = false;
        _this->read = Read::NONE;
        _this->data_edge = -1;
        _this->id_index = 0;
    }
    else if (_this->selected)
    {
        if (!_this->ignored)
        {
            _this->command_end();
        }
        _this->selected = false;
    }
}


void Mx25um51245g::edge_stub(vp::Block *__this, int data)
{
    ((Mx25um51245g *)__this)->edge(data);
}


extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new Mx25um51245g(config);
}
