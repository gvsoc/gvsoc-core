// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

/*
 * Write-through data cache with a store buffer and a coalescing write buffer (CVA6
 * wt_dcache and the store buffer of its load/store unit), on io_v2.
 *
 * Functional model: the cache holds the data of its lines and the write buffer the data
 * of the stores not yet written. A load hitting the cache gets the data of the line, with
 * the bytes of the write buffer over it; a miss refills the whole line from the next level.
 * A store is written to the next level only when the write buffer sends it, at the cycle
 * the timing model gives, and updates the line, if the cache holds it, when its write is
 * acknowledged. The next level, other masters included, thus sees the stores of the core
 * when the RTL would, and the core keeps seeing stale lines until they are refilled after
 * an invalidation (flush, atomic, external invalidation).
 *
 * Timing model: analytic for the cache and the store buffer: their state is a set of cycles
 * at which the resources become free, updated in the order the accesses arrive, which is
 * their program order since the core sends them in order; an access never changes the
 * timing of an older one. The write buffer is simulated cycle by cycle, lazily: up to the
 * cycle a store enters it, when the store comes, and up to the current cycle by the event
 * sending its writes, which runs only at the cycles something happens in it (a write sent
 * or acknowledged). Which word it sends next depends on the stores which came before, as
 * in the RTL (round-robin among its dirty words). A question about its future (when it is
 * empty, when the adapter takes a read) is answered on a copy, as if no store came.
 *
 * Simplifications:
 * - The functional part of an access is done when the core sends it. A load or a refill
 *   thus reads the next level at that cycle, not at the cycle the timing model sends it.
 * - The write buffer is run until it is empty, its writes sent before their cycle, when a
 *   load to a non-idempotent region, an atomic or a fence.i needs them in memory.
 * - The timing of a store uses the latency of the last access of the next level to the
 *   same 256 MB region, since its write is only sent later.
 *
 * See wt_dcache.py for the behaviour and the parameters.
 */

#include <vector>
#include <deque>
#include <list>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <cstring>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/itf/wire.hpp>
#include <vp/debug_mem.hpp>
#include <cache/dcache_ctrl.hpp>
#include <cache/wt_dcache/wt_dcache_config.hpp>


class WtDcache : public vp::Component, public vp::DebugMemIf
{
public:
    WtDcache(vp::ComponentConf &config);

    void reset(bool active) override;

    // Backdoor debug path (gdb, semi-hosting, HTIF): the view of the core, i.e. the next
    // level with the lines of the cache and the bytes of the write buffer over it. The
    // cache is the terminal of the backdoor (default debug_mem_regions), so that a map
    // built above it does not bypass it.
    vp::DebugMemIf *debug_mem_if() override { return this; }
    int debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
        bool is_write) override;

