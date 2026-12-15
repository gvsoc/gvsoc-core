// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

/*
 * Zicbom: cache-block management instructions. With the io_v2 LSU, the command goes to the
 * data cache behind its control port (LsuV2::cbo); without it there is no data cache to
 * manage and they do nothing.
 */

#pragma once

#if defined(CONFIG_GVSOC_ISS_V2) && defined(CONFIG_GVSOC_ISS_LSU_V2)
#include <cache/dcache_ctrl.hpp>
#endif

static inline iss_reg_t cbo_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc, int command)
{
#if defined(CONFIG_GVSOC_ISS_V2) && defined(CONFIG_GVSOC_ISS_LSU_V2)
    if (iss->lsu.cbo(REG_GET(0), command))
    {
        return pc;
    }
#endif
    return iss_insn_next(iss, insn, pc);
}

static inline iss_reg_t cbo_inval_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
#if defined(CONFIG_GVSOC_ISS_V2) && defined(CONFIG_GVSOC_ISS_LSU_V2)
    return cbo_exec(iss, insn, pc, DCACHE_CTRL_CBO_INVAL);
#else
    return cbo_exec(iss, insn, pc, 0);
#endif
}

static inline iss_reg_t cbo_clean_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
#if defined(CONFIG_GVSOC_ISS_V2) && defined(CONFIG_GVSOC_ISS_LSU_V2)
    return cbo_exec(iss, insn, pc, DCACHE_CTRL_CBO_CLEAN);
#else
    return cbo_exec(iss, insn, pc, 0);
#endif
}

static inline iss_reg_t cbo_flush_exec(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
#if defined(CONFIG_GVSOC_ISS_V2) && defined(CONFIG_GVSOC_ISS_LSU_V2)
    return cbo_exec(iss, insn, pc, DCACHE_CTRL_CBO_FLUSH);
#else
    return cbo_exec(iss, insn, pc, 0);
#endif
}
