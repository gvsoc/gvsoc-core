// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

/*
 * HPDcache data cache in its write-back mode (CVA6 DCacheType HPDCACHE_WB), with the store
 * buffer of the load/store unit of the core, on io_v2.
 *
 * Functional model: the cache holds the data of its lines, the dirty ones included. A store
 * to a cacheable address writes its line, allocated on a miss (write-allocate); the next
 * level sees it only when the line is written back: evicted by a miss, written back by a
 * fence.i, a cbo.clean or a cbo.flush, or before an atomic on it. Uncached loads and stores
 * and atomics go to the next level as they are; a line an atomic hits takes its result.
 *
 * Timing model: analytic. The HPDcache has a single pipeline which the core requests, the
 * refills and the requests on hold share: the model keeps the cycles its stage 0 is taken,
 * and the entries in flight of the MSHR (misses), of the flush controller (write-backs) and
 * of the replay table (requests on hold), as the cycles they are freed. Loads are timed when
 * they arrive; the stores of the store buffer later, when a request after them needs it, so
 * that a load arriving before a store reaches the arbiter takes the cycle it would get on
 * the RTL. A request never changes the timing of an older one, except a refill, which goes
 * before the core requests: it takes the first free cycles once back, and moves after the
 * stall of a request timed later in its cycles.
 *
 * Simplifications:
 * - The functional part of an access is done when the core sends it: a refill or a
 *   write-back reads or writes the next level at that cycle, not at the cycle the timing
 *   model gives it.
 * - A request which waits for a resource (an MSHR, a flush entry, a free way) delays the
 *   requests after it, while the RTL puts it on hold in the replay table and serves them.
 *
 * See hpd_dcache.py for the behaviour and the parameters.
 */

#include <vector>
#include <deque>
#include <map>
#include <algorithm>
#include <cstring>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/itf/wire.hpp>
#include <vp/debug_mem.hpp>
#include <cache/dcache_ctrl.hpp>
#include <cache/hpd_dcache/hpd_dcache_config.hpp>


class HpdDcache : public vp::Component, public vp::DebugMemIf
{
public:
    HpdDcache(vp::ComponentConf &config);

    void reset(bool active) override;

    // Backdoor debug path (gdb, semi-hosting, HTIF): the view of the core, i.e. the next
    // level with the lines of the cache over it
    vp::DebugMemIf *debug_mem_if() override { return this; }
    int debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
        bool is_write) override;