private:
    struct Region
    {
        uint64_t base;
        uint64_t size;
    };

    // A store in the store buffer: the bits compared with loads and the cycle it leaves
    struct SbEntry
    {
        uint64_t addr;
        int64_t leave;
    };

    // A word of the write buffer (CVA6 wt_dcache_wbuffer): its bytes holding data (valid),
    // the ones stored since they were last sent (dirty) and the ones of its write in flight
    // (txblock). It is free once no byte is valid. Loads see its valid bytes over the ones
    // of the cache and of the next level.
    struct WbSlot
    {
        uint64_t word;
        uint64_t valid;
        uint64_t dirty;
        uint64_t txblock;
        // First cycle its dirty bytes can be sent: the one after the store making the first
        // of them dirty (write_send_delay)
        int64_t ready;
        // Cycles from a write of the word being sent to its acknowledge
        int64_t write_cycles;
        // A store to a non-idempotent region: never merged, and sent in the order of the
        // stores (seq)
        bool ni;
        uint64_t seq;
        uint8_t data[64];
    };

    // A write of the write buffer in flight
    struct WbTx
    {
        int slot;
        uint64_t mask;
        int64_t send;
        // Cycle its bytes are released from the word (acknowledge + write_free_delay)
        int64_t done;
        // Cycle its slot of the adapter is free (acknowledge + write_tx_turnaround)
        int64_t end;
        bool released;
    };

    // The state of the write buffer at the start of a cycle: what the cycle-by-cycle
    // simulation works on, copied to look ahead
    struct WbState
    {
        std::vector<WbSlot> slots;
        std::vector<WbTx> txs;
        // One bit per slot, kept in step with the slots by wb_slot_sync: the slots holding
        // bytes (valid), the ones with dirty bytes and no write in flight (send) and the
        // ones of a non-idempotent region holding bytes (ni)
        uint32_t valid_mask = 0;
        uint32_t send_mask = 0;
        uint32_t ni_mask = 0;
        // The last result of wb_next, valid until the state changes (a step, a slot
        // changed): the cycle moving forward up to it does not change it
        int64_t next = INT64_MAX;
        bool next_valid = false;
        // Highest priority word of the round-robin arbiter picking the next word to send
        int rr;
        // First cycle not simulated yet
        int64_t cycle;
        int64_t last_send;
        // Cycle at which the last write was released
        int64_t last_done;
        uint64_t seq;
    };

    // A write of the write buffer to the next level, sent at its cycle: the bytes of mask
    struct WriteTx
    {
        int64_t cycle;
        uint64_t word;
        uint8_t data[64];
        uint64_t mask;
    };

    static vp::IoReqStatus req(vp::Block *__this, vp::IoReq *req);
    static vp::IoRespAck resp(vp::Block *__this, vp::IoReq *req);
    static void retry(vp::Block *__this, vp::IoRetryChannel channel);
    static void ctrl_sync(vp::Block *__this, int64_t value);
    static void ctrl_sync_back(vp::Block *__this, int64_t *value);
    static void inval_sync(vp::Block *__this, uint64_t addr);
    static void write_handler(vp::Block *__this, vp::ClockEvent *event);

    vp::IoReqStatus handle_load(vp::IoReq *req, int64_t now);
    vp::IoReqStatus handle_store(vp::IoReq *req, int64_t now);
    vp::IoReqStatus handle_amo(vp::IoReq *req, int64_t now);

    // Timing of a load: the cycle it starts (after the stores it aliases with), then for a
    // hit its latency, for a miss or an uncached load the cycle its read is sent and, with
    // the latency of the next level, its latency
    int64_t load_start(uint64_t addr, int64_t now, bool cached);
    int64_t load_hit(int64_t now, int64_t start);
    int64_t load_send(int64_t start);
    int64_t load_done(uint64_t addr, int64_t now, bool cached, int64_t start, int64_t send,
        int64_t next_latency);
    // Store of the bytes of one word: timing, and its data in the write buffer; returns the
    // cycles the core waits for it to enter the store buffer
    int64_t store_word(uint64_t addr, uint8_t *data, int size, int64_t now);
    int64_t amo_timing(int64_t now, int64_t next_latency, bool lrsc, bool sc_failed);
    // Cycle at which every store of the store buffer and of the write buffer is written
    int64_t drain_cycle();
    // The bytes of mask one write carries (write_chunks)
    uint64_t write_chunk(uint64_t mask);
    // The write buffer, cycle by cycle. wb_step simulates one cycle (writes released, then
    // a write sent), wb_next gives the next cycle from `from` at which something happens
    // (INT64_MAX if nothing, the buffer being empty), wb_advance simulates up to `until`
    // included. With emit, the writes are sent to the next level and the bytes released
    // written to the lines; without, the state is a copy looking ahead.
    void wb_step(WbState &st, int64_t cycle, bool emit);
    int64_t wb_next(WbState &st, int64_t from);
    void wb_advance(WbState &st, int64_t until, bool emit);
    // Writes in flight at `cycle` (sent at or before it, their slot of the adapter not free)
    int wb_in_flight(WbState &st, int64_t cycle, int64_t *first_end);
    // The words which can be sent (dirty bytes, no write in flight)
    static uint32_t wb_candidates(WbState &st);
    // Updates the masks of the state for slot i, after a change of its bytes
    static void wb_slot_sync(WbState &st, int i);
    // Word the round-robin arbiter of the RTL picks among the ones of req
    int wb_arbitrate(WbState &st, uint32_t req);
    // Arms the event for the next cycle something happens in the write buffer, or a write
    // is due
    void wb_schedule();
    // First cycle from `earliest` at which a read can be sent: the adapter to the memory takes
    // no request while all the writes it can have in flight are
    int64_t read_send(int64_t earliest);
    static bool in_regions(std::vector<Region> &regions, uint64_t addr);

    // The way holding the line of addr, or -1
    int find_way(uint64_t addr);
    // Allocates a way for the line of addr (the first free one, else the one of the LFSR)
    int alloc_way(uint64_t addr);
    uint8_t *line_data(uint64_t addr, int way);
    void invalidate_all();
    void invalidate_set(uint64_t addr);
    // Refills the line of addr from the next level; returns the status of the read and
    // gives its latency
    vp::IoReqStatus refill(uint64_t addr, int64_t *latency);
    // Copies into buf the bytes of the write buffer in [addr, addr + size)
    void overlay_wbuffer(uint64_t addr, uint8_t *buf, uint64_t size);
    // Applies to the state what happened up to now: writes sent, words freed
    void update(int64_t now);
    // Sends every write due at `until`, in order
    void send_writes(int64_t until);
    // Runs the write buffer until it is empty and sends every write, for an access which the
    // RTL only does once the write buffer is empty
    void drain();
    void send_write(WriteTx &tx);
    void flush(int64_t now);
    int64_t estimated_latency(uint64_t addr);
    void learn_latency(uint64_t addr, int64_t latency);
    vp::IoReq *alloc_write_req();

    WtDcacheConfig cfg;
    vp::Trace trace;
    vp::IoSlave input{&WtDcache::req};
    vp::IoMaster output{&WtDcache::retry, &WtDcache::resp};
    vp::WireSlave<int64_t> ctrl_itf;
    vp::WireSlave<uint64_t> inval_itf;
    vp::ClockEvent write_event;

    std::vector<Region> cached_regions;
    std::vector<Region> ni_regions;

    int nb_sets;
    int line_bits;
    int set_bits;
    int word_size;
    // Tag of each way of each set, set-major, its valid bit and its data
    std::vector<uint64_t> tags;
    std::vector<bool> valid;
    std::vector<uint8_t> data;
    uint8_t lfsr;
    bool enabled;

    // Cycle at which the cache can take the next load
    int64_t load_free;
    // Cycle at which the result of the last load is there: the stores issued after it are
    // committed, and leave the store buffer, only after it
    int64_t last_load_done;
    // Cycle at which the miss unit can send the next read (or atomic)
    int64_t mshr_free;
    // Cycle at which the last flush is over
    int64_t flush_end;

    std::deque<SbEntry> store_buffer;
    int64_t last_sb_leave;
    WbState wb;

    // Writes waiting for their cycle, sorted by cycle (one write is sent per cycle); a few
    // at most
    std::deque<WriteTx> write_txs;
    // Write denied by the next level, re-sent on retry, then the rest of its word and the
    // writes due after it
    vp::IoReq *denied_write;
    WriteTx denied_rest;

    // Requests of the cache to the next level
    vp::IoReq refill_req;
    std::vector<uint8_t> refill_data;
    std::vector<vp::IoReq *> free_write_reqs;
    std::unordered_set<vp::IoReq *> write_reqs;
    // Latency of the next level, per 256 MB region, as last seen, and the last region looked
    // up
    std::unordered_map<uint64_t, int64_t> region_latency;
    uint64_t last_region;
    int64_t last_region_latency;
    // The last line found, and its way (most accesses are to the line of the previous one)
    uint64_t last_line;
    int last_way;

    int64_t nb_loads, nb_misses, nb_uncached, nb_stores, nb_store_stalls, nb_flushes;
};


WtDcache::WtDcache(vp::ComponentConf &config)
    : vp::Component(config, this->cfg), write_event(this, &WtDcache::write_handler)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->new_slave_port("input", &this->input);
    this->new_master_port("output", &this->output);
    this->ctrl_itf.set_sync_meth(&WtDcache::ctrl_sync);
    this->ctrl_itf.set_sync_back_meth(&WtDcache::ctrl_sync_back);
    this->new_slave_port("ctrl", &this->ctrl_itf);
    this->inval_itf.set_sync_meth(&WtDcache::inval_sync);
    this->new_slave_port("inval", &this->inval_itf);

    for (size_t i = 0; i < this->cfg.cached_regions_count; i++)
    {
        this->cached_regions.push_back({(uint64_t)this->cfg.cached_regions[i].base,
            (uint64_t)this->cfg.cached_regions[i].size});
    }
    for (size_t i = 0; i < this->cfg.ni_regions_count; i++)
    {
        this->ni_regions.push_back({(uint64_t)this->cfg.ni_regions[i].base,
            (uint64_t)this->cfg.ni_regions[i].size});
    }

    this->nb_sets = this->cfg.size / this->cfg.ways / this->cfg.line_size;
    if (this->nb_sets * this->cfg.ways * this->cfg.line_size != this->cfg.size ||
        (this->nb_sets & (this->nb_sets - 1)) != 0 ||
        (this->cfg.line_size & (this->cfg.line_size - 1)) != 0 ||
        (this->cfg.ways & (this->cfg.ways - 1)) != 0)
    {
        this->trace.fatal("Invalid geometry (size: %d, ways: %d, line size: %d)\n",
            this->cfg.size, this->cfg.ways, this->cfg.line_size);
    }
    this->word_size = this->cfg.wbuffer_word_size;
    if (this->word_size > 64 || (this->word_size & (this->word_size - 1)) != 0)
    {
        this->trace.fatal("Invalid write buffer word size (%d)\n", this->word_size);
    }
    this->line_bits = __builtin_ctz(this->cfg.line_size);
    this->set_bits = __builtin_ctz(this->nb_sets);
    this->tags.resize(this->nb_sets * this->cfg.ways);
    this->valid.resize(this->nb_sets * this->cfg.ways);
    this->data.resize(this->cfg.size);
    if (this->cfg.wbuffer_depth > 32 ||
        (this->cfg.wbuffer_depth & (this->cfg.wbuffer_depth - 1)) != 0)
    {
        this->trace.fatal("Invalid write buffer depth (%d)\n", this->cfg.wbuffer_depth);
    }
    this->wb.slots.resize(this->cfg.wbuffer_depth);
    this->refill_data.resize(this->cfg.line_size);
    this->denied_write = nullptr;
    this->denied_rest.mask = 0;
}


