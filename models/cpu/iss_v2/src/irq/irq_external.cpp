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

#include <vp/vp.hpp>

IrqExternal::IrqExternal(Iss &iss)
    : iss(iss), irq_latency_event(&iss, &IrqExternal::irq_latency_handler)
{
    this->delayed_irq = -1;
    for (int i = 0; i < 32; i++)
    {
        this->vectors[i] = 0;
    }
    iss.traces.new_trace("irq", &this->trace, vp::DEBUG);

    irq_req_itf.set_sync_meth(&IrqExternal::irq_req_sync);
    this->iss.new_slave_port("irq_req", &irq_req_itf, (vp::Block *)this);
    this->iss.new_master_port("irq_ack", &irq_ack_itf);

    this->iss.new_reg("irq_enable", &this->irq_enable, false);

    this->iss.csr.mtvec.register_callback(std::bind(&IrqExternal::mtvec_access, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));
    this->iss.csr.stvec.register_callback(std::bind(&IrqExternal::stvec_access, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));

}

void IrqExternal::global_enable(int enable)
{
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Setting IRQ enable (value: %d)\n",
                    enable);

    this->iss.irq.irq_enable.set(enable);
    this->iss.exec.switch_to_full_mode();
}


void IrqExternal::reset(bool active)
{
    if (active)
    {
        this->irq_req = -1;
        this->irq_enable.set(0);
        this->req_irq = -1;
        this->irq_latency_event.cancel();
        this->req_debug = false;
        this->debug_handler = this->iss.exception.debug_handler_addr;
    }
    else
    {
        this->mtvec_set(this->iss.exec.bootaddr_reg.get() & ~((1 << 8) - 1));

    }
}

bool IrqExternal::mtvec_access(iss_insn_t *insn, bool is_write, iss_reg_t &value)
{
    if (is_write)
    {
        // A read-only mtvec follows the boot address (written without instruction)
        if (insn != NULL && !this->iss.cfg.mtvec_writable)
        {
            return false;
        }

        this->mtvec_set(value);
    }

    return true;
}

bool IrqExternal::stvec_access(iss_insn_t *insn, bool is_write, iss_reg_t &value)
{
    if (is_write)
    {
        this->stvec_set(value);
    }

    return true;
}

bool IrqExternal::mtvec_set(iss_addr_t base)
{
    base &= ~(3ULL);
    this->trace.msg("Setting mtvec (addr: 0x%x)\n", base);

    for (int i = 0; i < 32; i++)
    {
        this->iss.irq.vectors[i] = base + i * 4;
    }

    for (int i = 32; i < 35; i++)
    {
        this->iss.irq.vectors[i] = base + i * 4;
    }

    return true;
}

bool IrqExternal::stvec_set(iss_addr_t base)
{
    base &= ~(3ULL);
    this->trace.msg("Setting stvec (addr: 0x%x)\n", base);
    return true;
}

void IrqExternal::cache_flush()
{
    this->mtvec_set(this->iss.csr.mtvec.value);
    this->iss.irq.debug_handler = this->iss.exception.debug_handler_addr;
}

void IrqExternal::wfi_handle(iss_insn_t *insn)
{
    // The instruction loop is checking for IRQs only if interrupts are globally enable
    // while wfi ends as soon as one interrupt is active even if interrupts are globally disabled,
    // so we have to check now if we can really go to sleep.
    if (this->req_irq == -1)
    {
        this->iss.exec.sleep_enter(insn);
    }
}

void IrqExternal::irq_req_sync(vp::Block *__this, int irq)
{
    IrqExternal *_this = (IrqExternal *)__this;

    _this->trace.msg(vp::Trace::LEVEL_TRACE, "Received IRQ (irq: %d)\n", irq);

    // A request is seen irq_latency cycles later; its removal at once, so
    // that an interrupt which has been taken or cleared is not taken again
    if (_this->iss.cfg.irq_latency > 0 && irq != -1)
    {
        _this->delayed_irq = irq;
        _this->irq_latency_event.enqueue(_this->iss.cfg.irq_latency);
        return;
    }

    _this->irq_latency_event.cancel();
    _this->irq_req_apply(irq);
}

void IrqExternal::irq_latency_handler(vp::Block *__this, vp::ClockEvent *event)
{
    Iss *iss = (Iss *)__this;
    iss->irq.irq_req_apply(iss->irq.delayed_irq);
}

void IrqExternal::irq_req_apply(int irq)
{
    this->req_irq = irq;

    if (irq != -1 && this->iss.exec.wfi.get())
    {
        this->iss.exec.sleep_exit();
    }

    // Let the LSU react to the new interrupt state (e.g. the ri5ky p.elw
    // event load abandons its parked request and replays the instruction
    // after the handler).
    this->iss.lsu.irq_req_hook(irq, this->irq_enable.get());

    this->iss.exec.switch_to_full_mode();
}

int IrqExternal::check()
{
    if (this->req_debug && !this->iss.exec.debug_mode)
    {
        this->req_debug = false;
        // The debug unit stored the cause in dcsr along with the request
        this->iss.exec.current_insn = this->iss.core.debug_enter(this->iss.exec.current_insn,
            (this->iss.csr.dcsr >> 6) & 0x7);

        return 1;
    }
    else
    {
        int req_irq = this->req_irq;

        if (req_irq != -1 && this->irq_enable.get() && !this->iss.exec.irq_locked)
        {
            this->trace.msg(vp::Trace::LEVEL_TRACE, "Handling IRQ (irq: %d)\n", req_irq);

            this->iss.exec.irq_enter.set(1);

            this->iss.exec.interrupt_taken();
            this->iss.csr.mepc.value = this->iss.exec.current_insn;
            this->iss.csr.mstatus.mpie = this->irq_enable.get();
            this->iss.csr.mstatus.mie = 0;

            int next_mode = PRIV_M;
            int id = 0;
            if ((this->iss.csr.mideleg.value >> id) & 1)
            {
                next_mode = PRIV_S;
            }

            if (next_mode == PRIV_M)
            {
                this->iss.csr.mepc.value = this->iss.exec.current_insn;
                this->iss.csr.mstatus.mie = 0;
                this->iss.csr.mstatus.mpie = this->iss.irq.irq_enable.get();
                this->iss.csr.mstatus.mpp = this->iss.core.mode_get();
            }
            else
            {
                this->iss.csr.sepc.value = this->iss.exec.current_insn;
                this->iss.csr.mstatus.sie = 0;
                this->iss.csr.mstatus.spie = this->iss.irq.irq_enable.get();
                this->iss.csr.mstatus.spp = this->iss.core.mode_get();
            }
            this->iss.core.mode_set(next_mode);

            this->irq_enable.set(0);
            this->req_irq = -1;
            this->iss.exec.current_insn = this->vectors[req_irq];

            this->iss.csr.mcause.value = (1 << 31) | (unsigned int)req_irq;

            this->trace.msg("Acknowledging interrupt (irq: %d)\n", req_irq);
            this->irq_ack_itf.sync(req_irq);

            this->iss.timing.stall_insn_dependency_account(4);
            if (this->iss.cfg.irq_entry_stall > 0)
            {
                this->iss.exec.stall_cycles_inc(this->iss.cfg.irq_entry_stall);
            }

            return 1;
        }
    }

    return 0;
}