private:
    struct Region
    {
        uint64_t base;
        uint64_t size;
    };

    // A store in the store buffer: its bytes, the cycle it can commit (after the loads
    // before it), and once it has been applied to the cache, the cycle it left
    struct SbEntry
    {
        uint64_t addr;
        int size;
        uint8_t data[8];
        int64_t commit;
        bool cached;
        bool applied;
        int64_t leave;
    };

    // An entry in flight (MSHR, flush controller, replay table): its line and the cycle it
    // is freed
    struct Entry
    {
        uint64_t line;
        int64_t end;
    };

    // A refill scheduled in the pipeline: the cycle it enters it, its line and the way it
    // fills
    struct Refill
    {
        int64_t start;
        int idx;
        uint64_t line;
    };

    // An uncached store waiting for the cycle its write reaches the next level
    struct UncachedWrite
    {
        int64_t cycle;
        uint64_t addr;
        int size;
        uint8_t data[8];
    };

    static vp::IoReqStatus req(vp::Block *__this, vp::IoReq *req);
    static vp::IoRespAck resp(vp::Block *__this, vp::IoReq *req);
    static void retry(vp::Block *__this, vp::IoRetryChannel channel);
    static void ctrl_sync(vp::Block *__this, int64_t value);
    static void ctrl_sync_back(vp::Block *__this, int64_t *value);
    static void inval_sync(vp::Block *__this, uint64_t addr);
    static void write_handler(vp::Block *__this, vp::ClockEvent *event);
    // Sends the uncached writes due at or before `until` (all of them with INT64_MAX), in
    // order, and arms the event for the next one
    void send_uncached(int64_t until);

    vp::IoReqStatus handle_load(vp::IoReq *req, int64_t now);
    vp::IoReqStatus handle_store(vp::IoReq *req, int64_t now);
    vp::IoReqStatus handle_amo(vp::IoReq *req, int64_t now);

    // Store of bytes of one word into the store buffer; returns the cycles the core waits for
    // it to enter it
    int64_t store_word(uint64_t addr, uint8_t *data, int size, int64_t now, bool *error);
    // The stores of the store buffer reach the cache lazily, in order: a load which starts
    // before a store reaches the cache goes first, as on the RTL where loads issue while
    // older stores wait for their commit
    int64_t store_ready(SbEntry &entry);
    bool apply_store(SbEntry &entry);
    bool apply_stores(size_t last);
    void apply_stores_until(int64_t cycle);
    // First cycle of the run of cycles stage 0 does not take core requests until cycle c
    // (excluded), c if it takes them at c - 1: the cycle the arbiter picks the request which
    // enters at c
    int64_t stall_start(int64_t c);
    void apply_all() { if (!this->store_buffer.empty()) this->apply_stores(this->store_buffer.size() - 1); }

    // ---- the pipeline ----
    // First cycle from `from` at which a request can enter stage 0. A core request (core)
    // needs that cycle free, then stalls stage 0 for the next ones of its n cycles; it also
    // waits for the end of what holds the pipeline (uncached handler, atomic, cbo.*), and a
    // load (load) for the cycle after a store. Another request (a refill, a replay) needs its
    // n cycles free.
    int64_t slot(int64_t from, int n, bool core, bool load=false);
    // Stage 0 is taken from cycle c for n cycles; by a store (store), so that a load cannot
    // enter the next one. A refill scheduled in the stall cycles of the request goes after
    // them.
    void take(int64_t c, int n, bool store=false);
    // The refill of the line of index idx, back at cycle ready: it takes the pipeline at the
    // first free cycles from then, after which the line can be accessed and its MSHR is
    // freed. Returns the cycle it enters the pipeline.
    int64_t schedule_refill(int idx, uint64_t line, int64_t ready);
    void place_refill(size_t refill, int64_t start);
    // First cycle from `from` at which one of the entries of list is free, at most max of them
    // being in flight; the entries freed by then are dropped
    static int64_t wait_entry(std::deque<Entry> &list, int max, int64_t from);
    // Cycle at which the misses, write-backs and requests on hold in flight are all done, as
    // the requests which wait for them see it (uncached accesses, atomics, cbo.*)
    int64_t pending_end();
    // Cycle from which the line of addr can be accessed again if it is being written back
    int64_t flush_hit(uint64_t addr, int64_t from);

    // A miss on the line of addr ready to enter the pipeline at `from`: the victim picked,
    // written back if dirty, the line refilled. Returns the cycle it entered the pipeline and
    // gives the one its refill did, after which the line can be accessed (its way in *way).
    int64_t miss(uint64_t addr, int64_t from, int64_t *refill, int *way, bool *error);
    // The dirty lines written back from `start` (fence.i, disable), the lines staying
    // valid. Returns the cycle it is over.
    int64_t flush(int64_t start);
    // A cache-block management instruction (DCACHE_CTRL_CBO_*) on the line of addr reaching
    // the cache at `start`. Returns the cycle it is over.
    int64_t cbo(int command, uint64_t addr, int64_t start);
    // A cbo.* entering the store buffer at `now`: it reaches the cache after the stores
    // before it, and the stores after it wait for its response (the commit queue waits for
    // it). Returns the cycle the core can go on, once it is in the store buffer.
    int64_t cbo_enqueue(int command, uint64_t addr, int64_t now);
    // Cycle at which the stores are in the cache and any flush or cbo.* is over
    int64_t drain_cycle();
    static bool in_regions(std::vector<Region> &regions, uint64_t addr);

    // ---- lines ----
    // The way holding the line of addr, or -1
    int find_way(uint64_t addr);
    // The way a miss on the line of addr takes at cycle c, -1 if every way waits for its
    // refill (then *ready is the cycle the first one is back)
    int victim_way(uint64_t addr, int64_t c, int64_t *ready);
    uint8_t *line_data(int set, int way);
    int index(uint64_t addr, int way) { return ((addr >> this->line_bits) & (this->nb_sets - 1)) * this->cfg.ways + way; }
    // Writes a line to the next level; gives the latency it reports
    bool write_line(uint64_t base, uint8_t *data, int64_t *latency);
    // Writes the dirty line of index back from cycle c through the flush controller; returns
    // the cycle of its write response
    int64_t writeback(int idx, int64_t c);
    void lfsr_step();

    HpdDcacheConfig cfg;
    vp::Trace trace;
    vp::IoSlave input{&HpdDcache::req};
    vp::IoMaster output{&HpdDcache::retry, &HpdDcache::resp};
    vp::WireSlave<int64_t> ctrl_itf;
    vp::WireSlave<uint64_t> inval_itf;
    vp::ClockEvent write_event;

    std::vector<Region> cached_regions;
    std::vector<Region> ni_regions;

    int nb_sets;
    int line_bits;
    int set_bits;
    // Tag of each way of each set, set-major, its valid and dirty bits, its data and the cycle
    // its refill is over (fetch bit of the directory)
    std::vector<uint64_t> tags;
    std::vector<uint8_t> valid;
    std::vector<uint8_t> dirty;
    std::vector<uint8_t> data;
    std::vector<int64_t> fetch_end;
    uint8_t lfsr;
    bool enabled;

    // Cycles stage 0 is taken: bit 0 for every request, bit 1 for the loads only (the cycle
    // after a store), bit 2 by a refill, bit 3 when it does not take core requests (the cycles
    // of a request after its first one, the cycles of a refill)
    std::map<int64_t, uint8_t> busy;
    std::vector<Refill> refills;
    // Cycle until which the uncached handler, an atomic or the CMO handler holds the pipeline
    int64_t block_end;
    // Cycle at which the result of the last load is there: the stores issued after it are
    // committed only after it
    int64_t last_load_done;
    // Cycle at which the last fence.i flush is over
    int64_t cmo_end;
    // What sync_back gives for the last command of the control port, -1 for drain_cycle()
    int64_t ctrl_done;
    std::deque<Entry> mshrs;
    std::deque<Entry> flushes;
    std::deque<Entry> rtab;

    std::deque<SbEntry> store_buffer;
    int64_t last_sb_leave;
    std::deque<UncachedWrite> uncached_writes;

    // Requests of the cache to the next level
    vp::IoReq refill_req;
    vp::IoReq write_req;
    std::vector<uint8_t> refill_data;
    // The last line found, and its way (most accesses are to the line of the previous one)
    uint64_t last_line;
    int last_way;
};


HpdDcache::HpdDcache(vp::ComponentConf &config)
    : vp::Component(config, this->cfg), write_event(this, &HpdDcache::write_handler)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->new_slave_port("input", &this->input);
    this->new_master_port("output", &this->output);
    this->ctrl_itf.set_sync_meth(&HpdDcache::ctrl_sync);
    this->ctrl_itf.set_sync_back_meth(&HpdDcache::ctrl_sync_back);
    this->new_slave_port("ctrl", &this->ctrl_itf);
    this->inval_itf.set_sync_meth(&HpdDcache::inval_sync);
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
        (this->cfg.ways & (this->cfg.ways - 1)) != 0 || this->cfg.ways > 8)
    {
        this->trace.fatal("Invalid geometry (size: %d, ways: %d, line size: %d)\n",
            this->cfg.size, this->cfg.ways, this->cfg.line_size);
    }
    this->line_bits = __builtin_ctz(this->cfg.line_size);
    this->set_bits = __builtin_ctz(this->nb_sets);
    this->tags.resize(this->nb_sets * this->cfg.ways);
    this->valid.resize(this->nb_sets * this->cfg.ways);
    this->dirty.resize(this->nb_sets * this->cfg.ways);
    this->fetch_end.resize(this->nb_sets * this->cfg.ways);
    this->data.resize(this->cfg.size);
    this->refill_data.resize(this->cfg.line_size);
}


