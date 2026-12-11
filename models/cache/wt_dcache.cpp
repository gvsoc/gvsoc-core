// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

/*
 * Timing model of a write-through data cache with a store buffer and a coalescing write
 * buffer (CVA6 wt_dcache and the store buffer of its load/store unit), on io_v2.
 *
 * The model holds no data. Every access goes on, unchanged, to the next level, which does
 * the functional part and reports its latency; the model computes when the access
 * completes and returns it as the latency of the request, overwriting what the next level
 * reported. Nothing is scheduled: the state is a set of cycles at which the resources
 * become free, updated in the order the accesses arrive, which is their program order
 * since the core sends them in order. An access never changes the timing of an older one.
 *
 * See wt_dcache.py for the behaviour and the parameters.
 */

#include <vector>
#include <deque>
#include <algorithm>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/itf/wire.hpp>
#include <cache/wt_dcache/wt_dcache_config.hpp>


class WtDcache : public vp::Component
{
public:
    WtDcache(vp::ComponentConf &config);

    void reset(bool active) override;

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

    // A word of the write buffer. It is valid from its first store until free_at.
    struct WbEntry
    {
        uint64_t word;
        // Cycle at which the last write of the word was sent, and the one of its
        // acknowledge. A store reaching the word before sent_at merges into that write.
        int64_t sent_at;
        int64_t ack_at;
        int64_t free_at;
    };

    static vp::IoReqStatus req(vp::Block *__this, vp::IoReq *req);
    static vp::IoRespAck resp(vp::Block *__this, vp::IoReq *req);
    static void retry(vp::Block *__this, vp::IoRetryChannel channel);
    static void drain_sync_back(vp::Block *__this, int64_t *value);

    int64_t load(uint64_t addr, int64_t now, int64_t next_latency);
    int64_t store(uint64_t addr, int64_t now, int64_t next_latency);
    int64_t amo(int64_t now, int64_t next_latency, bool lrsc);
    // Cycle at which every store of the store buffer and of the write buffer is written
    int64_t drain_cycle();
    // Write of a word sent at the earliest at `earliest`: allocates a write in flight, and
    // returns the cycle it is sent
    int64_t write_send(int64_t earliest, int64_t write_cycles);
    // First cycle from `earliest` at which a read can be sent: the adapter to the memory takes
    // no request while all the writes it can have in flight are
    int64_t read_send(int64_t earliest);
    // True if the line of addr is in the cache. Otherwise allocates it if allocate is set.
    bool lookup(uint64_t addr, bool allocate);
    static bool in_regions(std::vector<Region> &regions, uint64_t addr);

    WtDcacheConfig cfg;
    vp::Trace trace;
    vp::IoSlave input{&WtDcache::req};
    vp::IoMaster output{&WtDcache::retry, &WtDcache::resp};
    vp::WireSlave<int64_t> drain_itf;

    std::vector<Region> cached_regions;
    std::vector<Region> ni_regions;

    int nb_sets;
    int line_bits;
    int set_bits;
    // Tag of each way of each set, set-major, and its valid bit
    std::vector<uint64_t> tags;
    std::vector<bool> valid;
    uint8_t lfsr;

    // Cycle at which the cache can take the next load
    int64_t load_free;
    // Cycle at which the result of the last load is there: the stores issued after it are
    // committed, and leave the store buffer, only after it
    int64_t last_load_done;
    // Cycle at which the miss unit can send the next read (or atomic)
    int64_t mshr_free;

    std::deque<SbEntry> store_buffer;
    int64_t last_sb_leave;
    std::vector<WbEntry> wbuffer;
    // Cycle at which each write in flight is acknowledged, and at which it was sent
    std::vector<int64_t> write_tx;
    std::vector<int64_t> write_tx_sent;
    int64_t last_write_send;

    int64_t nb_loads, nb_misses, nb_uncached, nb_stores, nb_store_stalls;
};


