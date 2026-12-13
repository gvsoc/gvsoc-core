/*
 * Copyright (C) 2020 ETH Zurich and University of Bologna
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
 * Authors: Germain Haugou (germain.haugou@gmail.com)
 */

#include <vp/vp.hpp>
#include <cpu/iss_v2/include/iss.hpp>



ExecInOrder::ExecInOrder(Iss &iss)
    : iss(iss), instr_event(&iss, &ExecInOrder::exec_instr_check_all)
{
    this->iss.traces.new_trace("exec", &this->trace, vp::DEBUG);

    this->iss.new_master_port("busy", &busy_itf);

    flush_cache_ack_itf.set_sync_meth(&ExecInOrder::flush_cache_ack_sync);
    this->iss.new_slave_port("flush_cache_ack", &flush_cache_ack_itf, (vp::Block *)this);
    this->iss.new_master_port("flush_cache_req", &flush_cache_req_itf);

    bootaddr_itf.set_sync_meth(&ExecInOrder::bootaddr_sync);
    this->iss.new_slave_port("bootaddr", &bootaddr_itf, (vp::Block *)this);

    clock_itf.set_sync_meth(&ExecInOrder::clock_sync);
    this->iss.new_slave_port("clock_en", &clock_itf, (vp::Block *)this);

    fetchen_itf.set_sync_meth(&ExecInOrder::fetchen_sync);
    this->iss.new_slave_port("fetchen", &fetchen_itf, (vp::Block *)this);

    this->iss.new_reg("step_mode", &this->step_mode, false);

    this->iss.new_reg("halted", &this->halted, false, false);

    this->iss.new_reg("busy", &this->busy, 1);

    this->iss.new_reg("bootaddr", &this->bootaddr_reg, this->iss.cfg.boot_addr);

    this->iss.new_reg("fetch_enable", &this->fetch_enable_reg, 0, true);
    this->iss.new_reg("retained", &this->retained, 0);
    this->iss.new_reg("wfi", &this->wfi, false);
    this->iss.new_reg("irq_enter", &this->irq_enter, false);
    this->iss.new_reg("irq_exit", &this->irq_exit, false);

    this->retained.set(false);
    this->halted.set(false);

    this->current_insn = 0;

    this->iss.traces.new_trace_event_string("label", &this->asm_trace_event);
}



void ExecInOrder::reset(bool active)
{
    if (active)
    {
        this->stall_cycles = 0;
        this->pending_flush = false;
        this->clock_active = false;
        this->skip_irq_check = true;
        this->has_exception = false;
        this->bootaddr_apply(this->bootaddr_reg.get());
        this->pc_set(this->bootaddr_reg.get());

        this->insn_table_index = 0;
        this->irq_locked = 0;
        this->cache_sync = false;
        this->is_insn_stalled = false;
        this->is_insn_hold = false;
        this->first_task = NULL;
        this->instr_disabled = false;

#ifdef CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT
        this->queue_head = NULL;
        this->queue_tail = NULL;
#endif
#ifdef CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW
        this->dispatch_seq = 0;
        for (WindowSlot &slot : this->window_held)
        {
            if (slot.entry) slot.entry->in_window = false;
        }
        this->window_held.clear();
#endif
#ifdef CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD
        this->unblock_slot_valid = false;
        this->unblock_task_pending = false;
        this->unblock_task.callback = &ExecInOrder::task_unblock_handle;
#endif

        // Always increase the stall when reset is asserted since stall count is set to 0
        // and we need to prevent the core from fetching instructions
        this->retain_inc();
    }
    else
    {
        // Check if the core should start fetching, if so this will unstall it and it will start
        // executing instructions.
        this->fetchen_sync((vp::Block *)this, this->iss.cfg.fetch_enable);
    }
}