void HpdDcache::reset(bool active)
{
    if (active)
    {
        std::fill(this->valid.begin(), this->valid.end(), 0);
        std::fill(this->dirty.begin(), this->dirty.end(), 0);
        std::fill(this->fetch_end.begin(), this->fetch_end.end(), 0);
        this->lfsr = 0xFF;
        this->enabled = true;
        this->busy.clear();
        this->refills.clear();
        this->block_end = 0;
        this->last_load_done = 0;
        this->cmo_end = 0;
        this->ctrl_done = -1;
        this->mshrs.clear();
        this->flushes.clear();
        this->rtab.clear();
        this->store_buffer.clear();
        this->last_sb_leave = -1;
        this->uncached_writes.clear();
        this->write_event.cancel();
        this->last_line = UINT64_MAX;
    }
}


bool HpdDcache::in_regions(std::vector<Region> &regions, uint64_t addr)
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


// ---- the pipeline -----------------------------------------------------------------------

int64_t HpdDcache::slot(int64_t from, int n, bool core, bool load)
{
    if (core)
    {
        if (!this->uncached_writes.empty())
        {
            this->send_uncached(INT64_MAX);
        }
        from = std::max(from, this->block_end);
        n = 1;
    }
    uint8_t mask = load ? 3 : 1;
    int64_t c = from;
    while (true)
    {
        int i;
        for (i = 0; i < n; i++)
        {
            auto it = this->busy.find(c + i);
            if (it != this->busy.end() && (it->second & (i == 0 ? mask : 1)))
            {
                break;
            }
        }
        if (i == n)
        {
            return c;
        }
        c += i + 1;
    }
}


void HpdDcache::take(int64_t c, int n, bool store)
{
    // The refills scheduled in the stall cycles of the request
    std::vector<size_t> moved;
    for (int i = 1; i < n; i++)
    {
        auto it = this->busy.find(c + i);
        if (it != this->busy.end() && (it->second & 4))
        {
            for (size_t r = 0; r < this->refills.size(); r++)
            {
                Refill &refill = this->refills[r];
                if (refill.start <= c + i && c + i < refill.start + this->cfg.refill_cycles &&
                    std::find(moved.begin(), moved.end(), r) == moved.end())
                {
                    moved.push_back(r);
                }
            }
        }
    }
    for (size_t r : moved)
    {
        for (int i = 0; i < this->cfg.refill_cycles; i++)
        {
            int64_t cycle = this->refills[r].start + i;
            auto it = this->busy.find(cycle);
            if (it != this->busy.end())
            {
                it->second &= ~13;
            }
        }
    }

    for (int i = 0; i < n; i++)
    {
        this->busy[c + i] |= i == 0 ? 1 : 9;
    }
    if (store && this->cfg.store_load_stall)
    {
        this->busy[c + n] |= 2;
    }

    for (size_t r : moved)
    {
        this->place_refill(r, this->slot(c + n, this->cfg.refill_cycles, false));
    }

    // The cycles long gone are forgotten
    if (this->busy.size() > 4096)
    {
        int64_t limit = this->clock.get_cycles() - 1024;
        this->busy.erase(this->busy.begin(), this->busy.lower_bound(limit));
        this->refills.erase(std::remove_if(this->refills.begin(), this->refills.end(),
            [limit](const Refill &r) { return r.start < limit; }), this->refills.end());
    }
}


void HpdDcache::place_refill(size_t r, int64_t start)
{
    Refill &refill = this->refills[r];
    refill.start = start;
    for (int i = 0; i < this->cfg.refill_cycles; i++)
    {
        this->busy[start + i] |= 13;
    }
    int64_t end = start + this->cfg.refill_cycles;
    this->fetch_end[refill.idx] = end;
    for (Entry &e : this->mshrs)
    {
        if (e.line == refill.line)
        {
            e.end = end;
        }
    }
    std::sort(this->mshrs.begin(), this->mshrs.end(),
        [](const Entry &a, const Entry &b) { return a.end < b.end; });
}


int64_t HpdDcache::schedule_refill(int idx, uint64_t line, int64_t ready)
{
    this->mshrs.push_back({line, INT64_MAX});
    this->refills.push_back({0, idx, line});
    int64_t start = this->slot(ready, this->cfg.refill_cycles, false);
    this->place_refill(this->refills.size() - 1, start);
    return start;
}


int64_t HpdDcache::wait_entry(std::deque<Entry> &list, int max, int64_t from)
{
    // The entries are kept in the order they are freed
    while (!list.empty() && list.front().end <= from)
    {
        list.pop_front();
    }
    if (max > 0 && (int)list.size() >= max)
    {
        from = list[list.size() - max].end;
    }
    return from;
}


int64_t HpdDcache::pending_end()
{
    int64_t end = 0;
    // A refill frees its MSHR during its cycles in the pipeline
    int64_t mshr_free = (int64_t)this->cfg.fence_refill_wait - this->cfg.refill_cycles;
    for (Entry &e : this->mshrs) end = std::max(end, e.end + mshr_free);
    for (Entry &e : this->flushes) end = std::max(end, e.end);
    for (Entry &e : this->rtab) end = std::max(end, e.end);
    return end;
}


int64_t HpdDcache::flush_hit(uint64_t addr, int64_t from)
{
    uint64_t line = addr >> this->line_bits;
    for (Entry &e : this->flushes)
    {
        if (e.line == line && e.end > from)
        {
            from = e.end;
        }
    }
    return from;
}


// ---- lines -------------------------------------------------------------------------------

int HpdDcache::find_way(uint64_t addr)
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


void HpdDcache::lfsr_step()
{
    // hpdcache_lfsr, 8 bits: Galois, polynomial 0xE1, shifting right
    uint8_t q = this->lfsr;
    this->lfsr = (q & 1) ? (uint8_t)((q >> 1) ^ 0xE1) : (uint8_t)(q >> 1);
}


