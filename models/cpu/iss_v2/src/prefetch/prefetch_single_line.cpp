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

#ifdef CONFIG_PREFETCHER_FI
#include <vp/fault_injector.hpp>
#endif
#include <vp/vp.hpp>

PrefetchSingleLine::PrefetchSingleLine(Iss &iss)
    : iss(iss)
{
    this->iss.traces.new_trace("prefetcher", &this->trace, vp::DEBUG);
#ifndef CONFIG_GVSOC_ISS_LSU_V2
    this->fetch_itf.set_resp_meth(&PrefetchSingleLine::fetch_response);
#endif
    this->iss.new_master_port("fetch", &fetch_itf, (vp::Block *)this);
}

void PrefetchSingleLine::reset(bool active)
{
    if (active)
    {
        this->refill_ready = -1;
#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
        this->walk_pending = 0;
#endif
        this->flush();
        this->prefetch_insn = NULL;
#ifdef CONFIG_GVSOC_ISS_LSU_V2
        this->fetch_denied = false;
        this->lookahead = this->iss.cfg.fetch_lookahead;
        this->split_jump_stall = this->iss.cfg.fetch_split_jump_stall;
        this->line_buffer = this->iss.cfg.fetch_line_buffer && this->lookahead &&
            this->split_jump_stall;
        this->fetch_after_compressed = false;
        this->ahead_late = false;
        this->fetch_width = this->iss.cfg.fetch_width > 0 &&
            this->iss.cfg.fetch_width < CONFIG_GVSOC_ISS_PREFETCH_SIZE ?
            this->iss.cfg.fetch_width : 0;
        this->lookahead_pending = false;
        this->lookahead_waiting = false;
        this->ahead_bytes = this->fetch_width ? this->iss.cfg.fetch_ahead_bytes : 0;
        this->ahead_ready_cycle = 0;
#endif
#ifdef CONFIG_PREFETCHER_FI
        if (!this->registered_with_fic)
        {
            bool fic_enabled = this->iss.cfg.prefetcher_fi;
            if (fic_enabled)
            {
                vp::FIC_registrator *fic = (vp::FIC_registrator *) this->iss.top.get_service("FIC");
                fic->register_prefetcher(&this->iss.top, this->data, ISS_PREFETCHER_SIZE);
            }
            this->registered_with_fic = true;
        }
#endif
    }
}

bool PrefetchSingleLine::fetch_refill(iss_insn_t *insn, iss_addr_t addr, iss_addr_t index)
{
    // We get here either if the instruction is entirely outside the buffer or if it is only
    // partially within.
    if (this->prefetch_insn == insn)
    {
        return true;
    }

    this->prefetch_insn = NULL;
    this->low_line_fetched = false;

    // If the instruction is entirely outside the buffer, first fetch the lower part
    if (unlikely(index >= CONFIG_GVSOC_ISS_PREFETCH_SIZE))
    {
        this->low_line_fetched = true;
        if (int err = this->fill(addr))
        {
            if (err == -1)
            {
                // In case of a pending refill, we have to register a callback and leave,
                // we'll get notified when the response is received
                this->handle_stall(fetch_resume_after_low_refill, insn);
            }
            return false;
        }
        index = addr - this->buffer_start_addr;
    }

    // Now check if we can fully get the instruction from the buffer, or it is only partially
    // inside.
    return this->fetch_check_overflow(insn, index);
}

void PrefetchSingleLine::fetch_resume_after_low_refill(PrefetchSingleLine *_this)
{
    iss_addr_t addr = _this->prefetch_insn->addr;
    int index = addr - _this->buffer_start_addr;
    _this->fetch_check_overflow(_this->prefetch_insn, index);
}

