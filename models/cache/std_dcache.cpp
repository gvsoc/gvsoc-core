// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

/*
 * Write-back data cache with a store buffer (CVA6 std_nbdcache and the store buffer of its
 * load/store unit), on io_v2.
 *
 * Functional model: the cache holds the data of its lines, the dirty ones included. A store
 * to a cacheable address writes its line, allocated on a miss (write-allocate); the next
 * level sees it only when the line is written back, evicted by a miss or flushed. Uncached
 * loads and stores, and atomics (after a flush), go to the next level as they are. The next
 * level, other masters included, thus sees the stores of the core when the RTL would.
 *
 * Timing model: analytic. Its state is a set of cycles at which the resources become free
 * (the load port, the store port, the miss handler, the flush), updated in the order the
 * accesses arrive, which is their program order since the core sends them in order; an
 * access never changes the timing of an older one.
 *
 * Simplifications:
 * - The functional part of an access is done when the core sends it: a refill or a
 *   write-back reads or writes the next level at that cycle, not at the cycle the timing
 *   model gives it.
 * - A store reaches the miss handler in program order with the loads, while on the RTL a
 *   later load may miss before an older store, which only goes at commit.
 * - The single port of the data arrays, shared by the load port, the store port and the
 *   miss handler, is not modelled.
 *
 * See std_dcache.py for the behaviour and the parameters.
 */

#include <vector>
#include <deque>
#include <algorithm>
#include <cstring>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/itf/wire.hpp>
#include <vp/debug_mem.hpp>
#include <cache/dcache_ctrl.hpp>
#include <cache/std_dcache/std_dcache_config.hpp>


class StdDcache : public vp::Component, public vp::DebugMemIf
{
public:
    StdDcache(vp::ComponentConf &config);

    void reset(bool active) override;

    // Backdoor debug path (gdb, semi-hosting, HTIF): the view of the core, i.e. the next
    // level with the lines of the cache over it. The cache is the terminal of the backdoor,
    // so that a map built above it does not bypass it.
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
    // before it), and once it has been applied to the cache (it reached the store port), the
    // cycle it leaves
    struct SbEntry
    {
        uint64_t addr;
        int size;
        uint8_t data[8];
        int64_t commit;
        bool cached;
        bool applied;
        // Once applied: whether it hit, the cycle of its tag read and the cycle it leaves
        // (for a hit, the cycle of its write)
        bool hit;
        int64_t tag_cycle;
        int64_t leave;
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
    // before a store reaches the store port goes first, as on the RTL where loads issue while
    // older stores wait for their commit. Applying a store gives its timing in the store port
    // and writes its line (or sends its uncached write).
    int64_t store_ready(SbEntry &entry);
    bool apply_store(SbEntry &entry);
    // Applies the stores up to the one of index last; false on an error
    bool apply_stores(size_t last);
    // Applies the stores reaching the store port at or before cycle
    void apply_stores_until(int64_t cycle);
    // The SRAM of the cache goes to the load port before the store port (tag_cmp.sv, fixed
    // priority): a store waits for a cycle no load reads it, for its tag read and its write
    bool load_sram_busy(int64_t cycle);
    // A load reads the SRAM at cycle: a store already applied which does it then too is
    // pushed back by a cycle, and the stores after it
    void load_sram_add(int64_t cycle);
    void apply_all() { if (!this->store_buffer.empty()) this->apply_stores(this->store_buffer.size() - 1); }
    // First cycle from `start` at which an access to addr can go on, if the miss handler is
    // refilling its line (a load), or a line of its set (a store, index_only)
    int64_t wait_mshr(uint64_t addr, int64_t start, bool index_only);
    // A miss on the line of addr reaching the miss handler at `request`: the victim written
    // back if dirty, then the refill. Returns the cycle the refill data is back and gives the
    // one the refill read is sent; the line is valid and clean, its data the next level's.
    int64_t miss(uint64_t addr, int64_t request, int64_t *send, bool *error);
    // The flush of the miss handler starting at `start`: every dirty line written back, every
    // line invalidated (or cleaned). Returns the cycle it is over.
    int64_t flush(int64_t start);
    // A cache-block management instruction (DCACHE_CTRL_CBO_*) on the line of addr, by the
    // miss handler from `start`, like the flush of one set. Returns the cycle it is over.
    int64_t cbo(int command, uint64_t addr, int64_t start);
    // Cycle at which the stores are in the cache, the miss handler free and any flush over
    int64_t drain_cycle();
    static bool in_regions(std::vector<Region> &regions, uint64_t addr);

