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

IrqRiscv::IrqRiscv(Iss &iss)
    : iss(iss)
#ifdef CONFIG_GVSOC_ISS_IRQ_DELAY
    , line_delay_event(&iss, &IrqRiscv::line_delay_handler)
#endif
{
    iss.traces.new_trace("irq", &this->trace, vp::DEBUG);

    this->iss.csr.mideleg.register_callback(std::bind(&IrqRiscv::mideleg_access, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));
    this->iss.csr.mip.register_callback(std::bind(&IrqRiscv::mip_access, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));
    this->iss.csr.mie.register_callback(std::bind(&IrqRiscv::mie_access, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));
    this->iss.csr.sip.register_callback(std::bind(&IrqRiscv::sip_access, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));
    this->iss.csr.sie.register_callback(std::bind(&IrqRiscv::sie_access, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));
    this->iss.csr.mtvec.register_callback(std::bind(&IrqRiscv::mtvec_access, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));
    this->iss.csr.stvec.register_callback(std::bind(&IrqRiscv::stvec_access, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));

    this->msi_itf.set_sync_meth(&IrqRiscv::msi_sync);
    this->iss.new_slave_port("msi", &this->msi_itf, (vp::Block *)this);

    this->mti_itf.set_sync_meth(&IrqRiscv::mti_sync);
    this->iss.new_slave_port("mti", &this->mti_itf, (vp::Block *)this);

    this->mei_itf.set_sync_meth(&IrqRiscv::mei_sync);
    this->iss.new_slave_port("mei", &this->mei_itf, (vp::Block *)this);

    this->sei_itf.set_sync_meth(&IrqRiscv::sei_sync);
    this->iss.new_slave_port("sei", &this->sei_itf, (vp::Block *)this);

    for (int i=0; i<20; i++)
    {
        this->external_irq_itf[i].set_sync_meth_muxed(&IrqRiscv::external_irq_sync, i + 12);
        this->iss.new_slave_port("external_irq_" + std::to_string(i + 12),
            &this->external_irq_itf[i], (vp::Block *)this);
    }
}

void IrqRiscv::global_enable(int enable)
{
    this->trace.msg(vp::Trace::LEVEL_TRACE, "Setting IRQ enable (value: %d)\n",
                    enable);

    this->iss.irq.irq_enable.set(enable);
    this->iss.exec.switch_to_full_mode();
}

void IrqRiscv::reset(bool active)
{
    if (active)
    {
        this->irq_enable.set(0);
        this->req_irq = -1;
#ifdef CONFIG_GVSOC_ISS_IRQ_DELAY
        this->delayed_lines.clear();
        this->line_delay_event.cancel();
#endif
        this->req_debug = false;
        this->debug_handler = this->iss.exception.debug_handler_addr;
    }
    else
    {
        this->mtvec_set(this->iss.exec.bootaddr_reg.get() & ~((1 << 8) - 1));
        this->stvec_set(this->iss.exec.bootaddr_reg.get() & ~((1 << 8) - 1));
    }
}

void IrqRiscv::line_set(int id, bool value)
{
#ifdef CONFIG_GVSOC_ISS_IRQ_DELAY
    this->delayed_lines.push_back({this->iss.clock.get_cycles() + CONFIG_GVSOC_ISS_IRQ_DELAY,
        id, value});
    this->line_delay_event.enqueue(CONFIG_GVSOC_ISS_IRQ_DELAY);
    return;
#endif
    this->iss.csr.mip.value =  (this->iss.csr.mip.value & ~((iss_reg_t)1 << id)) |
        ((iss_reg_t)value << id);
    this->check_interrupts();
}

#ifdef CONFIG_GVSOC_ISS_IRQ_DELAY
void IrqRiscv::line_delay_handler(vp::Block *__this, vp::ClockEvent *event)
{
    Iss *iss = (Iss *)__this;
    IrqRiscv *_this = &iss->irq;
    int64_t now = iss->clock.get_cycles();
    // In the order the lines changed, all with the same delay
    auto &lines = _this->delayed_lines;
    while (!lines.empty() && lines.front().cycle <= now)
    {
        DelayedLine &line = lines.front();
        iss->csr.mip.value = (iss->csr.mip.value & ~((iss_reg_t)1 << line.id)) |
            ((iss_reg_t)line.value << line.id);
        lines.erase(lines.begin());
    }
    if (!lines.empty())
    {
        _this->line_delay_event.enqueue(lines.front().cycle - now);
    }
    _this->check_interrupts();
}
#endif

