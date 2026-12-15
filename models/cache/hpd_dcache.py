# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""HPDcache data cache in its write-back mode, with the store buffer of the core, on io_v2.

The data cache of CVA6 configurations with ``DCacheType = HPDCACHE_WB`` (the OpenHW HPDcache,
``core/cache_subsystem/hpdcache``), in front of the data port of the core. The cache holds the
data of its lines, dirty ones included: the next level sees a store when its line is written
back (evicted, cleaned or flushed by a ``cbo.*``, or written back by a ``fence.i``). The timing
is analytic: an access answers ``IO_REQ_DONE`` with the latency the model computes.
"""

import gvsoc.systree
from config_tree import Config, cfg_field
from gvsoc.signature import IoV2SingleReq


class HpdDcacheRegion(Config):
    """An address region of :class:`HpdDcacheConfig`."""

    base: int = cfg_field(default=0, fmt="hex", dump=True, desc="First address of the region")
    size: int = cfg_field(default=0, fmt="hex", dump=True, desc="Size of the region in bytes")


class HpdDcacheConfig(Config):
    """Configuration of the HPDcache model.

    Times are in cycles of the cache clock, the one of the core. The pipeline costs are those
    of the RTL (hpdcache_ctrl_pe.sv), seen in its waves.
    """

    size: int = cfg_field(default=32768, dump=True, desc="Size of the cache in bytes")
    ways: int = cfg_field(default=8, dump=True, desc="Number of ways, at most 8")
    line_size: int = cfg_field(default=16, dump=True, desc="Size of a line in bytes")
    cached_regions: list[HpdDcacheRegion] = cfg_field(default_factory=list, dump=True, desc=(
        "Cacheable regions. Accesses elsewhere go through the uncached handler: a load is a "
        "single read, a store a single write."
    ))
    ni_regions: list[HpdDcacheRegion] = cfg_field(default_factory=list, dump=True, desc=(
        "Non-idempotent regions: a load there is only sent once the core has made it "
        "non-speculative, the loads before it done (ni_load_delay)."
    ))
    hit_latency: int = cfg_field(default=2, dump=True, desc=(
        "Cycles from a load entering the pipeline to its data on a hit: its user can start this "
        "number of cycles plus one after it"
    ))
    miss_cycles: int = cfg_field(default=3, dump=True, desc=(
        "Cycles of the pipeline a miss takes: the cycle it enters it, then the stall of stage 0 "
        "while it is in stage 1 (victim selection) and in stage 2 (MSHR and directory written)"
    ))
    victim_read_cycles: int = cfg_field(default=2, dump=True, desc=(
        "Cycles of the pipeline the flush controller takes, right after a miss, to read a "
        "dirty victim from the data RAM"
    ))
    miss_send_delay: int = cfg_field(default=3, dump=True, desc=(
        "Cycles from a miss entering the pipeline to its refill read (and the write-back of a "
        "dirty victim) leaving the cache"
    ))
    refill_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles added to the latency the next level reports for a refill: the AXI path both "
        "ways, to the last beat"
    ))
    refill_delay: int = cfg_field(default=1, dump=True, desc=(
        "Cycles from the last beat of a refill to its request to the pipeline (the refill "
        "FIFO)"
    ))
    refill_cycles: int = cfg_field(default=3, dump=True, desc=(
        "Cycles of the pipeline a refill takes, which it has before the requests of the core: "
        "the cycle it enters it, then its writes of the line"
    ))
    refill_rsp_delay: int = cfg_field(default=2, dump=True, desc=(
        "Cycles from a refill entering the pipeline to the data of the load which missed "
        "(refillCoreRspFeedthrough), like hit_latency"
    ))
    mshr_entries: int = cfg_field(default=8, dump=True, desc=(
        "Misses in flight at most (MSHR entries, NrLoadBufEntries); a miss finding them all "
        "taken waits for the first refill"
    ))
    flush_entries: int = cfg_field(default=7, dump=True, desc=(
        "Write-backs in flight at most (flush controller entries, WtDcacheWbufDepth); a miss "
        "with a dirty victim finding them all taken waits for the first write response"
    ))
    fence_refill_wait: int = cfg_field(default=3, dump=True, desc=(
        "Cycles from a refill entering the pipeline to the requests which wait for every miss "
        "in flight (uncached accesses, atomics, cbo.*) going on: its MSHR is freed then"
    ))
    rtab_entries: int = cfg_field(default=4, dump=True, desc=(
        "Requests on hold at most (replay table): accesses to a line being refilled, and "
        "stores to a line being written back, wait there"
    ))
    rtab_hold_cycles: int = cfg_field(default=2, dump=True, desc=(
        "Cycles of the pipeline a request put on hold takes (a stall of stage 0)"
    ))
    rtab_replay_delay: int = cfg_field(default=1, dump=True, desc=(
        "Cycles from the line a request on hold waits for being ready (refilled, written "
        "back) to its replay"
    ))
    writeback_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles added to the latency the next level reports for a write-back, to its write "
        "response"
    ))
    store_clean_cycles: int = cfg_field(default=2, dump=True, desc=(
        "Cycles of the pipeline a store hitting a clean line takes (the directory updated to "
        "dirty: one stall); a store to a dirty line takes one"
    ))
    store_load_stall: bool = cfg_field(default=True, dump=True, desc=(
        "A load cannot enter the pipeline the cycle after a store did (the store writes the "
        "data RAM in stage 1)"
    ))
    uncached_latency: int = cfg_field(default=0, dump=True, desc=(
        "Same as refill_latency, for an uncached read; the uncached handler holds the pipeline "
        "until its data"
    ))
    uncached_write_resp: int = cfg_field(default=0, dump=True, desc=(
        "Cycles from an uncached write reaching the next level plus the latency it reports to "
        "its response: the uncached handler holds the pipeline until then"
    ))
    uncached_write_delay: int = cfg_field(default=0, dump=True, desc=(
        "Cycles from an uncached store entering the pipeline to its write reaching the next "
        "level, when a device sees it"
    ))
    uncached_rsp_delay: int = cfg_field(default=0, dump=True, desc=(
        "Cycles from the uncached handler releasing the pipeline to the data of an uncached "
        "load reaching the core"
    ))
    ni_load_delay: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a load to a non-idempotent region waits after it reaches the cache and after "
        "the loads before it are done, for the core to make it non-speculative"
    ))
    store_buffer_depth: int = cfg_field(default=4, dump=True, desc=(
        "Number of stores the store buffer of the core holds until the cache takes them. A "
        "store finding it full stalls the core until the oldest one leaves."
    ))
    store_commit_delay: int = cfg_field(default=3, dump=True, desc=(
        "Cycles from a store entering the store buffer, or from the data of the last load "
        "before it if later (stores commit in order), to the earliest cycle the cache can take "
        "it"
    ))
    alias_mask: int = cfg_field(default=0xFF8, fmt="hex", dump=True, desc=(
        "Address bits a load compares with the stores of the store buffer (CVA6: the page "
        "offset bits 11:3). A load matching one waits until it has left."
    ))
    alias_delay: int = cfg_field(default=1, dump=True, desc=(
        "Cycles a load blocked by a store of the store buffer takes after it has left"
    ))
    cmo_cycles: int = cfg_field(default=2, dump=True, desc=(
        "Cycles from a cbo.* starting (nothing pending) to the CMO handler having read and "
        "updated the directory"
    ))
    cmo_update_cycles: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a cbo.* takes more on a line it changes: to invalidate it, or to read it and "
        "send its write-back if it is dirty"
    ))
    cmo_response_delay: int = cfg_field(default=0, dump=True, desc=(
        "Cycles from a cbo.* being over to its response, which the stores after it wait for"
    ))
    flush_on_fence_i: bool = cfg_field(default=True, dump=True, desc=(
        "Write the dirty lines back on every fence.i (CVA6 DcacheFlushOnFenceI), without "
        "invalidating them (DcacheInvalidateOnFlush = 0)"
    ))
    flush_set_cycles: int = cfg_field(default=16, dump=True, desc=(
        "Cycles the flush of a fence.i takes per set, from the first set with a dirty line to "
        "the last (2 per way)"
    ))
    flush_wait_writes: bool = cfg_field(default=True, dump=True, desc=(
        "The flush of a fence.i is over once the responses of its write-backs are back"
    ))
    amo_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles added to the latency of the accesses to the next level (amo_accesses) for an "
        "atomic memory operation, once nothing else is pending"
    ))
    amo_dirty_cycles: int = cfg_field(default=0, dump=True, desc=(
        "Cycles an atomic waits for the write-back of its line when it is dirty"
    ))
    amo_hit_cycles: int = cfg_field(default=0, dump=True, desc=(
        "Cycles an atomic takes more when its line is in the cache, to write its result there "
        "before answering"
    ))
    sc_hit_cycles: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a store-conditional which succeeds takes more when its line is in the cache"
    ))
    lrsc_latency: int = cfg_field(default=0, dump=True, desc=(
        "Same as amo_latency, for a load-reserved or a store-conditional"
    ))
    sc_fail_latency: int = cfg_field(default=-1, dump=True, desc=(
        "Cycles a failing store-conditional takes once nothing is pending, instead of the "
        "access to the next level (the reservation of the uncached handler). -1: like one "
        "which succeeds."
    ))
    amo_accesses: int = cfg_field(default=1, dump=True, desc=(
        "Accesses to the next level an atomic memory operation costs, each with the latency "
        "the next level reports (2 for an atomics filter reading then writing the word)"
    ))


class HpdDcache(gvsoc.systree.Component):
    """HPDcache in write-back mode (CVA6 DCacheType HPDCACHE_WB), with the store buffer of the
    core.

    The cache has a single 3-stage pipeline which the core requests, the refills and the
    requests on hold share; most of its timing is the occupancy of its stage 0:

    - **Loads** hit in ``hit_latency`` cycles. A miss takes ``miss_cycles`` of the pipeline
      and an MSHR (``mshr_entries`` misses in flight): the next requests go on, hits and
      other misses served under it. Its victim is the first free way, else a random one (an
      8-bit Galois LFSR), never a way waiting for its refill; a dirty victim is read by the
      flush controller (``victim_read_cycles``) and written back alongside the refill read.
      The refill takes ``refill_cycles`` of the pipeline once back, and gives the load its
      data. An access to a line being refilled waits for it in the replay table.
    - **Stores** enter the store buffer of the core and leave it in order, after the loads
      before them; the cache takes one a cycle (a stall more when its line was clean). A
      store miss allocates its line (write-allocate) and does not hold the next ones. The
      core requests go through a fixed-priority arbiter: a load goes before a store, unless
      the store was granted alone at the start of a stall it waits through.
    - **Fences** wait for the store buffer only: the cache is not flushed.
    - **fence.i** writes the dirty lines back (``flush_on_fence_i``), the lines stay valid.
    - **cbo.clean / cbo.flush / cbo.inval** (``dcache_ctrl.hpp`` commands) enter the store
      buffer; once nothing else is pending (the write-backs included), they write back and/or
      invalidate one line, and answer when the write-back is sent; the stores after them wait
      for that answer, a store to a line being written back for its write response.
    - **Atomics**, **uncached loads and stores** go through the uncached handler once nothing
      else is pending, and hold the pipeline until they are done. An atomic on a dirty line
      writes it back first; a line it hits is updated with its result. A load to a
      non-idempotent region waits for the loads before it, not for the stores (no write
      buffer in front of the cache).

    A store finding the store buffer full answers with the latency until it can enter it: the
    core is expected to stall that long (``lsu_store_stall_on_latency``).

    Ports: ``input`` (io_v2 slave, from the core), ``output`` (io_v2 master, to the next
    level, which must answer synchronously), ``ctrl`` (``wire<int64_t>`` slave: commands of
    ``cache/dcache_ctrl.hpp`` with ``sync``, and with ``sync_back`` the cycle the core can go
    on: once the stores are in the cache and a flush is over, once a cbo.* is in the store
    buffer), ``inval`` (``wire<uint64_t>`` slave: address of a line to invalidate).
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, config: HpdDcacheConfig):
        super().__init__(parent, name, config=config)

        self.add_sources(['cache/hpd_dcache.cpp'])

    def i_INPUT(self) -> gvsoc.systree.SlaveItf:
        """Returns the input port, from the core data port (io_v2)."""
        return gvsoc.systree.SlaveItf(self, 'input', signature=IoV2SingleReq())

    def o_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        """Binds the output port to the next level (io_v2)."""
        self.itf_bind('output', itf, signature=IoV2SingleReq())

    def i_CTRL(self) -> gvsoc.systree.SlaveItf:
        """Returns the control port, from the core: fence, fence.i, flush, cbo.*, enable and
        disable commands (sync), and the cycle at which they are done (sync_back)."""
        return gvsoc.systree.SlaveItf(self, 'ctrl', signature='wire<int64_t>')

    def i_INVAL(self) -> gvsoc.systree.SlaveItf:
        """Returns the invalidation port: the line holding the address is invalidated."""
        return gvsoc.systree.SlaveItf(self, 'inval', signature='wire<uint64_t>')