    // The way holding the line of addr, or -1
    int find_way(uint64_t addr);
    // The way a miss on the line of addr takes: the first free one, else the one of the LFSR,
    // which then moves on
    int victim_way(uint64_t addr);
    uint8_t *line_data(int set, int way);
    // Writes a line to the next level; gives the latency it reports
    bool write_line(uint64_t base, uint8_t *data, int64_t *latency);
    void lfsr_step();

    StdDcacheConfig cfg;
    vp::Trace trace;
    vp::IoSlave input{&StdDcache::req};
    vp::IoMaster output{&StdDcache::retry, &StdDcache::resp};
    vp::WireSlave<int64_t> ctrl_itf;
    vp::WireSlave<uint64_t> inval_itf;
    vp::ClockEvent write_event;

    std::vector<Region> cached_regions;
    std::vector<Region> ni_regions;

    int nb_sets;
    int line_bits;
    int set_bits;
    // Tag of each way of each set, set-major, its valid and dirty bits and its data
    std::vector<uint64_t> tags;
    std::vector<uint8_t> valid;
    std::vector<uint8_t> dirty;
    std::vector<uint8_t> data;
    uint8_t lfsr;
    bool enabled;

    // Cycle at which the load port can take the next load
    int64_t load_free;
    // Cycle at which the store port can take the next store
    int64_t store_free;
    // Cycle at which the result of the last load is there: the stores issued after it are
    // committed, and leave the store buffer, only after it
    int64_t last_load_done;
    // Cycle at which the miss handler can take the next miss (or flush, or atomic)
    int64_t mh_free;
    // The line the miss handler served last and the cycle it is valid
    uint64_t mshr_line;
    int64_t mshr_end;
    // Cycle at which the last flush is over
    int64_t flush_end;

    std::deque<SbEntry> store_buffer;
    int64_t last_sb_leave;
    // Cycle the response of the last uncached write comes back
    int64_t last_write_resp;
    std::deque<UncachedWrite> uncached_writes;
    // Response cycles of the uncached writes sent, in order (with uncached_max_outstanding)
    std::deque<int64_t> uncached_inflight;
    // The last cycles the load port read the SRAM
    std::deque<int64_t> load_sram;

    // Requests of the cache to the next level
    vp::IoReq refill_req;
    vp::IoReq write_req;
    std::vector<uint8_t> refill_data;
    // The last line found, and its way (most accesses are to the line of the previous one)
    uint64_t last_line;
    int last_way;

    int64_t nb_loads, nb_misses, nb_uncached, nb_stores, nb_store_misses, nb_store_stalls;
    int64_t nb_writebacks, nb_flushes;
};


StdDcache::StdDcache(vp::ComponentConf &config)
    : vp::Component(config, this->cfg), write_event(this, &StdDcache::write_handler)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->new_slave_port("input", &this->input);
    this->new_master_port("output", &this->output);
    this->ctrl_itf.set_sync_meth(&StdDcache::ctrl_sync);
    this->ctrl_itf.set_sync_back_meth(&StdDcache::ctrl_sync_back);
    this->new_slave_port("ctrl", &this->ctrl_itf);
    this->inval_itf.set_sync_meth(&StdDcache::inval_sync);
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
    this->data.resize(this->cfg.size);
    this->refill_data.resize(this->cfg.line_size);
}


