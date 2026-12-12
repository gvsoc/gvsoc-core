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

#include "exec_inorder.hpp"

inline iss_reg_t ExecInOrder::insn_exec(iss_insn_t *insn, iss_reg_t pc)
{
    return insn->handler(&this->iss, insn, pc);
}

inline iss_reg_t ExecInOrder::insn_exec_fast(iss_insn_t *insn, iss_reg_t pc)
{
    return insn->fast_handler(&this->iss, insn, pc);
}

inline void ExecInOrder::switch_to_full_mode()
{
    this->instr_event.set_callback(&ExecInOrder::exec_instr_check_all);
}

inline void ExecInOrder::interrupt_taken()
{
    this->insn_table_index = 0;
}

inline InsnEntry *ExecInOrder::get_entry()
{
    if (this->first_entry)
    {
        InsnEntry *entry = this->first_entry;
        this->first_entry = entry->next;
        return entry;
    }

    return new InsnEntry();
}

#ifdef CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW
inline bool ExecInOrder::issue_window_full()
{
    if (this->window_held.empty())
    {
        return false;
    }
    int64_t cycles = this->iss.clock.get_cycles();
    uint64_t oldest = (uint64_t)-1;
    for (size_t i = 0; i < this->window_held.size();)
    {
        WindowSlot &slot = this->window_held[i];
        if (slot.entry == NULL && slot.free_cycle <= cycles)
        {
            this->window_held.erase(this->window_held.begin() + i);
            continue;
        }
        oldest = std::min(oldest, slot.seq);
        i++;
    }
    return oldest != (uint64_t)-1 &&
        this->dispatch_seq - oldest >= CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW;
}
#endif

inline void ExecInOrder::release_entry(InsnEntry *entry)
{
#ifdef CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW
    if (entry->in_window)
    {
        entry->in_window = false;
        for (WindowSlot &slot : this->window_held)
        {
            if (slot.entry == entry)
            {
                slot.entry = NULL;
                slot.free_cycle = this->iss.clock.get_cycles() +
                    CONFIG_GVSOC_ISS_EXEC_ISSUE_WINDOW_RELEASE;
                break;
            }
        }
    }
#endif
    entry->next = this->first_entry;
    this->first_entry = entry;
}

inline void ExecInOrder::enqueue_task(Task *task)
{
    task->next = this->first_task;
    this->first_task = task;

    // A retained core has its instruction event disabled when it has no task, and only a
    // retain count change re-enables it. A task enqueued meanwhile (e.g. the second part
    // of a misaligned access completing from a response callback) must wake it up, or it
    // never runs; handle_tasks parks the core again once the tasks are done.
    if (unlikely(this->instr_disabled))
    {
        this->instr_disabled = false;
        this->instr_event.enable();
    }
}

inline void ExecInOrder::insn_exec_profiling()
{
    this->trace.msg("Executing instruction (addr: 0x%x)\n", this->iss.exec.current_insn);

    this->irq_enter.set(0);
    this->irq_exit.set(0);

    if (this->iss.timing.pc_trace_event.active_get())
    {
        this->iss.timing.pc_trace_event.dump((uint8_t *)&this->iss.exec.current_insn);
    }
    if (this->iss.timing.active_pc_trace_event.active_get())
    {
        this->iss.timing.active_pc_trace_event.dump((uint8_t *)&this->iss.exec.current_insn);
    }
    if (this->iss.trace.func_trace_event.get_event_active() ||
        this->iss.trace.inline_trace_event.get_event_active() ||
        this->iss.trace.file_trace_event.get_event_active() ||
        this->iss.trace.line_trace_event.get_event_active())
    {
        this->iss.trace.dump_debug_traces();
    }
}

inline void ExecInOrder::insn_exec_power(iss_insn_t *insn)
{
    if (this->iss.power.is_enabled())
    {
        this->iss.timing.insn_groups_power[insn->decoder_item->u.insn.power_group].account_energy_quantum();
    }
}

inline bool ExecInOrder::handle_tasks()
{
    Task *task = this->first_task;
    if (task)
    {
        this->first_task = NULL;

        do
        {
            Task *next = task->next;
            task->callback(&this->iss, task);
            task = next;
        } while (task);

        // In case the core is retained, it means it was only executing tasks. Try to stop it
        // and tell the caller to not continue
        if (this->retained.get())
        {
            this->retain_check();
            return true;
        }
    }
    return false;
}

inline bool ExecInOrder::can_switch_to_fast_mode()
{
    if (this->iss.gdbserver.is_enabled())
    {
        return false;
    }

#ifdef VP_TRACE_ACTIVE
    return false;
#else
    return true;
#endif
}
