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

#define IRQ_U_SOFT   0
#define IRQ_S_SOFT   1
#define IRQ_VS_SOFT  2
#define IRQ_M_SOFT   3
#define IRQ_U_TIMER  4
#define IRQ_S_TIMER  5
#define IRQ_VS_TIMER 6
#define IRQ_M_TIMER  7
#define IRQ_U_EXT    8
#define IRQ_S_EXT    9
#define IRQ_VS_EXT   10
#define IRQ_M_EXT    11
#define IRQ_S_GEXT   12
#define IRQ_COP      12
#define IRQ_LCOF     13

class IrqRiscv
{
public:
    IrqRiscv(Iss &iss);

    void start() {}
    void stop() {}

    bool mideleg_access(iss_insn_t *insn, bool is_write, iss_reg_t &value);
    bool mip_access(iss_insn_t *insn, bool is_write, iss_reg_t &value);
    bool mie_access(iss_insn_t *insn, bool is_write, iss_reg_t &value);
    bool sip_access(iss_insn_t *insn, bool is_write, iss_reg_t &value);
    bool sie_access(iss_insn_t *insn, bool is_write, iss_reg_t &value);
    bool mtvec_access(iss_insn_t *insn, bool is_write, iss_reg_t &value);
    bool stvec_access(iss_insn_t *insn, bool is_write, iss_reg_t &value);

    bool mtvec_set(iss_addr_t base);
    // The value of mtvec or stvec once written, and the entry of an interrupt in it
    // (vectored mode with CONFIG_GVSOC_ISS_IRQ_VECTORED, its alignment)
    iss_reg_t tvec_value(iss_reg_t value);
    iss_addr_t tvec_entry(iss_reg_t tvec, int irq);
    bool stvec_set(iss_addr_t base);
    void global_enable(int enable);
    void cache_flush();
    void reset(bool active);
    int check();
    void wfi_handle(iss_insn_t *insn);
    void check_interrupts();
    static void msi_sync(vp::Block *__this, bool value);
    static void mti_sync(vp::Block *__this, bool value);
    static void mei_sync(vp::Block *__this, bool value);
    static void sei_sync(vp::Block *__this, bool value);
    static void external_irq_sync(vp::Block *__this, bool value, int id);
    // Sets an interrupt line in mip. With CONFIG_GVSOC_ISS_IRQ_DELAY, the line reaches mip
    // that many cycles later, raised or lowered (the registers on the way and the
    // commit-time taking of a core like CVA6).
    void line_set(int id, bool value);
#ifdef CONFIG_GVSOC_ISS_IRQ_DELAY
    static void line_delay_handler(vp::Block *__this, vp::ClockEvent *event);
    struct DelayedLine
    {
        int64_t cycle;
        int id;
        bool value;
    };
    std::vector<DelayedLine> delayed_lines;
    vp::ClockEvent line_delay_event;
#endif

    Iss &iss;

    vp::reg_1 irq_enable;
    int debug_saved_irq_enable;
    int req_irq;
    bool req_debug;
    iss_reg_t debug_handler;
    vp::Trace trace;
    vp::WireSlave<bool> msi_itf;
    vp::WireSlave<bool> mti_itf;
    vp::WireSlave<bool> mei_itf;
    vp::WireSlave<bool> sei_itf;
    vp::WireSlave<bool> external_irq_itf[20];
};