void ExecInOrder::sleep_enter(iss_insn_t *insn)
{
    this->busy_exit();
    this->wfi.set(true);
    this->wfi_start = this->iss.clock.get_cycles();
    this->retain_inc();
    this->wfi_entry = this->insn_hold(insn);
    this->iss.arch.idle_hook(insn);
}

void ExecInOrder::sleep_exit()
{
    this->busy_enter();
    this->iss.exec.wfi.set(false);
    // Restart of the core (wfi_wake_stall)
    this->stall_cycles_inc(this->iss.cfg.wfi_wake_stall);
    this->iss.exec.retain_dec();
    this->iss.exec.insn_terminate(this->wfi_entry);
}

void ExecInOrder::icache_flush()
{
    if (this->flush_cache_req_itf.is_bound())
    {
        this->cache_sync = true;
        this->retain_inc();
        this->flush_cache_req_itf.sync(true);
    }

    // Delay the flush to the next instruction in case we are in the middle of an instruction
    this->pending_flush = true;
    this->switch_to_full_mode();
}

void ExecInOrder::dbg_unit_step_check()
{
    if (this->iss.gdbserver.gdbserver)
    {
        if (this->step_mode.get() && !this->debug_mode)
        {
            this->retain_inc();
            this->step_mode.set(false);
            this->halted.set(true);
            this->iss.gdbserver.gdbserver->signal(&this->iss.gdbserver, 5);
        }
    }
}



void ExecInOrder::exec_instr(vp::Block *__this, vp::ClockEvent *event)
{
    Iss *const iss = (Iss *)__this;

#if defined(CONFIG_GVSOC_ISS_TIMED)
    if (unlikely(iss->exec.stall_cycles > 0))
    {
        iss->exec.stall_cycles--;
        return;
    }
#endif

    iss->exec.trace.msg(vp::Trace::LEVEL_TRACE, "Handling instruction with fast handler\n");

    // Leave now in case the core is retained and we are only executing tasks
    if (unlikely(iss->exec.handle_tasks())) return;

    iss_reg_t pc = iss->exec.current_insn;

#if defined(CONFIG_GVSOC_ISS_TIMED)
    if (iss->prefetch.fetch(pc))
#endif
    {
        iss_insn_t *insn = iss->insn_cache.get_insn(pc);
        if (insn == NULL) return;

        if (!iss->decode.is_decoded(insn))
        {
#if !defined(CONFIG_GVSOC_ISS_TIMED)
            if (!iss->prefetch.fetch(pc)) return;
#endif

            iss->decode.decode_pc(insn, insn->addr);
        }

        if (iss->exec.issue_window_full()) return;

#if defined(CONFIG_GVSOC_ISS_TIMED)
        if (iss->timing.event_insn_issue_blocked(insn)) return;
#endif

        if (iss->regfile.scoreboard_insn_check(insn)) return;

        iss->regfile.scoreboard_insn_start(insn);

        // Takes care first of all optional features (traces, VCD and so on)
        iss->exec.insn_exec_profiling();

        // Execute the instruction and replace the current one with the new one
        iss_reg_t next_pc = iss->exec.insn_exec_fast(insn, pc);
        if (iss->exec.is_insn_stalled)
        {
            iss->exec.is_insn_stalled = false;
            iss->regfile.scoreboard_insn_clear(insn);
            return;
        }

        iss->exec.issue_window_dispatched();

        // Hardware-loop redirect: if pc matches a registered loop end
        // and its counter > 0, decrement and redirect to the loop start.
        // The default HwloopEmpty variant inlines to a no-op.
        next_pc = iss->hwloop.check(pc, next_pc);

        iss->exec.current_insn = next_pc;

        if (!iss->exec.is_insn_hold)
        {
            iss->regfile.scoreboard_insn_end(insn);
        }

        iss->exec.is_insn_hold = false;

        iss->exec.asm_trace_event.event_string(insn->desc->label, false);

        // Per-core retire hook (Ri5kyEvents uses it to track prev_dest_reg
        // so the next jalr can detect the jr_stall hazard). Skipping this
        // in the fast path would leave the dependency invisible to the
        // event hooks. The default Events implementation is a no-op so
        // cores without a retire hook pay nothing.
#if defined(CONFIG_GVSOC_ISS_TIMED)
        iss->timing.event_retire_account(insn);

        // Per-instruction extra latency, set at decoder time by a per-core
        // setup pass (see e.g. Ri5ky::start setting latency=4 on the "mulh"
        // tag). Each core decides what the value means via its
        // event_insn_latency_account override — unconditional stall,
        // scoreboard timestamp, resource serialisation, etc.
        if (insn->latency > 0)
        {
            iss->timing.event_insn_latency_account(insn, insn->latency);
        }

        // Instructions executed by a unit shared with other cores
        if (insn->resource_id >= 0)
        {
            iss->resources.insn_account(insn);
        }
#endif

        // Since power instruction information is filled when the instruction is decoded,
        // make sure we account it only after the instruction is executed
        iss->exec.insn_exec_power(insn);
    }

    // Check now register file access faults so that instruction is finished and properly displayed
    iss->regfile.memcheck_fault();
}