void StdDcache::reset(bool active)
{
    if (active)
    {
        std::fill(this->valid.begin(), this->valid.end(), 0);
        std::fill(this->dirty.begin(), this->dirty.end(), 0);
        this->lfsr = this->cfg.lfsr_seed;
        this->enabled = true;
        this->load_free = 0;
        this->store_free = 0;
        this->last_load_done = 0;
        this->mh_free = 0;
        this->mshr_line = UINT64_MAX;
        this->mshr_end = 0;
        this->flush_end = 0;
        this->store_buffer.clear();
        this->last_sb_leave = -1;
        this->last_write_resp = -1;
        this->uncached_writes.clear();
        this->uncached_inflight.clear();
        this->load_sram.clear();
        this->write_event.cancel();
        this->last_line = UINT64_MAX;
        this->nb_loads = this->nb_misses = this->nb_uncached = 0;
        this->nb_stores = this->nb_store_misses = this->nb_store_stalls = 0;
        this->nb_writebacks = this->nb_flushes = 0;
    }
}


bool StdDcache::in_regions(std::vector<Region> &regions, uint64_t addr)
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

int StdDcache::find_way(uint64_t addr)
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


void StdDcache::lfsr_step()
{
    // common_cells lfsr_8bit: shift left, the XNOR of bits 7, 3, 2 and 1 shifted in
    uint8_t q = this->lfsr;
    uint8_t in = !(((q >> 7) ^ (q >> 3) ^ (q >> 2) ^ (q >> 1)) & 1);
    this->lfsr = (uint8_t)((q << 1) | in);
}


int StdDcache::victim_way(uint64_t addr)
{
    int set = (addr >> this->line_bits) & (this->nb_sets - 1);
    int first = set * this->cfg.ways;

    for (int i = 0; i < this->cfg.ways; i++)
    {
        if (!this->valid[first + i])
        {
            return i;
        }
    }
    int way = this->lfsr & (this->cfg.ways - 1);
    this->lfsr_step();
    return way;
}


uint8_t *StdDcache::line_data(int set, int way)
{
    return &this->data[((uint64_t)set * this->cfg.ways + way) << this->line_bits];
}


bool StdDcache::write_line(uint64_t base, uint8_t *bytes, int64_t *latency)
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
    this->nb_writebacks++;
    if (req->get_resp_status() != vp::IO_RESP_OK)
    {
        this->trace.force_warning("Write-back error (addr: 0x%lx)\n", base);
        return false;
    }
    return true;
}


// ---- miss handler -------------------------------------------------------------------

int64_t StdDcache::wait_mshr(uint64_t addr, int64_t start, bool index_only)
{
    if (start >= this->mshr_end || this->mshr_line == UINT64_MAX)
    {
        return start;
    }
    uint64_t line = addr >> this->line_bits;
    uint64_t mask = index_only ? (uint64_t)(this->nb_sets - 1) : UINT64_MAX;
    if (((line ^ this->mshr_line) & mask) == 0)
    {
        return this->mshr_end;
    }
    return start;
}


int64_t StdDcache::miss(uint64_t addr, int64_t request, int64_t *send, bool *error)
{
    uint64_t base = addr & ~(uint64_t)(this->cfg.line_size - 1);
    uint64_t line = base >> this->line_bits;
    int set = line & (this->nb_sets - 1);
    int64_t begin = std::max(request, this->mh_free);
    int way = this->victim_way(base);
    int index = set * this->cfg.ways + way;

    // MISS, MISS_REPL: the set read, the victim picked
    int64_t cycle = begin + this->cfg.miss_handler_delay;

    // A dirty victim is written back first: the refill read waits for its write response,
    // then the set is read again
    if (this->valid[index] && this->dirty[index])
    {
        uint64_t victim = ((this->tags[index] << this->set_bits) | set) << this->line_bits;
        int64_t latency;
        this->write_line(victim, this->line_data(set, way), &latency);
        cycle += latency + this->cfg.writeback_latency + this->cfg.miss_handler_delay;
        this->trace.msg(vp::Trace::LEVEL_TRACE, "Write-back (addr: 0x%lx, way: %d)\n",
            victim, way);
    }
    this->valid[index] = 0;
    this->dirty[index] = 0;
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
    int64_t latency = req->get_full_latency();
    *error = req->get_resp_status() != vp::IO_RESP_OK;
    if (!*error)
    {
        this->valid[index] = 1;
        this->tags[index] = line >> this->set_bits;
        memcpy(this->line_data(set, way), this->refill_data.data(), this->cfg.line_size);
    }

    *send = cycle;
    int64_t back = cycle + latency + this->cfg.refill_latency;
    this->mh_free = back + this->cfg.refill_save;
    this->mshr_line = line;
    this->mshr_end = this->mh_free;

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Miss (addr: 0x%lx, way: %d, request: %ld, "
        "send: %ld, back: %ld)\n", base, way, request, cycle, back);
    return back;
}