bool PrefetchSingleLine::fetch_check_overflow(iss_insn_t *insn, int index)
{
    iss_addr_t addr = insn->addr;

    // Check if we overflow the buffer. If not, the instruction fetch is over
    if (likely(index + ISS_OPCODE_MAX_SIZE <= CONFIG_GVSOC_ISS_PREFETCH_SIZE))
    {
        insn->opcode = *(iss_opcode_t *)&this->data[index];
        if (unlikely(this->fetch_width) && this->word_split_stall(addr, insn->opcode))
        {
            return false;
        }
    }
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    else if ((this->lookahead || this->ahead_bytes || this->tail_compressed_complete) &&
        index + 2 == CONFIG_GVSOC_ISS_PREFETCH_SIZE && (this->data[index] & 0x3) != 0x3)
    {
        // A compressed instruction in the last two bytes of the line: it is
        // complete, and the line after it is only fetched ahead, if at all.
        insn->opcode = *(uint16_t *)&this->data[index];
        if (this->ahead_bytes)
        {
            this->fetch_ahead_fifo();
        }
        else if (this->lookahead)
        {
            this->fetch_ahead(addr, insn->opcode, addr + 2);
        }
    }
#endif
    else
    {
        // Case where the opcode is between 2 lines. The prefetcher can only store one line so we have
        // to temporarly store the first part to return it with the next one coming from the final line.
        iss_opcode_t opcode = 0;

        // Compute address of next line
        iss_addr_t next_addr = (this->current_pc + CONFIG_GVSOC_ISS_PREFETCH_SIZE - 1) & ~(CONFIG_GVSOC_ISS_PREFETCH_SIZE - 1);
        iss_reg_t next_phys_addr;
        // Number of bytes of the opcode which fits the first line
        int nb_bytes = next_addr - addr;
        int nb_bits = nb_bytes * 8;
        iss_addr_t mask = ((1ULL << (nb_bytes*8)) - 1);
        // Copy first part from first line
        opcode = *(iss_opcode_t *)&this->data[index] & mask;
#ifdef CONFIG_GVSOC_ISS_MMU
        if (this->iss.mmu.insn_virt_to_phys(next_addr, next_phys_addr))
        {
            return false;
        }
#else
        next_phys_addr = next_addr;
#endif

        // Fetch next line
        if (int err = this->fill(next_phys_addr))
        {
            // Stall the core if the fetch is pending
            // We need to remember the opcode since the buffer is fully replaced
            if (err == -1)
            {
                this->fetch_stall_opcode = opcode;
                this->handle_stall(fetch_resume_after_high_refill, insn);
            }
            return false;
        }
        // If the refill is received now, append the second part from second line to the previous opcode
        // and decode it
        opcode = (opcode  & mask) | ((*(iss_opcode_t *)&this->data[0]) << (nb_bytes*8));

        insn->opcode = opcode;

        if (this->split_jump_stall)
        {
            // Keep the instruction while the core is on it: when it is
            // fetched again (it could not issue, e.g. waiting for a register),
            // the buffer holds its second line only and must not be refilled.
            this->split_insn_addr = addr;
            this->split_insn_opcode = opcode;

            // Both lines fetched for this instruction (after a jump, the
            // fetch buffer is emptied even if it held the first line): the
            // second one is only asked for once the first is in, so the
            // instruction issues one cycle later. Nothing is fetched this
            // cycle; the core asks again next cycle and gets the opcode kept
            // here. A compressed instruction in the last two bytes of the
            // line is not split and does not wait.
            if ((opcode & 0x3) == 0x3 && (this->low_line_fetched || this->fetch_jumped) &&
                !this->hwloop_jumped)
            {
                this->low_line_fetched = false;
                this->fetch_jumped = false;
                return false;
            }
        }
    }

    return true;
}