void ExecInOrder::exec_instr_check_all(vp::Block *__this, vp::ClockEvent *event)
{
    Iss *iss = (Iss *)__this;
    ExecInOrder *_this = &iss->exec;

#if defined(CONFIG_GVSOC_ISS_TIMED)
    if (unlikely(iss->exec.stall_cycles > 0))
    {
        iss->exec.stall_cycles--;
        return;
    }
#endif

    _this->trace.msg(vp::Trace::LEVEL_TRACE, "Handling instruction with slow handler (pc: 0x%lx)\n", iss->exec.current_insn);

    if(_this->pending_flush)
    {
        iss->prefetch.flush();
        iss->insn_cache.flush();
        _this->pending_flush = false;
    }

    if (_this->has_exception)
    {
        _this->current_insn = _this->exception_pc;
        _this->has_exception = false;
    }

#if !defined(CONFIG_GVSOC_ISS_IRQ_AFTER_FETCH)
    // Switch back to optimize instruction handler only
    // if HW counters are disabled as they are checked with the slow handler
    if (_this->can_switch_to_fast_mode())
    {
        _this->switch_to_fast_mode();
    }

    if (!_this->skip_irq_check)
    {
        _this->iss.irq.check();
    }
    else
    {
        _this->skip_irq_check = false;
    }
#endif

    // Leave now in case the core is retained and we are only executing tasks
    if (_this->handle_tasks()) return;

    iss_reg_t pc = iss->exec.current_insn;

#if defined(CONFIG_GVSOC_ISS_TIMED)
    if (iss->prefetch.fetch(pc))
#endif
    {
        iss_insn_t *insn = iss->insn_cache.get_insn(pc);
        if (insn == NULL) return;

        if (!iss->decode.is_decoded(insn))
        {
#if !defined(CONFIG_GVSOC_ISS_TIMED)
            if (!iss->prefetch.fetch(pc)) return;
#endif

            iss->decode.decode_pc(insn, insn->addr);
        }

#if defined(CONFIG_GVSOC_ISS_IRQ_AFTER_FETCH)
        if (_this->issue_window_full() ||
            iss->timing.event_insn_issue_blocked(insn) ||
            iss->regfile.scoreboard_insn_check(insn))
        {
            _this->issue_waiting = true;
            return;
        }
#else
        if (_this->issue_window_full()) return;

#if defined(CONFIG_GVSOC_ISS_TIMED)
        if (iss->timing.event_insn_issue_blocked(insn)) return;
#endif

        if (iss->regfile.scoreboard_insn_check(insn)) return;
#endif

#if defined(CONFIG_GVSOC_ISS_IRQ_AFTER_FETCH)
        // An interrupt is taken on an instruction ready to go (CVA6 attaches it in decode and
        // takes it at commit): not while the fetch of the instruction is still pending, e.g.
        // after an xret, nor on an instruction waiting to issue (decoded before the interrupt
        // came, it goes first), nor before the older instructions whose result comes later
        // have committed (the check is then retried on the next cycle, in this handler)
        bool irq_deferred = false;
        bool waited = _this->issue_waiting;
        if (waited)
        {
            // Waited at issue: it went past decode before, the interrupt is the next one's,
            // checked once this one has issued
            _this->issue_waiting = false;
            irq_deferred = true;
        }
        else if (!_this->skip_irq_check)
        {
            irq_deferred = iss->timing.event_irq_deferred();
            if (!irq_deferred && _this->iss.irq.check()) return;
        }
        else
        {
            _this->skip_irq_check = false;
        }

        // Back to the fast handler only once the interrupts were checked
        if (!irq_deferred && _this->can_switch_to_fast_mode())
        {
            _this->switch_to_fast_mode();
        }
#endif

#ifdef CONFIG_GVSOC_STATS_ACTIVE
        // Open the per-label duration window once the instruction's input
        // dependencies are ready (after the scoreboard check, which returns
        // above while an input reg is still invalid). This excludes load-use /
        // RAW waits: the instruction effectively starts when its inputs are
        // ready. The icache miss already elapsed during the fetch (before this
        // point) so it stays excluded, and the stall_cycles baseline still
        // cancels a synchronous icache-miss stall. Opens once: the instruction's
        // own data-access retries (is_insn_stalled) re-enter here but keep the
        // original anchor, so that wait is counted.
        _this->iss.timing.dur_window_open(insn, _this->stall_cycles);
#endif

        iss->regfile.scoreboard_insn_start(insn);

        if (iss->trace.insn_trace.get_active())
        {
            iss->trace.insn_trace_start(insn, pc);
        }

        _this->insn_exec_profiling();

        iss_reg_t next_pc = _this->insn_exec(insn, pc);

        if (_this->is_insn_stalled)
        {
            _this->is_insn_stalled = false;
            iss->regfile.scoreboard_insn_clear(insn);
            return;
        }

        _this->issue_window_dispatched();

        // Hardware-loop redirect: see fast-path equivalent above.
        next_pc = iss->hwloop.check(pc, next_pc);

        _this->current_insn = next_pc;

#ifdef CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT
        if (!_this->is_insn_hold && _this->queue_head != NULL)
        {
            // Sync follower behind one or more held insns: park the
            // trace + entry on the FIFO tail with ready=true so it
            // commits in dispatch order, after the held head(s). The
            // follower has already executed synchronously, so its
            // result is in the regfile — clearing the scoreboard now
            // lets dependents dispatch without waiting for the head
            // to retire (and follower's commit only defers the trace
            // dump, not the writeback).
            InsnEntry *entry = _this->get_entry();
            entry->addr = insn->addr;
            entry->opcode = insn->opcode;
#ifdef VP_TRACE_ACTIVE
            if (iss->trace.insn_trace.get_active())
            {
                entry->trace = iss->trace.detach_entry();
            }
#endif
            entry->ready = true;
            entry->next = NULL;
            _this->queue_tail->next = entry;
            _this->queue_tail = entry;
            iss->regfile.scoreboard_insn_end(insn);
        }
        else
#endif
        if (!_this->is_insn_hold)
        {
            iss->regfile.scoreboard_insn_end(insn);

            if (iss->trace.insn_trace.get_active())
            {
                iss->trace.insn_trace_dump(insn, pc);
            }
        }

        _this->is_insn_hold = false;


        _this->asm_trace_event.event_string(insn->desc->label, false);

        _this->iss.timing.event_instr_account();
        // Per-core hook: lets Ri5kyEvents track the previous insn's
        // destination register so a following jalr can detect the
        // jr_stall hazard. Default in the base Events class is a no-op.
#if defined(CONFIG_GVSOC_ISS_TIMED)
        _this->iss.timing.event_retire_account(insn);

        // Per-instruction extra latency — see the fast-path equivalent
        // above. Each core's event_insn_latency_account picks its own
        // policy (unconditional stall, scoreboard timestamp, …).
        if (insn->latency > 0)
        {
            _this->iss.timing.event_insn_latency_account(insn, insn->latency);
        }

        if (insn->resource_id >= 0)
        {
            _this->iss.resources.insn_account(insn);
        }
#endif

#ifdef CONFIG_GVSOC_STATS_ACTIVE
        // Close the per-label duration window: exec + data-load/use wait, plus
        // the branch/jump/div latency just queued in stall_cycles (minus the
        // at-open fetch baseline). After the latency hook so div/mul is counted.
        _this->iss.timing.dur_window_close(_this->stall_cycles);
#endif

        _this->insn_exec_power(insn);

        _this->dbg_unit_step_check();

#if defined(CONFIG_GVSOC_ISS_IRQ_AFTER_FETCH)
        // The interrupt the instruction waiting at issue let go is attached to the next one
        // while this one issues: it can be taken from this cycle
        if (waited && !_this->has_exception && !_this->pending_flush &&
            !iss->timing.event_irq_deferred())
        {
            _this->iss.irq.check();
        }
#endif
    }

    // Check now register file access faults so that instruction is finished and properly displayed
    iss->regfile.memcheck_fault();
}