void WtDcache::reset(bool active)
{
    if (active)
    {
        std::fill(this->valid.begin(), this->valid.end(), false);
        this->lfsr = 0xFF;
        this->enabled = true;
        this->load_free = 0;
        this->last_load_done = 0;
        this->mshr_free = 0;
        this->flush_end = 0;
        this->store_buffer.clear();
        this->last_sb_leave = -1;
        for (WbSlot &slot : this->wb.slots)
        {
            slot.word = 0;
            slot.valid = slot.dirty = slot.txblock = 0;
            slot.ready = 0;
            slot.write_cycles = 0;
            slot.ni = false;
            slot.seq = 0;
        }
        this->wb.txs.clear();
        this->wb.valid_mask = this->wb.send_mask = this->wb.ni_mask = 0;
        this->wb.next_valid = false;
        this->wb.rr = 0;
        this->wb.cycle = 0;
        this->wb.last_send = -1;
        this->wb.last_done = 0;
        this->wb.seq = 0;
        this->write_txs.clear();
        this->write_event.cancel();
        this->region_latency.clear();
        this->last_region = UINT64_MAX;
        this->last_line = UINT64_MAX;
        this->nb_loads = this->nb_misses = this->nb_uncached = 0;
        this->nb_stores = this->nb_store_stalls = this->nb_flushes = 0;
    }
}


bool WtDcache::in_regions(std::vector<Region> &regions, uint64_t addr)
{
    for (Region &region : regions)
    {
        if (addr - region.base < region.size)
        {
            return true;
        }
    }
    return false;
}


// ---- lines -------------------------------------------------------------------------

int WtDcache::find_way(uint64_t addr)
{
    uint64_t line = addr >> this->line_bits;
    if (line == this->last_line)
    {
        return this->last_way;
    }
    int set = line & (this->nb_sets - 1);
    uint64_t tag = line >> this->set_bits;
    int ways = this->cfg.ways;
    int first = set * ways;

    for (int i = 0; i < ways; i++)
    {
        if (this->valid[first + i] && this->tags[first + i] == tag)
        {
            this->last_line = line;
            this->last_way = i;
            return i;
        }
    }
    return -1;
}


int WtDcache::alloc_way(uint64_t addr)
{
    uint64_t line = addr >> this->line_bits;
    int set = line & (this->nb_sets - 1);
    int ways = this->cfg.ways;
    int first = set * ways;

    // The first free way, else the one of the LFSR, which then moves on
    int way = -1;
    for (int i = 0; i < ways; i++)
    {
        if (!this->valid[first + i])
        {
            way = i;
            break;
        }
    }
    if (way == -1)
    {
        way = this->lfsr & (ways - 1);
        this->lfsr = (this->lfsr >> 1) ^ ((this->lfsr & 1) ? this->cfg.lfsr_mask : 0);
    }
    this->valid[first + way] = true;
    this->tags[first + way] = line >> this->set_bits;
    this->last_line = UINT64_MAX;
    return way;
}


uint8_t *WtDcache::line_data(uint64_t addr, int way)
{
    int set = (addr >> this->line_bits) & (this->nb_sets - 1);
    return &this->data[((uint64_t)set * this->cfg.ways + way) << this->line_bits];
}


void WtDcache::invalidate_all()
{
    std::fill(this->valid.begin(), this->valid.end(), false);
    this->last_line = UINT64_MAX;
}


void WtDcache::invalidate_set(uint64_t addr)
{
    int set = (addr >> this->line_bits) & (this->nb_sets - 1);
    std::fill(this->valid.begin() + set * this->cfg.ways,
        this->valid.begin() + (set + 1) * this->cfg.ways, false);
    this->last_line = UINT64_MAX;
}


vp::IoReqStatus WtDcache::refill(uint64_t addr, int64_t *latency)
{
    uint64_t base = addr & ~(uint64_t)(this->cfg.line_size - 1);
    vp::IoReq *req = &this->refill_req;
    req->prepare();
    req->set_addr(base);
    req->set_size(this->cfg.line_size);
    req->set_data(this->refill_data.data());
    req->set_opcode(vp::IoReqOpcode::READ);
    req->initiator = this;

    vp::IoReqStatus status = this->output.req(req);
    if (status != vp::IO_REQ_DONE)
    {
        this->trace.fatal("The next level must answer refills synchronously\n");
    }
    *latency = req->get_full_latency();
    if (req->get_resp_status() != vp::IO_RESP_OK)
    {
        return vp::IO_REQ_DONE;
    }
    this->learn_latency(base, *latency);

    // The bytes of the write buffer are newer than the ones of the next level
    this->overlay_wbuffer(base, this->refill_data.data(), this->cfg.line_size);
    int way = this->alloc_way(base);
    memcpy(this->line_data(base, way), this->refill_data.data(), this->cfg.line_size);
    return vp::IO_REQ_DONE;
}


// ---- write buffer data --------------------------------------------------------------

