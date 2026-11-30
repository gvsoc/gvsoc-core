// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

// ATXP032 octal SPI NOR flash, driven edge by edge through the hyper
// interface: cs_sync at each chip select change, then one sync_cycle per CK
// edge, the rising one first. The data byte holds the 8 lines; in single-line
// SPI only line 0 (SI) is used, and line 1 (SO) for the answers.
//
// Behaviour of the RTL model of the flash (ATXP032.v):
//   - STR: the inputs are sampled on the rising edges; DTR: on both. In octal
//     DTR the opcode takes a whole clock;
//   - after the dummy cycles, the data start on the clock following the last
//     dummy one;
//   - programs, erases and register writes need a write enable and are
//     executed at the end of the command; the flash is then busy, and ignores
//     them, for the time they take on the device;
//   - 01h and 31h write one status register in 200 ns, without showing busy;
//     71h writes several, busy meanwhile;
//   - the write enable latch is cleared at the end of the operation;
//   - the write mask of the bus is ignored, a program in octal DTR must start
//     at an even address.

#include <vp/vp.hpp>
#include <vp/itf/hyper.hpp>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <devices/spiflash/atxp032/atxp032_config.hpp>


#define OP_WRITE_ENABLE      0x06
#define OP_WRITE_DISABLE     0x04
#define OP_READ_ARRAY        0x0B
#define OP_PROGRAM           0x02
#define OP_READ_STATUS       0x05
#define OP_READ_REGS         0x65
#define OP_WRITE_REGS        0x71
#define OP_WRITE_STATUS1     0x01
#define OP_WRITE_STATUS2     0x31
#define OP_READ_ID           0x9F
#define OP_ERASE_4K          0x20
#define OP_ERASE_32K         0x52
#define OP_ERASE_64K         0xD8
#define OP_ERASE_CHIP        0x60
#define OP_ERASE_CHIP_ALT    0xC7

#define STATUS1_BUSY         (1 << 0)
#define STATUS1_WEL          (1 << 1)
#define STATUS2_DTR          (1 << 7)
#define STATUS2_OCTAL        (2 << 2)

#define PAGE_SIZE            256

// Manufacturer and device ID, in the order the bytes are sent
static const uint8_t atxp032_id[] = {
    0x7F, 0x7F, 0x7F, 0x7F, 0x7F, 0x7F, 0x7F, 0x43, 0xA7, 0x00, 0x01, 0x00
};


class Atxp032 : public vp::Component
{
public:
    Atxp032(vp::ComponentConf &config);
    void reset(bool active) override;

private:
    static void cs_stub(vp::Block *__this, int cs, int active);
    static void edge_stub(vp::Block *__this, int data);
    void edge(int data);
    void byte_in(uint8_t byte);
    void command_start();
    void command_end();
    uint8_t byte_out();
    uint8_t reg_read(uint8_t addr);
    bool busy() { return this->time.get_time() < this->busy_end; }
    void start_busy(int64_t duration_ns) { this->busy_end = this->time.get_time() + duration_ns * 1000; }
    bool write_allowed();
    void erase(uint32_t addr, uint32_t size, int64_t duration_ns);
    void update();
    void write_regs(const std::vector<uint8_t> &data, int64_t duration_ns);

    Atxp032Config cfg;
    vp::Trace trace;
    vp::HyperSlave in;
    std::vector<uint8_t> array;

    // Registers
    bool wel;
    bool is_protected;
    uint8_t status2;
    uint8_t status3;
    // The write enable latch is cleared at the end of the running operation
    bool wel_clear;
    // Register write, applied at regs_end
    bool regs_pending;
    int64_t regs_end;
    std::vector<uint8_t> regs_data;
    int64_t busy_end;

    // Current command
    bool selected = false;
    bool octal, dtr;
    int edge_idx;
    int bit_count;
    uint8_t shift;
    std::vector<uint8_t> bytes;
    uint8_t opcode;
    bool opcode_done;
    int addr_size;
    uint32_t addr;
    int header_bytes;
    bool is_read;
    int dummy;
    int data_edge;    // first edge of the read data, -1 until known
    int out_bit;
    uint8_t out_byte;
};


Atxp032::Atxp032(vp::ComponentConf &config)
    : vp::Component(config, this->cfg)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->in.set_cs_sync_meth(&Atxp032::cs_stub);
    this->in.set_sync_cycle_meth(&Atxp032::edge_stub);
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
}


void Atxp032::reset(bool active)
{
    if (active)
    {
        this->wel = false;
        this->is_protected = true;
        this->status2 = this->cfg.power_up_octal_dtr ? STATUS2_OCTAL | STATUS2_DTR : 0;
        this->status3 = 0x17;
        this->wel_clear = false;
        this->regs_pending = false;
        this->regs_end = 0;
        this->busy_end = 0;
        this->selected = false;
    }
}