int HpdDcache::victim_way(uint64_t addr, int64_t c, int64_t *ready)
{
    // hpdcache_victim_random: a free way, else the way of the LFSR, else a clean way, else a
    // dirty one; never a way waiting for its refill. The LFSR moves on when its way is taken.
    int set = (addr >> this->line_bits) & (this->nb_sets - 1);
    int first = set * this->cfg.ways;
    int ways = this->cfg.ways;
    auto fetching = [&](int i) { return this->fetch_end[first + i] > c; };

    for (int i = 0; i < ways; i++)
    {
        if (!this->valid[first + i] && !fetching(i))
        {
            return i;
        }
    }
    int way = this->lfsr & (ways - 1);
    if (!fetching(way))
    {
        this->lfsr_step();
        return way;
    }
    for (int pass = 0; pass < 2; pass++)
    {
        for (int i = 0; i < ways; i++)
        {
            if (!fetching(i) && (pass == 1 || !this->dirty[first + i]))
            {
                return i;
            }
        }
    }
    int64_t end = INT64_MAX;
    for (int i = 0; i < ways; i++)
    {
        end = std::min(end, this->fetch_end[first + i]);
    }
    *ready = end;
    return -1;
}


uint8_t *HpdDcache::line_data(int set, int way)
{
    return &this->data[((uint64_t)set * this->cfg.ways + way) << this->line_bits];
}


bool HpdDcache::write_line(uint64_t base, uint8_t *bytes, int64_t *latency)
{
    vp::IoReq *req = &this->write_req;
    req->prepare();
    req->set_addr(base);
    req->set_size(this->cfg.line_size);
    req->set_data(bytes);
    req->set_opcode(vp::IoReqOpcode::WRITE);
    req->initiator = this;

    vp::IoReqStatus status = this->output.req(req);
    if (status != vp::IO_REQ_DONE)
    {
        this->trace.fatal("The next level must answer write-backs synchronously\n");
    }
    *latency = req->get_full_latency();
    if (req->get_resp_status() != vp::IO_RESP_OK)
    {
        this->trace.force_warning("Write-back error (addr: 0x%lx)\n", base);
        return false;
    }
    return true;
}


int64_t HpdDcache::writeback(int idx, int64_t c)
{
    int set = idx / this->cfg.ways;
    int way = idx % this->cfg.ways;
    uint64_t line = (this->tags[idx] << this->set_bits) | set;
    int64_t latency;
    this->write_line(line << this->line_bits, this->line_data(set, way), &latency);
    this->dirty[idx] = 0;
    int64_t end = c + latency + this->cfg.writeback_latency;
    // Kept in the order they are freed
    auto it = this->flushes.end();
    while (it != this->flushes.begin() && (it - 1)->end > end) it--;
    this->flushes.insert(it, {line, end});
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Write-back (addr: 0x%lx, send: %ld, response: "
        "%ld)\n", line << this->line_bits, c, end);
    return end;
}


// ---- misses, flush, cbo.* -------------------------------------------------------------------

int64_t HpdDcache::miss(uint64_t addr, int64_t from, int64_t *refill, int *way_out, bool *error)
{
    uint64_t base = addr & ~(uint64_t)(this->cfg.line_size - 1);
    uint64_t line = base >> this->line_bits;
    int set = line & (this->nb_sets - 1);

    // An MSHR, the line not being written back, a way not waiting for its refill, and a flush
    // entry if the victim is dirty
    int way;
    int64_t c = from;
    while (true)
    {
        c = wait_entry(this->mshrs, this->cfg.mshr_entries, c);
        c = this->flush_hit(base, c);
        int64_t ready = c;
        way = this->victim_way(base, c, &ready);
        if (way == -1)
        {
            c = ready;
            continue;
        }
        int idx = set * this->cfg.ways + way;
        if (this->valid[idx] && this->dirty[idx])
        {
            int64_t flush_ready = wait_entry(this->flushes, this->cfg.flush_entries, c);
            if (flush_ready > c)
            {
                c = flush_ready;
                continue;
            }
        }
        break;
    }
    int idx = set * this->cfg.ways + way;
    bool dirty_victim = this->valid[idx] && this->dirty[idx];

    // The pipeline: the miss, then the read of a dirty victim by the flush controller
    int n = this->cfg.miss_cycles + (dirty_victim ? this->cfg.victim_read_cycles : 0);
    c = this->slot(c, n, true);
    this->take(c, n);
    int64_t send = c + this->cfg.miss_send_delay;

    if (dirty_victim)
    {
        this->writeback(idx, send);
    }
    this->valid[idx] = 0;
    this->dirty[idx] = 0;
    this->last_line = UINT64_MAX;

    // The refill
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
    int64_t back = send + req->get_full_latency() + this->cfg.refill_latency;
    *error = req->get_resp_status() != vp::IO_RESP_OK;
    if (!*error)
    {
        this->valid[idx] = 1;
        this->tags[idx] = line >> this->set_bits;
        memcpy(this->line_data(set, way), this->refill_data.data(), this->cfg.line_size);
    }

    // The refill takes the pipeline once back, before the requests of the core
    int64_t a = this->schedule_refill(idx, line, back + this->cfg.refill_delay);

    *refill = a;
    *way_out = way;
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Miss (addr: 0x%lx, way: %d, dirty victim: %d, "
        "from: %ld, enter: %ld, send: %ld, back: %ld, refill: %ld)\n", base, way, dirty_victim,
        from, c, send, back, a);
    return c;
}


int64_t HpdDcache::flush(int64_t start)
{
    // The CMO handler walks the sets from the first one with a dirty line to the last one,
    // each dirty line written back by the flush controller; the lines stay valid. The writes
    // of the uncached stores before it are done.
    this->send_uncached(INT64_MAX);
    int ways = this->cfg.ways;
    int first_set = -1, last_set = -1;
    for (int set = 0; set < this->nb_sets; set++)
    {
        for (int way = 0; way < ways; way++)
        {
            int idx = set * ways + way;
            if (this->valid[idx] && this->dirty[idx])
            {
                if (first_set == -1) first_set = set;
                last_set = set;
            }
        }
    }
    int64_t end = start;
    if (first_set != -1)
    {
        int64_t cycle = start;
        for (int set = first_set; set <= last_set; set++)
        {
            cycle += this->cfg.flush_set_cycles;
            for (int way = 0; way < ways; way++)
            {
                int idx = set * ways + way;
                if (this->valid[idx] && this->dirty[idx])
                {
                    int64_t resp = this->writeback(idx, cycle);
                    if (this->cfg.flush_wait_writes)
                    {
                        end = std::max(end, resp);
                    }
                }
            }
        }
        end = std::max(end, cycle);
    }

    this->cmo_end = std::max(this->cmo_end, end);
    this->block_end = std::max(this->block_end, end);
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Flush (start: %ld, end: %ld)\n", start, end);
    return end;
}


