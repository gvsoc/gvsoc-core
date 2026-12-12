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
};
