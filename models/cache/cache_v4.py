# SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Germain Haugou (germain.haugou@gmail.com)

"""io_v2 set-associative cache component.

This module provides the ``Cache`` generator for the io_v2 port of the cache
model (``cache_v4.cpp``). The configuration struct ``CacheConfig`` is shared
with the v3 variant and defined here inline — fields match cache_v3.py.
"""

from __future__ import annotations

from typing_extensions import override

from config_tree import Config, cfg_field
from gvsoc.systree import Component, SlaveItf
from gvsoc.signature import IoV2SingleReq
from gvsoc.gui import Signal


class CacheConfig(Config):
    """Configuration for the io_v2 cache component.

    Attributes
    ----------
    size : int
        Total cache size in bytes.
    line_size : int
        Cache line size in bytes.
    ways : int
        Number of ways (associativity).
    enabled : bool
        True if the cache is enabled at reset.
    refill_shift : int
        Shift applied to the address when issuing a refill request to the next
        memory level.
    refill_offset : int
        Offset added to the address when issuing a refill request to the next
        memory level.
    refill_latency : int
        Latency in cycles added to synchronous refill completions.
    max_refills : int
        Number of refills which can be in flight at once.
    refill_resp_latency : int
        With max_refills > 1, cycles from the last beat of a refill to the
        answer of the requests waiting for its line.
    """

    size: int = cfg_field(default=0, dump=True, desc=(
        "Total cache size in bytes"
    ))

    line_size: int = cfg_field(default=16, dump=True, desc=(
        "Cache line size in bytes"
    ))

    ways: int = cfg_field(default=1, dump=True, desc=(
        "Number of ways (associativity) of the cache"
    ))

    enabled: bool = cfg_field(default=True, dump=True, desc=(
        "True if the cache is enabled at reset"
    ))

    refill_shift: int = cfg_field(default=0, dump=True, desc=(
        "Shift applied to the address when issuing a refill request to the next memory level"
    ))

    refill_offset: int = cfg_field(default=0, dump=True, desc=(
        "Offset added to the address when issuing a refill request to the next memory level"
    ))

    refill_latency: int = cfg_field(default=0, dump=True, desc=(
        "Latency in cycles for a refill request to the next memory level"
    ))

    prefetch: bool = cfg_field(default=False, dump=True, desc=(
        "Enable the sequential next-line prefetcher: a demand miss (or the "
        "first hit on a prefetched line) prefetches the following line "
        "through the refill port when it is otherwise idle, hiding the "
        "refill latency of streaming code (RTL snitch_icache prefetcher)"
    ))
    max_refills: int = cfg_field(default=1, dump=True, desc=(
        "Number of refills which can be in flight at once. 1 (default): everything "
        "waits behind the refill in flight. More: a miss starts its refill and leaves "
        "the cache free, so hits are served and other misses start theirs meanwhile, "
        "up to this number (the refill table of a cache shared by several masters); a "
        "miss on a line already being refilled waits for that refill. Not supported "
        "with the prefetcher."
    ))
    set_index_shift: int = cfg_field(default=0, dump=True, desc=(
        "Number of line address bits above the line offset skipped by the set index: "
        "the set is (address >> (log2(line_size) + set_index_shift)) modulo the number "
        "of sets. For one bank of a cache interleaved on its lines in front of it, whose "
        "bank bits are the same for all its lines (the PULP L1.5 banks). 0 (default): "
        "the set index starts right above the line offset."
    ))
    refill_banks: int = cfg_field(default=1, dump=True, desc=(
        "With max_refills > 1, number of banks the refill table is split between "
        "(a power of two): a line belongs to the bank given by its line address "
        "modulo this number, and each bank can have max_refills refills in flight. "
        "For a cache made of several banks with a refill table of their own."
    ))
    bank_pipeline: bool = cfg_field(default=False, dump=True, desc=(
        "With max_refills > 1, each bank of the refill table is also a single "
        "pipeline taking one request per cycle, which stops taking any while it "
        "handles a miss (until it sends the refill, bank_refill_delay), writes a "
        "refill coming back (bank_refill_cycles), waits for a line which is already being refilled "
        "(until the line is there, then bank_wait_cycles) or finds its refill table "
        "full (until a refill of the bank completes): the PULP shared instruction "
        "cache controller. False (default): the cache serves any number of requests "
        "per cycle and only misses which find no room for their refill wait."
    ))
    bank_refill_delay: int = cfg_field(default=2, dump=True, desc=(
        "With bank_pipeline, cycles from a miss to the refill its bank sends, the "
        "bank taking its next request the cycle after"
    ))
    bank_refill_cycles: int = cfg_field(default=2, dump=True, desc=(
        "With bank_pipeline, cycles a refill coming back keeps its bank from taking "
        "requests, and delays a refill it has not sent yet"
    ))
    bank_wait_cycles: int = cfg_field(default=3, dump=True, desc=(
        "With bank_pipeline, cycles from the refill a miss waits for to the next "
        "request its bank takes"
    ))
    bank_queued_latency: int = cfg_field(default=0, dump=True, desc=(
        "With bank_pipeline, latency added to the answer of a hit which waited for "
        "its bank: the one the master adds to an answer given right away, since it "
        "adds nothing to a later one"
    ))
    refill_resp_latency: int = cfg_field(default=0, dump=True, desc=(
        "With max_refills > 1, cycles from the last beat of a refill to the answer "
        "of the requests waiting for its line"
    ))
    refill_free_way_first: bool = cfg_field(default=False, dump=True, desc=(
        "True if a refill goes to a free way of the set when there is one, and only "
        "evicts a pseudo-random way once every way is valid (the PULP caches). False "
        "(default) always picks a pseudo-random way."
    ))
    flush_cycles: int = cfg_field(default=0, dump=True, desc=(
        "Cycles from a flush to its acknowledge (flush_ack), for a cache invalidating its "
        "sets one after the other. 0 (default): acknowledged at once."
    ))