// What the end of an operation does: the write enable latch, the registers
void Atxp032::update()
{
    if (this->wel_clear && !this->busy())
    {
        this->wel_clear = false;
        this->wel = false;
    }

    if (!this->regs_pending || this->time.get_time() < this->regs_end)
    {
        return;
    }
    this->regs_pending = false;
    this->wel = false;

    uint8_t reg = this->regs_data[0];
    for (size_t i = 1; i < this->regs_data.size() && i <= 4; i++, reg++)
    {
        uint8_t value = this->regs_data[i];
        if (reg == 1)
        {
            if ((value & 0x3C) == 0) this->is_protected = false;
            else if ((value & 0x3C) == 0x3C) this->is_protected = true;
        }
        else if (reg == 2)
        {
            this->status2 = value & 0x9C;
        }
        else if (reg == 3)
        {
            this->status3 = (this->status3 & 0x10) | (value & 0xEF);
        }
    }
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Registers written (protected: %d, status2: 0x%x, "
        "status3: 0x%x)\n", this->is_protected, this->status2, this->status3);
}


// The register address, then the values
void Atxp032::write_regs(const std::vector<uint8_t> &data, int64_t duration_ns)
{
    this->regs_data = data;
    this->regs_pending = true;
    this->regs_end = this->time.get_time() + duration_ns * 1000;
}


uint8_t Atxp032::reg_read(uint8_t addr)
{
    this->update();
    switch (addr)
    {
        case 1: return (this->wel ? STATUS1_WEL : 0) | (this->busy() ? STATUS1_BUSY : 0) |
            (this->is_protected ? 0x0C : 0);
        case 2: return this->status2;
        case 3: return this->status3;
        default: return 0;
    }
}


bool Atxp032::write_allowed()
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


void Atxp032::erase(uint32_t addr, uint32_t size, int64_t duration_ns)
{
    if (this->is_protected)
    {
        this->wel = false;
        this->trace.force_warning("Erase of a protected sector (addr: 0x%x)\n", addr);
        return;
    }
    addr &= ~(size - 1);
    if ((uint64_t)addr + size <= this->cfg.size)
    {
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Erase (addr: 0x%x, size: 0x%x)\n", addr, size);
        memset(&this->array[addr], 0xFF, size);
    }
    this->wel_clear = true;
    this->start_busy(duration_ns);
}


void Atxp032::command_start()
{
    this->opcode_done = true;
    this->addr_size = 0;
    this->is_read = false;
    this->dummy = 0;

    switch (this->opcode)
    {
        case OP_READ_ARRAY:
            this->addr_size = 4;
            this->is_read = true;
            this->dummy = 6 + (((this->status3 & 7) + 1) << 1);
            break;
        case OP_READ_REGS:
            this->addr_size = 1;
            this->is_read = true;
            this->dummy = this->octal ? (this->dtr ? 3 : 4) : 8;
            break;
        case OP_READ_STATUS:
            this->is_read = true;
            this->dummy = this->octal ? 4 : 0;
            break;
        case OP_READ_ID:
            // Only answers in single-line SPI
            this->is_read = !this->octal;
            break;
        case OP_PROGRAM:
        case OP_ERASE_4K:
        case OP_ERASE_32K:
        case OP_ERASE_64K:
            this->addr_size = 4;
            break;
        case OP_WRITE_REGS:
            this->addr_size = 1;
            break;
        case OP_WRITE_STATUS1:
        case OP_WRITE_STATUS2:
        case OP_WRITE_ENABLE:
        case OP_WRITE_DISABLE:
        case OP_ERASE_CHIP:
        case OP_ERASE_CHIP_ALT:
            break;
        default:
            this->trace.msg(vp::Trace::LEVEL_DEBUG, "Unknown command (opcode: 0x%x)\n",
                this->opcode);
            break;
    }

    if (this->opcode == OP_READ_ARRAY && this->busy())
    {
        this->trace.force_warning("Read ignored, flash busy\n");
        this->is_read = false;
    }
}


// One byte of the command, sampled from the lines
void Atxp032::byte_in(uint8_t byte)
{
    if (!this->opcode_done)
    {
        this->bytes.push_back(byte);
        if (this->octal && this->dtr && this->bytes.size() < 2)
        {
            return;
        }
        this->opcode = this->bytes[0];
        this->bytes.clear();
        this->command_start();
    }
    else
    {
        this->bytes.push_back(byte);
    }

    if (this->is_read && this->data_edge == -1 && (int)this->bytes.size() == this->addr_size)
    {
        this->addr = 0;
        for (uint8_t b: this->bytes)
        {
            this->addr = (this->addr << 8) | b;
        }
        // The data start after the dummy rising edges, on the next clock (DTR:
        // once the falling edge of the last dummy clock has passed)
        int next_clock = this->edge_idx / 2 + 1;
        this->data_edge = (next_clock + this->dummy) * 2;
        this->out_bit = 8;
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Read (opcode: 0x%x, addr: 0x%x)\n",
            this->opcode, this->addr);
    }
}