int64_t HpdDcache::cbo(int command, uint64_t addr, int64_t start)
{
    // Like a fence, it waits for every request in flight, the write-backs included, then the
    // CMO handler reads the directory and updates it, and hands a dirty line to the flush
    // controller. Its response comes then, without waiting for the write-back.
    this->send_uncached(INT64_MAX);
    start = std::max(std::max(start, this->pending_end()), this->block_end);
    int64_t end = start + this->cfg.cmo_cycles;
    int way = this->find_way(addr);
    if (way != -1)
    {
        int idx = this->index(addr, way);
        bool writeback = this->dirty[idx] && command != DCACHE_CTRL_CBO_INVAL;
        if (writeback || command != DCACHE_CTRL_CBO_CLEAN)
        {
            end += this->cfg.cmo_update_cycles;
        }
        if (writeback)
        {
            this->writeback(idx, end);
        }
        this->dirty[idx] = 0;
        if (command != DCACHE_CTRL_CBO_CLEAN)
        {
            this->valid[idx] = 0;
        }
        this->last_line = UINT64_MAX;
    }
    end += this->cfg.cmo_response_delay;

    this->block_end = std::max(this->block_end, end);
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "CBO (command: %d, addr: 0x%lx, start: %ld, "
        "end: %ld)\n", command, addr, start, end);
    return end;
}


int64_t HpdDcache::cbo_enqueue(int command, uint64_t addr, int64_t now)
{
    // Its entry in the store buffer, waiting for a free one if it is full
    int64_t enter = now;
    while (!this->store_buffer.empty() && this->store_buffer.front().applied &&
        this->store_buffer.front().leave < now)
    {
        this->store_buffer.pop_front();
    }
    int depth = std::max(1, (int)this->cfg.store_buffer_depth);
    if ((int)this->store_buffer.size() >= depth)
    {
        size_t index = this->store_buffer.size() - depth;
        this->apply_stores(index);
        enter = std::max(enter, this->store_buffer[index].leave + 1);
    }
    this->apply_all();
    int64_t start = std::max(enter + this->cfg.store_commit_delay, this->last_sb_leave + 1);
    int64_t end = this->cbo(command, addr, start);

    SbEntry entry;
    entry.addr = addr;
    entry.size = 0;
    entry.commit = start;
    entry.cached = true;
    entry.applied = true;
    entry.leave = end;
    this->store_buffer.push_back(entry);
    this->last_sb_leave = end;
    return enter;
}


int64_t HpdDcache::drain_cycle()
{
    this->apply_all();
    return std::max(this->last_sb_leave, this->cmo_end);
}


// ---- accesses -------------------------------------------------------------------------

vp::IoReqStatus HpdDcache::handle_load(vp::IoReq *req, int64_t now)
{
    uint64_t addr = req->get_addr();
    uint64_t size = req->get_size();
    uint8_t *bytes = req->get_data();
    bool cached = this->enabled && in_regions(this->cached_regions, addr);
    int64_t start = now;

    // The stores reaching the cache before the load go first. A store still in the store
    // buffer at the same page offset: wait for it to leave.
    this->apply_stores_until(start - 1);
    for (size_t i = 0; i < this->store_buffer.size(); i++)
    {
        SbEntry &entry = this->store_buffer[i];
        if (((entry.addr ^ addr) & this->cfg.alias_mask) == 0)
        {
            if (!entry.applied)
            {
                this->apply_stores(i);
            }
            if (entry.leave >= start)
            {
                start = entry.leave + this->cfg.alias_delay;
            }
        }
    }

    if (cached)
    {
        uint64_t line_size = this->cfg.line_size;
        uint64_t first = addr & ~(line_size - 1);
        int64_t done = 0;
        bool error = false;
        for (uint64_t line = first; line < addr + size; line += line_size)
        {
            int64_t c = this->slot(start, 1, true, true);
            int way = this->find_way(line);
            int64_t line_done;
            if (way != -1 && this->fetch_end[this->index(line, way)] <= c)
            {
                // Hit
                this->take(c, 1);
                line_done = c + this->cfg.hit_latency;
            }
            else if (way != -1)
            {
                // The line is being refilled: on hold until then, then replayed
                c = wait_entry(this->rtab, this->cfg.rtab_entries, c);
                c = this->slot(c, 1, true, true);
                this->take(c, this->cfg.rtab_hold_cycles);
                int64_t r = this->slot(this->fetch_end[this->index(line, way)] +
                    this->cfg.rtab_replay_delay, 1, false);
                this->take(r, 1);
                this->rtab.push_back({line >> this->line_bits, r + 1});
                std::sort(this->rtab.begin(), this->rtab.end(),
                    [](const Entry &a, const Entry &b) { return a.end < b.end; });
                line_done = r + this->cfg.hit_latency;
            }
            else
            {
                int64_t refill;
                bool line_error;
                this->miss(line, start, &refill, &way, &line_error);
                error = error || line_error;
                line_done = refill + this->cfg.refill_rsp_delay;
            }
            done = std::max(done, line_done);
        }
        this->last_load_done = std::max(this->last_load_done, done);
        this->trace.msg(vp::Trace::LEVEL_TRACE, "Load (addr: 0x%lx, size: %ld, start: %ld, "
            "done: %ld)\n", addr, size, start, done);

        if (error)
        {
            req->set_resp_status(vp::IO_RESP_INVALID);
        }
        else
        {
            for (uint64_t line = first; line < addr + size; line += line_size)
            {
                int set = (line >> this->line_bits) & (this->nb_sets - 1);
                uint8_t *line_bytes = this->line_data(set, this->find_way(line));
                uint64_t from = std::max(line, addr);
                uint64_t to = std::min(line + line_size, addr + size);
                memcpy(bytes + (from - addr), line_bytes + (from - line), to - from);
            }
        }
        req->inc_latency(done - now);
        return vp::IO_REQ_DONE;
    }

    // Uncached, through the uncached handler, which waits for every request in flight and
    // holds the pipeline until its data. A load to a non-idempotent region waits for the core
    // to make it non-speculative, i.e. for the loads before it to be done; not for the stores
    // before it (no write buffer in front of the HPDcache).
    if (in_regions(this->ni_regions, addr))
    {
        start = std::max(start, this->last_load_done) + this->cfg.ni_load_delay;
    }
    this->send_uncached(INT64_MAX);
    start = std::max(start, this->pending_end());
    int64_t c = this->slot(start, 1, true, true);
    this->take(c, 1);
    int64_t send = c + this->cfg.miss_send_delay;
    vp::IoReqStatus status = this->output.req(req);
    if (status != vp::IO_REQ_DONE)
    {
        return status;
    }
    int64_t next_latency = req->get_full_latency();
    int64_t done = send + next_latency + this->cfg.uncached_latency;
    this->block_end = std::max(this->block_end, done);
    done += this->cfg.uncached_rsp_delay;
    this->last_load_done = std::max(this->last_load_done, done);
    req->inc_latency(done - now - next_latency);
    return vp::IO_REQ_DONE;
}