bool PrefetchSingleLine::word_split_stall(iss_addr_t addr, iss_opcode_t opcode)
{
    // Only a 32-bit instruction reached by a jump whose two halves are in two
    // fetch words: the core asks for the second word once the first is in.
    // Reached in sequence, the first word is already in the core.
    if (!this->split_jump_stall || !this->fetch_jumped || (opcode & 0x3) != 0x3 ||
        (addr % this->fetch_width) + 4 <= (iss_addr_t)this->fetch_width)
    {
        return false;
    }

    // Held for one cycle: the core asks again next cycle and gets the opcode
    // kept here.
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Instruction split over two fetch words after a jump, "
        "one more cycle (addr: 0x%lx)\n", addr);
    this->fetch_jumped = false;
    this->split_insn_addr = addr;
    this->split_insn_opcode = opcode;
    return true;
}

void PrefetchSingleLine::fetch_resume_after_high_refill(PrefetchSingleLine *_this)
{
    iss_addr_t addr = _this->prefetch_insn->addr;
    iss_addr_t next_addr = (addr + CONFIG_GVSOC_ISS_PREFETCH_SIZE - 1) & ~(CONFIG_GVSOC_ISS_PREFETCH_SIZE - 1);
    // Number of bytes of the opcode which fits the first line
    int nb_bytes = next_addr - addr;

    // And append the second part from second line
    _this->prefetch_insn->opcode = _this->fetch_stall_opcode | ((*(iss_opcode_t *)&_this->data[0]) << (nb_bytes * 8));
}

#ifdef CONFIG_GVSOC_ISS_LSU_V2
// Fetch the line which follows the one being executed, while its last
// instruction executes. That instruction is not held: a line which is there
// within one cycle costs nothing, and the next instruction only waits for
// what is left of the fetch.
void PrefetchSingleLine::fetch_ahead(iss_addr_t insn_addr, iss_opcode_t opcode, iss_addr_t addr)
{
    iss_reg_t phys_addr;
#ifdef CONFIG_GVSOC_ISS_MMU
    if (this->iss.mmu.insn_virt_to_phys(addr, phys_addr))
    {
        return;
    }
#else
    phys_addr = addr;
#endif

    this->buffer_start_addr = phys_addr & ~(CONFIG_GVSOC_ISS_PREFETCH_SIZE - 1);
    // The instruction which is executing has left the buffer: keep it, in case
    // it is fetched again before it completes (it may be stalled for a
    // register).
    this->ahead_insn_addr = insn_addr;
    this->ahead_insn_opcode = opcode;
    int err = this->send_fetch_req(this->buffer_start_addr, this->data,
        CONFIG_GVSOC_ISS_PREFETCH_SIZE, false, 1);
    // The line buffer asked for it one cycle ago if the last word holds two
    // compressed instructions, now otherwise
    this->ahead_late = !this->fetch_after_compressed || (opcode & 0x3) == 0x3;
    if (err == -1)
    {
        // Still on its way: whatever is fetched next waits for it.
        this->lookahead_pending = true;
    }
    else if (err != 0)
    {
        this->flush();
    }
}
#endif