WtDcache::WtDcache(vp::ComponentConf &config)
    : vp::Component(config, this->cfg)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->new_slave_port("input", &this->input);
    this->new_master_port("output", &this->output);
    this->drain_itf.set_sync_back_meth(&WtDcache::drain_sync_back);
    this->new_slave_port("drain", &this->drain_itf);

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
    this->line_bits = __builtin_ctz(this->cfg.line_size);
    this->set_bits = __builtin_ctz(this->nb_sets);
    this->tags.resize(this->nb_sets * this->cfg.ways);
    this->valid.resize(this->nb_sets * this->cfg.ways);
    this->wbuffer.resize(this->cfg.wbuffer_depth);
    this->write_tx.resize(this->cfg.max_write_tx);
    this->write_tx_sent.resize(this->cfg.max_write_tx);
}


void WtDcache::reset(bool active)
{
    if (active)
    {
        std::fill(this->valid.begin(), this->valid.end(), false);
        this->lfsr = 0xFF;
        this->load_free = 0;
        this->last_load_done = 0;
        this->mshr_free = 0;
        this->store_buffer.clear();
        this->last_sb_leave = -1;
        for (WbEntry &entry : this->wbuffer)
        {
            entry = {0, 0, 0, 0};
        }
        std::fill(this->write_tx.begin(), this->write_tx.end(), 0);
        std::fill(this->write_tx_sent.begin(), this->write_tx_sent.end(), 0);
        this->last_write_send = -1;
        this->nb_loads = this->nb_misses = this->nb_uncached = 0;
        this->nb_stores = this->nb_store_stalls = 0;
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


bool WtDcache::lookup(uint64_t addr, bool allocate)
{
    uint64_t line = addr >> this->line_bits;
    int set = line & (this->nb_sets - 1);
    uint64_t tag = line >> this->set_bits;
    int ways = this->cfg.ways;
    int first = set * ways;

    for (int i = 0; i < ways; i++)
    {
        if (this->valid[first + i] && this->tags[first + i] == tag)
        {
            return true;
        }
    }

    if (allocate)
    {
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
        this->tags[first + way] = tag;
    }

    return false;
}


int64_t WtDcache::load(uint64_t addr, int64_t now, int64_t next_latency)
{
    this->nb_loads++;
    int64_t start = std::max(now, this->load_free);

    // A store still in the store buffer at the same page offset: wait for it to leave
    for (SbEntry &entry : this->store_buffer)
    {
        if (entry.leave >= start &&
            ((entry.addr ^ addr) & this->cfg.alias_mask) == 0)
        {
            start = entry.leave + this->cfg.alias_delay;
        }
    }

    bool cached = in_regions(this->cached_regions, addr);
    if (cached && this->lookup(addr, false))
    {
        this->load_free = start + 1;
        this->last_load_done = std::max(this->last_load_done, start + this->cfg.hit_latency);
        return start + this->cfg.hit_latency - now;
    }

    // Miss or uncached read: through the miss unit, the cache takes no other load meanwhile
    if (cached)
    {
        this->nb_misses++;
    }
    else
    {
        this->nb_uncached++;
        if (in_regions(this->ni_regions, addr))
        {
            start += this->cfg.ni_load_delay;
        }
    }

    int64_t send = this->read_send(std::max(start + this->cfg.miss_delay, this->mshr_free));
    int64_t back = send + next_latency +
        (cached ? this->cfg.refill_latency : this->cfg.uncached_latency);
    if (cached)
    {
        this->lookup(addr, true);
    }
    this->mshr_free = back;
    int64_t done = back + this->cfg.refill_end;
    this->load_free = done;
    this->last_load_done = std::max(this->last_load_done, done);

    this->trace.msg(vp::Trace::LEVEL_TRACE, "%s load (addr: 0x%lx, start: %ld, send: %ld, "
        "done: %ld)\n", cached ? "Miss" : "Uncached", addr, start, send, done);

    return done - now;
}


int64_t WtDcache::write_send(int64_t earliest, int64_t write_cycles)
{
    // The write in flight acknowledged first gives its slot
    auto slot = std::min_element(this->write_tx.begin(), this->write_tx.end());
    int64_t send = std::max(std::max(earliest, *slot), this->last_write_send + 1);
    *slot = send + write_cycles + this->cfg.write_tx_turnaround;
    this->write_tx_sent[slot - this->write_tx.begin()] = send;
    this->last_write_send = send;
    return send;
}


int64_t WtDcache::read_send(int64_t earliest)
{
    int64_t send = earliest;
    while (true)
    {
        int64_t first_free = INT64_MAX;
        size_t busy = 0;
        for (size_t i = 0; i < this->write_tx.size(); i++)
        {
            if (this->write_tx_sent[i] <= send && this->write_tx[i] > send)
            {
                busy++;
                first_free = std::min(first_free, this->write_tx[i]);
            }
        }
        if (busy < this->write_tx.size())
        {
            return send;
        }
        send = first_free;
    }
}


int64_t WtDcache::store(uint64_t addr, int64_t now, int64_t next_latency)
{
    this->nb_stores++;
    int64_t write_cycles = next_latency + this->cfg.write_latency;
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

    // The write buffer: merge into the word if it holds it, else take a free word
    uint64_t word = addr / this->cfg.wbuffer_word_size;
    WbEntry *hit = nullptr;
    for (WbEntry &entry : this->wbuffer)
    {
        if (entry.free_at > leave && entry.word == word)
        {
            hit = &entry;
            break;
        }
    }

    if (hit != nullptr)
    {
        if (hit->sent_at <= leave)
        {
            // The word is being written: it is written again after the acknowledge
            hit->sent_at = this->write_send(hit->ack_at + this->cfg.write_free_delay,
                write_cycles);
            hit->ack_at = hit->sent_at + write_cycles;
            hit->free_at = hit->ack_at + this->cfg.write_free_delay;
        }
    }
    else
    {
        auto entry = std::min_element(this->wbuffer.begin(), this->wbuffer.end(),
            [](const WbEntry &a, const WbEntry &b) { return a.free_at < b.free_at; });
        leave = std::max(leave, entry->free_at);
        entry->word = word;
        entry->sent_at = this->write_send(leave + this->cfg.write_send_delay, write_cycles);
        entry->ack_at = entry->sent_at + write_cycles;
        entry->free_at = entry->ack_at + this->cfg.write_free_delay;
    }

    this->last_sb_leave = leave;
    if (this->cfg.store_buffer_depth > 0)
    {
        this->store_buffer.push_back({addr, leave});
    }

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Store (addr: 0x%lx, enter: %ld, leave: %ld, "
        "merged: %d)\n", addr, enter, leave, hit != nullptr);

    return enter - now;
}


int64_t WtDcache::drain_cycle()
{
    int64_t cycle = this->last_sb_leave;
    for (WbEntry &entry : this->wbuffer)
    {
        cycle = std::max(cycle, entry.free_at);
    }
    return cycle;
}


int64_t WtDcache::amo(int64_t now, int64_t next_latency, bool lrsc)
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


vp::IoReqStatus WtDcache::req(vp::Block *__this, vp::IoReq *req)
{
    WtDcache *_this = (WtDcache *)__this;
    int64_t now = _this->clock.get_cycles();
    uint64_t addr = req->get_addr();
    vp::IoReqOpcode opcode = req->get_opcode();

    vp::IoReqStatus status = _this->output.req(req);
    if (status != vp::IO_REQ_DONE)
    {
        // Answered later (or denied) by the next level: its timing is the one of the
        // response, the request is passed through
        return status;
    }

    int64_t next_latency = req->get_full_latency();
    int64_t latency;
    if (opcode == vp::IoReqOpcode::READ)
    {
        latency = _this->load(addr, now, next_latency);
    }
    else if (opcode == vp::IoReqOpcode::WRITE)
    {
        latency = _this->store(addr, now, next_latency);
    }
    else
    {
        latency = _this->amo(now, next_latency,
            opcode == vp::IoReqOpcode::LR || opcode == vp::IoReqOpcode::SC);
    }

    // The latency of the request becomes the one of the cache
    req->inc_latency(latency - req->get_full_latency());

    return vp::IO_REQ_DONE;
}


vp::IoRespAck WtDcache::resp(vp::Block *__this, vp::IoReq *req)
{
    WtDcache *_this = (WtDcache *)__this;
    return _this->input.resp(req);
}


void WtDcache::retry(vp::Block *__this, vp::IoRetryChannel channel)
{
    WtDcache *_this = (WtDcache *)__this;
    _this->input.retry(channel);
}


void WtDcache::drain_sync_back(vp::Block *__this, int64_t *value)
{
    WtDcache *_this = (WtDcache *)__this;
    *value = _this->drain_cycle();
}


extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new WtDcache(config);
}
