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
 * Timing model: analytic. The state is a set of cycles at which the resources become free,
 * updated in the order the accesses arrive, which is their program order since the core
 * sends them in order; an access never changes the timing of an older one. The only event
 * is the one sending the writes of the write buffer at their cycle.
 *
 * Simplifications:
 * - The functional part of an access is done when the core sends it. A load or a refill
 *   thus reads the next level at that cycle, not at the cycle the timing model sends it.
 * - The writes waiting in the write buffer are sent at once, before their cycle, when a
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

    // The data of a word of the write buffer, from its first store until the write buffer
    // frees it. Loads see its bytes over the ones of the cache and of the next level.
    struct WbData
    {
        uint64_t word;
        uint8_t data[64];
        uint64_t mask;
        int64_t free_at;
    };

    // A word of the write buffer, timing part. It is valid from its first store until
    // free_at.
    struct WbEntry
    {
        uint64_t word;
        // Cycle at which the last write of the word was sent, and the one of its
        // acknowledge. A store reaching the word before sent_at merges into that write.
        int64_t sent_at;
        int64_t ack_at;
        int64_t free_at;
        // Its data, while it holds a word
        WbData *data;
        // The writes reserved for the word since all its writes were last sent, in order,
        // with the dirty bytes each carries; the last one is at sent_at
        struct Tx
        {
            int64_t send;
            uint64_t mask;
        };
        std::vector<Tx> chain;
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
    int64_t amo_timing(int64_t now, int64_t next_latency, bool lrsc);
    // Cycle at which every store of the store buffer and of the write buffer is written
    int64_t drain_cycle();
    // Write of a word sent at the earliest at `earliest`: allocates a write in flight, and
    // returns the cycle it is sent
    int64_t write_send(int64_t earliest, int64_t write_cycles);
    // The bytes of mask one write carries (write_chunks)
    uint64_t write_chunk(uint64_t mask);
    // Merges the bytes of mask into the writes of the entry not sent at leave, and
    // returns the cycle of the first of them
    int64_t write_chain_merge(WbEntry &entry, uint64_t mask, int64_t leave,
        int64_t write_cycles);
    // Number of writes in flight at `cycle`, the earliest end among them, and whether one is
    // sent at that cycle
    int writes_in_flight(int64_t cycle, int64_t *first_end, bool *sent_there);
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
    // Empties the write buffer at once: sends every write and frees every word, for an
    // access which the RTL only does once the write buffer is empty
    void drain();
    // Frees the words of the write buffer whose free cycle is before `until`
    void free_words(int64_t until);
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
    std::vector<WbEntry> wbuffer;
    // Writes in flight, as [send cycle, cycle their slot is free): at most max_write_tx at a
    // time, one sent per cycle, in any order (a word waiting for the acknowledge of its
    // previous write does not hold the others)
    std::vector<std::pair<int64_t, int64_t>> write_txs_flight;
    // Cycle at which the last write to a non-idempotent region is sent: they are sent in order
    int64_t last_ni_send;

    // Data of the words of the write buffer, oldest first, and the ones freed, kept for reuse
    // (moved between the lists, never reallocated)
    std::list<WbData> wb_data;
    std::list<WbData> wb_data_free;
    // Earliest free_at of wb_data (may be early: then nothing is freed and it is recomputed)
    int64_t next_free;
    // Writes waiting for their cycle, sorted by cycle (one write is sent per cycle); a few
    // at most
    std::vector<WriteTx> write_txs;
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
    this->wbuffer.resize(this->cfg.wbuffer_depth);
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
        for (WbEntry &entry : this->wbuffer)
        {
            entry.word = 0;
            entry.sent_at = 0;
            entry.ack_at = 0;
            entry.free_at = 0;
            entry.data = nullptr;
            entry.chain.clear();
        }
        this->write_txs_flight.clear();
        this->last_ni_send = -1;
        this->wb_data_free.splice(this->wb_data_free.end(), this->wb_data);
        this->next_free = INT64_MAX;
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
    // Oldest first, so that the newest bytes win
    for (WbData &word : this->wb_data)
    {
        uint64_t word_addr = word.word * this->word_size;
        if (word_addr >= addr + size || word_addr + this->word_size <= addr)
        {
            continue;
        }
        for (int i = 0; i < this->word_size; i++)
        {
            uint64_t byte_addr = word_addr + i;
            if (((word.mask >> i) & 1) && byte_addr >= addr && byte_addr < addr + size)
            {
                buf[byte_addr - addr] = word.data[i];
            }
        }
    }
}