void IrqRiscv::external_irq_sync(vp::Block *__this, bool value, int id)
{
    IrqRiscv *_this = (IrqRiscv *)__this;
    _this->line_set(id, value);
}

void IrqRiscv::msi_sync(vp::Block *__this, bool value)
{
    IrqRiscv *_this = (IrqRiscv *)__this;
    _this->line_set(IRQ_M_SOFT, value);
}

void IrqRiscv::mti_sync(vp::Block *__this, bool value)
{
    IrqRiscv *_this = (IrqRiscv *)__this;
    _this->line_set(IRQ_M_TIMER, value);
}

void IrqRiscv::mei_sync(vp::Block *__this, bool value)
{
    IrqRiscv *_this = (IrqRiscv *)__this;
    _this->line_set(IRQ_M_EXT, value);
}

void IrqRiscv::sei_sync(vp::Block *__this, bool value)
{
    IrqRiscv *_this = (IrqRiscv *)__this;
    _this->line_set(IRQ_S_EXT, value);
}

bool IrqRiscv::mideleg_access(iss_insn_t *insn, bool is_write, iss_reg_t &value)
{
    return true;
}

bool IrqRiscv::mip_access(iss_insn_t *insn, bool is_write, iss_reg_t &value)
{
    if (is_write)
    {
        this->iss.csr.mip.value = value & 0x00000AAA;
    }
    else
    {
        value = this->iss.csr.mip.value;
    }
    this->check_interrupts();
    return false;
}

bool IrqRiscv::mie_access(iss_insn_t *insn, bool is_write, iss_reg_t &value)
{
    if (is_write)
    {
        this->iss.csr.mie.value = value;
    }
    else
    {
        value = this->iss.csr.mie.value;
    }
    this->check_interrupts();
    return false;
}

bool IrqRiscv::sip_access(iss_insn_t *insn, bool is_write, iss_reg_t &value)
{
    if (is_write)
    {
        this->iss.csr.mip.value = (this->iss.csr.mip.value & ~0x00000222) | (value & 0x00000222);
    }
    else
    {
        value = this->iss.csr.mip.value & 0x00000222;
    }
    this->check_interrupts();
    return false;
}

bool IrqRiscv::sie_access(iss_insn_t *insn, bool is_write, iss_reg_t &value)
{
    if (is_write)
    {
        this->iss.csr.mie.value = (this->iss.csr.mie.value & ~0x00000222) | (value & 0x00000222);
    }
    else
    {
        value = this->iss.csr.mie.value & 0x00000222;
    }
    this->check_interrupts();
    return false;
}

bool IrqRiscv::mtvec_access(iss_insn_t *insn, bool is_write, iss_reg_t &value)
{
    if (is_write)
    {
        this->mtvec_set(value);
        this->iss.csr.mtvec.value = this->tvec_value(value);
        return false;
    }
    else
    {
        return true;
    }
}

bool IrqRiscv::stvec_access(iss_insn_t *insn, bool is_write, iss_reg_t &value)
{
    if (is_write)
    {
        this->stvec_set(value);
        this->iss.csr.stvec.value = this->tvec_value(value);
        return false;
    }
    else
    {
        return true;
    }
}

iss_reg_t IrqRiscv::tvec_value(iss_reg_t value)
{
#ifdef CONFIG_GVSOC_ISS_IRQ_VECTORED
    // Vectored mode (mode 1): the base aligned on CONFIG_GVSOC_ISS_IRQ_VECTORED bytes
    // (256 on CVA6, csr_regfile.sv), the mode kept; any other mode is direct
    if ((value & 3) == 1)
    {
        return (value & ~(iss_reg_t)(CONFIG_GVSOC_ISS_IRQ_VECTORED - 1)) | 1;
    }
    return value & ~(iss_reg_t)3;
#else
    // Direct mode only
    return value & ~(iss_reg_t)1;
#endif
}

iss_addr_t IrqRiscv::tvec_entry(iss_reg_t tvec, int irq)
{
#ifdef CONFIG_GVSOC_ISS_IRQ_VECTORED
    // An interrupt enters a vectored table at base + 4 * cause
    if ((tvec & 3) == 1)
    {
        return (tvec & ~(iss_reg_t)3) + 4 * irq;
    }
#endif
    return tvec & ~(iss_reg_t)3;
}

bool IrqRiscv::mtvec_set(iss_addr_t base)
{
    base &= ~(3ULL);
    this->trace.msg("Setting mtvec (addr: 0x%x)\n", base);

    return true;
}

