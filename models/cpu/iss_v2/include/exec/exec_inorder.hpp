/*
 * Copyright (C) 2020 GreenWaves Technologies, SAS, ETH Zurich and
 *                    University of Bologna
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Authors: Germain Haugou, GreenWaves Technologies (germain.haugou@greenwaves-technologies.com)
 */

#pragma once

#include <vp/vp.hpp>
#include <cpu/iss_v2/include/types.hpp>
#include <cpu/iss_v2/include/insn.hpp>
#include <cpu/iss_v2/include/offload.hpp>
#include <cpu/iss_v2/include/task.hpp>
#include <vector>
#include <algorithm>

// In-order single-issue dispatcher + held-insn tracker.
//
// Owns the per-cycle event that fetches the next insn, dispatches it
// through decode and the appropriate handler, and accounts for stalls
// (resource conflicts, scoreboard hazards, retain/halt, WFI). Held
// insns (LSU async loads and WFI) are parked through `insn_hold`; the
// hold is released by `insn_terminate` from the corresponding response
// path. Two optional features are gated by build-time macros:
//
// - `CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD`: a single-slot 1-cycle
//   delayed scoreboard release, used by `LsuV2` to model the load-use
//   stall. `schedule_scoreboard_release(mask)` parks the response's
//   destination mask; `task_unblock_handle` fires next cycle and
//   clears the bits via `Regfile::sb_reg_invalid_clear_mask`. One
//   retire per cycle is enforced by `LsuV2::next_retire_cycle`, so a
//   single slot is always sufficient even with `nb_outstanding > 1`.
//
// - `CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT`: an in-order commit FIFO
//   of `InsnEntry` carrying every dispatched insn from dispatch to
//   commit. Held async insns enter with `ready=false`; sync followers
//   dispatched in the meantime enter with `ready=true` (their result
//   is in the regfile and their scoreboard bits are cleared at
//   dispatch, but their trace dump is deferred). `insn_terminate`
//   flips the passed entry's ready bit and drains from the head
//   while heads are ready — guaranteeing dispatch-order trace output
//   regardless of how many async insns are in flight or how their
//   responses interleave.
//
// Both features can be enabled independently or together, and both
// compile out to nothing when not enabled.
class ExecInOrder
{
public:
    ExecInOrder(Iss &iss);

    void start() {}
    void stop() {}
    void reset(bool active);

    void retain_inc();
    void retain_dec();

    void icache_flush();

    void pc_set(iss_addr_t value);

    void sleep_enter(iss_insn_t *insn);
    void sleep_exit();

    inline bool is_retained() { return this->retained.get() > 0; }

    inline iss_reg_t insn_exec(iss_insn_t *insn, iss_reg_t pc);
    inline iss_reg_t insn_exec_fast(iss_insn_t *insn, iss_reg_t pc);

    virtual inline bool can_switch_to_fast_mode();
    inline void switch_to_full_mode();
    // Installs the fast dispatch callback once can_switch_to_fast_mode()
    // allowed it. Virtual so an exec variant with its own fast dispatch
    // (e.g. the DBT block executor) can substitute its own callback.
    virtual void switch_to_fast_mode();

    inline void enqueue_task(Task *task);

    void busy_enter();
    void busy_exit();

