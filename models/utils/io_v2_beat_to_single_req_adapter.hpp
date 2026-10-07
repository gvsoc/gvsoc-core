// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

/*
 * IoV2BeatToSingleReqAdapter — standalone component auto-inserted by the gvrun2
 * systree on io_v2 bindings whose master side declares signature IoV2Beat and
 * whose slave side declares signature IoV2SingleReq. A single-req slave answers
 * each request with a SINGLE-BEAT response — inline DONE, async GRANTED + one
 * resp(), or DENIED + retry() — but never a multi-beat stream. The adapter
 * normalises those single-beat responses into a uniform per-beat resp() stream
 * observed by the upstream master.
 *
 * Read path — in-order, like the HW axi2mem bridge it models:
 *   An incoming read burst is pushed whole onto the issue chain; each beat-sized
 *   sub-read is generated on the fly from the head burst's beat cursor when it is
 *   issued (one per cycle) — nothing is pre-expanded, exactly like the HW address
 *   generator (base address + counter). Once a burst's last sub-read is issued it
 *   moves to the drain chain (the HW r_id FIFO) where it waits for its responses.
 *   The number of read bursts in flight (accepted but not yet fully delivered) is
 *   bounded by `max_read_bursts` (default 4, the HW r_id FIFO depth): when the
 *   bound is hit the read request channel is back-pressured (IO_REQ_DENIED), and
 *   in.retry() is raised when a burst completes and frees a slot.
 *
 *   Because a single-req slave is in-order (a valid burst maps to one output, and
 *   the io_v2 response comes back on the very object sent), the adapter does NOT
 *   keep a searchable out-of-order reassembly buffer. It just tracks the
 *   sub-reads it has issued in a FIFO (`issued`), pops them in order as responses
 *   arrive, and forwards the SAME sub-read object straight upstream as the beat —
 *   no second allocation, no per-beat search. The in-order assumption is CHECKED
 *   with traces.assert (asserts/debug builds): a response that is not the oldest
 *   outstanding sub-read means the slave reordered, which is forbidden here.
 *   Contrast IoV2BeatAdapter, which is OOO-defensive (it serves IoV2BigPacket
 *   slaves that may legitimately reorder) and so reassembles per beat.
 *
 * Write path — WRITES are acknowledged once per burst (AXI B-channel semantics,
 * see io_v2.hpp "Write acknowledgement"). The adapter is the consumer of the
 * master's allocator-backed write beats: each upstream beat is forwarded as its
 * own downstream single-req request (single-beat framing — the single-req plane
 * round-trips the object and never frees it); once a beat's downstream leg
 * completes the adapter frees it (or parks it for recycling as the ack if it is
 * the burst's last beat) and, when the whole burst has completed, emits a single
 * data-less ack upstream. The per-beat ack-scheduling machinery
 * (schedule_chunk() queue + emit_write_beat() cursor, first_ready/step pacing)
 * is kept byte-for-byte as silent ticks (virtual acks), so the single real ack
 * fires on exactly the cycle the last per-beat ack fired before the protocol
 * change. Atomic opcodes (opcode != WRITE) are exempt: they carry response
 * data, so they keep the classic round-trip of the master's own request.
 *
 * SingleReq contract checks (asserts/debug builds): each forwarded request is
 * answered by exactly one single-beat response covering its whole size, and read
 * responses arrive in issue order.
 *
 * Wire-protocol invariants preserved across the adapter:
 *
 *   - submit() (the IoSlave "input" port's req callback) returns IO_REQ_GRANTED
 *     or IO_REQ_DENIED — never IO_REQ_DONE. An inline DONE from the downstream
 *     slave is converted to a scheduled per-beat resp() stream.
 *   - For each accepted READ submission, the upstream master receives exactly
 *     ceil(total_size / beat_width) resp() calls in cumulative byte order,
 *     with is_first=true on the first call, is_last=true on the last, and
 *     size / addr / burst_id / status set per beat. Read beats carry their data
 *     in their allocator-provided payload (the burst request is data-less).
 *     addr is the per-beat start address (burst_addr + cumulative bytes).
 *   - Each accepted WRITE burst is answered by exactly ONE resp(): a data-less,
 *     allocator-backed ack (is_first = is_last = true, burst_id / initiator
 *     copied from the beats, status = the burst's OR-latched final status),
 *     recycling the burst's consumed last beat as the ack object.
 *   - Per-beat ready cycle honours the slave's req->get_full_latency(): the LAST
 *     (or only real) beat lands at now+latency so a bandwidth annotation is not
 *     double-counted by the per-beat spread.
 *
 * Ownership (initiator-owned request convention): the upstream master owns its
 * READ burst request for the whole transaction and frees it itself (typically on
 * the last response); the adapter NEVER frees it. Each read beat delivered
 * upstream is a distinct allocator-backed object (IoReqAllocator, payload
 * co-allocated) that the master copies out of and frees with req->free() as it
 * consumes it — the master's request is never round-tripped as a read beat, even
 * for a single-beat read. WRITE beats travel the other way: the master's
 * allocator-backed beats are consumed and freed by the adapter (ownership
 * transfers on GRANTED, buffer included), and the initiator frees the single
 * burst ack it receives. Correlation back to the master's per-request state is
 * via req->initiator, copied onto every beat, not via object identity — a beat
 * master (e.g. the FloONoc NI) must therefore correlate by req->initiator, not
 * by assuming the response object is the one it sent.
 *
 * No public Handler API: the file is a private header for the component
 * implementation. The framework auto-inserts the component during the
 * gvrun2 binding-collection pass; no model includes this header.
 */