#ifdef CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT
void ExecInOrder::drain_entry(InsnEntry *entry)
{
    iss_insn_t *insn = this->get_insn(entry);
#ifdef VP_TRACE_ACTIVE
    if (this->iss.trace.insn_trace.get_active())
    {
        this->iss.trace.insn_trace_dump(insn, insn->addr, entry->trace);
    }
#endif

    this->release_entry(entry);
    this->iss.timing.insn_stall_account();
}
#endif

#ifdef CONFIG_GVSOC_ISS_REGFILE_SCOREBOARD
void ExecInOrder::schedule_scoreboard_release(uint64_t mask, int delay)
{
    if (mask == 0) return;

    // The slot is either empty, or its parked mask is already due
    // (timestamp ≤ current cycle) because the previous release was
    // scheduled at most one cycle ago. Drain it now (lazy-apply,
    // independent of when the unblock task happens to fire).
    if (this->unblock_slot_valid)
    {
        this->iss.regfile.sb_reg_invalid_clear_mask(this->unblock_slot_mask);
        this->unblock_slot_valid = false;
    }

    // Park the full destination mask for delayed release: an LSU
    // response writes all its destinations in the same cycle, so
    // their scoreboard bits all clear together one cycle later.
    this->unblock_slot_mask = mask;
    this->unblock_slot_timestamp = this->iss.clock.get_cycles() + delay;
    this->unblock_slot_valid = true;
    if (!this->unblock_task_pending)
    {
        this->iss.exec.enqueue_task(&this->unblock_task);
        this->unblock_task_pending = true;
    }
}

