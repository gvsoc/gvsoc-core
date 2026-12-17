// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#include <unordered_map>
#include <cpu/iss_v2/include/iss.hpp>

// The shared units, by scope and unit name: for each instance, the first
// cycle at which it accepts an instruction
static std::unordered_map<std::string, std::vector<int64_t>> units;

Resources::Resources(Iss &iss)
: iss(iss), release_event(&iss, &Resources::release_handler)
{
    iss.traces.new_trace("resources", &this->trace, vp::DEBUG);
}

void Resources::bind(int id, std::string scope, std::string unit, int nb_instances, int instance,
    int bandwidth, int latency, int stall)
{
    if (instance < 0 || instance >= nb_instances)
    {
        this->trace.fatal("Resource %d: invalid instance %d of %d units %s\n", id, instance,
            nb_instances, unit.c_str());
    }

#if defined(CONFIG_GVSOC_ISS_TIMED) && !defined(CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD)
    // The results are held in the scoreboard
    if (latency > 0)
    {
        this->trace.fatal("Resource %d: a latency needs the register file scoreboard\n", id);
    }
#endif

    std::vector<int64_t> &instances = units[scope + ":" + unit];
    if ((int)instances.size() < nb_instances)
    {
        instances.resize(nb_instances, 0);
    }

    if ((int)this->bindings.size() <= id)
    {
        this->bindings.resize(id + 1);
    }
    this->bindings[id] = {&instances[instance], bandwidth, latency, stall};
}

void Resources::attach_tag(std::string tag, int id)
{
    std::vector<iss_decoder_item_t *> *items = this->iss.decode.get_insns_from_tag(tag);
    if (items == NULL)
    {
        return;
    }
    for (iss_decoder_item_t *item : *items)
    {
        item->u.insn.resource_id = id;
    }
}

int64_t Resources::acquire(int id, Binding &binding, int bandwidth, int stall)
{
    int64_t now = this->iss.clock.get_cycles();

    // The first cycle the instruction can go to its unit: once the
    // multi-cycle operation in flight is done (non-blocking units), and the
    // unit accepts it
    int64_t start = now;
    if (this->nonblocking && this->busy_until > start)
    {
        start = this->busy_until;
    }
    if (bandwidth > 0)
    {
        if (start < *binding.next_cycle)
        {
            start = *binding.next_cycle;
        }
        *binding.next_cycle = start + bandwidth;
    }

    int64_t wait = start - now;
    if (wait > 0)
    {
        this->iss.exec.stall_cycles_inc(wait);
        this->iss.timing.event_resource_stall(id, wait);
    }

    // A blocking unit holds the core until its result is there
    if (stall > 0)
    {
        this->iss.exec.stall_cycles_inc(stall);
    }

    return wait;
}

bool Resources::use(int id, int bandwidth, int stall)
{
    if (id >= (int)this->bindings.size() || this->bindings[id].next_cycle == NULL)
    {
        return false;
    }
    this->acquire(id, this->bindings[id], bandwidth, stall);
    return true;
}

bool Resources::set_next_cost(int id, int bandwidth, int stall)
{
    if (id >= (int)this->bindings.size() || this->bindings[id].next_cycle == NULL)
    {
        return false;
    }
    this->bindings[id].next_bandwidth = bandwidth;
    this->bindings[id].next_stall = stall;
    return true;
}

void Resources::insn_account(iss_insn_t *insn)
{
    if (insn->resource_id >= (int)this->bindings.size())
    {
        return;
    }
    Binding &binding = this->bindings[insn->resource_id];
    if (binding.next_cycle == NULL)
    {
        return;
    }

    int bandwidth = binding.bandwidth, stall = binding.stall;
    if (binding.next_bandwidth >= 0)
    {
        bandwidth = binding.next_bandwidth;
        stall = binding.next_stall;
        binding.next_bandwidth = -1;
    }

    int64_t now = this->iss.clock.get_cycles();
    int latency = binding.latency;
#ifdef CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD
    // A non-blocking unit holds the destinations instead of the core
    if (this->nonblocking && stall > 0)
    {
        if (stall > latency)
        {
            latency = stall;
        }
        stall = 0;
    }
#endif
    int64_t wait = this->acquire(insn->resource_id, binding, bandwidth, stall);
    if (this->nonblocking && latency > binding.latency)
    {
        // The next instruction of a unit waits until this one is done
        this->busy_until = now + wait + 1 + latency;
    }

#ifdef CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD
    uint64_t mask = insn->sb_out_reg_mask;
    if (latency > 0 && mask != 0)
    {
        for (uint64_t m = mask; m != 0; m &= m - 1)
        {
            this->iss.regfile.sb_reg_invalid_set(__builtin_ctzll(m));
        }
        this->pending.push_back({mask, now + wait + latency});
        this->schedule_release();
    }
#endif
}

void Resources::schedule_release()
{
    if (this->pending.empty())
    {
        return;
    }
    int64_t done = this->pending.front().done;
    for (Pending &pending : this->pending)
    {
        done = std::min(done, pending.done);
    }
    // enqueue keeps the earliest cycle the event is already enqueued for
    int64_t delay = done - this->iss.clock.get_cycles();
    this->release_event.enqueue(delay > 0 ? delay : 1);
}

void Resources::release_handler(vp::Block *__this, vp::ClockEvent *event)
{
    Iss *iss = (Iss *)__this;
    Resources *_this = &iss->resources;
    int64_t now = iss->clock.get_cycles();
    uint64_t released = 0;
    uint64_t held = 0;

    for (auto it = _this->pending.begin(); it != _this->pending.end();)
    {
        if (it->done <= now)
        {
            released |= it->reg_mask;
            it = _this->pending.erase(it);
        }
        else
        {
            held |= it->reg_mask;
            it++;
        }
    }

#ifdef CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD
    // A register written again by a later instruction stays held for it
    iss->regfile.sb_reg_invalid_clear_mask(released & ~held);
#endif
    _this->schedule_release();
}

void Resources::reset(bool active)
{
    if (active)
    {
#ifdef CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD
        for (Pending &pending : this->pending)
        {
            this->iss.regfile.sb_reg_invalid_clear_mask(pending.reg_mask);
        }
#endif
        this->pending.clear();
        for (Binding &binding : this->bindings)
        {
            if (binding.next_cycle != NULL)
            {
                *binding.next_cycle = 0;
            }
            binding.next_bandwidth = -1;
        }
        this->busy_until = 0;
    }
}
