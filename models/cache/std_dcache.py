# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""Write-back data cache with a store buffer, on io_v2.

The data memory side of a core such as CVA6 in its write-back configurations (its
``std_nbdcache`` and the store buffer of its load/store unit), in front of the data port of the
core. The cache holds the data of its lines, dirty ones included: the next level sees a store
when its line is written back (evicted or flushed). The timing is analytic: an access answers
``IO_REQ_DONE`` with the latency the model computes (big-packet timing).
"""

import gvsoc.systree
from config_tree import Config, cfg_field
from gvsoc.signature import IoV2SingleReq


class StdDcacheRegion(Config):
    """An address region of :class:`StdDcacheConfig`."""

    base: int = cfg_field(default=0, fmt="hex", dump=True, desc="First address of the region")
    size: int = cfg_field(default=0, fmt="hex", dump=True, desc="Size of the region in bytes")


class StdDcacheConfig(Config):
    """Configuration of the write-back data cache model.

    Times are in cycles of the cache clock, the one of the core.
    """

    size: int = cfg_field(default=32768, dump=True, desc=(
        "Size of the cache in bytes"
    ))
    ways: int = cfg_field(default=8, dump=True, desc=(
        "Number of ways, at most 8 (the LFSR gives 3 bits)"
    ))
    line_size: int = cfg_field(default=16, dump=True, desc=(
        "Size of a line in bytes"
    ))
    lfsr_seed: int = cfg_field(default=0, fmt="hex", dump=True, desc=(
        "Initial value of the 8-bit LFSR picking the way a miss evicts once every way of the "
        "set is valid (common_cells lfsr_8bit: shifts left, XNOR of bits 7, 3, 2, 1; the way is "
        "its low bits). It moves on at each such miss. A free way, the first one, is taken "
        "before."
    ))
    cached_regions: list[StdDcacheRegion] = cfg_field(default_factory=list, dump=True, desc=(
        "Cacheable regions. Accesses elsewhere bypass the cache: a load is a single read, a "
        "store a single write, through the bypass port."
    ))
    ni_regions: list[StdDcacheRegion] = cfg_field(default_factory=list, dump=True, desc=(
        "Non-idempotent regions: a load there is only sent once the core has made it "
        "non-speculative (ni_load_delay)."
    ))
    hit_latency: int = cfg_field(default=2, dump=True, desc=(
        "Cycles from a load to its data on a hit: its user can start this number of cycles "
        "plus one after it"
    ))
    miss_delay: int = cfg_field(default=2, dump=True, desc=(
        "Cycles from the start of an access which misses (or is uncached) to its request to "
        "the miss handler (or the bypass port)"
    ))
    miss_handler_delay: int = cfg_field(default=2, dump=True, desc=(
        "Cycles the miss handler takes from a miss to its refill read, reading the set to "
        "pick the victim (MISS, MISS_REPL); again after a write-back"
    ))
    refill_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles added to the latency the next level reports for a refill: the bus between the "
        "cache and the memory, both ways"
    ))
    uncached_latency: int = cfg_field(default=0, dump=True, desc=(
        "Same as refill_latency, for an uncached read"
    ))
    refill_end: int = cfg_field(default=2, dump=True, desc=(
        "Cycles from the data of a read coming back to the data of the load, and to the next "
        "load the cache can take"
    ))
    refill_save: int = cfg_field(default=1, dump=True, desc=(
        "Cycles from the data of a refill coming back to the miss handler being free and the "
        "line valid (SAVE_CACHELINE)"
    ))
    writeback_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles added to the latency the next level reports for the write-back of a dirty "
        "victim, before its refill can be sent (the refill read waits for the write response)"
    ))
    ni_load_delay: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a load to a non-idempotent region waits before being sent, for the core to "
        "make it non-speculative"
    ))
    store_buffer_depth: int = cfg_field(default=4, dump=True, desc=(
        "Number of stores the store buffer of the core holds until the cache takes them. A "
        "store finding it full stalls the core until the oldest one leaves. 0: stores go to "
        "the cache at once and are never compared with loads."
    ))
    store_commit_delay: int = cfg_field(default=4, dump=True, desc=(
        "Cycles from a store entering the store buffer, or from the data of the last load "
        "before it if later (stores commit in order), to the earliest cycle the cache can take "
        "it"
    ))
    load_priority: bool = cfg_field(default=True, dump=True, desc=(
        "True when the load port has the SRAM before the store port (tag_cmp.sv, fixed "
        "priority): a store does its tag read and its write in cycles no load reads the SRAM"
    ))
    miss_load_free_delay: int = cfg_field(default=0, dump=True, desc=(
        "Cycles from the data of a load miss to the load port taking the next load "
        "(cache_ctrl.sv back in IDLE, then the load unit's grant)"
    ))
    store_hit_cycles: int = cfg_field(default=3, dump=True, desc=(
        "Cycles a store which hits takes in the store port of the cache (a tag read, then the "
        "write: IDLE, WAIT_TAG, STORE_REQ); it leaves the store buffer at the last one"
    ))
    store_mshr_replay: int = cfg_field(default=0, dump=True, desc=(
        "Cycles a store which waited for the MSHR, its set being the one the miss handler "
        "serves (cache_ctrl.sv WAIT_MSHR), takes after the MSHR is released before its tag "
        "read: the SRAM again once the miss handler has written the line"
    ))
    uncached_store_cycles: int = cfg_field(default=3, dump=True, desc=(
        "Cycles an uncached store takes in the store port, to its write being accepted by the "
        "bypass port (it does not wait for the write response)"
    ))
    uncached_write_delay: int = cfg_field(default=0, dump=True, desc=(
        "Cycles from an uncached store leaving the store port to its write reaching the next "
        "level (the bypass port and the bus), when a device sees it"
    ))
    uncached_load_wait_write: bool = cfg_field(default=False, dump=True, desc=(
        "An uncached load is sent once the response of the uncached writes before it came "
        "back (the bypass port of std_nbdcache serving one transaction after the other), "
        "instead of once they left the store port"
    ))
    uncached_write_resp: int = cfg_field(default=0, dump=True, desc=(
        "Cycles from an uncached write reaching the next level plus its latency to its "
        "response being seen by the bypass port (may be negative): when an uncached load "
        "with uncached_load_wait_write, or a store over uncached_max_outstanding, can go"
    ))
    uncached_max_outstanding: int = cfg_field(default=0, dump=True, desc=(
        "Uncached writes the bypass port has in flight at most (the bypass arbiter of "
        "miss_handler.sv: MaxOutstandingStores - 1): an uncached store finding them all in "
        "flight leaves the store port the cycle after the response of the oldest. 0: no limit."
    ))
    alias_mask: int = cfg_field(default=0xFF8, fmt="hex", dump=True, desc=(
        "Address bits a load compares with the stores of the store buffer (CVA6: the page "
        "offset bits 11:3). A load matching one waits until it has left."
    ))
    alias_delay: int = cfg_field(default=1, dump=True, desc=(
        "Cycles a load blocked by a store of the store buffer takes after it has left"
    ))
    flush_set_cycles: int = cfg_field(default=2, dump=True, desc=(
        "Cycles the flush takes per set: the read of its status, then its invalidation "
        "(FLUSH_REQ_STATUS, FLUSHING)"
    ))
    flush_writeback_cycles: int = cfg_field(default=0, dump=True, desc=(
        "Cycles the write-back of a dirty line takes during a flush, to its write being "
        "accepted (the flush does not wait for its response), after which the set is read "
        "again"
    ))
    flush_invalidates: bool = cfg_field(default=True, dump=True, desc=(
        "True if a flush invalidates every line (CVA6 ariane_pkg INVALIDATE_ON_FLUSH), else "
        "the lines stay valid and clean"
    ))
    flush_on_fence: bool = cfg_field(default=True, dump=True, desc=(
        "Flush the cache on every fence (CVA6 DcacheFlushOnFence)"
    ))
    flush_on_fence_i: bool = cfg_field(default=True, dump=True, desc=(
        "Flush the cache on every fence.i (CVA6 DcacheFlushOnFenceI)"
    ))
    amo_flush: bool = cfg_field(default=True, dump=True, desc=(
        "An atomic flushes the cache first, then goes to the next level (CVA6 std_nbdcache); "
        "otherwise only its line is written back if dirty and invalidated"
    ))
    amo_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles added to the latency of the accesses to the next level (amo_accesses) for an "
        "atomic memory operation, once the flush is over"
    ))
    lrsc_latency: int = cfg_field(default=0, dump=True, desc=(
        "Same as amo_latency, for a load-reserved or a store-conditional"
    ))
    sc_fail_latency: int = cfg_field(default=-1, dump=True, desc=(
        "Cycles a failing store-conditional takes once the flush is over, instead of the "
        "access to the next level (the atomics filter in front of the memory answers it). -1: "
        "like one which succeeds."
    ))
    amo_accesses: int = cfg_field(default=1, dump=True, desc=(
        "Accesses to the next level an atomic memory operation costs, each with the latency "
        "the next level reports (2 for an atomics filter reading then writing the word)"
    ))


class StdDcache(gvsoc.systree.Component):
    """Write-back data cache (CVA6 std_nbdcache) with the store buffer of the core.

    - **Loads** hit in ``hit_latency`` cycles. A miss goes to the miss handler, which serves
      one miss at a time (one MSHR): it picks the victim (the first free way, else the way of
      the LFSR), writes it back if dirty and waits for the write response, then refills the
      line. The load gets its data ``refill_end`` cycles after the refill data; the cache takes
      no other load meanwhile.
    - **Stores** enter the store buffer of the core and leave it in order, after the loads
      before them, for the store port of the cache. A hit takes ``store_hit_cycles`` there and
      makes its line dirty. A miss allocates the line (write-allocate): the store port is free
      once the miss handler has sent the refill, the store is merged into the line when it
      comes back. An access to a line the miss handler is refilling waits for it.
    - **Flush** (fences, fences.i, and before every atomic): the miss handler waits for the
      stores and the misses, walks the sets (``flush_set_cycles`` each), writes each dirty
      line back and invalidates every line (``flush_invalidates``).
    - **Atomics** go to the next level once the flush is over.
    - **Uncached** loads and stores go to the next level as they are.

    A store finding the store buffer full answers with the latency until it can enter it: the
    core is expected to stall that long (``lsu_store_stall_on_latency``).

    Ports: ``input`` (io_v2 slave, from the core), ``output`` (io_v2 master, to the next
    level, which must answer synchronously), ``ctrl`` (``wire<int64_t>`` slave: commands of
    ``cache/dcache_ctrl.hpp`` with ``sync``, the cycle at which the stores are in the cache and
    any flush is over with ``sync_back``), ``inval`` (``wire<uint64_t>`` slave: address of a
    line to invalidate).
    """

    def __init__(self, parent: gvsoc.systree.Component, name: str, config: StdDcacheConfig):
        super().__init__(parent, name, config=config)

        self.add_sources(['cache/std_dcache.cpp'])

    def i_INPUT(self) -> gvsoc.systree.SlaveItf:
        """Returns the input port, from the core data port (io_v2)."""
        return gvsoc.systree.SlaveItf(self, 'input', signature=IoV2SingleReq())

    def o_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        """Binds the output port to the next level (io_v2)."""
        self.itf_bind('output', itf, signature=IoV2SingleReq())

    def i_CTRL(self) -> gvsoc.systree.SlaveItf:
        """Returns the control port, from the core: fence, fence.i, flush, enable and disable
        commands (sync), and the cycle at which the stores are done (sync_back)."""
        return gvsoc.systree.SlaveItf(self, 'ctrl', signature='wire<int64_t>')

    def i_INVAL(self) -> gvsoc.systree.SlaveItf:
        """Returns the invalidation port: the line holding the address is invalidated."""
        return gvsoc.systree.SlaveItf(self, 'inval', signature='wire<uint64_t>')