class Cache(Component):
    """Set-associative cache on the io_v2 protocol.

    Overview
    ~~~~~~~~

    A functional, cycle-approximate set-associative cache sitting between
    a master that issues memory accesses (``INPUT``) and a downstream
    memory level that serves refills (``REFILL``). The cache observes
    requests, decides hit vs miss against its tag array, serves hits
    locally, and forwards misses as line-sized refill requests to the
    next memory level. Data for every line is stored verbatim inside the
    model (byte-accurate) so reads return the value that would flow
    through the real hardware. Replacement on full sets uses a
    pseudo-random 8-bit LFSR (deterministic across runs with a fixed seed
    pattern) — there is no LRU tracking.

    This is the io_v2 port of :class:`cache.cache_v3.Cache`. The
    functional scope (replacement policy, flush semantics, bypass mode)
    is identical; only the IO-side plumbing is new:

    - input and refill ports carry the ``io_v2`` signature
    - status is ``IO_REQ_DONE`` / ``IO_REQ_GRANTED`` / ``IO_REQ_DENIED``
    - error reporting is via ``req->set_resp_status(IO_RESP_INVALID)`` +
      ``IO_REQ_DONE``
    - replies travel back on the cache's own slave port (no v1
      ``resp_port`` indirection)

    Geometry
    ~~~~~~~~

    The three geometry knobs (:attr:`CacheConfig.size`,
    :attr:`CacheConfig.line_size`, :attr:`CacheConfig.ways`) pin down
    the cache shape. The model derives:

    - ``nb_sets = size / ways / line_size``
    - address split into ``tag | set_index | line_offset`` using
      ``nb_sets_bits = ceil_log2(nb_sets)`` and
      ``line_size_bits = ceil_log2(line_size)``

    The configuration must satisfy ``size == nb_sets * ways * line_size``
    exactly — the cache rejects geometries where one of the three does
    not divide the others cleanly. ``line_size`` and ``nb_sets`` should
    be powers of two for the tag/offset split to work as expected.

    Request flow
    ~~~~~~~~~~~~

    - **Hit**: the cache reads/writes the line's byte buffer and returns
      ``IO_REQ_DONE`` inline. If the line has just been filled and its
      ``timestamp`` is still in the future (because an earlier miss in
      the same cycle started a multi-cycle refill), the hit is stalled
      via ``req->inc_latency(timestamp - now)`` so the master paces
      itself. Hits never stall an in-flight refill.
    - **Miss, no refill pending**: a refill request is sent to the
      ``REFILL`` port. A synchronous ``IO_REQ_DONE`` from the downstream
      yields an inline ``IO_REQ_DONE`` on the input (with
      :attr:`CacheConfig.refill_latency` + any latency the downstream
      annotated on ``req->latency`` both added to the master's
      accumulated latency). A ``IO_REQ_GRANTED`` parks the CPU request
      in an internal FIFO; the master sees ``IO_REQ_GRANTED`` and later
      receives ``resp()`` once the refill lands.
    - **Miss, refill pending**: only one refill is ever in flight. A new
      miss arriving mid-refill is acked as ``IO_REQ_GRANTED`` and
      pushed to the FIFO. The internal ``fsm_handler`` drains the FIFO
      one request per cycle once the current refill resolves — the next
      miss in the FIFO may itself start a new refill, or be a hit if the
      landing refill happened to bring in its line.
    - **Several refills in flight** (:attr:`CacheConfig.max_refills` > 1):
      the cache keeps a table of the refills in flight instead of
      blocking behind one. A miss takes a free entry, sends its refill
      and is acked ``IO_REQ_GRANTED``; the cache then keeps serving the
      other requests, hits inline and other misses with a refill of
      their own. A miss on a line which is already being refilled waits
      for that refill and is answered with it. A miss finding the table
      full, or every way of its set being refilled, or the refill port
      denying, is queued and served in order, one per cycle, as refills
      complete. The way a refill goes to is invalidated when the refill
      starts. This is the behaviour of a cache shared by several
      masters, like the PULP shared instruction cache.
    - **Bank pipelines** (:attr:`CacheConfig.bank_pipeline`, with several
      refills in flight): each bank also takes one request per cycle and
      stops taking any for a few cycles on a miss or a refill coming
      back, until the line is there on a miss on a line being refilled,
      and until a refill completes when its table is full, as the PULP
      shared instruction cache controller. The requests a bank cannot
      take are queued per bank, granted, and served in order.
    - **Bypass** (cache disabled): the CPU request is forwarded verbatim
      through ``REFILL`` after the address is rewritten by
      :attr:`CacheConfig.refill_shift` / :attr:`CacheConfig.refill_offset`.
      Both sync and async target responses are bounced back on the
      input slave port. No tag is allocated, no line is touched.
    - **Refill DENIED**: the cache propagates ``IO_REQ_DENIED`` to the
      master and remembers that it owes an ``input_itf.retry()`` once
      its own refill port retries. The master is expected to hold the
      request until retry.
    - **Error** (straddled access, unmapped address propagated by the
      refill target): a single ``IO_REQ_DONE`` with
      ``IO_RESP_INVALID`` is returned on the input.

    Address transformation
    ~~~~~~~~~~~~~~~~~~~~~~

    Refill requests (and bypass forwards) rewrite the address as
    ``(addr << refill_shift) + refill_offset``. Use this to:

    - Chain caches at different address widths (``refill_shift``).
    - Relocate the refill window into a different memory region
      (``refill_offset``) — for example, an I-cache whose refills
      actually originate from a flash controller mapped at a high
      address while the CPU fetches at a low "program" address.

    Timing model (big-packet)
    ~~~~~~~~~~~~~~~~~~~~~~~~~

    The cache is a big-packet io_v2 model: it reports latency on the
    logical transaction via ``req->inc_latency(n)`` rather than by
    scheduling beat-per-cycle events on the input. Accumulated latency
    on a hit or sync miss is ``base-hit-latency`` (0) + any refill
    latency + any latency the downstream already annotated. On an async
    miss, wall-clock time between ``req()`` and ``resp()`` is the
    timing signal. Either way, the cache itself never adds bandwidth
    shaping — pair it with a :class:`interco.limiter_v2.Limiter` on the
    refill path if throughput shaping is needed.

    Control wires
    ~~~~~~~~~~~~~

    - **ENABLE** (``i_ENABLE``) — runtime enable/disable. While
      disabled every incoming request takes the bypass path described
      above. Writing ``True`` re-enables; no flush is implied, so stale
      lines present before the disable are still hits after the
      re-enable unless :attr:`CacheConfig.enabled` was ``False`` at
      reset (in which case the tag array never became valid).
    - **FLUSH** (``i_FLUSH``) — pulse to invalidate every line. The
      cache then pulses ``FLUSH_ACK`` to tell the driver the operation
      has completed. A flush is a single-cycle logical event in this
      model — no dirty writeback occurs because lines are not marked
      dirty (writes go straight through to the refilled line; there is
      no write-back buffer).
    - **FLUSH_LINE** / **FLUSH_LINE_ADDR** — latch a byte address via
      ``FLUSH_LINE_ADDR`` then pulse ``FLUSH_LINE`` to invalidate the
      single line containing that address. No ``FLUSH_ACK`` is pulsed
      for per-line flushes.

    Ports
    ~~~~~

    - **INPUT** (slave, ``io_v2``) — master-facing. Accepts reads and
      writes of any size up to ``line_size``.
    - **REFILL** (master, ``io_v2``) — downstream memory. Refills
      emit one request per miss at line granularity; in bypass mode,
      the CPU request is forwarded verbatim (size unchanged).
    - **ENABLE** (slave, ``wire<bool>``) — enable/disable control.
    - **FLUSH** (slave, ``wire<bool>``), **FLUSH_ACK** (master,
      ``wire<bool>``) — full-flush request/ack.
    - **FLUSH_LINE** (slave, ``wire<bool>``), **FLUSH_LINE_ADDR**
      (slave, ``wire<uint32_t>``) — line-flush request.

    Constraints and limitations
    ~~~~~~~~~~~~~~~~~~~~~~~~~~~

    - **Single refill in flight by default.** A new miss arriving
      while a refill is already outstanding is queued but never
      overlapped, and so is a hit. Set
      :attr:`CacheConfig.max_refills` for a cache which overlaps the
      refills of several masters. The prefetcher is only available
      with a single refill in flight.
    - **No write-back.** Writes hit lines in place; there is no dirty
      bit and no eviction writeback traffic. A write that crosses a
      miss refills the line first, then mutates the refilled data.
    - **Requests must fit within a single line.** An access that
      straddles two lines (``offset + size > line_size`` across a set
      boundary) is rejected with ``IO_RESP_INVALID`` — the cache does
      not split an input request into multiple internal refills.
    - **Replacement is pseudo-random.** Set-level replacement uses an
      8-bit LFSR tick per replacement. There is no LRU, no way-locking,
      no explicit bias. With ``ways=1`` the LFSR is effectively
      constant so the cache becomes fully deterministic — useful for
      tests.
    - **Access size up to the bus width.** No internal serialisation of
      wide accesses: a 64-byte read served by a 32-byte line requires
      the caller to split.
    - **``FLUSH_LINE`` has no ack.** If your driver cares about flush
      completion, use the full ``FLUSH`` + ``FLUSH_ACK`` handshake
      instead.

    Configuration fields
    ~~~~~~~~~~~~~~~~~~~~

    All cache parameters live on :class:`CacheConfig`. Each field is
    read once at construction; there is no runtime reconfiguration
    (except ``enabled`` which is mirrored onto the ``ENABLE`` wire).

    ``size``
        Total cache storage, in bytes. Must equal
        ``ways * line_size * nb_sets`` with ``nb_sets`` a power of two.
        Typical values: 2 KiB – 32 KiB. No default — must be set.

    ``line_size``
        Cache line size, in bytes. Power of two. Sets the granularity
        of refills: a miss on any byte within a line fetches exactly
        ``line_size`` bytes from ``REFILL``. Default: ``16``.

    ``ways``
        Associativity. ``1`` is direct-mapped, higher values are set
        associative with pseudo-random replacement. Default: ``1``.

    ``enabled``
        Initial state of the ``ENABLE`` wire. ``True`` makes the cache
        active from reset; ``False`` boots in bypass mode (every
        request forwarded to ``REFILL``). Default: ``True``.

    ``refill_shift``
        Left-shift applied to the address before the refill or bypass
        forward (``addr << refill_shift``). Default: ``0``.

    ``refill_offset``
        Offset added to the shifted address. The full transformation
        is ``(addr << refill_shift) + refill_offset``. Default: ``0``.

    ``refill_latency``
        Extra cycles stacked onto every synchronous refill completion.
        Added to ``req->latency`` on the inline ``IO_REQ_DONE`` path.
        Does not apply to async refills (the wall-clock time at which
        the downstream's ``resp()`` fires is already the signal).
        Default: ``0``.

    ``max_refills``
        Number of refills which can be in flight at once. ``1`` keeps
        everything behind the refill in flight; more lets the cache
        serve hits and start other refills meanwhile, see *Several
        refills in flight* above. Default: ``1``.

    ``set_index_shift``
        Line address bits above the line offset the set index skips, for
        one bank of a cache interleaved on its lines in front of it.
        Default: ``0``.

    ``refill_banks``
        With ``max_refills`` above 1, number of banks the refill table
        is split between: a line belongs to the bank given by its line
        address modulo this number, and each bank can have
        ``max_refills`` refills in flight. Default: ``1``.

    ``bank_pipeline``
        With ``max_refills`` above 1, each bank is a pipeline which takes
        one request per cycle and stalls on misses and refills, see *Bank
        pipelines* above; ``bank_refill_delay``, ``bank_refill_cycles``,
        ``bank_wait_cycles`` and ``bank_queued_latency`` give its timing.
        Default: ``False``.

    Parameters
    ----------
    parent : Component
        Parent component this cache is instantiated under.
    name : str
        Local name of the cache within ``parent``. Used for component
        path, traces, and as the lookup key for bindings.
    config : CacheConfig
        All cache parameters live here. The instance is taken over by
        the cache — pass a fresh :class:`CacheConfig` per instance.
    """

    # Developer-manual doc registration. Discovered by AST scan at doc
    # build time; the class docstring above is rendered via autoclass.
    __gvsoc_doc__ = {
        'title': 'Cache (v4)',
    }

    def __init__(self, parent: Component, name: str, config: CacheConfig):

        super(Cache, self).__init__(parent, name, config=config)
        self.add_sources(['cache/cache_v4.cpp'])

        self.add_properties({
            'size': config.size,
            'ways': config.ways,
            'line_size': config.line_size,
            'refill_latency': config.refill_latency,
            'refill_offset': config.refill_offset,
            'refill_shift': config.refill_shift,
            'enabled': config.enabled,
        })

    def i_INPUT(self) -> SlaveItf:
        """Returns the input slave port for memory access requests.

        Incoming io_v2 requests land here. Hits are served inline; misses
        trigger a refill via the ``REFILL`` master port. Each request gets a
        single-beat response (inline DONE on a hit, GRANTED + one resp() on
        a miss), so the port speaks the single-req contract.
        """
        return SlaveItf(self, 'input', signature=IoV2SingleReq())

    def i_PROBE(self) -> SlaveItf:
        """Returns the probe slave port.

        A read on this port looks the cache up without refilling it or touching the
        replacement state: a hit returns the data (with the cycles left if its line is
        being refilled), a miss is answered IO_RESP_INVALID with no data and the cycles of
        the last refill as latency. For a master modelling accesses that are cancelled
        before they complete, such as a core frontend fetching on a mispredicted path.
        """
        return SlaveItf(self, 'probe', signature=IoV2SingleReq())

    def i_FILL(self) -> SlaveItf:
        """Returns the fill slave port.

        A request on this port refills its line if it is not in the cache, as a refill
        which already completed: no latency for the master, and the demand refills are not
        delayed. The data comes through the refill port; nothing is done while a refill is
        in flight. For a master modelling a refill which returned while it was not looking,
        such as a miss on a mispredicted path which returned before the redirect.
        """
        return SlaveItf(self, 'fill', signature=IoV2SingleReq())

    def i_FLUSH(self) -> SlaveItf:
        """Returns the flush slave port.

        A ``True`` pulse on this wire invalidates the entire cache and then
        pulses the ``FLUSH_ACK`` master.
        """
        return SlaveItf(self, 'flush', signature='wire<bool>')

    def i_FLUSH_LINE(self) -> SlaveItf:
        """Returns the flush-line slave port.

        A ``True`` pulse invalidates the single line whose address was
        previously latched via ``FLUSH_LINE_ADDR``.
        """
        return SlaveItf(self, 'flush_line', signature='wire<bool>')

    def i_FLUSH_LINE_ADDR(self) -> SlaveItf:
        """Returns the flush-line-address slave port.

        Latches the address used by the next ``FLUSH_LINE`` pulse.
        """
        return SlaveItf(self, 'flush_line_addr', signature='wire<uint32_t>')

    def i_ENABLE(self) -> SlaveItf:
        """Returns the enable slave port.

        Writing ``True`` enables the cache, ``False`` disables it. While
        disabled every incoming request is forwarded verbatim through the
        ``REFILL`` port (address transformed by ``refill_shift`` /
        ``refill_offset``).
        """
        return SlaveItf(self, 'enable', signature='wire<bool>')

    def o_FLUSH_ACK(self, itf: SlaveItf):
        """Binds the flush-ack master port.

        Pulsed with ``True`` once a full flush completes.
        """
        self.itf_bind('flush_ack', itf, signature='wire<bool>')

    def o_REFILL(self, itf: SlaveItf):
        """Binds the refill master port to the next memory level.

        The address sent downstream is transformed according to the
        configured ``refill_shift`` and ``refill_offset``.

        The refill master routes responses by request identity (one request
        per refill in flight), expecting a single-beat response — so it is
        declared :class:`IoV2SingleReq`: against a beat slave (e.g. a
        ``router_v2`` beat crossbar) the framework auto-inserts the
        single-req-to-beat adapter instead of letting the per-beat response
        stream reach the cache directly.
        """
        self.itf_bind('refill', itf, signature=IoV2SingleReq())

    @override
    def gen_gui(self, parent_signal: Signal):
        """Generate GUI trace signals mirroring cache_v3."""
        cache = Signal(self, parent_signal, name=self.name, path='req_addr',
            groups=['cache', 'active'])
        _ = Signal(self, cache, name='refill', path='refill_addr', groups=['cache'])
        tags = Signal(self, cache, name='tags')

        ways = self.get_config().ways
        size = self.get_config().size
        line_size = self.get_config().line_size

        for way in range(0, ways):
            set_trace = Signal(self, tags, name=f'set_{way}')
            for line in range(0, int(size / line_size / ways)):
                _ = Signal(self, set_trace, name=f'line_{line}', path=f'set_{way}/line_{line}',
                    groups=['cache'])