int64_t HpdDcache::store_word(uint64_t addr, uint8_t *bytes, int size, int64_t now, bool *error)
{
    int64_t enter = now;

    // The store buffer: drop the stores which left, wait for a slot if it is full
    while (!this->store_buffer.empty() && this->store_buffer.front().applied &&
        this->store_buffer.front().leave < now)
    {
        this->store_buffer.pop_front();
    }
    int depth = std::max(1, (int)this->cfg.store_buffer_depth);
    if ((int)this->store_buffer.size() >= depth)
    {
        size_t index = this->store_buffer.size() - depth;
        this->apply_stores(index);
        enter = std::max(enter, this->store_buffer[index].leave + 1);
    }

    // Committed after the loads before it
    SbEntry entry;
    entry.addr = addr;
    entry.size = size;
    memcpy(entry.data, bytes, size);
    entry.commit = std::max(enter, this->last_load_done) + this->cfg.store_commit_delay;
    entry.cached = this->enabled && in_regions(this->cached_regions, addr);
    entry.applied = false;
    entry.leave = INT64_MAX;
    this->store_buffer.push_back(entry);

    // An uncached store goes at once, after the stores before it: a device sees it at its cycle
    if (!entry.cached || this->cfg.store_buffer_depth == 0)
    {
        *error = !this->apply_stores(this->store_buffer.size() - 1);
    }

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Store (addr: 0x%lx, size: %d, enter: %ld, "
        "commit: %ld)\n", addr, size, enter, entry.commit);
    return enter - now;
}


int64_t HpdDcache::store_ready(SbEntry &entry)
{
    // In order, one a cycle
    return std::max(entry.commit, this->last_sb_leave + 1);
}


bool HpdDcache::apply_store(SbEntry &entry)
{
    int64_t ready = this->store_ready(entry);
    int64_t leave;
    bool error = false;

    if (entry.cached)
    {
        int way = this->find_way(entry.addr);
        if (way != -1)
        {
            int idx = this->index(entry.addr, way);
            int64_t c = this->slot(ready, 1, true);
            // The cycle its line can be written: once refilled, once written back
            int64_t line_ready = std::max(this->fetch_end[idx], this->flush_hit(entry.addr, c));
            if (line_ready > c)
            {
                // On hold until then, then replayed
                c = wait_entry(this->rtab, this->cfg.rtab_entries, c);
                c = this->slot(c, 1, true);
                this->take(c, this->cfg.rtab_hold_cycles, true);
                // A refilled line comes clean: the store merged by the miss which allocated it
                // is in the data, the dirty bit is set by the first store after
                int n = this->dirty[idx] && this->fetch_end[idx] <= c ? 1 :
                    this->cfg.store_clean_cycles;
                int64_t r = this->slot(line_ready + this->cfg.rtab_replay_delay, n, false);
                this->take(r, n, true);
                this->rtab.push_back({entry.addr >> this->line_bits, r + n});
                std::sort(this->rtab.begin(), this->rtab.end(),
                    [](const Entry &a, const Entry &b) { return a.end < b.end; });
            }
            else
            {
                // A hit, which makes a clean line dirty with a stall
                int n = this->dirty[idx] ? 1 : this->cfg.store_clean_cycles;
                c = this->slot(ready, n, true);
                this->take(c, n, true);
            }
            leave = c;
        }
        else
        {
            // Write-allocate: the miss does not hold the next requests
            int64_t refill;
            leave = this->miss(entry.addr, ready, &refill, &way, &error);
            if (error)
            {
                way = -1;
            }
        }
        if (way != -1)
        {
            int idx = this->index(entry.addr, way);
            int set = idx / this->cfg.ways;
            memcpy(this->line_data(set, way) + (entry.addr & (this->cfg.line_size - 1)),
                entry.data, entry.size);
            this->dirty[idx] = 1;
        }
        else
        {
            this->trace.force_warning("Store error (addr: 0x%lx, size: %d)\n", entry.addr,
                entry.size);
        }
    }
    else
    {
        // Through the uncached handler, once every request in flight is done: its write
        // reaches the next level, which a device sees then, and the handler holds the pipeline
        // until its response
        this->send_uncached(INT64_MAX);
        ready = std::max(ready, this->pending_end());
        int64_t c = this->slot(ready, 1, true);
        this->take(c, 1, true);
        leave = c;
        UncachedWrite write;
        write.cycle = c + this->cfg.uncached_write_delay;
        write.addr = entry.addr;
        write.size = entry.size;
        memcpy(write.data, entry.data, entry.size);
        this->uncached_writes.push_back(write);
        this->send_uncached(this->clock.get_cycles());
    }

    entry.applied = true;
    entry.leave = leave;
    this->last_sb_leave = leave;
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Store to the cache (addr: 0x%lx, size: %d, "
        "ready: %ld, leave: %ld)\n", entry.addr, entry.size, ready, leave);
    return !error;
}