int64_t StdDcache::flush(int64_t start)
{
    // The miss handler reads the status of each set; each dirty line is written back, then
    // the set is read again. The writes of the uncached stores before it are done.
    this->send_uncached(INT64_MAX);
    this->nb_flushes++;
    int64_t cycle = start;
    int ways = this->cfg.ways;
    for (int set = 0; set < this->nb_sets; set++)
    {
        cycle += this->cfg.flush_set_cycles;
        for (int way = 0; way < ways; way++)
        {
            int index = set * ways + way;
            if (this->valid[index] && this->dirty[index])
            {
                uint64_t base = ((this->tags[index] << this->set_bits) | set) << this->line_bits;
                int64_t latency;
                this->write_line(base, this->line_data(set, way), &latency);
                cycle += this->cfg.flush_writeback_cycles + this->cfg.flush_set_cycles;
                this->dirty[index] = 0;
            }
        }
    }
    if (this->cfg.flush_invalidates)
    {
        std::fill(this->valid.begin(), this->valid.end(), 0);
    }
    this->last_line = UINT64_MAX;

    // Nothing else goes on in the cache meanwhile
    this->flush_end = cycle;
    this->mh_free = std::max(this->mh_free, cycle);
    this->store_free = std::max(this->store_free, cycle);
    this->load_free = std::max(this->load_free, cycle);
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Flush (start: %ld, end: %ld)\n", start, cycle);
    return cycle;
}


int64_t StdDcache::cbo(int command, uint64_t addr, int64_t start)
{
    this->send_uncached(INT64_MAX);
    int64_t cycle = start + this->cfg.flush_set_cycles;
    int way = this->find_way(addr);
    if (way != -1)
    {
        int set = (addr >> this->line_bits) & (this->nb_sets - 1);
        int index = set * this->cfg.ways + way;
        if (this->dirty[index] && command != DCACHE_CTRL_CBO_INVAL)
        {
            uint64_t base = addr & ~(uint64_t)(this->cfg.line_size - 1);
            int64_t latency;
            this->write_line(base, this->line_data(set, way), &latency);
            cycle += this->cfg.flush_writeback_cycles + this->cfg.flush_set_cycles;
        }
        this->dirty[index] = 0;
        if (command != DCACHE_CTRL_CBO_CLEAN)
        {
            this->valid[index] = 0;
        }
        this->last_line = UINT64_MAX;
    }

    this->flush_end = std::max(this->flush_end, cycle);
    this->mh_free = std::max(this->mh_free, cycle);
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "CBO (command: %d, addr: 0x%lx, start: %ld, "
        "end: %ld)\n", command, addr, start, cycle);
    return cycle;
}


int64_t StdDcache::drain_cycle()
{
    this->apply_all();
    return std::max(std::max(this->last_sb_leave + 1, this->store_free),
        std::max(this->mh_free, this->flush_end));
}


// ---- accesses -------------------------------------------------------------------------