void WtDcache::overlay_wbuffer(uint64_t addr, uint8_t *buf, uint64_t size)
{
    // The bytes not in the next level yet: the ones of the writes waiting for their cycle,
    // oldest first, then the words of the write buffer, newer
    if (this->wb.valid_mask == 0 && this->write_txs.empty() && this->denied_write == nullptr &&
        this->denied_rest.mask == 0)
    {
        return;
    }
    auto overlay = [&](uint64_t word, uint64_t mask, const uint8_t *data)
    {
        uint64_t word_addr = word * this->word_size;
        if (word_addr >= addr + size || word_addr + this->word_size <= addr)
        {
            return;
        }
        for (int i = 0; i < this->word_size; i++)
        {
            uint64_t byte_addr = word_addr + i;
            if (((mask >> i) & 1) && byte_addr >= addr && byte_addr < addr + size)
            {
                buf[byte_addr - addr] = data[i];
            }
        }
    };
    if (this->denied_write != nullptr)
    {
        uint64_t req_addr = this->denied_write->get_addr();
        uint64_t req_size = this->denied_write->get_size();
        uint64_t word = req_addr / this->word_size;
        uint8_t data[64];
        int offset = req_addr & (this->word_size - 1);
        memcpy(data + offset, this->denied_write->get_data(), req_size);
        overlay(word, (((uint64_t)1 << req_size) - 1) << offset, data);
    }
    if (this->denied_rest.mask != 0)
    {
        overlay(this->denied_rest.word, this->denied_rest.mask, this->denied_rest.data);
    }
    for (WriteTx &tx : this->write_txs)
    {
        overlay(tx.word, tx.mask, tx.data);
    }
    uint64_t first_word = addr / this->word_size;
    uint64_t last_word = (addr + size - 1) / this->word_size;
    for (uint32_t m = this->wb.valid_mask; m; m &= m - 1)
    {
        WbSlot &slot = this->wb.slots[__builtin_ctz(m)];
        if (slot.word >= first_word && slot.word <= last_word)
        {
            overlay(slot.word, slot.valid, slot.data);
        }
    }
}


void WtDcache::update(int64_t now)
{
    this->wb_advance(this->wb, now, true);
    this->send_writes(now);
    this->wb_schedule();
}


void WtDcache::drain()
{
    while (true)
    {
        int64_t cycle = this->wb_next(this->wb, this->wb.cycle);
        if (cycle == INT64_MAX)
        {
            break;
        }
        this->wb_step(this->wb, cycle, true);
        this->wb.cycle = cycle + 1;
    }
    this->send_writes(INT64_MAX);
}


void WtDcache::send_writes(int64_t until)
{
    size_t sent = 0;
    while (this->denied_write == nullptr && sent < this->write_txs.size() &&
        this->write_txs[sent].cycle <= until)
    {
        this->send_write(this->write_txs[sent]);
        sent++;
    }
    if (sent > 0)
    {
        this->write_txs.erase(this->write_txs.begin(), this->write_txs.begin() + sent);
    }
}


vp::IoReq *WtDcache::alloc_write_req()
{
    vp::IoReq *req;
    if (this->free_write_reqs.empty())
    {
        req = new vp::IoReq();
        req->set_data(new uint8_t[64]);
        this->write_reqs.insert(req);
    }
    else
    {
        req = this->free_write_reqs.back();
        this->free_write_reqs.pop_back();
    }
    return req;
}


void WtDcache::send_write(WriteTx &tx)
{
    uint64_t word_addr = tx.word * this->word_size;

    // One write per run of contiguous bytes
    int i = 0;
    while (i < this->word_size)
    {
        if (((tx.mask >> i) & 1) == 0)
        {
            i++;
            continue;
        }
        int first = i;
        while (i < this->word_size && ((tx.mask >> i) & 1))
        {
            i++;
        }

        vp::IoReq *req = this->alloc_write_req();
        uint8_t *buffer = req->get_data();
        req->prepare();
        req->set_data(buffer);
        req->set_addr(word_addr + first);
        req->set_size(i - first);
        req->set_opcode(vp::IoReqOpcode::WRITE);
        req->initiator = this;
        memcpy(buffer, &tx.data[first], i - first);

        this->trace.msg(vp::Trace::LEVEL_TRACE, "Write (addr: 0x%lx, size: %d)\n",
            word_addr + first, i - first);

        vp::IoReqStatus status = this->output.req(req);
        if (status == vp::IO_REQ_DONE)
        {
            if (req->get_resp_status() != vp::IO_RESP_OK)
            {
                this->trace.force_warning("Write error (addr: 0x%lx, size: %d)\n",
                    word_addr + first, i - first);
            }
            else
            {
                this->learn_latency(word_addr, req->get_full_latency());
            }
            this->free_write_reqs.push_back(req);
        }
        else if (status == vp::IO_REQ_DENIED)
        {
            // Re-sent on retry, then the rest of this word, then the next writes
            this->denied_write = req;
            this->denied_rest = tx;
            this->denied_rest.mask = i < 64 ? tx.mask & ~(((uint64_t)1 << i) - 1) : 0;
            return;
        }
        // GRANTED: the request comes back through resp()
    }
}


void WtDcache::write_handler(vp::Block *__this, vp::ClockEvent *event)
{
    WtDcache *_this = (WtDcache *)__this;
    _this->update(_this->clock.get_cycles());
}


void WtDcache::wb_schedule()
{
    int64_t next = this->wb_next(this->wb, this->wb.cycle);
    if (!this->write_txs.empty() && this->denied_write == nullptr)
    {
        next = std::min(next, this->write_txs.front().cycle);
    }
    if (next != INT64_MAX)
    {
        int64_t now = this->clock.get_cycles();
        this->write_event.enqueue(std::max((int64_t)1, next - now));
    }
}


int64_t WtDcache::estimated_latency(uint64_t addr)
{
    uint64_t region = addr >> 28;
    if (region != this->last_region)
    {
        auto it = this->region_latency.find(region);
        this->last_region = region;
        this->last_region_latency = it == this->region_latency.end() ? 0 : it->second;
    }
    return this->last_region_latency;
}


void WtDcache::learn_latency(uint64_t addr, int64_t latency)
{
    uint64_t region = addr >> 28;
    if (region == this->last_region)
    {
        if (latency == this->last_region_latency)
        {
            return;
        }
        this->last_region_latency = latency;
    }
    this->region_latency[region] = latency;
}


// ---- timing ---------------------------------------------------------------------------

int64_t WtDcache::load_start(uint64_t addr, int64_t now, bool cached)
{
    this->nb_loads++;
    int64_t start = std::max(std::max(now, this->load_free), this->flush_end);

    // A store still in the store buffer at the same page offset: wait for it to leave
    for (SbEntry &entry : this->store_buffer)
    {
        if (entry.leave >= start &&
            ((entry.addr ^ addr) & this->cfg.alias_mask) == 0)
        {
            start = entry.leave + this->cfg.alias_delay;
        }
    }

    // A load to a non-idempotent region waits for the core to make it non-speculative
    if (!cached && in_regions(this->ni_regions, addr))
    {
        start += this->cfg.ni_load_delay;
    }
    return start;
}


