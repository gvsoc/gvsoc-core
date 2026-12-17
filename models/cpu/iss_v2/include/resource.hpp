// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#pragma once

#include <string>
#include <vector>
#include <vp/vp.hpp>
#include "types.hpp"

class Iss;

// Execution units shared by several cores (FPUs of a cluster, ...), for the
// instructions attached to a resource (resource_id of their decoder items).
//
// A resource id of a core is bound to one instance of a unit, shared by the
// cores of a scope (a component path) which bind the same unit name. A unit
// accepts an instruction bandwidth cycles after the previous one: a core
// whose instruction finds it busy is stalled until then. The destination
// registers of the instruction are then held in the scoreboard for latency
// cycles, so that only the instructions using them wait. A unit can instead
// block the core: the instruction then stalls the core for `stall` more
// cycles, whatever follows it.
//
// The decoder items are shared by the cores of an ISA: they only carry the
// resource id, its cost is the binding of each core. A core without a
// binding for an id runs its instructions with no extra cost.
class Resources
{
public:
    Resources(Iss &iss);

    void reset(bool active);

    // Binds resource id to instance `instance` of the `nb_instances` units
    // `unit` of `scope`, with the cost of the instructions of the resource
    void bind(int id, std::string scope, std::string unit, int nb_instances, int instance,
        int bandwidth, int latency, int stall=0);
    // Attaches the decoder items of a tag to a resource id
    void attach_tag(std::string tag, int id);

    // A retiring instruction of a resource (resource_id >= 0)
    void insn_account(iss_insn_t *insn);
    // An instruction whose cost depends on its operands, accounted by the
    // core on resource id with that cost in place of the one of the
    // binding (no scoreboard latency). False if the id is not bound.
    bool use(int id, int bandwidth, int stall);
    // The next retiring instruction of resource id costs bandwidth and stall
    // in place of those of the binding (its scoreboard latency is kept), for
    // a cost which depends on the operands, known when the instruction
    // executes, before it retires
    bool set_next_cost(int id, int bandwidth, int stall);
    // Non-blocking units (CV32E40P APU): an instruction whose unit would hold
    // the core (stall) instead holds its destinations in the scoreboard for
    // those cycles, so that only the instructions using them wait, and the
    // next instruction of any unit waits until it is done (one multi-cycle
    // operation at a time)
    void set_nonblocking(bool nonblocking) { this->nonblocking = nonblocking; }

private:
    struct Binding
    {
        // First cycle at which the instance accepts an instruction, NULL
        // without a binding
        int64_t *next_cycle = NULL;
        int bandwidth = 0;
        int latency = 0;
        int stall = 0;
        // Cost of the next instruction set by set_next_cost, -1 if none
        int next_bandwidth = -1;
        int next_stall = 0;
    };

    struct Pending
    {
        uint64_t reg_mask;
        int64_t done;
    };

    // Waits for the unit of a binding, takes it for bandwidth cycles and
    // holds the core for stall more: returns the wait
    int64_t acquire(int id, Binding &binding, int bandwidth, int stall);
    static void release_handler(vp::Block *__this, vp::ClockEvent *event);
    void schedule_release();

    Iss &iss;
    vp::Trace trace;
    std::vector<Binding> bindings;
    // See set_nonblocking
    bool nonblocking = false;
    // Non-blocking mode: first cycle at which the next instruction of a unit
    // can issue, once the multi-cycle operation in flight is done
    int64_t busy_until = 0;
    // Destinations held until the result of their instruction is there
    std::vector<Pending> pending;
    vp::ClockEvent release_event;
};