vp::IoReqStatus StdDcache::handle_load(vp::IoReq *req, int64_t now)
{
    uint64_t addr = req->get_addr();
    uint64_t size = req->get_size();
    uint8_t *bytes = req->get_data();
    bool cached = this->enabled && in_regions(this->cached_regions, addr);

    this->nb_loads++;
    int64_t start = std::max(std::max(now, this->load_free), this->flush_end);

    // The stores reaching the cache before the load go first. A store still in the store
    // buffer at the same page offset: wait for it to leave.
    this->apply_stores_until(start);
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
        int64_t done = -1;
        bool error = false;
        for (uint64_t line = first; line < addr + size; line += line_size)
        {
            start = this->wait_mshr(line, start, false);
        }
        this->load_sram_add(start);
        for (uint64_t line = first; line < addr + size; line += line_size)
        {
            if (this->find_way(line) == -1)
            {
                int64_t send;
                bool line_error;
                int64_t back = this->miss(line, std::max(start, done) + this->cfg.miss_delay,
                    &send, &line_error);
                error = error || line_error;
                done = back + this->cfg.refill_end;
                this->nb_misses++;
            }
        }

        int64_t latency;
        if (done == -1)
        {
            this->load_free = start + 1;
            this->last_load_done = std::max(this->last_load_done, start + this->cfg.hit_latency);
            latency = start + this->cfg.hit_latency - now;
        }
        else
        {
            // The load port takes the next load a few cycles after the data of the miss
            this->load_free = done + this->cfg.miss_load_free_delay;
            this->last_load_done = std::max(this->last_load_done, done);
            latency = done - now;
        }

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
        req->inc_latency(latency);
        return vp::IO_REQ_DONE;
    }

    // Uncached, through the bypass port. A load to a non-idempotent region waits for the core
    // to make it non-speculative, and for the stores before it to be done.
    if (in_regions(this->ni_regions, addr))
    {
        this->apply_all();
        start = std::max(start + this->cfg.ni_load_delay, this->last_sb_leave + this->cfg.alias_delay);
    }
    int64_t send = start + this->cfg.miss_delay;
    // The uncached stores before it are written first (the bypass port keeps them in order)
    this->send_uncached(INT64_MAX);
    if (this->cfg.uncached_load_wait_write)
    {
        // The bypass port sends the read once the writes before it are answered
        send = std::max(send, this->last_write_resp);
    }
    vp::IoReqStatus status = this->output.req(req);
    if (status != vp::IO_REQ_DONE)
    {
        // Answered later (or denied) by the next level: its timing is the one of the
        // response, the request is passed through
        return status;
    }
    this->nb_uncached++;
    int64_t next_latency = req->get_full_latency();
    int64_t done = send + next_latency + this->cfg.uncached_latency + this->cfg.refill_end;
    this->load_free = done;
    this->last_load_done = std::max(this->last_load_done, done);
    req->inc_latency(done - now - next_latency);
    return vp::IO_REQ_DONE;
}