int64_t WtDcache::load_hit(int64_t now, int64_t start)
{
    this->load_free = start + 1;
    this->last_load_done = std::max(this->last_load_done, start + this->cfg.hit_latency);
    return start + this->cfg.hit_latency - now;
}


int64_t WtDcache::load_send(int64_t start)
{
    // Miss or uncached read: through the miss unit
    return this->read_send(std::max(start + this->cfg.miss_delay, this->mshr_free));
}


int64_t WtDcache::load_done(uint64_t addr, int64_t now, bool cached, int64_t start,
    int64_t send, int64_t next_latency)
{
    // The cache takes no other load until the data is back
    if (cached)
    {
        this->nb_misses++;
    }
    else
    {
        this->nb_uncached++;
    }

    int64_t back = send + next_latency +
        (cached ? this->cfg.refill_latency : this->cfg.uncached_latency);
    this->mshr_free = back;
    int64_t done = back + this->cfg.refill_end;
    this->load_free = done;
    this->last_load_done = std::max(this->last_load_done, done);

    this->trace.msg(vp::Trace::LEVEL_TRACE, "%s load (addr: 0x%lx, start: %ld, send: %ld, "
        "done: %ld)\n", cached ? "Miss" : "Uncached", addr, start, send, done);

    return done - now;
}


uint64_t WtDcache::write_chunk(uint64_t mask)
{
    // A naturally aligned block of 2 bytes or more goes in one write, else the lowest byte
    for (int size = this->word_size; size >= 2; size /= 2)
    {
        uint64_t block = size >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << size) - 1);
        for (int offset = 0; offset < this->word_size; offset += size)
        {
            if (mask == block << offset)
            {
                return mask;
            }
        }
    }
    return mask & (~mask + 1);
}


int WtDcache::wb_arbitrate(WbState &st, uint32_t req)
{
    // common_cells rr_arb_tree (FairArb): at each level of the tree, from the leaves, the
    // right input if it requests and the bit of rr for that level is set, else the left one
    // if it requests, so that the word of index rr goes if it requests. rr then moves to the
    // first word requesting after it, else to the first one from 0.
    int n = this->cfg.wbuffer_depth;
    int idx[32];
    bool rq[32];
    for (int i = 0; i < n; i++)
    {
        idx[i] = i;
        rq[i] = (req >> i) & 1;
    }
    for (int level = 0, width = n; width > 1; level++, width /= 2)
    {
        bool bit = (st.rr >> level) & 1;
        for (int j = 0; j < width / 2; j++)
        {
            bool sel = !rq[2 * j] || (rq[2 * j + 1] && bit);
            idx[j] = sel ? idx[2 * j + 1] : idx[2 * j];
            rq[j] = rq[2 * j] || rq[2 * j + 1];
        }
    }

    uint32_t upper = st.rr + 1 >= 32 ? 0 : req & ~(((uint32_t)2 << st.rr) - 1);
    st.rr = upper ? __builtin_ctz(upper) : __builtin_ctz(req);
    return idx[0];
}


int WtDcache::wb_in_flight(WbState &st, int64_t cycle, int64_t *first_end)
{
    int count = 0;
    *first_end = INT64_MAX;
    for (WbTx &tx : st.txs)
    {
        if (tx.send <= cycle && tx.end > cycle)
        {
            count++;
            *first_end = std::min(*first_end, tx.end);
        }
    }
    return count;
}


// The words which can be sent: dirty bytes, no write in flight, and for the ones of a
// non-idempotent region, the oldest of them only
uint32_t WtDcache::wb_candidates(WbState &st)
{
    uint32_t req = st.send_mask & ~st.ni_mask;
    if (st.ni_mask)
    {
        int ni_first = -1;
        for (uint32_t m = st.ni_mask; m; m &= m - 1)
        {
            int i = __builtin_ctz(m);
            if (ni_first == -1 || st.slots[i].seq < st.slots[ni_first].seq)
            {
                ni_first = i;
            }
        }
        req |= st.send_mask & (1u << ni_first);
    }
    return req;
}


void WtDcache::wb_slot_sync(WbState &st, int i)
{
    WbSlot &slot = st.slots[i];
    uint32_t bit = 1u << i;
    st.next_valid = false;
    st.valid_mask = slot.valid ? st.valid_mask | bit : st.valid_mask & ~bit;
    st.send_mask = slot.dirty && !slot.txblock ? st.send_mask | bit : st.send_mask & ~bit;
    st.ni_mask = slot.ni && slot.valid ? st.ni_mask | bit : st.ni_mask & ~bit;
}


int64_t WtDcache::wb_next(WbState &st, int64_t from)
{
    // Every term below is at least `from`, and the writes in flight only end at the cycles
    // it jumps to, so a result computed from an earlier cycle still holds while `from` has
    // not gone past it
    if (st.next_valid && st.next >= from)
    {
        return st.next;
    }
    int64_t next = INT64_MAX;
    if (st.txs.empty() && st.send_mask == 0)
    {
        // Nothing in flight, nothing to send
        st.next = next;
        st.next_valid = true;
        return next;
    }

    // A write released
    for (WbTx &tx : st.txs)
    {
        if (!tx.released)
        {
            next = std::min(next, std::max(tx.done, from));
        }
    }

    // A write sent: a word ready, a slot of the adapter free, one write per cycle
    uint32_t req = wb_candidates(st);
    if (req)
    {
        int64_t send = INT64_MAX;
        for (uint32_t m = req; m; m &= m - 1)
        {
            send = std::min(send, st.slots[__builtin_ctz(m)].ready);
        }
        send = std::max(std::max(send, from), st.last_send + 1);
        int64_t first_end;
        while (this->wb_in_flight(st, send, &first_end) >= this->cfg.max_write_tx)
        {
            send = first_end;
        }
        next = std::min(next, send);
    }
    st.next = next;
    st.next_valid = true;
    return next;
}