int PrefetchSingleLine::send_fetch_req(uint64_t addr, uint8_t *data, uint64_t size, bool is_write,
    int ahead)
{
    vp::IoReq *req = &this->fetch_req;

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Fetch request (addr: 0x%lx, size: 0x%lx)\n", addr, size);

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    req->prepare();
#else
    req->init();
#endif
    req->set_addr(addr);
    req->set_size(size);
    req->set_is_write(is_write);
    req->set_data(data);
    vp::IoReqStatus err = this->fetch_itf.req(req);
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    if (err == vp::IO_REQ_DONE)
    {
        if (req->get_resp_status() == vp::IO_RESP_INVALID)
        {
#ifndef CONFIG_GVSOC_ISS_RISCV_EXCEPTIONS
            this->trace.force_warning("Invalid fetch request (addr: 0x%x, size: 0x%x)\n", addr, size);
#endif
            if (ahead)
            {
                // Nothing was asked for there: the fault is for whoever really
                // fetches this line.
                return 1;
            }
            this->iss.exception.raise(this->iss.exec.current_insn, ISS_EXCEPT_INSN_FAULT);
            return 1;
        }
    }
    else
    {
        if (err == vp::IO_REQ_DENIED)
        {
            // Not accepted at all: no response is coming for this request, the
            // target owes us a retry() and we must re-send the very same
            // object then (io_v2 deny/retry handshake). Happens as soon as the
            // fetch path is shared and outstanding-limited, e.g. every core's
            // fetch going through the one icache refill port while the caches
            // are bypassed.
            this->fetch_denied = true;
            this->trace.msg(vp::Trace::LEVEL_TRACE,
                "Fetch denied, waiting for retry\n");
        }
        else
        {
            this->trace.msg(vp::Trace::LEVEL_TRACE, "Waiting for asynchronous response\n");
        }
        this->iss.timing.event_imiss_start();
        return -1;
    }
#else
    if (err != vp::IO_REQ_OK)
    {
        if (err == vp::IO_REQ_INVALID)
        {
#ifndef CONFIG_GVSOC_ISS_RISCV_EXCEPTIONS
            this->trace.force_warning("Invalid fetch request (addr: 0x%x, size: 0x%x)\n", addr, size);
#endif
            this->iss.exception.raise(this->iss.exec.current_insn, ISS_EXCEPT_INSN_FAULT);
            return 1;
        }
        else
        {
            this->trace.msg(vp::Trace::LEVEL_TRACE, "Waiting for asynchronous response\n");
            this->iss.timing.event_imiss_start();
            return -1;
        }
    }
#endif

    this->iss.timing.event_fetch_account();
    this->stall_latency(req, ahead);

    return 0;
}

// Stall the core for the latency of a fetch answered inline. A line fetched
// ahead had `ahead` cycles to come in before it is needed.
void PrefetchSingleLine::stall_latency(vp::IoReq *req, int ahead)
{
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    // The inline latency annotation includes the bandwidth occupancy
    int64_t latency = req->get_full_latency();
#else
    int64_t latency = req->get_latency();
#endif
    if (latency > 1 && latency > ahead)
    {
        this->trace.msg(vp::Trace::LEVEL_TRACE, "Fetch stall (latency: %ld, ahead: %d)\n",
            (long)latency, ahead);
        this->iss.timing.event_imiss_account(latency - ahead);
        if (this->latency_in_timeline)
        {
            int64_t start = this->iss.clock.get_cycles();
#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
            start += this->walk_pending;
#endif
            this->refill_ready = start + latency - ahead;
        }
        else
        {
            this->iss.exec.stall_cycles_inc(latency - ahead);
        }
    }
}

#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
void PrefetchSingleLine::walk_account()
{
    int64_t cycles = this->iss.mmu.insn_walk_cycles;
    this->iss.mmu.insn_walk_cycles = 0;
    if (this->latency_in_timeline)
    {
        this->walk_pending += cycles;
    }
    else
    {
        this->iss.exec.stall_cycles_inc(cycles);
    }
}
#endif

int PrefetchSingleLine::fill(iss_addr_t addr)
{
    iss_addr_t aligned_addr = addr & ~(CONFIG_GVSOC_ISS_PREFETCH_SIZE - 1);
    this->buffer_start_addr = aligned_addr;
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    this->ahead_insn_addr = -1;
    if (unlikely(this->ahead_bytes))
    {
        // The fetch starts again from the word of this instruction
        this->prev_start_addr = -(iss_addr_t)(2 * CONFIG_GVSOC_ISS_PREFETCH_SIZE);
        this->ahead_ready_cycle = 0;
        this->room_cycle = -1;
        this->fill_word = addr & ~(iss_addr_t)(this->fetch_width - 1);
    }
#endif
    int err = this->send_fetch_req(aligned_addr, this->data, CONFIG_GVSOC_ISS_PREFETCH_SIZE, false);
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    if (unlikely(this->ahead_bytes) && err == 0)
    {
        // The instruction is there now, after the stall of its latency: its
        // word came in the cycle before
        int64_t latency = this->fetch_req.get_full_latency();
        this->front_cycle = this->iss.clock.get_cycles() + (latency > 1 ? latency : 0) - 1;
        this->front_word = this->fill_word;
    }
#endif
    return err;
}