bool ExecInOrder::postpone_scoreboard_release(int64_t cycle)
{
    if (this->unblock_slot_valid && this->unblock_slot_timestamp == cycle)
    {
        this->unblock_slot_timestamp++;
        return true;
    }
    return false;
}

void ExecInOrder::task_unblock_handle(Iss *iss, Task *task)
{
    ExecInOrder *_this = &iss->exec;
    _this->unblock_task_pending = false;
    if (_this->unblock_slot_valid &&
        iss->clock.get_cycles() >= _this->unblock_slot_timestamp)
    {
        iss->regfile.sb_reg_invalid_clear_mask(_this->unblock_slot_mask);
        _this->unblock_slot_valid = false;
    }
    if (_this->unblock_slot_valid)
    {
        // Slot still pending (timestamp not yet reached). Keep the
        // task armed so we get another shot next cycle.
        iss->exec.enqueue_task(task);
        _this->unblock_task_pending = true;
    }
}
#endif

void ExecInOrder::insn_terminate(InsnEntry *entry, bool defer_scoreboard_release)
{
#if !defined(CONFIG_GVSOC_ISS_TIMED)
    this->retain_dec();
#endif
#ifdef CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT
    // Flip this entry's ready bit and drain the FIFO from the head
    // while heads are ready: the entry may be anywhere in the queue
    // (e.g. with nb_outstanding>1, an earlier async response can
    // arrive after a later one), but commit only happens once the
    // head — and every contiguous ready entry behind it — is ready.
    // For LsuV2 retires `defer_scoreboard_release=true` and the
    // scoreboard clear is parked by `schedule_scoreboard_release`;
    // all other async callers (vector unit, WFI, ...) release the
    // dest regs here so dependents can dispatch.
    if (!defer_scoreboard_release)
    {
        this->iss.regfile.scoreboard_insn_end(this->get_insn(entry));
    }
    entry->ready = true;
    while (this->queue_head != NULL && this->queue_head->ready)
    {
        InsnEntry *head = this->queue_head;
        this->queue_head = head->next;
        if (this->queue_head == NULL)
        {
            this->queue_tail = NULL;
        }
        this->drain_entry(head);
    }
#else
#ifdef VP_TRACE_ACTIVE
    if (this->iss.trace.insn_trace.get_active())
    {
        iss_insn_t *insn = this->get_insn(entry);
        this->iss.trace.insn_trace_dump(insn, insn->addr, entry->trace);
    }
#endif

    // For LsuV2 retires the dest regs were parked by
    // `schedule_scoreboard_release` for delayed clear (load-use
    // stall), so the caller passes `defer_scoreboard_release=true`
    // and we leave the scoreboard alone here. Every other caller
    // (vector unit's `Vu::insn_commit`, WFI wake-up, Lsu v1, snitch
    // variants) leaves it false so the dest regs are released here
    // — without this, async insns with a scalar dest (e.g. vsetvli
    // from the vector queue, or any Lsu v1 load) would hang the
    // dispatcher on the first dependent insn.
    if (!defer_scoreboard_release)
    {
        this->iss.regfile.scoreboard_insn_end(this->get_insn(entry));
    }

    this->release_entry(entry);
    this->iss.timing.insn_stall_account();
#endif
}