    iss_insn_t *get_insn(InsnEntry *entry);
    inline void insn_stall() { this->is_insn_stalled = true; }
    // True if the instruction being executed has just stalled (data access not
    // accepted): it is retried on the next cycle.
    inline bool insn_is_stalled() { return this->is_insn_stalled; }
    InsnEntry *insn_hold(iss_insn_t *insn);
    // `defer_scoreboard_release=true` skips the immediate
    // `scoreboard_insn_end` at commit. Used by `LsuV2` when paired
    // with `CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD`: the load's dest
    // regs are released one cycle later through
    // `schedule_scoreboard_release` so a dependent insn dispatched
    // the same cycle the response lands still sees them in flight
    // (load-use stall). All other callers (vector unit, WFI, Lsu v1,
    // snitch variants) leave it false so the scoreboard is cleared
    // here as before.
    void insn_terminate(InsnEntry *entry, bool defer_scoreboard_release = false);
#ifdef CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD
public:
    // Park the regs in `mask` in the single-slot `unblock_slot`, so
    // their `sb_reg_invalid_clear` runs one cycle later. Used by
    // `LsuV2` on retire to model the load-use writeback delay (the
    // load's dest is valid the cycle after the response arrives).
    // Available to any core wired with a scoreboard, regardless of
    // whether it opts into the in-order-commit trace mechanism.
    // ``delay`` is the number of cycles after which the registers become
    // readable (1 = the usual load-use stall).
    void schedule_scoreboard_release(uint64_t mask, int delay=1);
    // Move the parked release due at `cycle` one cycle later, for a core
    // whose load response is written back after its retire cycle (its
    // write port taken). Returns false if no release is due then.
    bool postpone_scoreboard_release(int64_t cycle);
    // Registers whose value is written back and which only wait out their
    // load-use delay
    uint64_t delayed_release_mask() { return this->unblock_slot_valid ? this->unblock_slot_mask : 0; }
    // A younger instruction writes these registers: their delayed release is
    // its business now
    void delayed_release_drop(uint64_t mask) { this->unblock_slot_mask &= ~mask; }
private:
    static void task_unblock_handle(Iss *iss, Task *task);
public:
#endif
#ifdef CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT
private:
    // Trace dump + return entry to the InsnEntry pool + timing
    // accounting. No scoreboard release here — the caller is
    // responsible for scheduling it (delayed via
    // `schedule_scoreboard_release` for retired loads, immediate via
    // `Regfile::scoreboard_insn_end` for deferred sync followers).
    void drain_entry(InsnEntry *entry);
public:
#endif

    void dbg_unit_step_check();

    inline void insn_exec_profiling();
    inline void insn_exec_power(iss_insn_t *insn);

    inline void interrupt_taken();

    // Stall cycles are timing only, an untimed core ignores them
#if defined(CONFIG_GVSOC_ISS_TIMED)
    inline void stall_cycles_inc(int inc) { this->stall_cycles += inc; }
#else
    inline void stall_cycles_inc(int inc) {}
#endif

    // Issue window: the instruction just dispatched delivers its result at cycle done
    // without being held: it keeps its place until then, freed like that of a held one
#ifdef CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW
    inline void issue_window_occupy(int64_t done)
    {
        this->window_held.push_back({NULL, this->dispatch_seq - 1,
            done + CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW_RELEASE});
    }
#else
    inline void issue_window_occupy(int64_t done) {}
#endif

    iss_reg_t current_insn;
    vp::ClockEvent instr_event;
    vp::reg_64 retained;

    vp::Trace trace;

    static void exec_instr(vp::Block *__this, vp::ClockEvent *event);
    static void exec_instr_check_all(vp::Block *__this, vp::ClockEvent *event);

    vp::reg_32 bootaddr_reg;
    vp::reg_1 fetch_enable_reg;
    vp::reg_1 wfi;
    int64_t wfi_start;
    vp::reg_1 busy;

    bool instr_disabled;

    vp::reg_1 halted;
    vp::reg_1 step_mode;
    vp::reg_1 irq_enter;
    vp::reg_1 irq_exit;

    bool cache_sync;

    bool debug_mode = false;

    bool skip_irq_check;
#if defined(CONFIG_GVSOC_ISS_IRQ_AFTER_FETCH)
    // The instruction to issue waited at issue (window, unit or operands): an interrupt
    // coming meanwhile goes to the next one
    bool issue_waiting = false;
#endif

    bool has_exception;
    iss_reg_t exception_pc;

    int insn_table_index;

    // This tells if interrupts should not be handled, due to an on-going activity,
    // like a page-table walk or a push/pop instruction in its atomic phase.
    int irq_locked;

    bool pending_flush;

protected:
    Iss &iss;