#ifdef CONFIG_GVSOC_ISS_LSU_V2
void PrefetchSingleLine::fetch_retry(vp::Block *__this, vp::IoRetryChannel)
{
    PrefetchSingleLine *_this = (PrefetchSingleLine *)__this;

    if (!_this->fetch_denied)
    {
        // Retry broadcast with nothing held here: another master was the one
        // denied on the shared path. Nothing to re-send.
        return;
    }

    _this->trace.msg(vp::Trace::LEVEL_TRACE, "Re-sending denied fetch\n");

    // Re-issue synchronously, inside the retry() callback: a zero-buffer
    // arbiter only keeps its accept window open for the duration of this call.
    vp::IoReqStatus err = _this->fetch_itf.req(&_this->fetch_req);

    if (err == vp::IO_REQ_DENIED)
    {
        // Lost the arbitration again; keep holding for the next retry.
        return;
    }

    _this->fetch_denied = false;

    if (err == vp::IO_REQ_DONE)
    {
        // Served inline this time: finish it exactly like an asynchronous
        // response would, which un-retains the core and resumes the refill,
        // and stall the core for its latency if it is waiting for it.
        // (the port registers the block as a cast of this pointer, cf. build())
        if (!_this->lookahead_pending || _this->lookahead_waiting)
        {
            _this->stall_latency(&_this->fetch_req, 0);
        }
        _this->fetch_response((vp::Block *)_this, &_this->fetch_req);
    }
    // GRANTED: fetch_response will resume the core when the data arrives.
}


vp::IoRespAck PrefetchSingleLine::fetch_response(vp::Block *__this, vp::IoReq *req)
#else
void PrefetchSingleLine::fetch_response(vp::Block *__this, vp::IoReq *req)
#endif
{
    PrefetchSingleLine *_this = (PrefetchSingleLine *)__this;

    _this->trace.msg(vp::Trace::LEVEL_TRACE, "Received fetch response\n");

    _this->iss.timing.event_imiss_stop();

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    if (_this->lookahead_pending)
    {
        // The line fetched ahead is there. The core only has to be resumed if
        // it got to need it meanwhile, and then fetches again.
        _this->lookahead_pending = false;
        if (unlikely(_this->ahead_bytes))
        {
            _this->front_cycle = _this->iss.clock.get_cycles();
            _this->front_word = _this->buffer_start_addr;
        }
        if (req->get_resp_status() == vp::IO_RESP_INVALID)
        {
            _this->flush();
        }
        if (_this->lookahead_waiting)
        {
            _this->lookahead_waiting = false;
            if (unlikely(_this->line_buffer))
            {
                // The line goes through the line buffer. A jump taken
                // meanwhile asks for its target again.
                _this->iss.exec.stall_cycles_inc(1 + (_this->ahead_late ? 1 : 0) +
                    (_this->fetch_jumped ? 2 : 0));
            }
            _this->iss.exec.retain_dec();
        }
        return vp::IO_RESP_ACCEPTED;
    }
#endif

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    if (unlikely(_this->line_buffer))
    {
        _this->iss.exec.stall_cycles_inc(1);
    }
    if (unlikely(_this->ahead_bytes))
    {
        // The word of the instruction which needed the line is in
        _this->front_cycle = _this->iss.clock.get_cycles();
        _this->front_word = _this->fill_word;
    }
#endif

    // Now unstall the core and call the fetch callback so that we can continue the refill
    // operation
    _this->iss.exec.retain_dec();
    if (_this->fetch_stall_callback)
    {
        _this->fetch_stall_callback(_this);
    }

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    return vp::IO_RESP_ACCEPTED;
#endif
}

