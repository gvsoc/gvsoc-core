# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""Write-through data cache with a store buffer and a write buffer, on io_v2.

The data memory side of a core such as CVA6 (its ``wt_dcache`` and the store buffer of its
load/store unit), in front of the data port of the core. The cache holds the data of its
lines and the write buffer the one of the stores not yet written: the next level, and the
other masters of it, see a store when the write buffer sends it, and the core keeps reading
a line from the cache until it is invalidated. The timing is analytic: an access answers
``IO_REQ_DONE`` with the latency the model computes (big-packet timing).
"""

import gvsoc.systree
from config_tree import Config, cfg_field
from gvsoc.signature import IoV2SingleReq


class WtDcacheRegion(Config):
    """An address region of :class:`WtDcacheConfig`."""
    base: int = cfg_field(default=0, fmt="hex", dump=True, desc="First address of the region")
    size: int = cfg_field(default=0, fmt="hex", dump=True, desc="Size of the region in bytes")


class WtDcacheConfig(Config):
    """Configuration of the write-through data cache model.

    Times are in cycles of the cache clock, the one of the core.
    """

    size: int = cfg_field(default=32768, dump=True, desc=(
        "Size of the cache in bytes"
    ))
    ways: int = cfg_field(default=8, dump=True, desc=(
        "Number of ways"
    ))
    line_size: int = cfg_field(default=16, dump=True, desc=(
        "Size of a line in bytes"
    ))
    lfsr_mask: int = cfg_field(default=0xFA, fmt="hex", dump=True, desc=(
        "Feedback mask of the 8-bit Galois LFSR picking the way a refill evicts once every "
        "way of the set is valid (common_cells lfsr, LfsrWidth 8). It starts at 0xFF and "
        "moves on at each such refill. A free way, the first one, is taken before."
    ))
    cached_regions: list[WtDcacheRegion] = cfg_field(default_factory=list, dump=True, desc=(
        "Cacheable regions. Accesses elsewhere bypass the cache: "
        "a load is a single uncached read through the miss unit."
    ))
    ni_regions: list[WtDcacheRegion] = cfg_field(default_factory=list, dump=True, desc=(
        "Non-idempotent regions: a load there is only sent once "
        "the core has made it non-speculative (ni_load_delay)."
    ))
    hit_latency: int = cfg_field(default=2, dump=True, desc=(
        "Cycles from a load to its data on a hit: its user can start this number of "
        "cycles plus one after it"
    ))
    miss_delay: int = cfg_field(default=2, dump=True, desc=(
        "Cycles from the start of a load which misses (or is uncached) to its read request "
        "on the next level"
    ))
    refill_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles added to the latency the next level reports for a read (refill or uncached "
        "read): the bus between the cache and the memory, both ways"
    ))
    uncached_latency: int = cfg_field(default=0, dump=True, desc=(
        "Same as refill_latency, for an uncached read"
    ))
    refill_end: int = cfg_field(default=2, dump=True, desc=(
        "Cycles from the data of a read coming back to the data of the load, and to the "
        "next load the cache can take"
    ))
    ni_load_delay: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a load to a non-idempotent region waits before being sent, for the core to "
        "make it non-speculative"
    ))
    store_buffer_depth: int = cfg_field(default=4, dump=True, desc=(
        "Number of stores the store buffer of the core holds until the write buffer takes "
        "them. A store finding it full stalls the core until the oldest one leaves (CVA6: "
        "the commit queue, DEPTH_COMMIT; a store commits only when it has room). 0: stores "
        "go to the write buffer at once and are never compared with loads."
    ))
    store_commit_delay: int = cfg_field(default=4, dump=True, desc=(
        "Cycles from a store entering the store buffer, or from the data of the last load "
        "before it if later (stores commit in order), to the earliest cycle the write buffer "
        "can take it. The stores leave in order, one per cycle."
    ))
    alias_mask: int = cfg_field(default=0xFF8, fmt="hex", dump=True, desc=(
        "Address bits a load compares with the stores of the store buffer (CVA6: the page "
        "offset bits 11:3). A load matching one waits until it has left."
    ))
    alias_delay: int = cfg_field(default=1, dump=True, desc=(
        "Cycles a load blocked by a store of the store buffer takes after it has left"
    ))
    wbuffer_depth: int = cfg_field(default=8, dump=True, desc=(
        "Number of words the coalescing write buffer holds. A store to a word it holds "
        "merges into it; otherwise it needs a free entry, which is freed when the write of "
        "the word is acknowledged. A power of 2, at most 32 (the round-robin arbiter)."
    ))
    wbuffer_word_size: int = cfg_field(default=8, dump=True, desc=(
        "Size in bytes of a word of the write buffer"
    ))
    max_write_tx: int = cfg_field(default=4, dump=True, desc=(
        "Number of writes of the write buffer in flight to the next level. One is sent per "
        "cycle, oldest word first. While that many are in flight, no read is sent either "
        "(CVA6 wt_axi_adapter: one request queue)."
    ))
    write_send_delay: int = cfg_field(default=1, dump=True, desc=(
        "Cycles from a word entering the write buffer to its write being sent at the "
        "earliest"
    ))
    write_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles added to the latency the next level reports for a write, up to its "
        "acknowledge"
    ))
    ni_write_latency: int = cfg_field(default=0, dump=True, desc=(
        "Same as write_latency, for a write to a non-idempotent region (device registers, "
        "not behind the delays of the memory)"
    ))
    write_chunks: bool = cfg_field(default=False, dump=True, desc=(
        "True if a write of the write buffer carries one naturally aligned chunk of the "
        "dirty bytes of its word (all of them, an aligned half or an aligned pair, else only "
        "the lowest one), the next chunk being sent after its acknowledge (CVA6 "
        "wt_dcache_wbuffer: toSize64 and txblock). False (default): one write carries "
        "every dirty byte."
    ))
    write_free_delay: int = cfg_field(default=1, dump=True, desc=(
        "Cycles from the acknowledge of a write to its word being free in the write buffer"
    ))
    write_tx_turnaround: int = cfg_field(default=1, dump=True, desc=(
        "Cycles from the acknowledge of a write to its slot sending another write"
    ))
    amo_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles added to the latency of the accesses to the next level (amo_accesses) for an "
        "atomic memory operation (read-modify-write). An atomic waits for the store buffer and "
        "the write buffer to drain and for the miss unit to be free, then goes to the next "
        "level."
    ))
    lrsc_latency: int = cfg_field(default=0, dump=True, desc=(
        "Same as amo_latency, for a load-reserved or a store-conditional"
    ))
    sc_fail_latency: int = cfg_field(default=-1, dump=True, desc=(
        "Cycles a failing store-conditional takes once the stores are written, instead of the "
        "access to the next level: the atomics filter in front of the memory, which holds the "
        "reservations (axi_riscv_lrsc), answers it without going to the memory. -1: like one "
        "which succeeds."
    ))
    amo_accesses: int = cfg_field(default=1, dump=True, desc=(
        "Accesses to the next level an atomic memory operation costs, each with the latency "
        "the next level reports: 2 when it is done by an atomics filter in front of the "
        "memory (axi_riscv_atomics), which reads the word then writes it. A load-reserved or "
        "a store-conditional is one access."
    ))
    flush_on_fence: bool = cfg_field(default=False, dump=True, desc=(
        "Flush the cache on every fence (CVA6 DcacheFlushOnFence), so that the core sees "
        "the writes of the other masters after a fence"
    ))
    flush_on_fence_i: bool = cfg_field(default=False, dump=True, desc=(
        "Flush the cache on every fence.i (CVA6 DcacheFlushOnFenceI)"
    ))


class WtDcache(gvsoc.systree.Component):
    """Write-through data cache (io_v2).

    The model follows the CVA6 ``wt_dcache`` and the store buffer of its load/store unit.

    Data:

    - **Loads** get the data of the line, refilled from the next level on a miss, with the
      bytes of the stores still in the write buffer over it. A load outside the cacheable
      regions goes to the next level, and a load to a non-idempotent region only once the
      write buffer is empty.
    - **Stores** are written to the next level when the write buffer sends their word, and
      update the line, if the cache holds it, when the write buffer frees the word. Stores
      do not allocate lines (write-through, no write allocate).
    - **Atomics** go to the next level once the write buffer is empty, and invalidate the
      set of their line.
    - **Flush** (``ctrl`` port): the write buffer is emptied, then every line invalidated,
      one set per cycle. On a fence if ``flush_on_fence``, on a fence.i if
      ``flush_on_fence_i``, on an explicit flush and when the cache is enabled again.
      A fence.i always empties the write buffer at once, since the instruction fetch reads
      the next level directly. A disabled cache sends every access to the next level.
    - **Invalidation** (``inval`` port): the line holding the address is invalidated, e.g.
      when another master writes it.
    - **Backdoor** (gdb, semi-hosting, HTIF): the view of the core, the next level with the
      lines and the write buffer over it; a backdoor write updates all three.

    Simplifications: the functional part of a load is done when the core sends it, a load
    to a non-idempotent region, an atomic or a fence.i sends the writes of the write buffer
    at once instead of waiting for their cycle, and the timing of a store uses the latency
    of the last access of the next level to its 256 MB region (its write is only sent later).
    The next level must answer the refills synchronously.

    Timing:

    - **Loads** are looked up one per cycle. A hit returns its data ``hit_latency`` cycles
      later. A miss, or a load outside the cacheable regions, goes through a single miss
      unit (one read in flight): the cache takes no other load until its data is back,
      ``miss_delay + next level latency + refill_latency + refill_end`` cycles after it
      started. A miss allocates its line (the first free way, else the way given by the
      LFSR), an uncached read does not.
    - **Stores** enter the store buffer of the core, leave it in order for the write buffer
      (``store_commit_delay`` after entering at the earliest, one per cycle), are merged
      into the word of the write buffer they write, or take the first free one. The write
      buffer sends the words it holds to the next level, one per cycle, ``max_write_tx`` in
      flight, the next one picked among the words with bytes to send by a round-robin
      arbiter (common_cells ``rr_arb_tree``, as in the RTL); a word is freed when its write
      is acknowledged, and sent again if written meanwhile. The write buffer is simulated
      cycle by cycle, up to the cycle each store reaches it and by an event at the cycles
      something happens in it. Stores do
      not allocate lines (write-through, no write allocate). A store leaves the store buffer
      only after the data of the loads before it (in-order commit).
    - **Loads and stores**: a load whose ``alias_mask`` bits match a store still in the
      store buffer waits for it to leave.
    - **Atomics** wait for the stores to drain and the miss unit to be free.
    - **Drain**: the cycle at which every store is written and any flush is over is given
      on the ``ctrl`` wire (``sync_back``), for a fence.

    A store finding the store buffer full answers with the latency until it can enter it:
    the core is expected to stall that long (``lsu_store_stall_on_latency``).

    Ports: ``input`` (io_v2 slave, from the core), ``output`` (io_v2 master, to the next
    level), ``ctrl`` (``wire<int64_t>`` slave: commands of ``cache/dcache_ctrl.hpp`` with
    ``sync``, the drain cycle with ``sync_back``), ``inval`` (``wire<uint64_t>`` slave:
    address to invalidate).
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, config: WtDcacheConfig):
        super().__init__(parent, name, config=config)

        self.add_sources(['cache/wt_dcache.cpp'])

    def i_INPUT(self) -> gvsoc.systree.SlaveItf:
        """Returns the input port, from the core data port (io_v2)."""
        return gvsoc.systree.SlaveItf(self, 'input', signature=IoV2SingleReq())

    def o_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        """Binds the output port to the next level (io_v2)."""
        self.itf_bind('output', itf, signature=IoV2SingleReq())

    def i_CTRL(self) -> gvsoc.systree.SlaveItf:
        """Returns the control port, from the core: fence, fence.i, flush, enable and disable
        commands (sync), and the cycle at which every store is written (sync_back)."""
        return gvsoc.systree.SlaveItf(self, 'ctrl', signature='wire<int64_t>')

    def i_INVAL(self) -> gvsoc.systree.SlaveItf:
        """Returns the invalidation port: the line holding the address is invalidated."""
        return gvsoc.systree.SlaveItf(self, 'inval', signature='wire<uint64_t>')