#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/debug_mem.hpp>
// Generated from the IoV2BeatToSingleReqAdapterConfig dataclass in the Python
// generator (config tree). Provides struct IoV2BeatToSingleReqAdapterConfig.
#include <utils/io_v2_beat_to_single_req_adapter/io_v2_beat_to_single_req_adapter_config.hpp>


class IoV2BeatToSingleReqAdapter : public vp::Component, public vp::DebugMemIf
{
public:
    IoV2BeatToSingleReqAdapter(vp::ComponentConf &config);
    void reset(bool active) override;

    // Backdoor debug path (vp/debug_mem.hpp): the adapter is invisible —
    // both calls are forwarded unchanged to the component bound downstream.
    vp::DebugMemIf *debug_mem_if() override { return this; }
    int debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
        bool is_write) override;
    void debug_mem_regions(std::vector<vp::DebugMemRegion> &regions,
        uint64_t local_base, uint64_t window_size, uint64_t entry_base,
        int depth) override;

private:
    vp::DebugMemIf *resolve_debug_mem();

    // One upstream write burst in flight. Opened by the is_first beat,
    // submission-closed by the is_last beat (last_seen), deleted when every
    // beat has completed downstream and the ack stream has been scheduled.
    struct WriteBurst
    {
        bool last_seen = false;   // the is_last beat has been submitted
        uint64_t total = 0;       // bytes submitted so far (final once last_seen)
        uint64_t completed = 0;   // bytes whose downstream leg completed
        uint64_t base_addr = 0;
        int64_t burst_id = -1;    // snapshot from the opening beat
        void *initiator = nullptr;
        vp::IoRespStatus status = vp::IO_RESP_OK;
        // The burst's is_last beat, parked at its downstream completion for
        // recycling as the upstream ack (data-less, size-0-pool object).
        vp::IoReq *last_beat = nullptr;
    };

    // The scheduled ack stream of one completed downstream write leg. This is
    // the pre-burst-ack per-beat ack machinery kept as-is: each entry is
    // generated on the fly from emitted_beats when its modeled ready cycle
    // arrives — beat i is due at first_ready + i*step (step = the slave's
    // per-beat time, so the last beat lands at the response's full latency).
    // All entries are SILENT virtual acks (they only advance the cursor)
    // except the final one of the stream that closes the burst, which emits
    // the single recycled data-less burst ack — on exactly the cycle the last
    // per-beat ack fired before the per-burst-ack protocol change. An atomic
    // (classic round-trip) rides the same channel as a 1-beat stream whose
    // final entry round-trips the master's own request.
    struct WriteAckStream
    {
        int        nb_beats;      // size==0 ? 1 : ceil(size/beat_width)
        int        emitted_beats; // running cursor: entries already consumed
        int64_t    first_ready;   // ready cycle of entry 0
        int64_t    step;          // cycles between consecutive entries
        bool       closes_burst;  // final entry emits the real burst ack
        bool       is_atomic;     // final entry round-trips the master's req
        // Final-entry payload: the recycled last beat (closes_burst), the
        // master's own request (is_atomic), or nullptr (all-silent stream).
        vp::IoReq *ack;
        // Burst ack fields, snapshot when the burst closed.
        uint64_t   ack_addr;      // burst base address
        uint64_t   ack_size;      // burst total byte count
        int64_t    ack_burst_id;
        vp::IoRespStatus ack_status;
        void      *ack_initiator;
    };

    // Per-in-flight WRITE/atomic-request progress, keyed by the upstream
    // IoReq*. Alive from submit() until cumulative bytes routed reach
    // total_size.
    struct InFlight
    {
        uint64_t total_size;
        uint64_t bytes_routed;
        uint64_t burst_addr;      // snapshot of req->addr at submit time
        bool burst_last;          // snapshot of req->is_last at submit time
        WriteBurst *burst;        // owning burst record (nullptr for atomics)
    };

    // An accepted read burst, alive from accept until its last response has been
    // received. ALL per-sub-read state lives here: each beat is generated on the
    // fly from the beat index (the HW address-generator model — nothing is
    // pre-expanded into per-beat job objects). issued_beats / completed_beats are
    // the running cursors for issuing downstream and forwarding upstream.
    struct ReadBurst
    {
        vp::IoReq *up_req;        // master burst req (initiator-owned, data-less)
        uint64_t   base_addr;     // snapshot of req->addr at submit time
        uint64_t   total_size;
        int64_t    burst_id;      // snapshot of req->burst_id
        int        nb_beats;      // total==0 ? 1 : ceil(total/beat_width)
        int        issued_beats;  // beats already issued downstream
        int        completed_beats; // beats whose response has been received
    };

    // A completed read beat waiting for its modeled ready cycle, then forwarded
    // upstream. `beat` is the sub-read object itself (framing already rewritten to
    // the burst position) — it becomes the response the initiator frees; the
    // adapter never frees it or the master's request.
    struct ReadyBeat
    {
        vp::IoReq *beat;
        int64_t    ready_cycle;
    };

    static vp::IoReqStatus req_handler(vp::Block *__this, vp::IoReq *req);
    static vp::IoRespAck   resp_handler(vp::Block *__this, vp::IoReq *req);
    static void            retry_handler(vp::Block *__this, vp::IoRetryChannel channel);
    // Upstream master is ready to accept responses again: re-send the beat we
    // are holding (response-path back-pressure).
    static void            resp_retry_in_handler(vp::Block *__this, vp::IoRetryChannel channel);
    static void            fsm_handler(vp::Block *__this, vp::ClockEvent *event);

    void reschedule_fsm();

    // Write path.
    void schedule_chunk(vp::IoReq *req, uint64_t size, int64_t latency_cycles);
    // Consume the front ack stream's next entry (generated from its cursor):
    // silent tick, or the burst-final real ack.
    void emit_write_beat(WriteAckStream &b);

    // Read path.
    bool issue_one_sub_read();
    void issue_pending_sub_reads();
    void complete_read_beat(vp::IoReq *req, vp::IoRespStatus status,
                            int64_t latency_cycles);
    void emit_read_beat(const ReadyBeat &rb);
    // A read burst's last beat reached the master: free its slot and, if the read
    // request channel was back-pressured, raise in.retry().
    void on_read_burst_complete();
    // Free one read-burst slot and wake the master if it was held for it
    void release_read_slot();

    // Populated from the generated config tree by the Component(config, cfg)
    // constructor (memcpy of tree_config). beat_width / max_read_bursts below are
    // the runtime copies read from it at construction.
    IoV2BeatToSingleReqAdapterConfig cfg;

    int beat_width;
    // Shared pool serving beat-sized requests with their payload co-allocated.
    // Sub-reads are drawn from it and forwarded upstream as the response beats;
    // the terminal master frees them back with req->free().
    vp::IoReqAllocator *beat_allocator;
    vp::IoSlave in;
    vp::IoMaster out;
    vp::ClockEvent fsm_event;

    // Scheduled write-ack streams (mostly silent ticks), drained FIFO from the
    // front; each entry is generated on the fly from the front stream's cursor.
    std::deque<WriteAckStream> ack_streams;
    // READ beats awaiting their ready cycle (the sub-read objects themselves).
    std::deque<ReadyBeat> read_pending;
    std::unordered_map<vp::IoReq *, InFlight> in_flight;
    // The write burst currently accepting beats (nullptr between bursts:
    // after an is_last submission and before the next is_first). Bursts may
    // pipeline — several may await completion — but their beats never
    // interleave on one binding, so a single open slot suffices.
    WriteBurst *open_wr_burst = nullptr;

    // Ready cycle of the last read beat scheduled so far, so the read channel never
    // exceeds one beat per cycle while still letting a read and a write proceed in
    // the same cycle (the split-channel behaviour of the beat router upstream). The
    // write channel paces itself from the front burst's cursor (one beat/cycle in
    // fsm_handler), so it needs no separate watermark.
    int64_t read_last_sched_cycle;
    // Cycle of the most recent sub-read issued downstream. Issuance is paced to
    // at most one sub-read per cycle so a *series* of bandwidth routers does not
    // each compound its per-request wait (which would halve throughput).
    int64_t read_issue_last_cycle = -1;

    // Read lanes (cfg.read_lane_width), after the PULP axi2mem: every read beat
    // puts one entry in the 2-entry queue of each lane, a real one on the lanes
    // it uses and an empty one on the others. A lane takes its next entry one
    // cycle after a real one (its data is back) but two cycles after an empty
    // one, and a beat is only accepted when both queues have room. Per lane: the
    // cycle it can take its next entry, and the cycles at which the entries
    // still in its queue are taken.
    struct ReadLane { int64_t next_free = 0; std::deque<int64_t> takes; };
    std::vector<ReadLane> read_lanes;
    // Cycles each async sub-read waited in its lane queue, in issue order (added
    // to its response latency).
    std::deque<int64_t> issued_lane_wait;
    // Per entry of `issued`: -1 while its response is awaited, else the latency
    // of a sub-read answered inline while older ones were still awaited. Such
    // a sub-read completes in order, when it reaches the front (the downstream
    // may be a router mixing targets answering inline and asynchronously).
    std::deque<int64_t> issued_done;
    // First cycle a read beat can enter the lane queues (now if they have room).
    int64_t read_lanes_ready(int64_t now);
    // Queue one read beat in the lanes; returns how long its data is delayed by
    // the lane queues compared to an idle bridge.
    int64_t read_lanes_push(uint64_t addr, uint64_t size, int64_t now);

    // Read bursts in flight, split into two in-order chains so each chain's head
    // is the one to act on — no scanning (mirrors the HW: an address generator
    // issuing one burst, plus the r_id FIFO of bursts still draining responses):
    //   issue_bursts  — not yet fully issued; HEAD is the burst being issued.
    //   drain_bursts  — fully issued, awaiting responses; FRONT is the oldest.
    // A burst is accepted onto issue_bursts, moves to drain_bursts once its last
    // sub-read is issued, and is dropped once its last response arrives. The
    // completing burst is drain_bursts.front(), or — while a single burst is
    // still issuing and its early responses arrive — issue_bursts.front().
    std::deque<ReadBurst> issue_bursts;
    std::deque<ReadBurst> drain_bursts;
    // Max read bursts in flight (accepted but not fully delivered upstream). When
    // reached, the read request channel is back-pressured. HW r_id-FIFO analogue.
    int max_read_bursts = 4;
    int outstanding_read_bursts = 0;
    // True when a read request was DENIED for the burst limit and the master is
    // owed an in.retry() once a slot frees.
    bool read_blocked = false;

    // Write-burst pacing (cfg.write_burst_half_cycles): the half cycle up to
    // which the write side is busy with the bursts accepted so far. A new
    // burst is denied while the backlog reaches one burst; the master is
    // owed an in.retry(IO_RETRY_WRITE) then, raised from the fsm once the
    // backlog has drained enough.
    int64_t write_busy_until = 0;
    bool write_blocked = false;

    // Sub-reads issued downstream (GRANTED) and awaiting their async response, in
    // strict issue order. Holds just the req pointers — the response must come
    // back on the front one (in-order, asserted); the beat framing is derived
    // from the front burst's completed_beats cursor, not stored per sub-read.
    std::deque<vp::IoReq *> issued;
    // Outstanding-window depth (cfg.max_sub_reads): with one-per-cycle issuance the
    // window must cover the downstream round-trip latency to sustain 1 beat/cycle.
    int max_sub_outstanding = 32;

    // True when a sub-read was DENIED by the downstream: no further sub-reads are
    // issued until retry(), where it is re-generated from the burst cursor (the
    // issuing burst's issued_beats was not advanced, so it regenerates the same
    // beat — no separate held-job state needed).
    bool sub_read_denied = false;

    // Response-path back-pressure, per channel (AXI R and B): the upstream
    // master refused our most recent read beat (held_read) or write ack /
    // atomic round-trip (held_ack). The held object is re-sent from
    // resp_retry_in_handler; only its own channel waits meanwhile — the other
    // channel keeps draining and sub-reads keep being issued, like a target
    // whose r_ready is low. held_read_last: the held read beat is its burst's
    // last (release the in-flight slot when it lands). held_ack_owned
    // distinguishes, for reset(), an adapter-owned recycled burst ack (freed)
    // from a master-owned atomic round-trip (left alone).
    vp::IoReq *held_read = nullptr;
    bool held_read_last = false;
    vp::IoReq *held_ack = nullptr;
    bool held_ack_owned = false;

    vp::Trace trace;
};