void WtDcache::wb_step(WbState &st, int64_t cycle, bool emit)
{
    st.next_valid = false;
    // The writes acknowledged: their bytes not stored again meanwhile leave the word, and go
    // to the line if the cache holds it; the word is free once it has no byte left
    for (WbTx &tx : st.txs)
    {
        if (tx.released || tx.done > cycle)
        {
            continue;
        }
        WbSlot &slot = st.slots[tx.slot];
        slot.txblock &= ~tx.mask;
        uint64_t freed = tx.mask & ~slot.dirty & slot.valid;
        if (emit && freed && this->enabled)
        {
            uint64_t word_addr = slot.word * this->word_size;
            int way = this->find_way(word_addr);
            if (way != -1)
            {
                uint8_t *line = this->line_data(word_addr, way) +
                    (word_addr & (this->cfg.line_size - 1));
                for (int i = 0; i < this->word_size; i++)
                {
                    if ((freed >> i) & 1)
                    {
                        line[i] = slot.data[i];
                    }
                }
            }
        }
        slot.valid &= ~freed;
        wb_slot_sync(st, tx.slot);
        tx.released = true;
        st.last_done = std::max(st.last_done, tx.done);
    }
    st.txs.erase(std::remove_if(st.txs.begin(), st.txs.end(),
        [cycle](const WbTx &tx) { return tx.released && tx.end <= cycle; }), st.txs.end());

    // One write sent, if a slot of the adapter is free: the next word of the round-robin
    // among the ones with dirty bytes, one aligned chunk of them
    int64_t first_end;
    if (st.last_send >= cycle ||
        this->wb_in_flight(st, cycle, &first_end) >= this->cfg.max_write_tx)
    {
        return;
    }
    uint32_t req = 0;
    for (uint32_t m = wb_candidates(st); m; m &= m - 1)
    {
        int i = __builtin_ctz(m);
        if (st.slots[i].ready <= cycle)
        {
            req |= 1u << i;
        }
    }
    if (req == 0)
    {
        return;
    }
    int index = this->wb_arbitrate(st, req);
    WbSlot &slot = st.slots[index];
    uint64_t chunk = this->cfg.write_chunks ? this->write_chunk(slot.dirty) : slot.dirty;
    slot.dirty &= ~chunk;
    slot.txblock |= chunk;
    wb_slot_sync(st, index);
    st.last_send = cycle;
    st.txs.push_back({index, chunk, cycle, cycle + slot.write_cycles + this->cfg.write_free_delay,
        cycle + slot.write_cycles + this->cfg.write_tx_turnaround, false});

    if (emit)
    {
        this->trace.msg(vp::Trace::LEVEL_TRACE, "Write sent (slot: %d, addr: 0x%lx, mask: 0x%lx, "
            "cycle: %ld, done: %ld)\n", index, slot.word * this->word_size, chunk, cycle,
            st.txs.back().done);
        WriteTx tx;
        tx.cycle = cycle;
        tx.word = slot.word;
        tx.mask = chunk;
        memcpy(tx.data, slot.data, this->word_size);
        this->write_txs.push_back(tx);
    }
}


void WtDcache::wb_advance(WbState &st, int64_t until, bool emit)
{
    while (true)
    {
        int64_t cycle = this->wb_next(st, st.cycle);
        if (cycle > until)
        {
            break;
        }
        this->wb_step(st, cycle, emit);
        st.cycle = cycle + 1;
    }
    st.cycle = std::max(st.cycle, until + 1);
}


int64_t WtDcache::read_send(int64_t earliest)
{
    // The adapter takes no read while all the writes it can have in flight are: the write
    // buffer is looked ahead on a copy
    int64_t first_end;
    if (wb_candidates(this->wb) == 0 &&
        this->wb_in_flight(this->wb, earliest, &first_end) < this->cfg.max_write_tx)
    {
        return earliest;
    }
    // (when a drain ran it past `earliest`, with the writes it sent by then)
    WbState st = this->wb;
    int64_t send = earliest;
    while (true)
    {
        this->wb_advance(st, send, false);
        if (this->wb_in_flight(st, send, &first_end) < this->cfg.max_write_tx)
        {
            return send;
        }
        send = first_end;
    }
}


int64_t WtDcache::store_word(uint64_t addr, uint8_t *bytes, int size, int64_t now)
{
    this->nb_stores++;
    uint64_t word = addr / this->word_size;
    int offset = addr & (this->word_size - 1);
    uint64_t mask = (size >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << size) - 1)) << offset;
    bool ni = in_regions(this->ni_regions, addr);
    int64_t write_cycles = this->estimated_latency(addr) +
        (ni ? this->cfg.ni_write_latency : this->cfg.write_latency);
    int64_t enter = now;

    // The store buffer: drop the stores which left, wait for a slot if it is full
    if (this->cfg.store_buffer_depth > 0)
    {
        while (!this->store_buffer.empty() && this->store_buffer.front().leave < now)
        {
            this->store_buffer.pop_front();
        }
        int depth = this->cfg.store_buffer_depth;
        if ((int)this->store_buffer.size() >= depth)
        {
            enter = std::max(enter,
                this->store_buffer[this->store_buffer.size() - depth].leave + 1);
            this->nb_store_stalls++;
        }
    }

    int64_t leave = std::max(std::max(enter, this->last_load_done) + this->cfg.store_commit_delay,
        this->last_sb_leave + 1);

    // The write buffer, simulated up to the cycle the store reaches it (included: a write
    // sent at that cycle does not carry it)
    int64_t at = std::max(leave, this->wb.cycle - 1);
    this->wb_advance(this->wb, at, true);

    // Merged into the word if the write buffer holds it, else into the first free word,
    // once there is one. A store to a non-idempotent region (a device register) is never
    // merged, so that the device gets every write, in order.
    WbSlot *slot = nullptr;
    if (!ni)
    {
        for (uint32_t m = this->wb.valid_mask & ~this->wb.ni_mask; m; m &= m - 1)
        {
            WbSlot &candidate = this->wb.slots[__builtin_ctz(m)];
            if (candidate.word == word)
            {
                slot = &candidate;
                break;
            }
        }
    }
    if (slot == nullptr)
    {
        while (true)
        {
            uint32_t free_slots = ~this->wb.valid_mask &
                (uint32_t)(((uint64_t)1 << this->cfg.wbuffer_depth) - 1);
            if (free_slots)
            {
                slot = &this->wb.slots[__builtin_ctz(free_slots)];
            }
            if (slot != nullptr)
            {
                break;
            }
            int64_t cycle = this->wb_next(this->wb, this->wb.cycle);
            if (cycle == INT64_MAX)
            {
                this->trace.fatal("Write buffer full without any write to send\n");
            }
            this->wb_step(this->wb, cycle, true);
            this->wb.cycle = cycle + 1;
            at = cycle;
            // The store leaves the store buffer once a word is free
            leave = std::max(leave, at);
        }
        slot->word = word;
        slot->dirty = 0;
        slot->txblock = 0;
        slot->ni = ni;
        slot->seq = this->wb.seq++;
    }

    if (slot->dirty == 0)
    {
        slot->ready = at + this->cfg.write_send_delay;
    }
    slot->dirty |= mask;
    slot->valid |= mask;
    slot->write_cycles = write_cycles;
    for (int i = 0; i < size; i++)
    {
        slot->data[offset + i] = bytes[i];
    }
    wb_slot_sync(this->wb, slot - this->wb.slots.data());

    this->last_sb_leave = leave;
    if (this->cfg.store_buffer_depth > 0)
    {
        this->store_buffer.push_back({addr, leave});
    }

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Store (addr: 0x%lx, size: %d, enter: %ld, "
        "leave: %ld, slot: %d)\n", addr, size, enter, leave, (int)(slot - this->wb.slots.data()));

    this->wb_schedule();
    return enter - now;
}