bool PrefetchSingleLine::fetch(iss_reg_t addr)
{
    // Since an instruction can be 2 or 4 bytes, we need to be careful that only part of it can
    // fit the buffer, so we have to check both the low part and the high part.

    // Compute where the instructions address falls into the prefetch buffer
    iss_reg_t phys_addr;

#ifdef CONFIG_GVSOC_ISS_MMU
    if (this->iss.mmu.insn_virt_to_phys(addr, phys_addr))
    {
        return false;
    }
#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
    if (unlikely(this->iss.mmu.insn_walk_cycles != 0))
    {
        this->walk_account();
    }
#endif
#else
    phys_addr = addr;
#endif

    iss_insn_t *insn = this->iss.insn_cache.get_insn(addr);
    if (insn == NULL)
    {
        return false;
    }

    if (unlikely(this->split_jump_stall) && insn != this->cur_fetch_insn)
    {
        iss_insn_t *prev = this->cur_fetch_insn;
        this->fetch_jumped = prev == NULL ||
            addr != prev->addr + ((prev->opcode & 0x3) == 0x3 ? 4 : 2);
        // With a fetch narrower than the line (RI5CY with a 32-bit instruction
        // port), the jump back of a hardware loop is not a jump for the fetch:
        // the prefetch buffer asks for the loop start as soon as it fetches the
        // loop end (hwloop_target_i) and keeps both words of an instruction
        // split over two, so it is there when the core gets to it, as if
        // reached in sequence.
        // Only when the loop ends with a compressed instruction in the upper
        // half of a word does the jump back cost a cycle: the prefetch buffer
        // learns that the instruction is compressed when its word comes in,
        // too late to jump, and jumps one cycle later, emptying the fetch
        // stage as a branch (HWLP_UNALIGNED_COMPRESSED).
        this->hwloop_jumped = false;
        if (this->fetch_width && this->fetch_jumped && prev != NULL &&
            this->iss.hwloop.is_loop_jump(prev->addr, addr))
        {
            this->fetch_jumped = false;
            this->hwloop_jumped = true;
            if ((prev->opcode & 0x3) != 0x3 && (prev->addr & 0x2))
            {
                this->trace.msg(vp::Trace::LEVEL_TRACE, "Hardware loop ending with a "
                    "compressed instruction in the upper half of a word, one more cycle "
                    "(end: 0x%lx)\n", (unsigned long)prev->addr);
                this->iss.exec.stall_cycles_inc(1);
            }
        }
        this->fetch_after_compressed = prev != NULL && addr == prev->addr + 2 &&
            (prev->opcode & 0x3) != 0x3;
        this->cur_fetch_insn = insn;
    }

    if (unlikely(this->split_insn_addr != (iss_addr_t)-1))
    {
        if (phys_addr == this->split_insn_addr)
        {
            // Split instruction fetched again (it waited for its second line,
            // or could not issue): it is still there
            insn->opcode = this->split_insn_opcode;
            return true;
        }
        // The core moved on
        this->split_insn_addr = -1;
    }

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    if (unlikely(this->ahead_bytes))
    {
        this->current_pc = addr;
        return this->fetch_fifo(insn, phys_addr);
    }

    if (unlikely(phys_addr == this->ahead_insn_addr))
    {
        // The instruction which triggered the fetch of the next line
        insn->opcode = this->ahead_insn_opcode;
        return true;
    }

    if (unlikely(this->lookahead_pending))
    {
        // The line fetched ahead is not there yet: wait for it, whether it is
        // the one needed or not (a pending fetch cannot be cancelled). The
        // instruction is fetched again once it is.
        this->wait_lookahead();
        return false;
    }
#endif

    // Full width, so that an address several times 4 GiB away from the buffer does not alias it
    iss_addr_t index = phys_addr - this->buffer_start_addr;

    // If it is entirely within the buffer, get the opcode and decode it.
    if (likely(index <= CONFIG_GVSOC_ISS_PREFETCH_SIZE - sizeof(iss_opcode_t)))
    {
        insn->opcode = *(iss_opcode_t *)&this->data[index];
#ifdef CONFIG_GVSOC_ISS_LSU_V2
        if (unlikely(this->lookahead && index == CONFIG_GVSOC_ISS_PREFETCH_SIZE - 4 &&
            (insn->opcode & 0x3) == 0x3))
        {
            // The last instruction of the line: the next line is fetched ahead
            this->fetch_ahead(phys_addr, insn->opcode, phys_addr + 4);
        }
#endif
        if (unlikely(this->fetch_width) && this->word_split_stall(phys_addr, insn->opcode))
        {
            return false;
        }
        return true;
    }

    // Otherwise, fake a refill
    this->current_pc = addr;
    return this->fetch_refill(insn, phys_addr, index);
}