bool IrqRiscv::stvec_set(iss_addr_t base)
{
    base &= ~(3ULL);
    this->trace.msg("Setting stvec (addr: 0x%x)\n", base);
    return true;
}

void IrqRiscv::cache_flush()
{
}

void IrqRiscv::wfi_handle(iss_insn_t *insn)
{
    // The instruction loop is checking for IRQs only if interrupts are globally enable
    // while wfi ends as soon as one interrupt is active even if interrupts are globally disabled,
    // so we have to check now if we can really go to sleep.
    if ((this->iss.csr.mie.value & this->iss.csr.mip.value) == 0)
    {
        this->iss.exec.sleep_enter(insn);
    }
}

void IrqRiscv::check_interrupts()
{
    iss_reg_t pending_interrupts = this->iss.csr.mie.value & this->iss.csr.mip.value;

    if (pending_interrupts && !this->iss.exec.irq_locked)
    {
        this->iss.exec.switch_to_full_mode();

        if (this->iss.exec.wfi.get())
        {
            this->iss.exec.sleep_exit();
        }
    }
}

int IrqRiscv::check()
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
        iss_reg_t pending_interrupts = this->iss.csr.mie.value & this->iss.csr.mip.value;

        if (pending_interrupts)
        {
            int next_mode = PRIV_M;

            // First check if the interrupt is handled in M mode
            iss_reg_t enabled_interrupts = pending_interrupts & ~this->iss.csr.mideleg.value;
            bool m_irq_enabled = (this->iss.core.mode_get() == PRIV_M && this->iss.csr.mstatus.mie) ||
                this->iss.core.mode_get() < PRIV_M;

            if (!enabled_interrupts || !m_irq_enabled)
            {
                // Otherwise, check if it is handled in S mode
                next_mode = PRIV_S;
                enabled_interrupts = pending_interrupts & this->iss.csr.mideleg.value;
                bool s_irq_enabled = (this->iss.core.mode_get() == PRIV_S && this->iss.csr.mstatus.sie) ||
                    this->iss.core.mode_get() < PRIV_S;

                if (!s_irq_enabled)
                {
                    enabled_interrupts = 0;
                }
            }

            if (enabled_interrupts)
            {
                int irq;
                if ((enabled_interrupts >> 11) & 1)
                {
                    irq = 11;
                }
                else if ((enabled_interrupts >> 3) & 1)
                {
                    irq = 3;
                }
                else if ((enabled_interrupts >> 7) & 1)
                {
                    irq = 7;
                }
                else if ((enabled_interrupts >> 9) & 1)
                {
                    irq = 9;
                }
                else if ((enabled_interrupts >> 1) & 1)
                {
                    irq = 1;
                }
                else if ((enabled_interrupts >> 5) & 1)
                {
                    irq = 5;
                }
                else
                {
                    irq = ffs(enabled_interrupts) - 1;
                }

                this->trace.msg(vp::Trace::LEVEL_TRACE, "Handling IRQ (irq: %d)\n", irq);

                this->iss.exec.interrupt_taken();
                this->iss.csr.mepc.value = this->iss.exec.current_insn;
                this->iss.csr.mstatus.mpie = this->irq_enable.get();
                this->iss.csr.mstatus.mie = 0;

                if (next_mode == PRIV_M)
                {
                    this->iss.csr.mepc.value = this->iss.exec.current_insn;
                    this->iss.csr.mstatus.mie = 0;
                    this->iss.csr.mstatus.mpie = this->iss.irq.irq_enable.get();
                    this->iss.csr.mstatus.mpp = this->iss.core.mode_get();
                    this->iss.exec.current_insn = this->tvec_entry(this->iss.csr.mtvec.value, irq);
                    this->iss.csr.mcause.value = (1ULL << (ISS_REG_WIDTH - 1)) | (unsigned int)irq;
                }
                else
                {
                    this->iss.csr.sepc.value = this->iss.exec.current_insn;
                    this->iss.csr.mstatus.sie = 0;
                    this->iss.csr.mstatus.spie = this->iss.irq.irq_enable.get();
                    this->iss.csr.mstatus.spp = this->iss.core.mode_get();
                    this->iss.exec.current_insn = this->tvec_entry(this->iss.csr.stvec.value, irq);
                    this->iss.csr.scause.value = (1ULL << (ISS_REG_WIDTH - 1)) | (unsigned int)irq;
                }
                this->iss.core.mode_set(next_mode);

                this->irq_enable.set(0);

                this->iss.timing.stall_insn_dependency_account(4);

                return 1;
            }
        }
    }

    return 0;
}