int64_t WtDcache::drain_cycle()
{
    // The write buffer run on a copy until it is empty
    WbState st = this->wb;
    while (true)
    {
        int64_t cycle = this->wb_next(st, st.cycle);
        if (cycle == INT64_MAX)
        {
            break;
        }
        this->wb_step(st, cycle, false);
        st.cycle = cycle + 1;
    }
    return std::max(std::max(this->last_sb_leave, this->flush_end), st.last_done);
}


int64_t WtDcache::amo_timing(int64_t now, int64_t next_latency, bool lrsc, bool sc_failed)
{
    // Atomics are done at commit by the miss unit, once the stores are written
    int64_t start = std::max(std::max(now + this->cfg.store_commit_delay, this->drain_cycle()),
        std::max(this->mshr_free, this->load_free));
    // The latency of the target memory, once per access the atomic makes to it, none for a
    // store-conditional which fails if the atomics filter answers it
    int64_t done;
    if (sc_failed && this->cfg.sc_fail_latency >= 0)
    {
        done = start + this->cfg.sc_fail_latency;
    }
    else
    {
        done = start + (lrsc ? next_latency : next_latency * this->cfg.amo_accesses) +
            (lrsc ? this->cfg.lrsc_latency : this->cfg.amo_latency);
    }
    this->mshr_free = done;
    this->load_free = done;
    this->last_load_done = std::max(this->last_load_done, done);
    return done - now;
}


void WtDcache::flush(int64_t now)
{
    // The miss unit waits for the writes, then invalidates one set per cycle
    this->nb_flushes++;
    int64_t start = std::max(now, this->drain_cycle());
    this->flush_end = start + this->nb_sets;
    this->mshr_free = std::max(this->mshr_free, this->flush_end);
    this->invalidate_all();
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Flush (start: %ld, end: %ld)\n", start,
        this->flush_end);
}


// ---- accesses -------------------------------------------------------------------------

vp::IoReqStatus WtDcache::handle_load(vp::IoReq *req, int64_t now)
{
    uint64_t addr = req->get_addr();
    uint64_t size = req->get_size();
    uint8_t *data = req->get_data();
    bool cached = this->enabled && in_regions(this->cached_regions, addr);
    int64_t start = this->load_start(addr, now, cached);

    if (cached)
    {
        uint64_t line_size = this->cfg.line_size;
        uint64_t first = addr & ~(line_size - 1);
        bool hit = true;
        for (uint64_t line = first; line < addr + size; line += line_size)
        {
            hit = hit && this->find_way(line) != -1;
        }

        int64_t latency;
        if (hit)
        {
            latency = this->load_hit(now, start);
        }
        else
        {
            // The lines missing are refilled by a read sent at `send`: the writes sent
            // before are in the next level when it reads
            int64_t send = this->load_send(start);
            this->send_writes(send);
            int64_t next_latency = 0;
            for (uint64_t line = first; line < addr + size; line += line_size)
            {
                if (this->find_way(line) != -1)
                {
                    continue;
                }
                int64_t line_latency;
                this->refill(line, &line_latency);
                next_latency = std::max(next_latency, line_latency);
                if (this->refill_req.get_resp_status() != vp::IO_RESP_OK)
                {
                    req->set_resp_status(vp::IO_RESP_INVALID);
                    req->inc_latency(this->load_done(addr, now, true, start, send,
                        next_latency));
                    return vp::IO_REQ_DONE;
                }
            }
            latency = this->load_done(addr, now, true, start, send, next_latency);
        }

        // The data of the lines, with the bytes of the write buffer over it
        for (uint64_t line = first; line < addr + size; line += line_size)
        {
            uint8_t *line_bytes = this->line_data(line, this->find_way(line));
            uint64_t from = std::max(line, addr);
            uint64_t to = std::min(line + line_size, addr + size);
            memcpy(data + (from - addr), line_bytes + (from - line), to - from);
        }
        this->overlay_wbuffer(addr, data, size);

        req->inc_latency(latency);
        return vp::IO_REQ_DONE;
    }

    // Uncached: the request goes on as it is, once the writes sent before its read are in
    // the next level. A load to a non-idempotent region is sent once the write buffer is
    // empty (CVA6 WAIT_WB_EMPTY), and does not see its bytes since the region is not memory.
    bool ni = in_regions(this->ni_regions, addr);
    int64_t send = this->load_send(start);
    if (ni)
    {
        this->drain();
    }
    else
    {
        this->send_writes(send);
    }

    vp::IoReqStatus status = this->output.req(req);
    if (status != vp::IO_REQ_DONE)
    {
        // Answered later (or denied) by the next level: its timing is the one of the
        // response, the request is passed through
        return status;
    }
    if (!ni)
    {
        this->overlay_wbuffer(addr, data, size);
    }
    int64_t next_latency = req->get_full_latency();
    this->learn_latency(addr, next_latency);
    int64_t latency = this->load_done(addr, now, false, start, send, next_latency);
    req->inc_latency(latency - req->get_full_latency());
    return vp::IO_REQ_DONE;
}


vp::IoReqStatus WtDcache::handle_store(vp::IoReq *req, int64_t now)
{
    uint64_t addr = req->get_addr();
    uint64_t size = req->get_size();
    uint8_t *data = req->get_data();

    // One store per word of the write buffer it writes
    int64_t latency = 0;
    uint64_t offset = 0;
    while (offset < size)
    {
        uint64_t piece_addr = addr + offset;
        uint64_t piece_size = std::min(size - offset,
            this->word_size - (piece_addr & (this->word_size - 1)));
        latency = std::max(latency,
            this->store_word(piece_addr, data + offset, piece_size, now));
        offset += piece_size;
    }

    req->inc_latency(latency);
    return vp::IO_REQ_DONE;
}