uint8_t Atxp032::byte_out()
{
    uint8_t value;
    if (this->opcode == OP_READ_ARRAY)
    {
        value = this->array[this->addr % this->cfg.size];
        this->addr++;
    }
    else if (this->opcode == OP_READ_ID)
    {
        value = this->addr < sizeof(atxp032_id) ? atxp032_id[this->addr++] : 0;
    }
    else if (this->opcode == OP_READ_REGS)
    {
        value = this->reg_read(this->addr++);
    }
    else
    {
        value = this->reg_read(1);
    }
    return value;
}


void Atxp032::edge(int data)
{
    if (!this->selected)
    {
        return;
    }

    int idx = this->edge_idx;

    if (this->is_read && this->data_edge != -1)
    {
        if (idx >= this->data_edge)
        {
            if (this->octal)
            {
                if (this->dtr || !(idx & 1))
                {
                    this->in.sync_cycle(this->byte_out());
                }
            }
            else if (!(idx & 1))
            {
                if (this->out_bit == 8)
                {
                    this->out_byte = this->byte_out();
                    this->out_bit = 0;
                }
                this->in.sync_cycle(((this->out_byte >> (7 - this->out_bit++)) & 1) << 1);
            }
        }
    }
    else if (this->octal)
    {
        if (this->dtr || !(idx & 1))
        {
            this->byte_in(data);
        }
    }
    else if (!(idx & 1))
    {
        this->shift = (this->shift << 1) | (data & 1);
        if (++this->bit_count == 8)
        {
            this->bit_count = 0;
            this->byte_in(this->shift);
        }
    }

    this->edge_idx++;
}


// The chip select goes high: execute the writing commands
void Atxp032::command_end()
{
    if (!this->opcode_done || this->is_read)
    {
        return;
    }

    int nb_bytes = this->bytes.size();
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Command (opcode: 0x%x, bytes: %d)\n", this->opcode,
        nb_bytes);

    switch (this->opcode)
    {
        case OP_WRITE_ENABLE:
        case OP_WRITE_DISABLE:
            if (!this->busy())
            {
                this->wel = this->opcode == OP_WRITE_ENABLE;
            }
            return;

        case OP_WRITE_REGS:
            if (this->write_allowed() && nb_bytes > 1)
            {
                this->write_regs(this->bytes, this->cfg.write_regs_ns);
                this->start_busy(this->cfg.write_regs_ns);
            }
            return;

        case OP_WRITE_STATUS1:
        case OP_WRITE_STATUS2:
            if (this->write_allowed() && nb_bytes > 0)
            {
                // In octal DTR the byte comes twice, the first one is kept
                uint8_t reg = this->opcode == OP_WRITE_STATUS1 ? 1 : 2;
                this->write_regs({reg, this->bytes[0]}, this->cfg.write_status_ns);
            }
            return;

        case OP_ERASE_CHIP:
        case OP_ERASE_CHIP_ALT:
            if (this->write_allowed())
            {
                this->erase(0, this->cfg.size, this->cfg.erase_chip_ns);
            }
            return;

        case OP_PROGRAM:
        case OP_ERASE_4K:
        case OP_ERASE_32K:
        case OP_ERASE_64K:
            break;

        default:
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
        case OP_ERASE_4K:
            this->erase(addr, 4 * 1024, this->cfg.erase_4k_ns);
            return;
        case OP_ERASE_32K:
            this->erase(addr, 32 * 1024, this->cfg.erase_32k_ns);
            return;
        case OP_ERASE_64K:
            this->erase(addr, 64 * 1024, this->cfg.erase_64k_ns);
            return;
    }

    // Page program: a NOR cell only goes from 1 to 0, the address wraps in the
    // page
    int size = nb_bytes - 4;
    if (this->is_protected || (this->octal && this->dtr && (addr & 1)) || size == 0 ||
        addr >= this->cfg.size)
    {
        this->trace.force_warning("Program ignored (addr: 0x%x, size: %d, protected: %d)\n",
            addr, size, this->is_protected);
        this->wel = false;
        return;
    }
    uint32_t page = addr & ~(PAGE_SIZE - 1);
    for (int i = 0; i < size; i++)
    {
        this->array[page + ((addr + i) & (PAGE_SIZE - 1))] &= this->bytes[4 + i];
    }
    this->wel_clear = true;
    this->start_busy(std::min((int64_t)this->cfg.program_byte_ns * size,
        (int64_t)this->cfg.program_page_ns));
}


void Atxp032::cs_stub(vp::Block *__this, int cs, int active)
{
    Atxp032 *_this = (Atxp032 *)__this;

    if (active)
    {
        _this->update();
        _this->selected = true;
        _this->octal = ((_this->status2 >> 2) & 3) == 2;
        _this->dtr = _this->octal && (_this->status2 & STATUS2_DTR);
        _this->edge_idx = 0;
        _this->bit_count = 0;
        _this->shift = 0;
        _this->bytes.clear();
        _this->opcode_done = false;
        _this->is_read = false;
        _this->data_edge = -1;
    }
    else if (_this->selected)
    {
        _this->command_end();
        _this->selected = false;
    }
}


void Atxp032::edge_stub(vp::Block *__this, int data)
{
    ((Atxp032 *)__this)->edge(data);
}


extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new Atxp032(config);
}