#ifdef CONFIG_GVSOC_ISS_LSU_V2
void PrefetchSingleLine::wait_lookahead()
{
    if (!this->lookahead_waiting)
    {
        this->lookahead_waiting = true;
        this->prefetch_insn = NULL;
        this->fetch_stall_callback = NULL;
        this->iss.exec.retain_inc();
    }
}


// Ask for the line which follows the one in the buffer, as the fetch of a core
// with a fetch FIFO gets there (fetch_ahead_bytes). The buffer goes to
// prev_data, from which the rest of its instructions are served meanwhile.
void PrefetchSingleLine::fetch_ahead_fifo()
{
    memcpy(this->prev_data, this->data, CONFIG_GVSOC_ISS_PREFETCH_SIZE);
    this->prev_start_addr = this->buffer_start_addr;
    // The buffer holds physical addresses: the next line is the next physical
    // one, as the fetch of the core without MMU modeled here
    this->buffer_start_addr += CONFIG_GVSOC_ISS_PREFETCH_SIZE;
    this->ahead_insn_addr = -1;
    this->ahead_ready_cycle = 0;
    this->room_cycle = -1;

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Fetch ahead (addr: 0x%lx)\n",
        (unsigned long)this->buffer_start_addr);

    // No stall now: the line is waited for when it is needed
    int err = this->send_fetch_req(this->buffer_start_addr, this->data,
        CONFIG_GVSOC_ISS_PREFETCH_SIZE, false, INT32_MAX);
    if (err == -1)
    {
        this->lookahead_pending = true;
    }
    else if (err == 0)
    {
        int64_t now = this->iss.clock.get_cycles();
        int64_t latency = this->fetch_req.get_full_latency();
        if (latency > 1)
        {
            this->ahead_ready_cycle = now + latency;
        }
        this->front_cycle = now + (latency > 1 ? latency : 1);
        this->front_word = this->buffer_start_addr;
    }
    else
    {
        this->flush();
    }
}


// Cycles a fetch of the core comes before the request this model makes for an
// instruction it needs: from the request to the instruction being decoded, a
// line answered at once costs the core 2 cycles and the model none
#define FETCH_AHEAD_PIPE 2