vp::IoReqStatus WtDcache::handle_amo(vp::IoReq *req, int64_t now)
{
    // Done by the next level once every store is written. The line is invalidated (CVA6:
    // its whole set), so that the cache does not keep a stale copy.
    vp::IoReqOpcode opcode = req->get_opcode();
    this->drain();
    this->invalidate_set(req->get_addr());

    vp::IoReqStatus status = this->output.req(req);
    if (status != vp::IO_REQ_DONE)
    {
        return status;
    }

    // A store-conditional returns 0 if it succeeded
    bool sc_failed = false;
    if (opcode == vp::IoReqOpcode::SC && req->get_second_data() != nullptr)
    {
        uint64_t result = 0;
        memcpy(&result, req->get_second_data(), std::min((uint64_t)8, req->get_size()));
        sc_failed = result != 0;
    }
    int64_t latency = this->amo_timing(now, req->get_full_latency(),
        opcode == vp::IoReqOpcode::LR || opcode == vp::IoReqOpcode::SC, sc_failed);
    req->inc_latency(latency - req->get_full_latency());
    return vp::IO_REQ_DONE;
}


vp::IoReqStatus WtDcache::req(vp::Block *__this, vp::IoReq *req)
{
    WtDcache *_this = (WtDcache *)__this;
    int64_t now = _this->clock.get_cycles();

    _this->update(now);

    vp::IoReqOpcode opcode = req->get_opcode();
    if (opcode == vp::IoReqOpcode::READ)
    {
        return _this->handle_load(req, now);
    }
    else if (opcode == vp::IoReqOpcode::WRITE)
    {
        return _this->handle_store(req, now);
    }
    else
    {
        return _this->handle_amo(req, now);
    }
}


vp::IoRespAck WtDcache::resp(vp::Block *__this, vp::IoReq *req)
{
    WtDcache *_this = (WtDcache *)__this;
    if (_this->write_reqs.count(req))
    {
        // A write of the write buffer
        if (req->get_resp_status() != vp::IO_RESP_OK)
        {
            _this->trace.force_warning("Write error (addr: 0x%lx, size: %ld)\n",
                req->get_addr(), req->get_size());
        }
        _this->free_write_reqs.push_back(req);
        return vp::IO_RESP_ACCEPTED;
    }
    // A request of the core passed through
    return _this->input.resp(req);
}


void WtDcache::retry(vp::Block *__this, vp::IoRetryChannel channel)
{
    WtDcache *_this = (WtDcache *)__this;
    if (_this->denied_write != nullptr)
    {
        vp::IoReq *req = _this->denied_write;
        _this->denied_write = nullptr;
        vp::IoReqStatus status = _this->output.req(req);
        if (status == vp::IO_REQ_DENIED)
        {
            _this->denied_write = req;
            return;
        }
        if (status == vp::IO_REQ_DONE)
        {
            _this->free_write_reqs.push_back(req);
        }
        if (_this->denied_rest.mask != 0)
        {
            WriteTx rest = _this->denied_rest;
            _this->denied_rest.mask = 0;
            _this->send_write(rest);
            if (_this->denied_write != nullptr)
            {
                return;
            }
        }
        _this->send_writes(_this->clock.get_cycles());
    }
    _this->input.retry(channel);
}


// ---- control ----------------------------------------------------------------------------

void WtDcache::ctrl_sync(vp::Block *__this, int64_t value)
{
    WtDcache *_this = (WtDcache *)__this;
    int64_t now = _this->clock.get_cycles();
    _this->update(now);

    switch (value)
    {
        case DCACHE_CTRL_FENCE:
            if (_this->cfg.flush_on_fence)
            {
                _this->flush(now);
            }
            break;

        case DCACHE_CTRL_FENCE_I:
            // The instruction fetch reads the next level directly
            _this->drain();
            if (_this->cfg.flush_on_fence_i)
            {
                _this->flush(now);
            }
            break;

        case DCACHE_CTRL_FLUSH:
            _this->flush(now);
            break;

        case DCACHE_CTRL_ENABLE:
            if (!_this->enabled)
            {
                _this->flush(now);
                _this->enabled = true;
            }
            break;

        case DCACHE_CTRL_DISABLE:
            _this->enabled = false;
            break;
    }
}


void WtDcache::ctrl_sync_back(vp::Block *__this, int64_t *value)
{
    WtDcache *_this = (WtDcache *)__this;
    *value = _this->drain_cycle();
}


void WtDcache::inval_sync(vp::Block *__this, uint64_t addr)
{
    WtDcache *_this = (WtDcache *)__this;
    int way = _this->find_way(addr);
    if (way != -1)
    {
        uint64_t line = addr >> _this->line_bits;
        int set = line & (_this->nb_sets - 1);
        _this->valid[set * _this->cfg.ways + way] = false;
        _this->last_line = UINT64_MAX;
    }
}


// ---- debug backdoor ---------------------------------------------------------------------

static vp::DebugMemIf *downstream_debug_mem(vp::IoMaster &itf)
{
    std::vector<vp::SlavePort *> finals = itf.get_final_ports();
    if (finals.empty() || finals[0]->get_owner() == nullptr)
    {
        return nullptr;
    }
    return finals[0]->get_owner()->debug_mem_if();
}


int WtDcache::debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size, bool is_write)
{
    vp::DebugMemIf *child = downstream_debug_mem(this->output);
    if (child == nullptr)
    {
        return -1;
    }

    int err = child->debug_mem_access(addr, data, size, is_write);
    if (err != 0)
    {
        return err;
    }

    uint64_t line_size = this->cfg.line_size;
    uint64_t first = addr & ~(line_size - 1);
    for (uint64_t line = first; line < addr + size; line += line_size)
    {
        int way = this->find_way(line);
        if (way == -1)
        {
            continue;
        }
        uint8_t *line_bytes = this->line_data(line, way);
        uint64_t start = std::max(line, addr);
        uint64_t end = std::min(line + line_size, addr + size);
        if (is_write)
        {
            memcpy(line_bytes + (start - line), data + (start - addr), end - start);
        }
        else
        {
            memcpy(data + (start - addr), line_bytes + (start - line), end - start);
        }
    }

    if (!is_write)
    {
        this->overlay_wbuffer(addr, data, size);
        return 0;
    }

    // The bytes written replace the ones of the stores not yet written, so that these do
    // not overwrite them later
    for (WbSlot &slot : this->wb.slots)
    {
        uint64_t word_addr = slot.word * this->word_size;
        for (int i = 0; slot.valid && i < this->word_size; i++)
        {
            if (word_addr + i >= addr && word_addr + i < addr + size)
            {
                slot.data[i] = data[word_addr + i - addr];
            }
        }
    }
    for (WriteTx &tx : this->write_txs)
    {
        uint64_t word_addr = tx.word * this->word_size;
        for (int i = 0; i < this->word_size; i++)
        {
            if (word_addr + i >= addr && word_addr + i < addr + size)
            {
                tx.data[i] = data[word_addr + i - addr];
            }
        }
    }
    return 0;
}


extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new WtDcache(config);
}
