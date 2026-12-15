// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

/*
 * Commands a core sends to its data cache on the control wire (wire<int64_t>, sync()).
 * A sync_back() on the same wire returns the cycle at which every store is written to
 * memory and any flush is over (used by fences).
 */

#pragma once

enum DcacheCtrl
{
    // A fence: the cache flushes if configured to on fences
    DCACHE_CTRL_FENCE = 1,
    // A fence.i: the stores must reach memory now, since the instruction fetch reads it
    // directly; the cache also flushes if configured to on fences.i
    DCACHE_CTRL_FENCE_I = 2,
    // Write every pending store and invalidate every line
    DCACHE_CTRL_FLUSH = 3,
    // Enable or disable the cache (CVA6 DCACHE CSR): a disabled cache sends every access to
    // memory, enabling it flushes it
    DCACHE_CTRL_ENABLE = 4,
    DCACHE_CTRL_DISABLE = 5,
    // Cache-block management instructions (Zicbom) on the line of an address, given with
    // dcache_ctrl_cbo(): clean (write the line back if dirty, keep it), flush (write it back
    // if dirty, invalidate it), inval (invalidate it, its dirty bytes dropped)
    DCACHE_CTRL_CBO_CLEAN = 6,
    DCACHE_CTRL_CBO_FLUSH = 7,
    DCACHE_CTRL_CBO_INVAL = 8,
};

// A command with an address (the CBOs): the physical address above the 4 bits of the
// command. The commands without one are their own value.
static inline int64_t dcache_ctrl_cbo(DcacheCtrl command, uint64_t addr)
{
    return (int64_t)((addr << 4) | command);
}

static inline int dcache_ctrl_command(int64_t value)
{
    return (int)(value & 0xF);
}

static inline uint64_t dcache_ctrl_addr(int64_t value)
{
    return (uint64_t)value >> 4;
}