void ExecInOrder::clock_sync(vp::Block *__this, bool active)
{
    ExecInOrder *_this = (ExecInOrder *)__this;
    _this->trace.msg("Setting clock (active: %d)\n", active);

    _this->clock_active = active;
}


void ExecInOrder::switch_to_fast_mode()
{
    this->instr_event.set_callback(&ExecInOrder::exec_instr);
}

void ExecInOrder::retain_check()
{
    if (this->retained.get() == 0)
    {
        if (this->instr_disabled)
        {
            this->instr_disabled = false;
            this->instr_event.enable();
        }
    }
    else
    {
        if (!this->instr_disabled && this->first_task == NULL)
        {
            this->instr_disabled = true;
            this->instr_event.disable();
        }
    }
}

void ExecInOrder::retain_inc()
{
    this->retained.inc(1);
    this->retain_check();
}

void ExecInOrder::retain_dec()
{
    this->retained.dec(1);
    this->retain_check();
}


void ExecInOrder::busy_enter()
{
    uint8_t one = 1;
    this->iss.timing.state_event.dump(&one);
    this->iss.timing.event_cycle_enable();
    this->busy.set(1);
    if (this->busy_itf.is_bound())
    {
        this->busy_itf.sync(1);
    }
}

void ExecInOrder::busy_exit()
{
    this->iss.timing.state_event.dump_highz();
    this->iss.timing.event_cycle_disable();
    this->busy.release();
    if (this->busy_itf.is_bound())
    {
        this->busy_itf.sync(0);
    }
    if (this->iss.timing.active_pc_trace_event.active_get())
    {
        this->iss.timing.active_pc_trace_event.dump_highz();
    }
}