bool HpdDcache::apply_stores(size_t last)
{
    bool ok = true;
    for (size_t i = 0; i <= last && i < this->store_buffer.size(); i++)
    {
        if (!this->store_buffer[i].applied)
        {
            ok = this->apply_store(this->store_buffer[i]) && ok;
        }
    }
    return ok;
}


void HpdDcache::apply_stores_until(int64_t cycle)
{
    // The core requests go through a fixed-priority arbiter where the loads come first, and
    // which keeps its grant while the pipeline is stalled: a store gets the pipeline before a
    // load arriving at cycle+1 if it can enter it before, or if it was granted, alone, at the
    // first cycle of the stall it waits for.
    int64_t load = cycle + 1;
    for (SbEntry &entry : this->store_buffer)
    {
        if (!entry.applied)
        {
            int64_t ready = this->store_ready(entry);
            if (ready > cycle)
            {
                break;
            }
            int64_t c = this->slot(ready, 1, true);
            if (c > cycle && load <= std::max(this->stall_start(c), ready))
            {
                break;
            }
            this->apply_store(entry);
        }
    }
}


int64_t HpdDcache::stall_start(int64_t c)
{
    while (true)
    {
        auto it = this->busy.find(c - 1);
        if (it == this->busy.end() || !(it->second & 8))
        {
            return c;
        }
        c--;
    }
}


vp::IoReqStatus HpdDcache::handle_store(vp::IoReq *req, int64_t now)
{
    uint64_t addr = req->get_addr();
    uint64_t size = req->get_size();
    uint8_t *bytes = req->get_data();

    // One store per 8-byte word it writes
    int64_t latency = 0;
    uint64_t offset = 0;
    bool error = false;
    while (offset < size)
    {
        uint64_t piece_addr = addr + offset;
        uint64_t piece_size = std::min(size - offset, 8 - (piece_addr & 7));
        bool piece_error = false;
        latency = std::max(latency,
            this->store_word(piece_addr, bytes + offset, piece_size, now, &piece_error));
        error = error || piece_error;
        offset += piece_size;
    }

    if (error)
    {
        req->set_resp_status(vp::IO_RESP_INVALID);
    }
    req->inc_latency(latency);
    return vp::IO_REQ_DONE;
}


static int64_t sign_extend(int64_t value, int bits)
{
    return bits >= 64 ? value : (value << (64 - bits)) >> (64 - bits);
}


vp::IoReqStatus HpdDcache::handle_amo(vp::IoReq *req, int64_t now)
{
    // Done by the uncached handler at commit, once the stores are in the cache and nothing
    // else is in flight; it holds the pipeline until it is done. A dirty line is written back
    // first, so that the next level computes it on the data of the core.
    vp::IoReqOpcode opcode = req->get_opcode();
    uint64_t addr = req->get_addr();
    uint64_t size = std::min((uint64_t)8, req->get_size());
    this->send_uncached(INT64_MAX);
    int64_t start = std::max(now + this->cfg.store_commit_delay, this->drain_cycle());
    start = std::max(start, this->pending_end());
    start = this->slot(start, 1, true);
    this->take(start, 1);
    int way = this->enabled && in_regions(this->cached_regions, addr) ? this->find_way(addr) : -1;
    if (way != -1 && this->dirty[this->index(addr, way)])
    {
        this->writeback(this->index(addr, way), start);
        start += this->cfg.amo_dirty_cycles;
    }

    int64_t operand = 0;
    memcpy(&operand, req->get_data(), size);

    vp::IoReqStatus status = this->output.req(req);
    if (status != vp::IO_REQ_DONE)
    {
        return status;
    }

    // The old value from the next level (a store-conditional: 0 if it succeeded)
    int64_t old = 0;
    if (req->get_second_data() != nullptr)
    {
        memcpy(&old, req->get_second_data(), size);
    }
    bool sc_failed = opcode == vp::IoReqOpcode::SC && old != 0;

    // A line it hits takes its result, computed from the old value of the next level
    if (way != -1 && req->get_resp_status() == vp::IO_RESP_OK && opcode != vp::IoReqOpcode::LR &&
        !sc_failed)
    {
        int bits = size * 8;
        int64_t a = sign_extend(old, bits), b = sign_extend(operand, bits), result;
        switch (opcode)
        {
            case vp::IoReqOpcode::SC:
            case vp::IoReqOpcode::SWAP: result = b; break;
            case vp::IoReqOpcode::ADD:  result = a + b; break;
            case vp::IoReqOpcode::XOR:  result = a ^ b; break;
            case vp::IoReqOpcode::AND:  result = a & b; break;
            case vp::IoReqOpcode::OR:   result = a | b; break;
            case vp::IoReqOpcode::MIN:  result = a < b ? a : b; break;
            case vp::IoReqOpcode::MAX:  result = a > b ? a : b; break;
            case vp::IoReqOpcode::MINU: result = (uint64_t)a < (uint64_t)b ? a : b; break;
            case vp::IoReqOpcode::MAXU: result = (uint64_t)a > (uint64_t)b ? a : b; break;
            default: result = a; break;
        }
        int idx = this->index(addr, way);
        memcpy(this->line_data(idx / this->cfg.ways, way) + (addr & (this->cfg.line_size - 1)),
            &result, size);
    }
    int64_t hit_cycles = 0;
    if (way != -1 && opcode == vp::IoReqOpcode::SC)
    {
        hit_cycles = sc_failed ? 0 : this->cfg.sc_hit_cycles;
    }
    else if (way != -1 && opcode != vp::IoReqOpcode::LR)
    {
        hit_cycles = this->cfg.amo_hit_cycles;
    }

    bool lrsc = opcode == vp::IoReqOpcode::LR || opcode == vp::IoReqOpcode::SC;
    int64_t next_latency = req->get_full_latency();
    int64_t done;
    if (sc_failed && this->cfg.sc_fail_latency >= 0)
    {
        done = start + this->cfg.sc_fail_latency;
    }
    else if (lrsc)
    {
        done = start + next_latency + this->cfg.lrsc_latency;
    }
    else
    {
        // An AMO is a read then a write at the next level: its latency twice. What it
        // reports as the duration of the request (an atomics unit there, its wait and its
        // execution) is counted once.
        done = start + req->get_latency() * this->cfg.amo_accesses + req->get_duration() +
            this->cfg.amo_latency;
    }
    done += hit_cycles;
    this->block_end = std::max(this->block_end, done);
    this->last_load_done = std::max(this->last_load_done, done);
    req->inc_latency(done - now - next_latency);
    return vp::IO_REQ_DONE;
}