int64_t StdDcache::store_word(uint64_t addr, uint8_t *bytes, int size, int64_t now, bool *error)
{
    this->nb_stores++;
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
        this->nb_store_stalls++;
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


int64_t StdDcache::store_ready(SbEntry &entry)
{
    // In order, when the store port is free
    return std::max(entry.commit, std::max(this->store_free, this->last_sb_leave + 1));
}


bool StdDcache::apply_store(SbEntry &entry)
{
    int64_t ready = this->store_ready(entry);
    int64_t leave;
    bool error = false;

    // Its tag read, in a cycle the load port leaves the SRAM free
    while (this->load_sram_busy(ready))
    {
        ready++;
    }
    entry.tag_cycle = ready;
    entry.hit = false;

    if (entry.cached)
    {
        int64_t unblocked = this->wait_mshr(entry.addr, ready, true);
        if (unblocked > ready)
        {
            // It waited for the line the miss handler serves (WAIT_MSHR): its replay comes
            // after the release
            unblocked += this->cfg.store_mshr_replay;
        }
        ready = unblocked;
        entry.tag_cycle = ready;
        int way = this->find_way(entry.addr);
        if (way != -1)
        {
            // Its write, also in a cycle without load
            leave = ready + this->cfg.store_hit_cycles - 1;
            while (this->load_sram_busy(leave))
            {
                leave++;
            }
            this->store_free = leave + 1;
            entry.hit = true;
        }
        else
        {
            // Write-allocate: the store port is free once the miss handler has sent the refill
            int64_t send;
            this->miss(entry.addr, ready + this->cfg.miss_delay, &send, &error);
            this->nb_store_misses++;
            leave = send;
            this->store_free = send + 1;
            way = error ? -1 : this->find_way(entry.addr);
        }
        if (way != -1)
        {
            int set = (entry.addr >> this->line_bits) & (this->nb_sets - 1);
            memcpy(this->line_data(set, way) + (entry.addr & (this->cfg.line_size - 1)),
                entry.data, entry.size);
            this->dirty[set * this->cfg.ways + way] = 1;
        }
        else
        {
            this->trace.force_warning("Store error (addr: 0x%lx, size: %d)\n", entry.addr,
                entry.size);
        }
    }
    else
    {
        // Through the bypass port: its write reaches the next level once accepted, which a
        // device (an interrupt controller) sees then. With all the writes it can have in
        // flight, it takes the store the cycle after the response of the oldest.
        int max_outstanding = this->cfg.uncached_max_outstanding;
        if (max_outstanding > 0)
        {
            if ((int)(this->uncached_inflight.size() + this->uncached_writes.size()) >=
                max_outstanding)
            {
                // Their responses are needed: the writes waiting for their cycle go now
                this->send_uncached(INT64_MAX);
            }
            while (!this->uncached_inflight.empty() &&
                (this->uncached_inflight.front() < ready ||
                (int)this->uncached_inflight.size() >= max_outstanding))
            {
                ready = std::max(ready, this->uncached_inflight.front() + 1);
                this->uncached_inflight.pop_front();
            }
        }
        leave = ready + this->cfg.uncached_store_cycles - 1;
        this->store_free = leave + 1;
        UncachedWrite write;
        write.cycle = ready + this->cfg.uncached_write_delay;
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


bool StdDcache::apply_stores(size_t last)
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


bool StdDcache::load_sram_busy(int64_t cycle)
{
    if (!this->cfg.load_priority)
    {
        return false;
    }
    for (int64_t load_cycle : this->load_sram)
    {
        if (load_cycle == cycle)
        {
            return true;
        }
    }
    return false;
}


void StdDcache::load_sram_add(int64_t cycle)
{
    if (!this->cfg.load_priority)
    {
        return;
    }
    this->load_sram.push_back(cycle);
    if (this->load_sram.size() > 32)
    {
        this->load_sram.pop_front();
    }

    int64_t shift = 0;
    for (SbEntry &entry : this->store_buffer)
    {
        if (!entry.applied)
        {
            break;
        }
        if (shift)
        {
            entry.tag_cycle += shift;
            entry.leave += shift;
        }
        else if (entry.tag_cycle == cycle || (entry.hit && entry.leave == cycle))
        {
            if (entry.tag_cycle == cycle)
            {
                entry.tag_cycle++;
            }
            entry.leave++;
            shift = 1;
        }
    }
    if (shift)
    {
        this->last_sb_leave += shift;
        this->store_free = std::max(this->store_free, this->last_sb_leave + 1);
    }
}


void StdDcache::apply_stores_until(int64_t cycle)
{
    for (SbEntry &entry : this->store_buffer)
    {
        if (!entry.applied)
        {
            if (this->store_ready(entry) > cycle)
            {
                break;
            }
            this->apply_store(entry);
        }
    }
}


vp::IoReqStatus StdDcache::handle_store(vp::IoReq *req, int64_t now)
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


vp::IoReqStatus StdDcache::handle_amo(vp::IoReq *req, int64_t now)
{
    // Done at commit by the miss handler, once the stores are in the cache and nothing else
    // goes on in it: it flushes the cache, then sends the atomic to the next level
    vp::IoReqOpcode opcode = req->get_opcode();
    int64_t start = std::max(std::max(now + this->cfg.store_commit_delay, this->drain_cycle()),
        this->load_free);
    this->send_uncached(INT64_MAX);
    // Without the flush, the line of the atomic is written back if dirty and invalidated, so
    // that the next level computes it on the data of the core
    int64_t end = this->cfg.amo_flush ? this->flush(start) :
        this->cbo(DCACHE_CTRL_CBO_FLUSH, req->get_addr(), start) - this->cfg.flush_set_cycles;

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
    bool lrsc = opcode == vp::IoReqOpcode::LR || opcode == vp::IoReqOpcode::SC;
    int64_t next_latency = req->get_full_latency();
    int64_t done;
    if (sc_failed && this->cfg.sc_fail_latency >= 0)
    {
        done = end + this->cfg.sc_fail_latency;
    }
    else
    {
        done = end + (lrsc ? next_latency : next_latency * this->cfg.amo_accesses) +
            (lrsc ? this->cfg.lrsc_latency : this->cfg.amo_latency);
    }
    this->mh_free = done;
    this->load_free = std::max(this->load_free, done);
    this->store_free = std::max(this->store_free, done);
    this->last_load_done = std::max(this->last_load_done, done);
    req->inc_latency(done - now - next_latency);
    return vp::IO_REQ_DONE;
}


vp::IoReqStatus StdDcache::req(vp::Block *__this, vp::IoReq *req)
{
    StdDcache *_this = (StdDcache *)__this;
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


vp::IoRespAck StdDcache::resp(vp::Block *__this, vp::IoReq *req)
{
    // A request of the core passed through (uncached load, atomic)
    StdDcache *_this = (StdDcache *)__this;
    return _this->input.resp(req);
}


void StdDcache::retry(vp::Block *__this, vp::IoRetryChannel channel)
{
    StdDcache *_this = (StdDcache *)__this;
    _this->input.retry(channel);
}


void StdDcache::send_uncached(int64_t until)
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
        int64_t resp = write.cycle + req->get_full_latency() + this->cfg.uncached_write_resp;
        this->last_write_resp = std::max(this->last_write_resp, resp);
        if (this->cfg.uncached_max_outstanding > 0)
        {
            this->uncached_inflight.push_back(resp);
        }
        if (req->get_resp_status() != vp::IO_RESP_OK)
        {
            this->trace.force_warning("Uncached store error (addr: 0x%lx, size: %d)\n",
                write.addr, write.size);
        }
        this->uncached_writes.pop_front();
    }
    this->write_event.cancel();
    if (!this->uncached_writes.empty())
    {
        int64_t now = this->clock.get_cycles();
        this->write_event.enqueue(std::max((int64_t)1, this->uncached_writes.front().cycle - now));
    }
}


void StdDcache::write_handler(vp::Block *__this, vp::ClockEvent *event)
{
    StdDcache *_this = (StdDcache *)__this;
    _this->send_uncached(_this->clock.get_cycles());
}


// ---- control ----------------------------------------------------------------------------

void StdDcache::ctrl_sync(vp::Block *__this, int64_t value)
{
    StdDcache *_this = (StdDcache *)__this;
    int64_t now = _this->clock.get_cycles();
    // The miss handler flushes once the stores are in the cache and nothing goes on in it
    int64_t start = std::max(std::max(now, _this->drain_cycle()), _this->load_free);

    switch (dcache_ctrl_command(value))
    {
        case DCACHE_CTRL_CBO_CLEAN:
        case DCACHE_CTRL_CBO_FLUSH:
        case DCACHE_CTRL_CBO_INVAL:
            _this->apply_all();
            _this->cbo(dcache_ctrl_command(value), dcache_ctrl_addr(value), start);
            break;

        case DCACHE_CTRL_FENCE:
            if (_this->cfg.flush_on_fence)
            {
                _this->flush(start);
            }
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


void StdDcache::ctrl_sync_back(vp::Block *__this, int64_t *value)
{
    StdDcache *_this = (StdDcache *)__this;
    *value = _this->drain_cycle();
}


void StdDcache::inval_sync(vp::Block *__this, uint64_t addr)
{
    StdDcache *_this = (StdDcache *)__this;
    _this->apply_all();
    int way = _this->find_way(addr);
    if (way != -1)
    {
        int set = (addr >> _this->line_bits) & (_this->nb_sets - 1);
        int index = set * _this->cfg.ways + way;
        if (_this->dirty[index])
        {
            int64_t latency;
            uint64_t base = addr & ~(uint64_t)(_this->cfg.line_size - 1);
            _this->write_line(base, _this->line_data(set, way), &latency);
        }
        _this->valid[index] = 0;
        _this->dirty[index] = 0;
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


int StdDcache::debug_mem_access(uint64_t addr, uint8_t *bytes, uint64_t size, bool is_write)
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
    return new StdDcache(config);
}