void WtDcache::update(int64_t now)
{
    this->send_writes(now);
    this->free_words(now);
}


void WtDcache::drain()
{
    this->send_writes(INT64_MAX);
    this->free_words(INT64_MAX);
}


void WtDcache::free_words(int64_t now)
{
    // The words freed: their bytes go to the line, if the cache holds it (in the RTL, at
    // the acknowledge of their write)
    if (now >= this->next_free)
    {
        int64_t next = INT64_MAX;
        for (auto it = this->wb_data.begin(); it != this->wb_data.end();)
        {
            if (it->free_at <= now)
            {
                uint64_t word_addr = it->word * this->word_size;
                int way = this->find_way(word_addr);
                if (way != -1 && this->enabled)
                {
                    uint8_t *line = this->line_data(word_addr, way) +
                        (word_addr & (this->cfg.line_size - 1));
                    for (int i = 0; i < this->word_size; i++)
                    {
                        if ((it->mask >> i) & 1)
                        {
                            line[i] = it->data[i];
                        }
                    }
                }
                for (WbEntry &entry : this->wbuffer)
                {
                    if (entry.data == &*it)
                    {
                        entry.data = nullptr;
                    }
                }
                auto freed = it++;
                this->wb_data_free.splice(this->wb_data_free.end(), this->wb_data, freed);
            }
            else
            {
                next = std::min(next, it->free_at);
                it++;
            }
        }
        this->next_free = next;
    }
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

    if (!this->write_txs.empty() && this->denied_write == nullptr)
    {
        int64_t now = this->clock.get_cycles();
        this->write_event.enqueue(std::max((int64_t)1, this->write_txs.front().cycle - now));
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


int WtDcache::writes_in_flight(int64_t cycle, int64_t *first_end, bool *sent_there)
{
    int count = 0;
    *first_end = INT64_MAX;
    *sent_there = false;
    for (auto &tx : this->write_txs_flight)
    {
        if (tx.first == cycle)
        {
            *sent_there = true;
        }
        if (tx.first <= cycle && tx.second > cycle)
        {
            count++;
            *first_end = std::min(*first_end, tx.second);
        }
    }
    return count;
}


int64_t WtDcache::write_send(int64_t earliest, int64_t write_cycles)
{
    // Forget the writes over
    int64_t now = this->clock.get_cycles();
    auto &flight = this->write_txs_flight;
    flight.erase(std::remove_if(flight.begin(), flight.end(),
        [now](const std::pair<int64_t, int64_t> &tx) { return tx.second <= now; }),
        flight.end());

    // The first cycle with a free slot and no other write sent
    int64_t send = earliest;
    while ((int)flight.size() >= this->cfg.max_write_tx)
    {
        int64_t first_end;
        bool sent_there;
        int count = this->writes_in_flight(send, &first_end, &sent_there);
        if (count >= this->cfg.max_write_tx)
        {
            send = first_end;
        }
        else if (sent_there)
        {
            send++;
        }
        else
        {
            break;
        }
    }
    if ((int)flight.size() < this->cfg.max_write_tx)
    {
        // Fewer writes in flight than slots: only the cycle of another write is taken
        bool taken;
        do
        {
            taken = false;
            for (auto &tx : flight)
            {
                if (tx.first == send)
                {
                    taken = true;
                    send++;
                }
            }
        } while (taken);
    }

    flight.push_back({send, send + write_cycles + this->cfg.write_tx_turnaround});
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Write slot (earliest: %ld, send: %ld, end: %ld)\n",
        earliest, send, send + write_cycles + this->cfg.write_tx_turnaround);
    return send;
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


int64_t WtDcache::write_chain_merge(WbEntry &entry, uint64_t mask, int64_t leave,
    int64_t write_cycles)
{
    auto &chain = entry.chain;

    // Forget the writes already sent: the first one left is the next to go
    size_t first = 0;
    while (first + 1 < chain.size() && chain[first].send <= leave)
    {
        first++;
    }
    chain.erase(chain.begin(), chain.begin() + first);

    if (!this->cfg.write_chunks)
    {
        chain[0].mask |= mask;
        return chain[0].send;
    }

    // The bytes not sent yet, and the writes after the next one, to decompose again
    uint64_t unsent = mask;
    auto &flight = this->write_txs_flight;
    int64_t tx_cycles = write_cycles + this->cfg.write_tx_turnaround;
    for (size_t i = 0; i < chain.size(); i++)
    {
        unsent |= chain[i].mask;
        if (i > 0)
        {
            auto it = std::find(flight.begin(), flight.end(),
                std::make_pair(chain[i].send, chain[i].send + tx_cycles));
            if (it != flight.end())
            {
                this->trace.msg(vp::Trace::LEVEL_TRACE, "Write slot released (send: %ld)\n",
                    chain[i].send);
                flight.erase(it);
            }
        }
    }
    chain.resize(1);

    // One write per chunk, each once the previous one is acknowledged
    uint64_t chunk = this->write_chunk(unsent);
    chain[0].mask = chunk;
    unsent &= ~chunk;
    while (unsent)
    {
        chunk = this->write_chunk(unsent);
        unsent &= ~chunk;
        int64_t send = this->write_send(chain.back().send + write_cycles +
            this->cfg.write_free_delay, write_cycles);
        chain.push_back({send, chunk});
    }

    entry.sent_at = chain.back().send;
    entry.ack_at = entry.sent_at + write_cycles;
    entry.free_at = entry.ack_at + this->cfg.write_free_delay;
    return chain[0].send;
}


int64_t WtDcache::read_send(int64_t earliest)
{
    // The adapter takes no read while all the writes it can have in flight are
    int64_t send = earliest;
    if ((int)this->write_txs_flight.size() < this->cfg.max_write_tx)
    {
        return send;
    }
    while (true)
    {
        int64_t first_end;
        bool sent_there;
        if (this->writes_in_flight(send, &first_end, &sent_there) < this->cfg.max_write_tx)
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

    // The write buffer: merge into the word if it holds it, else take a free word. A store
    // to a non-idempotent region (a device register) is never merged, so that the device
    // gets every write, in order.
    WbEntry *hit = nullptr;
    if (!ni)
    {
        for (WbEntry &entry : this->wbuffer)
        {
            if (entry.free_at > leave && entry.word == word)
            {
                hit = &entry;
                break;
            }
        }
    }

    // The cycle of the write carrying the data of the store to the next level
    int64_t data_send;
    if (hit != nullptr)
    {
        if (hit->sent_at <= leave)
        {
            // The word is being written: it is written again after the acknowledge
            hit->sent_at = this->write_send(hit->ack_at + this->cfg.write_free_delay,
                write_cycles);
            hit->ack_at = hit->sent_at + write_cycles;
            hit->free_at = hit->ack_at + this->cfg.write_free_delay;
            hit->chain.clear();
            hit->chain.push_back({hit->sent_at, mask});
            data_send = hit->sent_at;
        }
        else
        {
            // Merged into the writes not sent yet. Its data goes with the first one: the
            // next level gets every byte, in order, the timing being that of the chain.
            data_send = this->write_chain_merge(*hit, mask, leave, write_cycles);
        }
    }
    else
    {
        auto entry = std::min_element(this->wbuffer.begin(), this->wbuffer.end(),
            [](const WbEntry &a, const WbEntry &b) { return a.free_at < b.free_at; });
        leave = std::max(leave, entry->free_at);
        entry->word = word;
        entry->sent_at = this->write_send(std::max(leave + this->cfg.write_send_delay,
            ni ? this->last_ni_send + 1 : 0), write_cycles);
        if (ni)
        {
            this->last_ni_send = entry->sent_at;
        }
        entry->ack_at = entry->sent_at + write_cycles;
        entry->free_at = entry->ack_at + this->cfg.write_free_delay;
        entry->chain.clear();
        entry->chain.push_back({entry->sent_at, mask});
        data_send = entry->sent_at;

        // Its data is new: the one of the word it held, if any, lives on until freed
        entry->data = nullptr;
        hit = &*entry;
    }

    // Data of the word, new if the word is new or its data was freed by a drain
    if (hit->data == nullptr)
    {
        if (this->wb_data_free.empty())
        {
            this->wb_data.emplace_back();
        }
        else
        {
            this->wb_data.splice(this->wb_data.end(), this->wb_data_free,
                this->wb_data_free.begin());
        }
        hit->data = &this->wb_data.back();
        hit->data->word = word;
        hit->data->mask = 0;
    }
    WbData *wb_data = hit->data;

    // The data: for the loads, and for the write sending it
    for (int i = 0; i < size; i++)
    {
        wb_data->data[offset + i] = bytes[i];
    }
    wb_data->mask |= mask;
    wb_data->free_at = hit->free_at;
    this->next_free = std::min(this->next_free, hit->free_at);

    // The write sent at that cycle, or a new one, at its place in the cycle order
    auto tx = this->write_txs.end();
    while (tx != this->write_txs.begin() && (tx - 1)->cycle >= data_send)
    {
        tx--;
    }
    if (tx == this->write_txs.end() || tx->cycle != data_send)
    {
        tx = this->write_txs.insert(tx, WriteTx());
        tx->cycle = data_send;
        tx->word = word;
        tx->mask = 0;
    }
    for (int i = 0; i < size; i++)
    {
        tx->data[offset + i] = bytes[i];
    }
    tx->mask |= mask;
    if (this->denied_write == nullptr)
    {
        this->write_event.enqueue(std::max((int64_t)1, this->write_txs.front().cycle - now));
    }

    this->last_sb_leave = leave;
    if (this->cfg.store_buffer_depth > 0)
    {
        this->store_buffer.push_back({addr, leave});
    }

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Store (addr: 0x%lx, size: %d, enter: %ld, "
        "leave: %ld, send: %ld, last send: %ld)\n", addr, size, enter, leave, data_send,
        hit->sent_at);

    return enter - now;
}


int64_t WtDcache::drain_cycle()
{
    int64_t cycle = std::max(this->last_sb_leave, this->flush_end);
    for (WbEntry &entry : this->wbuffer)
    {
        cycle = std::max(cycle, entry.free_at);
    }
    return cycle;
}


int64_t WtDcache::amo_timing(int64_t now, int64_t next_latency, bool lrsc)
{
    // Atomics are done at commit by the miss unit, once the stores are written
    int64_t start = std::max(std::max(now + this->cfg.store_commit_delay, this->drain_cycle()),
        std::max(this->mshr_free, this->load_free));
    int64_t done = start + next_latency +
        (lrsc ? this->cfg.lrsc_latency : this->cfg.amo_latency);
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

    int64_t latency = this->amo_timing(now, req->get_full_latency(),
        opcode == vp::IoReqOpcode::LR || opcode == vp::IoReqOpcode::SC);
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
    for (WbData &word : this->wb_data)
    {
        uint64_t word_addr = word.word * this->word_size;
        for (int i = 0; i < this->word_size; i++)
        {
            if (word_addr + i >= addr && word_addr + i < addr + size)
            {
                word.data[i] = data[word_addr + i - addr];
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