void ExecInOrder::fetchen_sync(vp::Block *__this, bool active)
{
    ExecInOrder *_this = (ExecInOrder *)__this;

    _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Setting fetch enable (active: %d)\n", active);
    int old_val = _this->fetch_enable_reg.get();
    _this->fetch_enable_reg.set(active);

    if (!old_val && active)
    {
        _this->pc_set(_this->bootaddr_reg.get());
        _this->retain_dec();
        // The core starts executing: it is now active, until it sleeps
        if (!_this->wfi.get())
        {
            _this->busy_enter();
        }
    }
    else if (old_val && !active)
    {
        // In case of a falling edge, stall the core to prevent him from executing
        _this->retain_inc();
        if (!_this->wfi.get())
        {
            _this->busy_exit();
        }
    }
}


void ExecInOrder::bootaddr_apply(uint32_t value)
{
    this->trace.msg("Setting boot address (value: 0x%x)\n", value);
    iss_reg_t bootaddr = this->bootaddr_reg.get() & ~((1 << 8) - 1);
    this->iss.csr.mtvec.access(NULL, true, bootaddr);

}


void ExecInOrder::bootaddr_sync(vp::Block *__this, uint32_t value)
{
    ExecInOrder *_this = (ExecInOrder *)__this;
    _this->bootaddr_reg.set(value);
    _this->bootaddr_apply(value);
}



void ExecInOrder::pc_set(iss_addr_t value)
{
    this->current_insn = value;
}


void ExecInOrder::flush_cache_ack_sync(vp::Block *__this, bool active)
{
    ExecInOrder *_this = (ExecInOrder *)__this;
    if (_this->cache_sync)
    {
        _this->cache_sync = false;
        _this->retain_dec();
    }
}

InsnEntry *ExecInOrder::insn_hold(iss_insn_t *insn)
{
    this->is_insn_hold = true;
#if !defined(CONFIG_GVSOC_ISS_TIMED)
    // An untimed core has no scoreboard: it executes each instruction to
    // completion, so a held instruction holds the core until insn_terminate
    this->retain_inc();
#endif
    InsnEntry *entry = this->get_entry();
    entry->addr = insn->addr;
    entry->opcode = insn->opcode;
#ifdef VP_TRACE_ACTIVE
    if (this->iss.trace.insn_trace.get_active())
    {
        entry->trace = this->iss.trace.detach_entry();
    }
#endif
#ifdef CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW
    // Not dispatched yet: the instruction takes the current dispatch number
    entry->in_window = true;
    this->window_held.push_back({entry, this->dispatch_seq, 0});
#endif
#ifdef CONFIG_GVSOC_ISS_EXEC_INORDER_COMMIT
    // Append to the in-order commit FIFO with ready=false. The entry
    // becomes drainable when `insn_terminate` is called for it (LSU
    // response for an async load, or sleep_exit for WFI).
    entry->ready = false;
    entry->next = NULL;
    if (this->queue_tail == NULL)
    {
        this->queue_head = entry;
    }
    else
    {
        this->queue_tail->next = entry;
    }
    this->queue_tail = entry;
#endif
    return entry;
}

iss_insn_t *ExecInOrder::get_insn(InsnEntry *entry)
{
    // The entry addr comes from the insn addr field which is a physical address, so
    // it must not go through the virtual-address lookup (with the MMU enabled, this
    // could even trigger a page-table walk on a physical address).
    iss_insn_t *insn = this->iss.insn_cache.get_insn_phys(entry->addr);
    if (!this->iss.decode.is_decoded(insn))
    {
        insn->opcode = entry->opcode;
        this->iss.decode.decode_pc(insn, entry->addr);
    }
    return insn;
}
