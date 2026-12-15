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


Exception::Exception(Iss &iss)
: iss(iss)
{
    this->iss.traces.new_trace("exception", &this->trace, vp::DEBUG);

    this->debug_handler_addr = this->iss.cfg.debug_handler;
}

void Exception::raise(iss_reg_t pc, int id)
{
    this->trace.msg(vp::Trace::LEVEL_DEBUG, "Raising exception (id: %d)\n", id);

    this->iss.exec.switch_to_full_mode();

    int next_mode = PRIV_M;
    // Exceptions are delegated to supervisor mode only when they occur in
    // supervisor or user mode
    if (this->iss.core.mode_get() < PRIV_M && ((this->iss.csr.medeleg.value >> id) & 1))
    {
        next_mode = PRIV_S;
    }

    if (next_mode == PRIV_M)
    {
        this->iss.csr.mepc.value = pc;
        this->iss.csr.mstatus.mie = 0;
        this->iss.csr.mstatus.mpie = this->iss.irq.irq_enable.get();
        this->iss.csr.mstatus.mpp = this->iss.core.mode_get();
    }
    else
    {
        this->iss.csr.sepc.value = pc;
        this->iss.csr.mstatus.sie = 0;
        this->iss.csr.mstatus.spie = this->iss.irq.irq_enable.get();
        this->iss.csr.mstatus.spp = this->iss.core.mode_get();
    }
    this->iss.core.mode_set(next_mode);

    this->iss.irq.irq_enable.set(0);

#ifdef CONFIG_GVSOC_ISS_RISCV_EXCEPTIONS
    if (next_mode == PRIV_M)
    {
        // The base, without the mode bits (vectored mode, CONFIG_GVSOC_ISS_IRQ_VECTORED,
        // only applies to interrupts)
        pc = this->iss.csr.mtvec.value & ~(iss_reg_t)3;
        this->iss.csr.mcause.value = id;
    }
    else
    {
        pc = this->iss.csr.stvec.value & ~(iss_reg_t)3;
        this->iss.csr.scause.value = id;
    }
#else
    this->iss.csr.mcause.value = 0xb;
    pc = this->iss.irq.vectors[0];
#endif

    this->iss.exec.has_exception = true;
    this->iss.exec.exception_pc = pc;
}

void Exception::invalid_access(iss_reg_t pc, uint64_t addr, uint64_t size, vp::IoReqOpcode opcode)
{
    if (this->iss.gdbserver.gdbserver)
    {
        this->trace.msg(vp::Trace::LEVEL_WARNING,"Invalid access (pc: 0x%" PRIxFULLREG ", offset: 0x%" PRIx64 ", size: 0x%" PRIx64 ", opcode: %d)\n",
                        this->iss.exec.current_insn, addr, size, (int)opcode);
        this->iss.exec.retain_inc();
        this->iss.exec.halted.set(true);
        this->iss.gdbserver.gdbserver->signal(&this->iss.gdbserver, vp::Gdbserver_engine::SIGNAL_BUS);
    }
    else
    {
        vp_warning_always(&this->trace,
                        "Invalid access (pc: 0x%" PRIxFULLREG ", offset: 0x%" PRIx64 ", size: 0x%" PRIx64 ", opcode: %d)\n",
                        this->iss.exec.current_insn, addr, size, (int)opcode);
    }

#ifdef CONFIG_GVSOC_ISS_RISCV_EXCEPTIONS
    int trap = opcode != 0 ? ISS_EXCEPT_STORE_FAULT : ISS_EXCEPT_LOAD_FAULT;
    this->iss.exception.raise(this->iss.exec.current_insn, trap);
#endif
}
