# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""Timing model of a write-through data cache with a write buffer, on io_v2.

The data memory side of a core such as CVA6 (its ``wt_dcache`` and the store buffer of its
load/store unit), in front of the data port of the core. It holds no data: every access
goes on, as it is, to the next level, which does the functional part and reports its
latency; the model only computes when the access completes, and returns it as the latency
of the request (``IO_REQ_DONE``, big-packet timing).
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
        "the word is acknowledged."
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
    write_free_delay: int = cfg_field(default=1, dump=True, desc=(
        "Cycles from the acknowledge of a write to its word being free in the write buffer"
    ))
    write_tx_turnaround: int = cfg_field(default=1, dump=True, desc=(
        "Cycles from the acknowledge of a write to its slot sending another write"
    ))
    amo_latency: int = cfg_field(default=0, dump=True, desc=(
        "Cycles added to the latency the next level reports for an atomic memory operation "
        "(read-modify-write). An atomic waits for the store buffer and the write buffer to "
        "drain and for the miss unit to be free, then goes to the next level."
    ))
    lrsc_latency: int = cfg_field(default=0, dump=True, desc=(
        "Same as amo_latency, for a load-reserved or a store-conditional"
    ))


class WtDcache(gvsoc.systree.Component):
    """Write-through data cache timing model (io_v2).

    The model follows the CVA6 ``wt_dcache`` and the store buffer of its load/store unit:

    - **Loads** are looked up one per cycle. A hit returns its data ``hit_latency`` cycles
      later. A miss, or a load outside the cacheable regions, goes through a single miss
      unit (one read in flight): the cache takes no other load until its data is back,
      ``miss_delay + next level latency + refill_latency + refill_end`` cycles after it
      started. A miss allocates its line (the first free way, else the way given by the
      LFSR), an uncached read does not.
    - **Stores** enter the store buffer of the core, leave it in order for the write buffer
      (``store_commit_delay`` after entering at the earliest, one per cycle), are merged
      into the word of the write buffer they write, or take a free one. The write buffer
      sends the words it holds to the next level, ``max_write_tx`` in flight; a word is
      freed when its write is acknowledged, and sent again if written meanwhile. Stores do
      not allocate lines (write-through, no write allocate). A store leaves the store buffer
      only after the data of the loads before it (in-order commit).
    - **Loads and stores**: a load whose ``alias_mask`` bits match a store still in the
      store buffer waits for it to leave.
    - **Atomics** wait for the stores to drain and the miss unit to be free.
    - **Drain**: the cycle at which every store is written is given on the ``drain`` wire
      (``sync_back``), for a fence.

    A store finding the store buffer full answers with the latency until it can enter it:
    the core is expected to stall that long (``lsu_store_stall_on_latency``).

    Ports: ``input`` (io_v2 slave, from the core), ``output`` (io_v2 master, to the next
    level), ``drain`` (``wire<int64_t>`` slave).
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

    def i_DRAIN(self) -> gvsoc.systree.SlaveItf:
        """Returns the drain port: sync_back gives the cycle at which every store is written."""
        return gvsoc.systree.SlaveItf(self, 'drain', signature='wire<int64_t>')