    // Reflects retained transitions on the dispatch event. Virtual so an
    // exec variant driving its event in enqueued mode (DBT) can
    // substitute cancel/enqueue for the disable/enable done here.
    virtual void retain_check();
    inline bool handle_tasks();

    bool is_insn_stalled;
    bool is_insn_hold;

#ifdef CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW
    // Issue window (e.g. the scoreboard of CVA6): instructions commit in order, so an
    // instruction cannot issue CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW instructions or more after
    // the oldest one not committed. Only held instructions (waiting for a response) and
    // those registered with issue_window_occupy (a result coming later) finish late; the
    // others are counted by their dispatch number. A late instruction frees its place
    // CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW_RELEASE cycles after it finishes (its commit).
    inline bool issue_window_full();
    inline void issue_window_dispatched() { this->dispatch_seq++; }
    struct WindowSlot
    {
        // Held instruction, NULL once finished
        InsnEntry *entry;
        uint64_t seq;
        // Cycle its place is free, once finished
        int64_t free_cycle;
    };
    uint64_t dispatch_seq;
    std::vector<WindowSlot> window_held;
#else
    inline bool issue_window_full() { return false; }
    inline void issue_window_dispatched() {}
#endif
    Task *first_task;
    int stall_cycles;
    vp::Trace asm_trace_event;

private:
    static void flush_cache_ack_sync(vp::Block *_this, bool active);
    static void clock_sync(vp::Block *_this, bool active);
    static void bootaddr_sync(vp::Block *_this, uint32_t value);
    static void fetchen_sync(vp::Block *_this, bool active);
    void bootaddr_apply(uint32_t value);
    inline InsnEntry *get_entry();
    inline void release_entry(InsnEntry *entry);

    vp::WireMaster<bool> busy_itf;
    vp::WireMaster<bool> flush_cache_req_itf;
    vp::WireSlave<bool> flush_cache_ack_itf;
    vp::WireSlave<uint32_t> bootaddr_itf;
    vp::WireSlave<bool> clock_itf;
    vp::WireSlave<bool> fetchen_itf;

    bool clock_active;

    InsnEntry *first_entry = NULL;
    InsnEntry *wfi_entry;

#ifdef CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT
public:
    // In-order commit FIFO. While the queue is non-empty its head is
    // a held insn whose response (LSU async load, or WFI wakeup) has
    // not yet arrived; sync followers dispatched in the meantime are
    // appended to the tail with `ready=true` so their commit (trace
    // dump + entry release) is deferred behind the head, even though
    // their result was already written to the regfile at dispatch.
    // `insn_terminate` flips the passed entry's ready bit and drains
    // from the head while heads are ready, releasing as many entries
    // in program order as became ready since the previous call. The
    // queue grows to arbitrary depth, supporting any number of
    // outstanding async insns (LsuV2 nb_outstanding > 1, multiple
    // followers behind them, etc.).
    InsnEntry *queue_head;
    InsnEntry *queue_tail;
#endif

#ifdef CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD
public:
    // Single-slot delayed scoreboard release. When LsuV2 retires a
    // load (or any multi-dest LSU insn — `unblock_slot_mask` is a
    // register bitmask, so all destinations written in the same
    // response cycle get their bits cleared together), the response's
    // dest reg(s) are parked here for one cycle before
    // `sb_reg_invalid_clear_mask` is called — that one-cycle delay
    // models the load-use stall (registers are observable only the
    // cycle after the response). Drained either by `unblock_task` at
    // the next cycle, or pre-emptively by the next
    // `schedule_scoreboard_release` call if the new push finds the
    // slot already due. Single slot is sufficient because LsuV2
    // elects one retire per cycle (see `LsuV2::next_retire_cycle`):
    // every push lands exactly one cycle after the previous one, so
    // the parked mask is always already due by the time the next
    // push arrives. Independent of `CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT`:
    // load-use stall is a property of the LSU/scoreboard pairing,
    // not of the trace-ordering policy.
    uint64_t unblock_slot_mask;
    int64_t unblock_slot_timestamp;
    bool unblock_slot_valid;
    bool unblock_task_pending;
    Task unblock_task;
#endif
};