bool PrefetchSingleLine::fetch_fifo(iss_insn_t *insn, iss_addr_t phys_addr)
{
    const iss_addr_t size = CONFIG_GVSOC_ISS_PREFETCH_SIZE;
    int64_t now = this->iss.clock.get_cycles();

    // The rest of the line the core was executing when it asked for the next one
    iss_addr_t pidx = phys_addr - this->prev_start_addr;
    if (pidx < size)
    {
        uint16_t low = *(uint16_t *)&this->prev_data[pidx];
        if (pidx + 4 <= size || (low & 0x3) != 0x3)
        {
            insn->opcode = pidx + 4 <= size ? *(iss_opcode_t *)&this->prev_data[pidx] : low;
            return !this->word_split_stall(phys_addr, insn->opcode);
        }
        // A 32-bit instruction whose upper half is in the next line
        if (this->lookahead_pending)
        {
            this->wait_lookahead();
            return false;
        }
        if (this->buffer_start_addr == this->prev_start_addr + size)
        {
            if (this->ahead_ready_cycle > now)
            {
                this->iss.exec.stall_cycles_inc(this->ahead_ready_cycle - now);
            }
            this->ahead_ready_cycle = 0;
            insn->opcode = low | ((iss_opcode_t)*(uint16_t *)&this->data[0] << 16);
            // Reached by a jump, its second word is only asked for once the
            // first is in
            return !this->word_split_stall(phys_addr, insn->opcode);
        }
    }

    if (this->lookahead_pending)
    {
        // The next line is still on its way: wait for it, whether it is the one
        // needed or not (a pending fetch cannot be cancelled)
        this->wait_lookahead();
        return false;
    }

    iss_addr_t index = phys_addr - this->buffer_start_addr;
    if (index < size)
    {
        if (unlikely(this->ahead_ready_cycle > now))
        {
            // Asked for ahead and answered with a latency it has not hidden
            this->iss.exec.stall_cycles_inc(this->ahead_ready_cycle - now);
        }
        this->ahead_ready_cycle = 0;

        uint16_t low = *(uint16_t *)&this->data[index];
        iss_addr_t insn_size = (low & 0x3) == 0x3 ? 4 : 2;
        iss_addr_t line_end = this->buffer_start_addr + size;
        iss_addr_t word = phys_addr & ~(iss_addr_t)(this->fetch_width - 1);
        // The fetch gets to the next line once it has fetched the words of
        // this one, one per cycle from the cycle it came in, and its FIFO has
        // room for it. This model asks for a line it needs in the cycle it
        // needs it, which stands for a fetch of the core FETCH_AHEAD_PIPE
        // cycles earlier (its fetch stage and FIFO): a line is asked for ahead
        // as many cycles after the fetch got there. An instruction reaching the
        // end of the line needs the next one anyway.
        bool room = word + this->ahead_bytes >= line_end;
        if (room && this->room_cycle < 0)
        {
            this->room_cycle = now;
        }
        int64_t front_end = this->front_cycle +
            (int64_t)((line_end - this->front_word) / this->fetch_width);
        if (index + insn_size >= size || (room &&
            now >= std::max(this->room_cycle, front_end) + FETCH_AHEAD_PIPE))
        {
            this->fetch_ahead_fifo();
            // The instruction is now in prev_data
            return this->fetch_fifo(insn, phys_addr);
        }

        if (index + insn_size <= size)
        {
            insn->opcode = index + 4 <= size ? *(iss_opcode_t *)&this->data[index] : low;
            return !this->word_split_stall(phys_addr, insn->opcode);
        }
    }

    // Outside the buffer (a jump), or split over its end: fetch it as without
    // the FIFO
    return this->fetch_refill(insn, phys_addr, index);
}
#endif


void PrefetchSingleLine::flush()
{
    // Make the buffer start one line below address 0: the offset of any fetch address from it is
    // then at least one line, which forces a refill without any check on the fetch path. Only the
    // last line of the address space would wrap around into the buffer, and no code runs there.
    this->buffer_start_addr = -(iss_addr_t)(CONFIG_GVSOC_ISS_PREFETCH_SIZE);
    this->split_insn_addr = -1;
    this->cur_fetch_insn = NULL;
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    this->ahead_insn_addr = -1;
    this->prev_start_addr = -(iss_addr_t)(2 * CONFIG_GVSOC_ISS_PREFETCH_SIZE);
    this->ahead_ready_cycle = 0;
#endif
}

void PrefetchSingleLine::handle_stall(void (*callback)(PrefetchSingleLine *), iss_insn_t *current_insn)
{
    Iss *iss = &this->iss;

    // Function to be called when teh refill is done
    this->fetch_stall_callback = callback;
    // Remember the current instruction since the core may switch to a new one while the prefetch buffer
    // is being refilled
    this->prefetch_insn = current_insn;
    // Stall the core
    iss->exec.retain_inc();
}