vp::IoReqStatus HpdDcache::req(vp::Block *__this, vp::IoReq *req)
{
    HpdDcache *_this = (HpdDcache *)__this;
    int64_t now = _this->clock.get_cycles();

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


vp::IoRespAck HpdDcache::resp(vp::Block *__this, vp::IoReq *req)
{
    // A request of the core passed through (uncached load, atomic)
    HpdDcache *_this = (HpdDcache *)__this;
    return _this->input.resp(req);
}


void HpdDcache::retry(vp::Block *__this, vp::IoRetryChannel channel)
{
    HpdDcache *_this = (HpdDcache *)__this;
    _this->input.retry(channel);
}


void HpdDcache::send_uncached(int64_t until)
{
    while (!this->uncached_writes.empty() && this->uncached_writes.front().cycle <= until)
    {
        UncachedWrite &write = this->uncached_writes.front();
        vp::IoReq *req = &this->write_req;
        req->prepare();
        req->set_addr(write.addr);
        req->set_size(write.size);
        req->set_data(write.data);
        req->set_opcode(vp::IoReqOpcode::WRITE);
        req->initiator = this;
        vp::IoReqStatus status = this->output.req(req);
        if (status != vp::IO_REQ_DONE)
        {
            this->trace.fatal("The next level must answer uncached stores synchronously\n");
        }
        if (req->get_resp_status() != vp::IO_RESP_OK)
        {
            this->trace.force_warning("Uncached store error (addr: 0x%lx, size: %d)\n",
                write.addr, write.size);
        }
        // The uncached handler holds the pipeline until its response
        this->block_end = std::max(this->block_end, write.cycle + req->get_full_latency() +
            this->cfg.uncached_write_resp);
        this->uncached_writes.pop_front();
    }
    this->write_event.cancel();
    if (!this->uncached_writes.empty())
    {
        int64_t now = this->clock.get_cycles();
        this->write_event.enqueue(std::max((int64_t)1, this->uncached_writes.front().cycle - now));
    }
}


void HpdDcache::write_handler(vp::Block *__this, vp::ClockEvent *event)
{
    HpdDcache *_this = (HpdDcache *)__this;
    _this->send_uncached(_this->clock.get_cycles());
}


// ---- control ----------------------------------------------------------------------------

void HpdDcache::ctrl_sync(vp::Block *__this, int64_t value)
{
    HpdDcache *_this = (HpdDcache *)__this;
    int64_t now = _this->clock.get_cycles();
    int64_t start = std::max(now, _this->drain_cycle());

    _this->ctrl_done = -1;
    switch (dcache_ctrl_command(value))
    {
        case DCACHE_CTRL_CBO_CLEAN:
        case DCACHE_CTRL_CBO_FLUSH:
        case DCACHE_CTRL_CBO_INVAL:
            _this->ctrl_done = _this->cbo_enqueue(dcache_ctrl_command(value),
                dcache_ctrl_addr(value), now);
            return;

        case DCACHE_CTRL_FENCE:
            // A fence only waits for the store buffer: the cache is not flushed
            break;

        case DCACHE_CTRL_FENCE_I:
            if (_this->cfg.flush_on_fence_i)
            {
                _this->flush(start);
            }
            break;

        case DCACHE_CTRL_FLUSH:
            _this->flush(start);
            break;

        case DCACHE_CTRL_ENABLE:
            _this->enabled = true;
            break;

        case DCACHE_CTRL_DISABLE:
            // The dirty lines are written back, so that the accesses going to the next level
            // from now on see them
            if (_this->enabled)
            {
                _this->flush(start);
                _this->enabled = false;
            }
            break;
    }
}


void HpdDcache::ctrl_sync_back(vp::Block *__this, int64_t *value)
{
    HpdDcache *_this = (HpdDcache *)__this;
    *value = _this->ctrl_done >= 0 ? _this->ctrl_done : _this->drain_cycle();
}


void HpdDcache::inval_sync(vp::Block *__this, uint64_t addr)
{
    HpdDcache *_this = (HpdDcache *)__this;
    _this->apply_all();
    int way = _this->find_way(addr);
    if (way != -1)
    {
        int idx = _this->index(addr, way);
        if (_this->dirty[idx])
        {
            _this->writeback(idx, _this->clock.get_cycles());
        }
        _this->valid[idx] = 0;
        _this->dirty[idx] = 0;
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


int HpdDcache::debug_mem_access(uint64_t addr, uint8_t *bytes, uint64_t size, bool is_write)
{
    this->apply_all();
    this->send_uncached(INT64_MAX);
    vp::DebugMemIf *child = downstream_debug_mem(this->output);
    if (child == nullptr)
    {
        return -1;
    }

    int err = child->debug_mem_access(addr, bytes, size, is_write);
    if (err != 0)
    {
        return err;
    }

    // The lines of the cache are the view of the core, dirty ones included
    uint64_t line_size = this->cfg.line_size;
    uint64_t first = addr & ~(line_size - 1);
    for (uint64_t line = first; line < addr + size; line += line_size)
    {
        int way = this->find_way(line);
        if (way == -1)
        {
            continue;
        }
        int set = (line >> this->line_bits) & (this->nb_sets - 1);
        uint8_t *line_bytes = this->line_data(set, way);
        uint64_t start = std::max(line, addr);
        uint64_t end = std::min(line + line_size, addr + size);
        if (is_write)
        {
            memcpy(line_bytes + (start - line), bytes + (start - addr), end - start);
        }
        else
        {
            memcpy(bytes + (start - addr), line_bytes + (start - line), end - start);
        }
    }
    return 0;
}


extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new HpdDcache(config);
}
