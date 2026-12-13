// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

/*
 * Beat-streaming address-decoding router on the io_v2 protocol.
 *
 * Wire shapes (per the io_v2 read-asymmetry convention):
 *   - Reads:  exactly one forward req() per burst, with size=total_burst_bytes,
 *             is_first=is_last=true. The response is a stream of beats. The
 *             framework auto-inserts an IoV2BeatAdapter between this router's
 *             outbound IoMaster and any downstream IoV2BigPacket slave, so the
 *             response stream is uniform per-beat regardless of the slave's
 *             actual response form (sync DONE, async big-packet, native beat
 *             stream). The router emits one upstream resp() per response beat;
 *             the slot stays alive until the response stream's is_last.
 *   - Writes: N forward req() beats per burst (size <= width each), with
 *             per-beat is_first/is_last/burst_id from the master. The burst is
 *             acknowledged exactly ONCE (AXI B-channel semantics, see
 *             io_v2.hpp "Write acknowledgement"): the router passes the
 *             master's beats through unchanged (ownership travels with the
 *             beat — the downstream consumer frees them), and forwards the
 *             single data-less burst ack back upstream when it arrives. A
 *             native beat slave answering the last beat with an inline DONE
 *             has its ack synthesized by the router (a dedicated data-less
 *             request; the beat it still owns is freed) through the
 *             response FSM.
 *
 * Per-burst routing slots: a pool of `max_pending_bursts` slots (or one
 * which grows when max_pending_bursts_per_input is -1), by blocks which never
 * move. On is_first of a burst the input takes a slot; subsequent beats
 * (writes only) reuse it. The slot holds the originating input, the translated
 * output, the burst's direction-channel, the master's original burst_id and
 * the write-burst accounting for the ack (base addr, total bytes, latched
 * error status). On forward we remap beat.burst_id to the address of the
 * slot; the downstream slave (or auto-inserted adapter) echoes it back on the
 * response (read beats and the write burst ack alike); the response handler
 * gets the slot back from it with a cast. *
 * Master-side is_last preservation (reads/atomics only): when the framework
 * auto-inserts an IoV2BeatAdapter on the path, the adapter mutates
 * ``req->is_last`` per resp() to reflect position within the response stream.
 * That destroys the master's per-forward is_last (which the router needs to
 * decide when the burst is done). We snapshot ``req->is_last`` per forward
 * into the slot's ``pending_master_is_last`` deque and pop it on the matching
 * resp. Pure write beats produce no per-forward response, so nothing is
 * pushed for them — the burst completes on its single ack.
 *
 * Throughput: 1 forward beat per cycle per (output, channel) on the forward
 * side; 1 response beat per cycle per output on the response side (paced by
 * the adapter). Burst atomicity: an output channel locked to an input on
 * is_first forward stays locked until the last beat of a write burst (the
 * write data channel is then free for another input, the acknowledgement
 * comes later) / the is_last response of a multi-request read. Reads and
 * writes are apart all along: an input queues them separately and counts its
 * outstanding bursts per channel, so a read waiting for its output does not
 * hold the write beats behind it.
 *
 * Latency: a beat is elected and forwarded the cycle after it arrived, as a
 * crossbar with registered inputs. With `combinational`, as a crossbar
 * without registers (PULP axi_node), a beat is forwarded in the cycle it
 * arrives: its election runs at the end of that cycle, once every input had
 * the chance to issue, and a beat arriving after it (a master re-sending
 * inside a retry, or woken up after the election) counts for the next cycle.
 * A write beat carries its address and its data and moves as the address
 * does: the data of a real crossbar may follow one cycle later, which the
 * target accounts for. What the election forwards reaches the output at the
 * end of the cycle, so this is only valid when the outputs lead to components
 * which buffer what they receive.
 */

#include <climits>
#include <deque>
#include <memory>
#include <string>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/stats/stats.hpp>
#include <vp/mapping_tree.hpp>
#include <vp/clocked_signal.hpp>
#include <vp/signal.hpp>
#include <vp/proxy.hpp>
#include <interco/router_v2/router_config.hpp>

#include "proxy_command.hpp"
#include "router_v2_debug.hpp"

class RouterBeat;
class InputPort;
class OutputPort;

// Number of independent forward channels per output. Indexed [0]=read, [1]=write
// when ``cfg.shared_rw_channel`` is false; both directions collapse onto [0]
// when true (the helper ``RouterBeat::channel_of`` performs the mapping).
static constexpr int NB_CHANNELS = 2;

struct BurstEntry
{
    bool in_use = false;
    BurstEntry *next_free = nullptr;   // free list of the slot pool
    InputPort *input = nullptr;
    int output_id = -1;                // -1 until fsm has decoded the first beat's mapping
    int channel = 0;                   // resolved direction-channel for this burst
    bool is_write = false;             // direction, for the per-direction limits
    int64_t original_burst_id = -1;    // master's burst_id, restored on response
    // Snapshot of req->is_last as the master submitted each forward beat into
    // this slot — reads and atomics only (pure write beats produce no
    // per-forward response). Used to detect burst completion in the resp
    // handler because an auto-inserted IoV2BeatAdapter may overwrite
    // req->is_last with the per-response-beat value. Pop on each resp whose
    // resp_is_last_of_chunk is true; peek otherwise (multi-beat read
    // response).
    std::deque<bool> pending_master_is_last;
    // Write-burst accounting for the single burst ack: master-side base
    // address of the first beat, cumulative forwarded payload bytes, and the
    // OR-latched error status (any rejected beat flips it to INVALID).
    uint64_t base_addr = 0;
    uint64_t total_bytes = 0;
    vp::IoRespStatus status = vp::IO_RESP_OK;
    // The burst holds one of its output's outstanding-transaction slots
    // (mapping max_pending_bursts): taken when its first beat is forwarded,
    // given back when the slot is freed.
    bool counted_on_output = false;
    // The burst is counted in its input's bursts in flight to one output
    // (axi_id_ordering)
    bool counted_on_id = false;
    // The burst is counted in its output's bursts in flight of one input
    // (single_id_outputs)
    bool counted_on_single_id = false;
};

class OutputPort
{
public:
    OutputPort(RouterBeat *top, int id, std::string name);

    void log_access(uint64_t addr, uint64_t size, bool is_write,
                    bool is_first, bool is_last);
    void log_resp(uint64_t addr, uint64_t size, bool is_first, bool is_last);

    RouterBeat *top;
    int id;
    // Bus-facing master. The framework auto-inserts an IoV2BeatAdapter
    // downstream when this master's signature (IoV2Beat) differs from the
    // bound slave's signature (IoV2BigPacket). resp() / retry() are dispatched
    // to RouterBeat via the muxed callbacks, keyed by ``id``.
    vp::IoMaster bus;
    uint64_t remove_offset = 0;
    uint64_t add_offset = 0;
    // Outstanding transactions the downstream accepts per channel (mapping
    // max_pending_bursts, 0 = unlimited) and how many are in flight: a burst
    // counts from the forward of its first beat to its completion. While a
    // channel is at its limit no new burst is opened on it, whichever input
    // asks: the arbitration becomes transaction-granular, as behind a slave
    // that serialises its requests (an AXI-to-register bridge, a memory with
    // a small transaction table).
    int max_pending = 0;
    int nb_pending[NB_CHANNELS] = {0, 0};
    // Mapping full_registered: cycle at which a transaction completed while
    // the channel was full, no burst opens on it in that cycle
    bool full_registered = false;
    int64_t full_free_cycle[NB_CHANNELS] = {-1, -1};
    // Mapping max_pending_per_dir and rw_exclusive: the outstanding reads ([0])
    // and writes ([1]), whatever the channels
    int max_pending_per_dir = 0;
    bool rw_exclusive = false;
    int nb_pending_dir[2] = {0, 0};
    // Bursts are counted on this output (one of the limits above is set)
    bool counts = false;
    // rr_arb_tree: priority pointer of each channel, and the input locked in
    // (lock_in) because the output could not take its elected request
    int rr_q[NB_CHANNELS] = {0, 0};
    int locked_input[NB_CHANNELS] = {-1, -1};
    // arb_fair_tree: the input elected while blocked (single_id_outputs) and
    // the inputs requesting when it was, which its grant moves the pointers over
    InputPort *fair_lock_input[NB_CHANNELS] = {nullptr, nullptr};
    uint64_t fair_lock_inputs[NB_CHANNELS] = {0, 0};
    // arb_fair_tree: cycle of the last grant, and the cycle the slots of the
    // input elected while blocked are taken again (-1: they are final)
    int64_t fair_grant_cycle[NB_CHANNELS] = {-1, -1};
    int64_t fair_lock_refresh[NB_CHANNELS] = {-1, -1};
    // axi_node_arb: grant counter of each channel, which steers the tree
    int axi_cnt[NB_CHANNELS] = {0, 0};
    // Input currently holding this output for a burst, per channel; nullptr when
    // the channel is free. With shared_rw_channel=true only [0] is used.
    InputPort *elected_input[NB_CHANNELS] = {nullptr, nullptr};
    // Burst slot the lock was taken for. An input may open its next burst
    // while the previous one still awaits its ack (write pipelining), so a
    // completing burst only releases the lock if it is the one holding it:
    // otherwise the earlier burst's ack would free the channel under the
    // later burst and let another input's beats interleave with it.
    BurstEntry *elected_slot[NB_CHANNELS] = {nullptr, nullptr};
    // single_id_outputs: the input whose bursts are in flight on each channel,
    // and their number
    InputPort *single_id_input[NB_CHANNELS] = {nullptr, nullptr};
    int single_id_count[NB_CHANNELS] = {0, 0};
    // single_id_initiators: the initiator of these bursts, on an input whose
    // initiators are IDs of their own (nullptr otherwise)
    void *single_id_initiator[NB_CHANNELS] = {nullptr, nullptr};
    // single_id_outputs: the cycle the last burst in flight of each channel
    // completed. The RTL ID remapper frees its slot on the clock edge after
    // the last response: another ID only goes from the next cycle.
    int64_t single_id_free_cycle[NB_CHANNELS] = {-1, -1};
    // single_id_outputs: the input elected while blocked by the bursts of
    // another input, which holds the channel until its burst opens (the AXI
    // mux in front of the RTL ID remapper keeps its elected request valid)
    InputPort *single_id_waiting[NB_CHANNELS] = {nullptr, nullptr};
    // Round-robin pointer of each channel: the input with the highest priority
    // the next time several of them want it. It moves past an input each time
    // that input is given a transaction, and only then: a pointer moving with
    // the cycles instead would hand the channel to the same input over and
    // over whenever the channel frees with a period the number of inputs
    // divides (a DMA sending bursts of a fixed length).
    int rr_next[NB_CHANNELS] = {0, 0};
    // arb_groups: per slot, the member of the slot whose turn it is
    std::vector<int> rr_inner[NB_CHANNELS];
    // Order of the write bursts on this output (cfg.write_order_depth > 0): the
    // inputs whose write address was taken, oldest first. Only the first one
    // sends its beats. An entry is `started` once its first beat went, and
    // `virt` while it stands for the next burst of the input which is
    // sending, whose first beat has not been seen yet.
    struct WriteOrder
    {
        int input;
        bool started;
        bool virt;
    };
    std::deque<WriteOrder> write_order;
    // Downstream returned DENIED for the most recent forward on a channel;
    // waiting for retry(). Stall is per (output, channel) so a back-pressured
    // write does not block reads to the same output (and vice versa). With
    // shared_rw_channel only [0] is ever used.
    bool stalled[NB_CHANNELS] = {false, false};
    // Input that owns the single beat denied on this (output, channel) while
    // stalled. The denied beat is that input's pending.front(); on retry() we
    // re-issue it synchronously (see retry_muxed). At most one beat is stalled
    // per (output, channel): the FSM skips a stalled channel, and one input's
    // in-order FIFO front is a single beat (one direction), so this never
    // aliases.
    InputPort *stalled_input[NB_CHANNELS] = {nullptr, nullptr};
    // Set, per response channel, when this output's most recent response beat
    // on that channel was back-pressured: the target input had already
    // forwarded its one beat for the cycle, so the downstream (the
    // auto-inserted beat adapter or a native beat slave) was told to hold the
    // beat (resp_muxed returned IO_RESP_DENIED). The response FSM releases it
    // on a later cycle by calling bus.resp_retry() for that channel, which
    // makes the downstream re-send synchronously. At most one beat is ever
    // held per output and channel because the downstream stops streaming that
    // channel the instant it is denied; R and B stall independently.
    bool resp_stalled[NB_CHANNELS] = {false, false};
    // Input the stalled beat of each channel is for: an input's round robin
    // only weighs the stalled outputs which want it.
    InputPort *resp_stalled_in[NB_CHANNELS] = {nullptr, nullptr};
    // Per-mapping VCD traces split into request and response sub-trees.
    // req/* logs every outgoing forward — read setup reqs and per-beat writes.
    // resp/* logs every read beat returned upstream (writes get no per-resp
    // beats in the beat-stream form).
    vp::Signal<uint64_t> req_addr;
    vp::Signal<uint64_t> req_size;
    vp::Signal<uint64_t> req_is_write;
    vp::Signal<uint64_t> req_is_first;
    vp::Signal<uint64_t> req_is_last;
    vp::Signal<uint64_t> resp_addr;
    vp::Signal<uint64_t> resp_size;
    vp::Signal<uint64_t> resp_is_first;
    vp::Signal<uint64_t> resp_is_last;
    // Explicit per-mapping busy bit: pulsed for one cycle on every log_access
    // or log_resp on this output. Used as the "busy strip" path of the
    // mapping's row in the GUI.
    vp::Signal<uint64_t> active;
    int64_t last_logged_req = -1;
    int nb_logged_req_in_same_cycle = 0;
    int64_t last_logged_resp = -1;
    int nb_logged_resp_in_same_cycle = 0;
};

class InputPort
{
public:
    InputPort(RouterBeat *top, int id, std::string name);
    RouterBeat *top;
    int id;
    vp::IoSlave itf;
    // One entry per queued beat. Each beat carries the slot it was assigned in
    // req_muxed so the fsm doesn't need any per-input "current burst slot"
    // lookup; multiple bursts can coexist in the queue.
    struct PendingBeat
    {
        vp::IoReq *req;
        BurstEntry *slot_idx;
    };
    // The queued beats of one channel, in order. Reads and writes queue apart
    // ([0]=read, [1]=write; all on [0] with shared_rw_channel), as the address
    // channels of an AXI do: a read waiting for its output does not hold the
    // write beats behind it, nor a write the reads.
    struct Queue
    {
        Queue(RouterBeat *top, std::string name);
        std::deque<PendingBeat> pending;
        // Cycle-latched "head arrival" gate — beats pushed in cycle T are only
        // visible to an fsm running at cycle T+1.
        vp::ClockedSignal<int64_t> head_cycle;
        // Same value, visible at once: the combinational mode needs the arrival
        // of a beat in the cycle it arrived.
        int64_t head_cycle_now = INT64_MAX;
        void set_head_cycle(int64_t cycle)
        {
            this->head_cycle.set(cycle);
            this->head_cycle_now = cycle;
        }
    };
    Queue queue[NB_CHANNELS];
    uint64_t pending_bytes = 0;
    // Read addresses queued here, not yet taken by their output
    // (max_input_pending_reads)
    int pending_reads = 0;
    // Tracks the in-progress multi-beat burst on this input (between its
    // is_first and is_last beats). -1 when no such burst is open. Used only by
    // continuation beats (is_first=false) to look up their slot; single-beat
    // bursts (is_first=is_last=true) don't touch it and can pipeline freely
    // alongside others. Reads and writes use it symmetrically — io_v2 lets a
    // master send a multi-beat read as N reqs the same way it does for writes.
    BurstEntry *active_multi_beat_slot = nullptr;
    // Number of bursts this input currently has in flight on each channel
    // ([0]=read, [1]=write; both on [0] with shared_rw_channel), from a
    // burst's is_first beat until its last response beat frees the slot. When
    // the router is configured with a per-input budget
    // (max_pending_bursts_per_input > 0), a new burst is denied once its
    // channel reaches that cap — so each input has its own independent
    // outstanding budget, matching how each AXI master's ID-bounded
    // outstanding is private in HW and no shared pool can starve one input,
    // and the reads of an input do not hold its writes (an AXI master counts
    // its read and write transactions apart).
    int nb_outstanding_bursts[NB_CHANNELS] = {0, 0};
    // axi_id_ordering: the output the bursts in flight of each channel go to,
    // and their number
    int id_output[NB_CHANNELS] = {-1, -1};
    int id_count[NB_CHANNELS] = {0, 0};
    // Set when handle_req denied the master (FIFO full or no burst slot). Cleared
    // and propagated to the master via retry() when the blocking condition clears.
    bool denied_upstream = false;
    // Cycle at which this input last forwarded a response beat upstream, per
    // response channel ([0]=read, [1]=write; collapsed to [0] when
    // shared_rw_channel). The response path forwards at most one beat per cycle
    // per (input, channel): a real master's R (and B) channel accepts one
    // arbitrated beat per cycle, so when several outputs return a beat for this
    // input in the same cycle only one is forwarded and the rest are
    // back-pressured. INT64_MIN means "never used".
    int64_t resp_used_cycle[NB_CHANNELS] = {INT64_MIN, INT64_MIN};
    // Response beats the upstream master denied, per channel, in order. The
    // burst bookkeeping was done when they arrived (the downstream producer is
    // done with them), so they are re-sent from here on the master's
    // resp_retry(); later beats for the channel queue behind them.
    std::deque<vp::IoReq *> held_resps[NB_CHANNELS];
    // Response round robin of this input, per channel (RTL axi_node
    // axi_BR_allocator / axi_BW_allocator): the output whose beat it took last
    // (-1: none yet). When several outputs have a beat for the input, the next
    // one after it goes first.
    int resp_rr_last[NB_CHANNELS] = {-1, -1};
    // Write addresses ahead: the addresses of the address-only write requests
    // (io_v2_is_write_addr) the master sent ahead of their data, not taken
    // yet by their output, and the number of those taken whose burst has not
    // opened yet. Once the master sent one, each of its write bursts opens
    // on the address it sent. write_addrs_ahead counts the accepted addresses
    // whose first beat has not arrived yet: they are outstanding bursts of the
    // input for max_pending_bursts_per_input, as an AW at the RTL crossbar.
    std::deque<uint64_t> write_addrs;
    int write_addrs_taken = 0;
    int write_addrs_ahead = 0;
    bool uses_write_addr = false;
    // ar_handshake: the input's read addresses are granted to the master only
    // when they go to their output. The read the input queued while its master
    // still holds it (denied), and set while the router retries the master so
    // that it re-sends it, to be granted.
    bool ar_handshake = false;
    // single_id_initiators: each initiator of the input (req->initiator) is
    // an AXI ID of its own, as the cores behind per2axi
    bool id_by_initiator = false;
    vp::IoReq *presented = nullptr;
    bool presented_go = false;
};

class RouterBeat : public vp::Component, public vp::DebugMemIf
{
    friend class InputPort;
    friend class OutputPort;

public:
    RouterBeat(vp::ComponentConf &conf);
    std::string handle_command(gv::GvProxy *proxy, FILE *req_file,
        FILE *reply_file, std::vector<std::string> args,
        std::string cmd_req) override;

    // Backdoor debug access (proxy mem_read/mem_write, GDB) — resolved
    // through the lazily-built flat map, bypassing the timed path entirely.
    vp::DebugMemIf *debug_mem_if() override { return this; }
    int debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
        bool is_write) override;
    void debug_mem_regions(std::vector<vp::DebugMemRegion> &regions,
        uint64_t local_base, uint64_t window_size, uint64_t entry_base,
        int depth) override;

private:
    static vp::IoReqStatus req_muxed(vp::Block *__this, vp::IoReq *req, int port);
    static vp::IoRespAck resp_muxed(vp::Block *__this, vp::IoReq *req, int port);
    static void retry_muxed(vp::Block *__this, int port, vp::IoRetryChannel channel);
    // Response-path back-pressure: the upstream master signals it can accept
    // responses again on this input. Re-drive any outputs whose beat to this
    // input we are holding.
    static void resp_retry_in_muxed(vp::Block *__this, int port, vp::IoRetryChannel channel);
    static void fsm_handler(vp::Block *__this, vp::ClockEvent *event);
    // Forward arbitration helpers: whether the head beat of `in` wants
    // (out, ch) this cycle and may have it, and whether `in` is the one the
    // round-robin of that channel elects among those.
    void release_write_lock(OutputPort *out, BurstEntry *slot_idx, bool first_beat, bool last_beat,
        bool pure_write);
    // `blocked_too`: an input the bursts of another ID in flight block
    // (single_id_outputs) counts, as it requests the mux in front of the ID
    // remapper all the same
    bool is_candidate(InputPort *in, OutputPort *out, int ch, int64_t now,
        bool ignore_lock=false, bool blocked_too=false);
    void update_write_order(OutputPort *out, int64_t now);
    // `for_id`: the election is for an address that takes the ID of the
    // output (a burst's first beat whose address was not taken ahead): with
    // single_id_outputs, the inputs another ID blocks compete for it too
    bool wins_election(int input_idx, OutputPort *out, int ch, int64_t now,
        bool for_id=false);
    // Response FSM: each cycle it releases the outputs back-pressured on the
    // previous cycle (one beat/cycle/input pacing), letting their downstream
    // re-send the held beat.
    static void resp_fsm_handler(vp::Block *__this, vp::ClockEvent *event);
    void resend_held_resps();

    // Flat backdoor map, built lazily on first debug access
    vp::DebugMemMap debug_map;

    // Arm the forward election: on the next cycle by default. With
    // `combinational`, `this_cycle` (a beat arrived) arms it at the end of the
    // current cycle, unless its election already ran.
    void schedule_fsm(bool this_cycle=false);
    // Forward one committed beat (front of `in`'s FIFO, already assigned to
    // `out`/`slot_idx`) to its output: translate addr, remap burst_id, snapshot
    // is_last, and submit. On GRANTED, pop the beat and account it; on DENIED,
    // fully roll the beat back so it stays re-issuable at the FIFO head. The
    // caller owns the stall/output_used/wake bookkeeping. Shared by the FSM
    // arbitration sweep and the synchronous retry path.
    vp::IoReqStatus forward_beat(InputPort *in, OutputPort *out, BurstEntry *slot_idx,
                                 vp::IoReq *beat);
    BurstEntry *alloc_burst_slot();
    void free_burst_slot(BurstEntry *slot);
    void schedule_resp_fsm();
    // A beat of `out` for `in` must yield: an output after the last one the
    // input took and before `out` in the round robin has a stalled beat for it
    bool resp_yields(InputPort *in, int ch, OutputPort *out);
    // Re-send the held response beat of every output currently back-pressured,
    // by calling bus.resp_retry() (the downstream re-issues synchronously). An
    // output whose target input is still busy this cycle re-stalls and is
    // retried again on the next response-FSM tick.
    void drive_stalled_resps();
    // Deliver due synthesized write-burst acks (produced when a native beat
    // slave answered the burst's last beat with an inline DONE, or on a
    // decode error), honouring the per-(input, channel) one-beat-per-cycle
    // response pacing.
    void deliver_synth_acks();
    // Reads and writes share channel 0
    bool one_channel() const
    {
        return this->cfg.shared_rw_channel || this->cfg.ordered_channel;
    }
    int channel_of(bool is_write) const
    {
        return this->one_channel() ? 0 : (is_write ? 1 : 0);
    }
    // The output is full for a new burst on this channel (max_pending_bursts)
    bool out_full(OutputPort *out, int ch, int64_t now) const
    {
        return out->max_pending > 0 && (out->nb_pending[ch] >= out->max_pending ||
            out->full_free_cycle[ch] == now);
    }
    // The output takes no new burst in this direction for now
    // (max_pending_per_dir, rw_exclusive)
    bool dir_blocked(OutputPort *out, bool is_write) const
    {
        return (out->max_pending_per_dir > 0 &&
                out->nb_pending_dir[is_write] >= out->max_pending_per_dir) ||
            (out->rw_exclusive && out->nb_pending_dir[!is_write] > 0);
    }
    // single_id_outputs: bursts of another input are in flight on this
    // channel of the output, a new burst of this input waits for them
    // single_id_initiators: the initiator of the head of the channel of `in`,
    // the ID it opens its burst with (nullptr: the input's own ID)
    void *head_initiator(InputPort *in, int ch) const
    {
        if (!in->id_by_initiator || in->queue[ch].pending.empty()) return nullptr;
        return in->queue[ch].pending.front().req->initiator;
    }
    bool single_id_blocked(InputPort *in, OutputPort *out, int ch)
    {
        return this->cfg.single_id_outputs &&
            (out->single_id_input[ch] != in ||
             (in->id_by_initiator && out->single_id_initiator[ch] != this->head_initiator(in, ch))) &&
            (out->single_id_count[ch] > 0 ||
             out->single_id_free_cycle[ch] == this->clock.get_cycles());
    }
    // single_id_outputs: another input, elected while blocked, holds the
    // channel of the output, no other burst opens there before its own
    // Write addresses ahead: the output the first write address `in` gave and
    // which its output has not taken yet goes to (nullptr: none)
    OutputPort *write_addr_output(InputPort *in);
    // Write addresses ahead: take the write addresses given ahead of their data
    void take_write_addrs(std::vector<bool> &aw_used, int64_t now);
    // Write addresses ahead: the first beat of a write burst of `in` opens on an
    // address its output already took
    bool write_addr_taken(InputPort *in, const vp::IoReq *beat, const BurstEntry &slot) const
    {
        return beat->is_first && slot.is_write && in->uses_write_addr &&
            in->write_addrs_taken > 0;
    }
    // Write addresses ahead: the first beat of a write burst of `in` waits for its
    // address to be taken
    bool write_addr_pending(InputPort *in, const vp::IoReq *beat, const BurstEntry &slot) const
    {
        return beat->is_first && slot.is_write && in->uses_write_addr &&
            in->write_addrs_taken == 0;
    }
    // An address-only write request of `in`: queued until its output takes
    // it (the input's address buffer, never full), consumed here
    vp::IoReqStatus accept_write_addr(InputPort *in, vp::IoReq *req);
    // An address-only write request came on some input
    bool write_addrs_used = false;
    bool single_id_held(InputPort *in, OutputPort *out, int ch) const
    {
        return this->cfg.single_id_outputs && out->single_id_waiting[ch] != nullptr &&
            out->single_id_waiting[ch] != in;
    }
    // rr_arb_tree: the input elected among the candidates for this channel
    // of this output, and the candidates (bit i for input i)
    int rr_tree_winner(OutputPort *out, int ch, int64_t now, std::vector<bool> &req);
    // axi_node_arb: the input the PULP axi_node arbitration tree elects
    int axi_node_winner(OutputPort *out, int ch, int64_t now);
    // axi_node_arb: the head of the input is a read address the tree elects
    // again when the output it was denied by is ready
    bool reelects(InputPort *in, int ch);
    int input_index(InputPort *in);
    // Round robin: rank of input i on the channel of the output (the lower,
    // the sooner its turn), and the turn given to input i. rr_next is a slot
    // of arb_groups, which inputs sharing one take in turn.
    int rr_rank(OutputPort *out, int ch, int i);
    void rr_grant(OutputPort *out, int ch, int i);
    // arb_fair_tree: the inputs requesting the channel of the output, blocked
    // ones included (bit j for input j)
    uint64_t requesting_inputs(OutputPort *out, int ch, int64_t now);
    // arb_fair_tree: the input elected while blocked in the cycle of a grant
    // takes the slots requesting the next cycle, when the RTL arbiter locks
    void fair_lock_update(OutputPort *out, int ch, InputPort *in, int64_t now);
    // arb_fair_tree: input `in` is elected while blocked, the output keeps it
    void fair_lock(OutputPort *out, int ch, InputPort *in, int64_t now);
    // ar_handshake: the read `beat` the election takes from input `in` was
    // presented, not granted: retry the master, which re-sends it inside the
    // call, and grant it now
    void take_presented(InputPort *in, vp::IoReq *beat);
    // arb_groups: slot of each input, its place among the inputs of its slot,
    // the number of inputs of each slot and the number of slots
    std::vector<int> arb_slot;
    std::vector<int> arb_member;
    std::vector<int> arb_slot_size;
    int arb_nb_slots = 0;
    // axi_node_arb: leaf of each input, and number of leaves (0: not used)
    std::vector<int> axi_leaf;
    int axi_nb_leaves = 0;
    // Retry channel naming channel index `ch` (ANY when the router shares one
    // channel for reads and writes).
    vp::IoRetryChannel retry_channel_of(int ch) const
    {
        if (this->one_channel()) return vp::IO_RETRY_ANY;
        return ch == 1 ? vp::IO_RETRY_WRITE : vp::IO_RETRY_READ;
    }
    // Channel indices a retry on `channel` should re-issue: ANY -> both;
    // READ/WRITE -> the matching index, collapsed to 0 when shared_rw_channel.
    // Fills `out` (capacity NB_CHANNELS) and returns the count.
    int channels_for(vp::IoRetryChannel channel, int *out) const
    {
        if (this->one_channel()) { out[0] = 0; return 1; }
        if (channel == vp::IO_RETRY_READ)  { out[0] = 0; return 1; }
        if (channel == vp::IO_RETRY_WRITE) { out[0] = 1; return 1; }
        out[0] = 0; out[1] = 1; return 2;  // IO_RETRY_ANY
    }
    void wake_denied_masters();

    RouterConfig cfg;
    int max_pending_bursts;
    // Per-input outstanding-burst budget (0 = disabled, shared table only).
    int max_pending_per_input;
    vp::MappingTree mapping_tree;
    int error_id = -1;
    std::vector<InputPort *> inputs;
    std::vector<OutputPort *> entries;
    // Pool of the per-burst slots, by blocks which never move: a slot is
    // named by its address, which the forward puts in burst_id and the
    // response casts back (no table lookup). Free slots are chained.
    std::vector<std::unique_ptr<BurstEntry[]>> burst_blocks;
    BurstEntry *burst_free = nullptr;
    int burst_used = 0;
    // max_pending_bursts_per_input < 0: no limit on the slots in use
    bool burst_unlimited = false;
    void burst_pool_add(int nb);
    // Synthesized write-burst acks awaiting delivery (recycled last beats;
    // see deliver_synth_acks). Drained by the response FSM.
    struct SynthAck
    {
        vp::IoReq *ack;
        BurstEntry *slot_idx;
        int64_t ready;
    };
    std::deque<SynthAck> synth_acks;
    vp::ClockEvent fsm_event;
    vp::ClockEvent resp_fsm_event;
    // Combinational mode: fires at the start of a cycle to arm the election at
    // the end of it. Enqueued with a delay of 1, the election would be placed
    // among the events of that cycle in enqueue order, possibly before an
    // input issuing in that cycle.
    vp::ClockEvent next_cycle_event;
    static void next_cycle_handler(vp::Block *__this, vp::ClockEvent *event);
    // Combinational mode: the election is running, and the cycle of the last
    // one. A beat arriving during or after the election of its cycle counts
    // for the next one.
    bool in_election = false;
    int64_t election_cycle = -1;
#ifdef VP_ASSERT_ACTIVE
    // Retries sent by wake_denied_masters are running: the beats they bring
    // are re-sends, which may legitimately arrive after the election.
    bool in_wake = false;
#endif
    // Rotating start index for the response arbiter, so a long burst on a
    // low-index output cannot perpetually win an input's response channel over a
    // higher-index output.
    int resp_round_robin_next = 0;

    vp::Trace trace;

    // Top-level busy bit: pulsed for one cycle whenever any output port
    // logs an access or a response. Used as the path for the router row's
    // busy strip in the GUI.
    vp::Signal<uint64_t> active;

    vp::StatScalar stat_reads;
    vp::StatScalar stat_writes;
    vp::StatScalar stat_bytes_read;
    vp::StatScalar stat_bytes_written;
    vp::StatScalar stat_errors;
};


//
// OutputPort / InputPort
//

OutputPort::OutputPort(RouterBeat *top, int id, std::string name)
    : top(top), id(id),
      bus(id, &RouterBeat::retry_muxed, &RouterBeat::resp_muxed),
      req_addr(*top, name + "/req/addr", 64, vp::SignalCommon::ResetKind::HighZ),
      req_size(*top, name + "/req/size", 64, vp::SignalCommon::ResetKind::HighZ),
      req_is_write(*top, name + "/req/is_write", 1, vp::SignalCommon::ResetKind::HighZ),
      req_is_first(*top, name + "/req/is_first", 1, vp::SignalCommon::ResetKind::HighZ),
      req_is_last(*top, name + "/req/is_last", 1, vp::SignalCommon::ResetKind::HighZ),
      resp_addr(*top, name + "/resp/addr", 64, vp::SignalCommon::ResetKind::HighZ),
      resp_size(*top, name + "/resp/size", 64, vp::SignalCommon::ResetKind::HighZ),
      resp_is_first(*top, name + "/resp/is_first", 1, vp::SignalCommon::ResetKind::HighZ),
      resp_is_last(*top, name + "/resp/is_last", 1, vp::SignalCommon::ResetKind::HighZ),
      active(*top, name + "/active", 1, vp::SignalCommon::ResetKind::HighZ)
{
}

void OutputPort::log_access(uint64_t addr, uint64_t size, bool is_write,
                            bool is_first, bool is_last)
{
    int64_t cycles = this->top->clock.get_cycles();
    if (cycles > this->last_logged_req)
        this->nb_logged_req_in_same_cycle = 0;

    int64_t period = this->top->clock.get_period();
    int64_t delay = 0;
    if (this->nb_logged_req_in_same_cycle > 0)
    {
        delay = period - (period >> this->nb_logged_req_in_same_cycle);
    }
    // Dump value now and high-Z at +1 cycle. set_and_release() would defer the
    // high-Z via dump_highz_next, which only fires on the next clock tick;
    // when the router is idle for many cycles between events that deferred
    // dump never lands and the value visually persists. release() with a
    // non-zero time_delay dumps high-Z immediately into the trace buffer at
    // the future timestamp, independent of clock ticks.
    this->req_addr.set(addr, (int64_t)0, delay);
    this->req_addr.release(0, delay + period);
    this->req_size.set(size, (int64_t)0, delay);
    this->req_size.release(0, delay + period);
    this->req_is_write.set(is_write ? 1 : 0, (int64_t)0, delay);
    this->req_is_write.release(0, delay + period);
    this->req_is_first.set(is_first ? 1 : 0, (int64_t)0, delay);
    this->req_is_first.release(0, delay + period);
    this->req_is_last.set(is_last ? 1 : 0, (int64_t)0, delay);
    this->req_is_last.release(0, delay + period);
    // Pulse the per-mapping and top-level busy bits for one cycle.
    this->active.set((uint64_t)1, (int64_t)0, delay);
    this->active.release(0, delay + period);
    this->top->active.set((uint64_t)1, (int64_t)0, delay);
    this->top->active.release(0, delay + period);
    this->nb_logged_req_in_same_cycle++;
    this->last_logged_req = cycles;
}

void OutputPort::log_resp(uint64_t addr, uint64_t size,
                          bool is_first, bool is_last)
{
    int64_t cycles = this->top->clock.get_cycles();
    if (cycles > this->last_logged_resp)
        this->nb_logged_resp_in_same_cycle = 0;

    int64_t period = this->top->clock.get_period();
    int64_t delay = 0;
    if (this->nb_logged_resp_in_same_cycle > 0)
    {
        delay = period - (period >> this->nb_logged_resp_in_same_cycle);
    }
    // See log_access — use explicit release(time_delay=delay+period) so the
    // high-Z lands in the trace at the right time even when the router has no
    // clock event at +1 cycle (which is the case for the gap between the
    // first read-response beat and the second).
    this->resp_addr.set(addr, (int64_t)0, delay);
    this->resp_addr.release(0, delay + period);
    this->resp_size.set(size, (int64_t)0, delay);
    this->resp_size.release(0, delay + period);
    this->resp_is_first.set(is_first ? 1 : 0, (int64_t)0, delay);
    this->resp_is_first.release(0, delay + period);
    this->resp_is_last.set(is_last ? 1 : 0, (int64_t)0, delay);
    this->resp_is_last.release(0, delay + period);
    // Pulse the per-mapping and top-level busy bits for one cycle.
    this->active.set((uint64_t)1, (int64_t)0, delay);
    this->active.release(0, delay + period);
    this->top->active.set((uint64_t)1, (int64_t)0, delay);
    this->top->active.release(0, delay + period);
    this->nb_logged_resp_in_same_cycle++;
    this->last_logged_resp = cycles;
}

InputPort::Queue::Queue(RouterBeat *top, std::string name)
    : head_cycle(*top, name, 64, true, /*reset=*/INT64_MAX)
{
}

InputPort::InputPort(RouterBeat *top, int id, std::string name)
    : top(top), id(id),
      itf(id, &RouterBeat::req_muxed, &RouterBeat::resp_retry_in_muxed),
      queue{Queue(top, name + "/head_cycle"), Queue(top, name + "/head_cycle_write")}
{
}


//
// RouterBeat construction
//

RouterBeat::RouterBeat(vp::ComponentConf &config)
    : vp::Component(config, this->cfg),
      mapping_tree(&this->trace),
      fsm_event(this, &RouterBeat::fsm_handler),
      resp_fsm_event(this, &RouterBeat::resp_fsm_handler),
      next_cycle_event(this, &RouterBeat::next_cycle_handler),
      active(*this, "active", 1, vp::SignalCommon::ResetKind::HighZ)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->stats.register_stat(&this->stat_reads, "reads", "Number of read requests");
    this->stats.register_stat(&this->stat_writes, "writes", "Number of write beats");
    this->stats.register_stat(&this->stat_bytes_read, "bytes_read", "Total bytes read");
    this->stats.register_stat(&this->stat_bytes_written, "bytes_written", "Total bytes written");
    this->stats.register_stat(&this->stat_errors, "errors", "Beats rejected due to size or mapping");

    if (this->cfg.width <= 0)
    {
        this->trace.fatal("router_v2_beat needs a positive `width`\n");
    }
    if (this->cfg.max_input_pending_size == 0)
    {
        this->cfg.max_input_pending_size = (uint64_t)this->cfg.width;
    }
    int nb_input = this->cfg.nb_input_port > 0 ? this->cfg.nb_input_port : 1;
    if (this->cfg.axi_node_arb != nullptr && this->cfg.axi_node_arb[0] != 0)
    {
        // Leaf of each input, comma-separated
        std::string list = this->cfg.axi_node_arb;
        size_t pos = 0;
        while (pos <= list.size())
        {
            size_t end = list.find(',', pos);
            if (end == std::string::npos) end = list.size();
            int leaf = std::stoi(list.substr(pos, end - pos));
            this->axi_leaf.push_back(leaf);
            this->axi_nb_leaves = std::max(this->axi_nb_leaves, leaf + 1);
            pos = end + 1;
        }
        if ((int)this->axi_leaf.size() != nb_input)
        {
            this->trace.fatal("axi_node_arb gives %d leaves for %d inputs\n",
                (int)this->axi_leaf.size(), nb_input);
        }
        if (this->cfg.rr_arb_tree)
        {
            this->trace.fatal("axi_node_arb and rr_arb_tree are exclusive\n");
        }
    }
    if (this->cfg.arb_groups != nullptr && this->cfg.arb_groups[0] != 0)
    {
        // Slot of each input, comma-separated
        std::string list = this->cfg.arb_groups;
        size_t pos = 0;
        while (pos <= list.size())
        {
            size_t end = list.find(',', pos);
            if (end == std::string::npos) end = list.size();
            this->arb_slot.push_back(std::stoi(list.substr(pos, end - pos)));
            pos = end + 1;
        }
        if ((int)this->arb_slot.size() != nb_input)
        {
            this->trace.fatal("arb_groups gives %d slots for %d inputs\n",
                (int)this->arb_slot.size(), nb_input);
        }
        if (this->cfg.rr_arb_tree || !this->axi_leaf.empty())
        {
            this->trace.fatal("arb_groups is for the round robin, not rr_arb_tree or "
                "axi_node_arb\n");
        }
    }
    else
    {
        for (int i = 0; i < nb_input; i++) this->arb_slot.push_back(i);
    }
    for (int i = 0; i < nb_input; i++)
    {
        int slot = this->arb_slot[i];
        if (slot < 0) this->trace.fatal("arb_groups: negative slot\n");
        if (slot >= (int)this->arb_slot_size.size()) this->arb_slot_size.resize(slot + 1, 0);
        this->arb_member.push_back(this->arb_slot_size[slot]++);
    }
    this->arb_nb_slots = (int)this->arb_slot_size.size();
    if (this->cfg.arb_fair_tree && nb_input > 64)
    {
        this->trace.fatal("arb_fair_tree supports up to 64 inputs (%d)\n", nb_input);
    }
    this->max_pending_per_input = this->cfg.max_pending_bursts_per_input;
    if (this->max_pending_per_input < 0)
    {
        // No outstanding-burst budget (an AXI crossbar such as the PULP
        // axi_node, which never holds an address back for the transactions in
        // flight): the masters and the slaves bound them, and the pool grows
        // with them.
        this->burst_unlimited = true;
        this->max_pending_per_input = 0;
        this->max_pending_bursts = 4 * nb_input * NB_CHANNELS;
    }
    else if (this->max_pending_per_input > 0)
    {
        // Per-input outstanding budget: each input independently allows up to
        // max_pending_per_input in-flight bursts on each channel. The shared
        // table is sized to hold every input's budget so the global allocation
        // never becomes the binding constraint — the per-input counters are.
        this->max_pending_bursts = this->max_pending_per_input * nb_input * NB_CHANNELS;
    }
    else
    {
        this->max_pending_bursts = this->cfg.max_pending_bursts;
        if (this->max_pending_bursts <= 0)
        {
            // Default: enough for one burst per input.
            this->max_pending_bursts = nb_input;
        }
    }

    this->burst_pool_add(this->max_pending_bursts);

    this->inputs.resize(this->cfg.nb_input_port);
    for (int i = 0; i < this->cfg.nb_input_port; i++)
    {
        std::string name = i == 0 ? "input" : "input_" + std::to_string(i);
        InputPort *in = new InputPort(this, i, name);
        this->inputs[i] = in;
        this->new_slave_port(name, &in->itf, this);
    }
    // Per-input flags, 0 or 1 each, comma-separated
    auto input_flags = [&](const char *list_str, const char *name, auto set)
    {
        if (list_str == nullptr || list_str[0] == 0) return;
        std::string list = list_str;
        size_t pos = 0;
        int i = 0;
        while (pos <= list.size())
        {
            size_t end = list.find(',', pos);
            if (end == std::string::npos) end = list.size();
            if (i < nb_input) set(this->inputs[i], std::stoi(list.substr(pos, end - pos)) != 0);
            i++;
            pos = end + 1;
        }
        if (i != nb_input)
        {
            this->trace.fatal("%s gives %d values for %d inputs\n", name, i, nb_input);
        }
    };
    input_flags(this->cfg.ar_handshake, "ar_handshake",
        [](InputPort *in, bool v) { in->ar_handshake = v; });
    input_flags(this->cfg.single_id_initiators, "single_id_initiators",
        [](InputPort *in, bool v) { in->id_by_initiator = v; });

    for (int mapping_id = 0; mapping_id < (int)this->cfg.mappings_count; mapping_id++)
    {
        const RouterMapping &m = this->cfg.mappings[mapping_id];
        std::string name = m.name ? m.name : "";

        this->mapping_tree.insert(mapping_id, name, m.base, m.size);

        OutputPort *out = new OutputPort(this, mapping_id, name);
        out->remove_offset = m.remove_offset;
        out->add_offset = m.add_offset;
        out->max_pending = m.max_pending_bursts;
        out->full_registered = m.full_registered;
        out->max_pending_per_dir = m.max_pending_per_dir;
        out->rw_exclusive = m.rw_exclusive;
        out->counts = out->max_pending > 0 || out->max_pending_per_dir > 0 || out->rw_exclusive;
        for (int ch = 0; ch < NB_CHANNELS; ch++)
        {
            out->rr_inner[ch].assign(this->arb_nb_slots, 0);
        }
        this->entries.push_back(out);
        // Bind the per-output bus master to the named port. resp() and retry()
        // dispatch back through RouterBeat::resp_muxed / retry_muxed keyed by
        // the mapping id (set as the master's mux_id in OutputPort's ctor).
        this->new_master_port(name, &out->bus, this);

        if (m.is_error) this->error_id = mapping_id;
    }
    this->mapping_tree.build();
}

void RouterBeat::burst_pool_add(int nb)
{
    BurstEntry *block = new BurstEntry[nb];
    this->burst_blocks.emplace_back(block);
    for (int i = nb - 1; i >= 0; i--)
    {
        block[i].next_free = this->burst_free;
        this->burst_free = &block[i];
    }
}

BurstEntry *RouterBeat::alloc_burst_slot()
{
    // The table is full: max_pending_bursts slots in use, unless unlimited
    if (!this->burst_unlimited && this->burst_used >= this->max_pending_bursts)
    {
        return nullptr;
    }
    if (this->burst_free == nullptr)
    {
        // Unlimited and all taken: one more block, the slots in use stay put
        this->burst_pool_add(this->burst_used);
    }
    BurstEntry *slot = this->burst_free;
    this->burst_free = slot->next_free;
    slot->next_free = nullptr;
    slot->in_use = true;
    this->burst_used++;
    return slot;
}

void RouterBeat::free_burst_slot(BurstEntry *slot_ptr)
{
    BurstEntry &slot = *slot_ptr;
    // Release this input's outstanding-burst budget. Decrement before clearing
    // slot.input so we credit the right input.
    if (slot.input != nullptr && slot.input->nb_outstanding_bursts[slot.channel] > 0)
    {
        slot.input->nb_outstanding_bursts[slot.channel]--;
    }
    if (slot.counted_on_id && slot.input != nullptr)
    {
        slot.input->id_count[slot.channel]--;
    }
    slot.counted_on_id = false;
    if (slot.counted_on_single_id && slot.output_id >= 0)
    {
        OutputPort *out = this->entries[slot.output_id];
        if (--out->single_id_count[slot.channel] == 0)
        {
            out->single_id_free_cycle[slot.channel] = this->clock.get_cycles();
        }
    }
    slot.counted_on_single_id = false;
    if (slot.counted_on_output && slot.output_id >= 0)
    {
        OutputPort *out = this->entries[slot.output_id];
        if (out->full_registered && out->nb_pending[slot.channel] == out->max_pending)
        {
            out->full_free_cycle[slot.channel] = this->clock.get_cycles();
        }
        out->nb_pending[slot.channel]--;
        out->nb_pending_dir[slot.is_write]--;
    }
    slot.counted_on_output = false;
    slot.in_use = false;
    slot.input = nullptr;
    slot.output_id = -1;
    slot.original_burst_id = -1;
    slot.pending_master_is_last.clear();
    slot.base_addr = 0;
    slot.total_bytes = 0;
    slot.status = vp::IO_RESP_OK;
    slot.next_free = this->burst_free;
    this->burst_free = slot_ptr;
    this->burst_used--;
}

void RouterBeat::schedule_fsm(bool this_cycle)
{
    if (!this->cfg.combinational)
    {
        if (!this->fsm_event.is_enqueued())
        {
            this->fsm_event.enqueue(1);
        }
        return;
    }

    if (this_cycle && !this->in_election &&
        this->election_cycle != this->clock.get_cycles())
    {
        // Behind every event already queued for this cycle. enqueue() keeps
        // the earliest cycle if it was already armed.
        this->fsm_event.enqueue(0);
    }
    else
    {
        this->next_cycle_event.enqueue(1);
    }
}

void RouterBeat::next_cycle_handler(vp::Block *__this, vp::ClockEvent *event)
{
    RouterBeat *_this = (RouterBeat *)__this;
    _this->fsm_event.enqueue(0);
}

bool RouterBeat::resp_yields(InputPort *in, int ch, OutputPort *out)
{
    int n = (int)this->entries.size();
    int last = in->resp_rr_last[ch];
    // Distance from the last output taken, in the round robin order
    auto rank = [n, last](int id) { return ((id - last - 1) % n + n) % n; };
    int own = rank(out->id);
    for (OutputPort *other: this->entries)
    {
        if (other != out && other->resp_stalled[ch] && other->resp_stalled_in[ch] == in
            && rank(other->id) < own)
        {
            return true;
        }
    }
    return false;
}

void RouterBeat::schedule_resp_fsm()
{
    if (!this->resp_fsm_event.is_enqueued())
    {
        this->resp_fsm_event.enqueue(1);
    }
}

void RouterBeat::wake_denied_masters()
{
    for (auto *in : this->inputs)
    {
        if (in->denied_upstream)
        {
            in->denied_upstream = false;
#ifdef VP_ASSERT_ACTIVE
            bool in_wake = this->in_wake;
            this->in_wake = true;
#endif
            in->itf.retry();
#ifdef VP_ASSERT_ACTIVE
            this->in_wake = in_wake;
#endif
        }
    }
}

// A beat went through on the write channel. If it is the last beat of a write
// burst, its data is all on the output,
// so the W channel is free for the burst of another input, as on an AXI node,
// which hands the write data channel over at WLAST without waiting for the
// response. Otherwise an input opening its bursts back to back, each before
// the acknowledgement of the previous one, would keep the output for itself.
// A shared read/write channel is a bus, held until the acknowledgement.
void RouterBeat::release_write_lock(OutputPort *out, BurstEntry *slot_idx, bool first_beat,
    bool last_beat, bool pure_write)
{
    int ch = (*slot_idx).channel;
    if (this->cfg.shared_rw_channel || ch != this->channel_of(true))
    {
        return;
    }
    // The burst at the head of the write order has started for good (a
    // denied first beat is still to be sent, and has not).
    if (first_beat && this->cfg.write_order_depth > 0 && !out->write_order.empty())
    {
        out->write_order.front().started = true;
        out->write_order.front().virt = false;
    }
    if (!last_beat)
    {
        return;
    }
    if (pure_write && out->elected_slot[ch] == slot_idx)
    {
        out->elected_input[ch] = nullptr;
        out->elected_slot[ch] = nullptr;
    }
    // Whatever travels on the write channel took its turn in the order
    if (this->cfg.write_order_depth > 0 && !out->write_order.empty())
    {
        out->write_order.pop_front();
    }
}

vp::IoReqStatus RouterBeat::forward_beat(InputPort *in, OutputPort *out,
                                         BurstEntry *slot_idx, vp::IoReq *beat)
{
    BurstEntry &slot = (*slot_idx);

    // Translate addr, remap burst_id to slot index. We capture originals only
    // for the rollback-on-DENIED path; on accepted forward the response side
    // restores burst_id from slot.original_burst_id.
    uint64_t original_addr = beat->get_addr();
    int64_t original_burst_id = beat->burst_id;
    // Snapshot everything we still need after the forward. A granted pure
    // write beat is consumed (and possibly freed) by the downstream inside
    // req(), so the beat must not be dereferenced after a successful forward.
    // The access is logged only once it is actually accepted (below): a
    // denied forward is re-tried later and must not show up as a separate
    // access at the denied address.
    uint64_t log_size     = beat->get_size();
    bool     log_is_write = beat->get_is_write();
    bool     log_first    = beat->is_first;
    bool     log_last     = beat->is_last;
    bool     is_pure_write = beat->get_opcode() == vp::WRITE;
    beat->set_addr(original_addr - out->remove_offset + out->add_offset);
    beat->burst_id = (int64_t)(intptr_t)slot_idx;

    // Snapshot the master's is_last so the resp handler can detect burst
    // completion — reads and atomics only: a pure write burst produces no
    // per-forward response, just the single burst ack. The downstream (or
    // auto-inserted IoV2BeatAdapter) is free to overwrite req->is_last with a
    // per-response-beat value, so we cannot rely on reading it back later.
    if (!is_pure_write)
    {
        slot.pending_master_is_last.push_back(log_last);
    }

    vp::IoReqStatus st = out->bus.req(beat);

    if (st == vp::IO_REQ_DONE)
    {
        // Only a pure write beat may legally complete inline on the beat
        // plane: the last beat's inline burst ack (native beat slave fast
        // path), or the DONE + IO_RESP_INVALID escape hatch on a malformed
        // beat. Reads and atomics must respond asynchronously (an
        // auto-inserted IoV2BeatAdapter converts inline DONEs for them).
        vp_assert(is_pure_write, &this->trace,
            "IoV2Beat master must not surface IO_REQ_DONE on reads/atomics\n");
        vp_assert(log_last || beat->get_resp_status() == vp::IO_RESP_INVALID,
            &this->trace,
            "inline DONE on a non-last write beat must carry IO_RESP_INVALID\n");

        out->log_access(original_addr, log_size, log_is_write, log_first, log_last);
        InputPort::Queue &queue = in->queue[slot.channel];
        queue.pending.pop_front();
        in->pending_bytes -= log_size;
        if (queue.pending.empty()) queue.set_head_cycle(INT64_MAX);
        if (log_first && out->counts)
        {
            out->nb_pending[slot.channel]++;
            out->nb_pending_dir[slot.is_write]++;
            slot.counted_on_output = true;
        }

        if (beat->get_resp_status() == vp::IO_RESP_INVALID)
        {
            slot.status = vp::IO_RESP_INVALID;
        }
        slot.total_bytes += log_size;
        this->release_write_lock(out, slot_idx, log_first, log_last, is_pure_write);

        if (log_last)
        {
            // Inline burst ack: DONE keeps ownership with the caller, so the
            // router owns the beat — release it and synthesize the upstream
            // ack as a dedicated data-less request (the beat's pool promises
            // its payload buffer to the next user, so it is not reused),
            // delivered through the response FSM so it honours the
            // per-(input, channel) response pacing and lands at
            // now + full_latency, like a downstream-produced ack would.
            int64_t lat = beat->get_full_latency();
            vp::IoReq *ack = vp::io_v2_write_ack(beat);
            ack->set_addr(slot.base_addr);
            ack->set_size(slot.total_bytes);
            ack->burst_id = slot.original_burst_id;
            ack->set_resp_status(slot.status);
            this->synth_acks.push_back(SynthAck{ack, slot_idx,
                this->clock.get_cycles() + std::max((int64_t)1, lat)});
            this->schedule_resp_fsm();
        }
        else
        {
            // Escape hatch on a mid-burst beat: the burst continues and its
            // ack will carry IO_RESP_INVALID. The router owns the rejected
            // beat — release it.
            beat->free();
        }
        // The FIFO advanced either way — report GRANTED to the arbitration
        // caller (DONE never leaks upstream of the router).
        return vp::IO_REQ_GRANTED;
    }

    if (st == vp::IO_REQ_GRANTED)
    {
        // Accepted: log the access now (once), at the master-side address.
        // Use the snapshots — a granted pure write beat now belongs to the
        // downstream consumer and may already be freed.
        out->log_access(original_addr, log_size, log_is_write, log_first, log_last);
        InputPort::Queue &queue = in->queue[slot.channel];
        queue.pending.pop_front();
        // Mirror the directional accounting from req_muxed.
        in->pending_bytes -= log_is_write ? log_size : 0;
        in->pending_reads -= log_is_write ? 0 : 1;
        if (queue.pending.empty()) queue.set_head_cycle(INT64_MAX);
        // The downstream took a new transaction: one of its outstanding slots
        // is held until the burst completes (free_burst_slot gives it back).
        if (log_first && out->counts)
        {
            out->nb_pending[slot.channel]++;
            out->nb_pending_dir[slot.is_write]++;
            slot.counted_on_output = true;
        }
        if (is_pure_write)
        {
            slot.total_bytes += log_size;
        }
        this->release_write_lock(out, slot_idx, log_first, log_last, is_pure_write);
        // Slot stays alive until the burst ack (write) / is_last response
        // (read) fires in the resp handler.
    }
    else // IO_REQ_DENIED
    {
        // Roll back the forward: beat stays at head of FIFO with original
        // addr/burst_id so it can be re-issued verbatim. The caller stalls the
        // output until retry().
        beat->set_addr(original_addr);
        beat->burst_id = original_burst_id;
        if (!is_pure_write)
        {
            slot.pending_master_is_last.pop_back();
        }
    }

    return st;
}


//
// Forward path
//

vp::IoReqStatus RouterBeat::req_muxed(vp::Block *__this, vp::IoReq *req, int port)
{
    RouterBeat *_this = (RouterBeat *)__this;
    InputPort *in = _this->inputs[port];
    uint64_t size = req->get_size();
    bool is_write = req->get_is_write();
    int64_t now = _this->clock.get_cycles();

    _this->trace.msg(vp::Trace::LEVEL_DEBUG,
        "Beat arrived (input: %d, addr: 0x%lx, size: %lu, write: %d, burst_id: %ld, first: %d, last: %d)\n",
        port, req->get_addr(), size, is_write ? 1 : 0,
        (long)req->burst_id, req->is_first ? 1 : 0, req->is_last ? 1 : 0);

    if (vp::io_v2_is_write_addr(req))
    {
        return _this->accept_write_addr(in, req);
    }

    // ar_handshake: the master re-sends the read it holds, queued here. It is
    // granted when the router retried it to take it, else it stays held.
    if (in->presented != nullptr && req == in->presented)
    {
        if (!in->presented_go) return vp::IO_REQ_DENIED;
        in->presented = nullptr;
        in->presented_go = false;
        return vp::IO_REQ_GRANTED;
    }
    // A master holds one read at a time: another one waits for the retry
    bool held_read = in->ar_handshake && !is_write && req->is_first && req->is_last;
    if (held_read && in->presented != nullptr)
    {
        in->denied_upstream = true;
        return vp::IO_REQ_DENIED;
    }

    // Size check is direction-asymmetric: a write beat fits in `width`, but a
    // read request carries the full burst size and may exceed `width` — the
    // response is then chunked into beats by the downstream adapter.
    if (is_write && size > (uint64_t)_this->cfg.width)
    {
        _this->stat_errors++;
        req->set_resp_status(vp::IO_RESP_INVALID);
        return vp::IO_REQ_DONE;
    }

    // Protocol checks. Multiple bursts may coexist on the same input, just
    // like multiple outstanding AXI ARs / AWs. The only constraint is that
    // continuation beats of a multi-beat burst must follow its is_first beat
    // without another multi-beat burst interleaving — that's tracked via
    // active_multi_beat_slot.
    if (!req->is_first && in->active_multi_beat_slot == nullptr)
    {
        // Continuation beat without a started multi-beat burst.
        _this->stat_errors++;
        req->set_resp_status(vp::IO_RESP_INVALID);
        return vp::IO_REQ_DONE;
    }

    // FIFO overflow check (before slot allocation — we don't want to consume a
    // slot and then fail on FIFO). Only write beats consume FIFO bytes: their
    // payload sits in the queue until the fsm forwards it. Read reqs carry
    // only the descriptor (the data streams back later as response beats), so
    // their `size` field (the full burst length) MUST NOT be charged against
    // the input FIFO — otherwise a 4 KB read against a width=32 router would
    // always exceed the default cap and deadlock.
    uint64_t fifo_cost = is_write ? size : 0;
    if (in->pending_bytes + fifo_cost > _this->cfg.max_input_pending_size)
    {
        in->denied_upstream = true;
        return vp::IO_REQ_DENIED;
    }
    // Read addresses waiting for their output: an input of a crossbar with no
    // address buffer holds its master off instead of queueing them
    if (!is_write && _this->cfg.max_input_pending_reads > 0
        && in->pending_reads >= _this->cfg.max_input_pending_reads)
    {
        in->denied_upstream = true;
        return vp::IO_REQ_DENIED;
    }

    // Determine the slot this beat belongs to.
    BurstEntry *slot_idx;
    if (req->is_first)
    {
        // New burst: deny up front if this input is already at its per-input
        // outstanding budget. Each input has its own budget, so a busy input
        // can't consume the slots another input needs.
        if (_this->max_pending_per_input > 0 &&
            in->nb_outstanding_bursts[_this->channel_of(is_write)] >=
                _this->max_pending_per_input)
        {
            in->denied_upstream = true;
            return vp::IO_REQ_DENIED;
        }
        // Allocate a fresh slot. If the table is full, deny the beat; we'll wake
        // the master when a slot frees.
        slot_idx = _this->alloc_burst_slot();
        if (slot_idx == nullptr)
        {
            in->denied_upstream = true;
            return vp::IO_REQ_DENIED;
        }
        in->nb_outstanding_bursts[_this->channel_of(is_write)]++;
        // The burst's address was sent ahead: it now counts as outstanding
        if (is_write && in->write_addrs_ahead > 0)
        {
            in->write_addrs_ahead--;
        }
        BurstEntry &slot = (*slot_idx);
        slot.input = in;
        slot.output_id = -1;                          // decoded later by fsm
        slot.channel = _this->channel_of(is_write);
        slot.is_write = is_write;
        slot.original_burst_id = req->burst_id;
        slot.base_addr = req->get_addr();
        slot.total_bytes = 0;
        slot.status = vp::IO_RESP_OK;

        // Lock the input only while a multi-beat burst is mid-stream so its
        // continuation beats can find their slot. Single-beat bursts
        // (is_first=is_last=true) don't need any locking — multiple of them
        // can pipeline freely on the same input alongside one open
        // multi-beat burst. Reads and writes are symmetric here: io_v2 lets a
        // master spread a multi-beat read across N reqs the same way as a
        // multi-beat write.
        if (!req->is_last)
        {
            in->active_multi_beat_slot = slot_idx;
        }
    }
    else
    {
        // Continuation beat of the in-progress multi-beat burst on this input.
        slot_idx = in->active_multi_beat_slot;
        if (req->is_last)
        {
            // Last beat of the multi-beat burst — the input is free to start
            // another multi-beat burst as soon as this one is queued.
            in->active_multi_beat_slot = nullptr;
        }
    }

    if (is_write) { _this->stat_writes++; _this->stat_bytes_written += size; }
    else          { _this->stat_reads++;  _this->stat_bytes_read    += size; }

    InputPort::Queue &queue = in->queue[(*slot_idx).channel];
    bool was_empty = queue.pending.empty();
    queue.pending.push_back(InputPort::PendingBeat{req, slot_idx});
    in->pending_bytes += fifo_cost;
    in->pending_reads += is_write ? 0 : 1;
    if (was_empty)
    {
        // Combinational mode: a beat arriving during or after the election of
        // its cycle is taken as arriving in the next cycle, so that it is not
        // granted by a second election in the same cycle.
        bool late = _this->cfg.combinational &&
            (_this->in_election || _this->election_cycle == now);
#ifdef VP_ASSERT_ACTIVE
        // Outside a retry we sent, a beat arriving after the election was
        // issued in this cycle by an input which then misses it: it must
        // issue before, e.g. from the next cycle if it waited for something
        // freed in this one.
        _this->traces.assert(!late || _this->in_election || _this->in_wake,
            "input %d issued a beat after the election of its cycle (addr: 0x%lx)\n",
            port, req->get_addr());
#endif
        queue.set_head_cycle(late ? now + 1 : now);
    }

    _this->schedule_fsm(true);
    if (held_read)
    {
        // Queued for the election, but the master keeps it until it goes
        in->presented = req;
        return vp::IO_REQ_DENIED;
    }
    return vp::IO_REQ_GRANTED;
}

void RouterBeat::take_presented(InputPort *in, vp::IoReq *beat)
{
    if (in->presented != beat) return;
    in->presented_go = true;
    in->itf.retry(vp::IO_RETRY_READ);
    if (in->presented != nullptr)
    {
        this->trace.fatal("input %d did not re-send its read inside retry() (addr: 0x%lx)\n",
            in->id, beat->get_addr());
    }
}

bool RouterBeat::is_candidate(InputPort *in, OutputPort *out, int ch, int64_t now,
    bool ignore_lock, bool blocked_too)
{
    InputPort::Queue &queue = in->queue[ch];
    if (queue.pending.empty()) return false;
    if (!this->cfg.combinational)
    {
        if (queue.head_cycle.get() >= now) return false;
    }
    else
    {
        if (queue.head_cycle_now > now) return false;
    }

    InputPort::PendingBeat head = queue.pending.front();
    vp::IoReq *beat = head.req;
    BurstEntry &slot = (*head.slot_idx);

    int output_id = slot.output_id;
    if (output_id == -1)
    {
        // Not decoded yet (the FSM has not reached this input): same decoding,
        // a beat that is going to be answered with an error wants no output.
        vp::MappingTreeEntry *mapping = this->mapping_tree.get(
            beat->get_addr(), beat->get_size(), beat->get_is_write());
        bool straddles = mapping && mapping->size != 0 &&
            beat->get_addr() + beat->get_size() > mapping->base + mapping->size;
        if (!mapping || mapping->id == this->error_id || straddles ||
            !this->entries[mapping->id]->bus.is_bound())
        {
            return false;
        }
        output_id = mapping->id;
    }
    if (this->entries[output_id] != out) return false;

    if (!ignore_lock && out->elected_input[ch] != nullptr && out->elected_input[ch] != in)
        return false;
    if (beat->is_first && this->out_full(out, ch, now)) return false;
    if (this->write_addr_pending(in, beat, slot)) return false;
    bool taken = this->write_addr_taken(in, beat, slot);
    if (beat->is_first && !taken && !blocked_too && this->single_id_blocked(in, out, ch))
        return false;
    if (beat->is_first && !taken && this->single_id_held(in, out, ch)) return false;
    // Without lock-in, a request the output cannot take in its direction is
    // not elected
    if (beat->is_first && !this->cfg.lock_in &&
        this->dir_blocked(out, (*head.slot_idx).is_write)) return false;
    return true;
}

int RouterBeat::rr_tree_winner(OutputPort *out, int ch, int64_t now, std::vector<bool> &req)
{
    int n = (int)this->inputs.size();
    req.assign(n, false);
    bool any = false;
    for (int j = 0; j < n; j++)
    {
        req[j] = this->is_candidate(this->inputs[j], out, ch, now);
        any |= req[j];
    }
    if (!any) return -1;
    // Locked in: the input keeps the output while it can still go
    int locked = out->locked_input[ch];
    if (locked >= 0 && req[locked]) return locked;
    out->locked_input[ch] = -1;
    // Down the tree from the root: the right half when the left one has no
    // request, or both have and the pointer bit of the level is set
    int nb_levels = 0;
    while ((1 << nb_levels) < n) nb_levels++;
    auto any_in = [&](int lo, int hi) {
        for (int j = lo; j < hi && j < n; j++) if (req[j]) return true;
        return false;
    };
    int lo = 0;
    for (int bit = nb_levels - 1; bit >= 0; bit--)
    {
        int half = 1 << bit;
        bool left = any_in(lo, lo + half);
        bool right = any_in(lo + half, lo + 2 * half);
        if (!left || (right && ((out->rr_q[ch] >> bit) & 1))) lo += half;
    }
    return lo;
}

// The PULP axi_node arbitration tree (axi_ArbitrationTree): a binary tree of
// fan-in primitives over the leaves, padded to a power of two, steered by a
// counter of the grants which wraps at the number of leaves. Each node takes
// its side with requests, and when both have some, the right one if the bit
// of the counter for its stage is set, the root using bit 0. Unlike a round
// robin, the counter moves whoever is granted: with 3 leaves, leaf 0 against
// leaf 1 wins 2 grants out of 3.
int RouterBeat::axi_node_winner(OutputPort *out, int ch, int64_t now)
{
    int n = (int)this->inputs.size();
    int nb_leaves = this->axi_nb_leaves;
    // The input asking for each leaf (the first one when several share it)
    std::vector<int> leaf_input(nb_leaves, -1);
    bool any = false;
    for (int j = 0; j < n; j++)
    {
        int leaf = this->axi_leaf[j];
        if (leaf_input[leaf] == -1 && this->is_candidate(this->inputs[j], out, ch, now))
        {
            leaf_input[leaf] = j;
            any = true;
        }
    }
    if (!any) return -1;
    int nb_stages = 0;
    while ((1 << nb_stages) < nb_leaves) nb_stages++;
    auto any_in = [&](int lo, int hi) {
        for (int j = lo; j < hi && j < nb_leaves; j++) if (leaf_input[j] != -1) return true;
        return false;
    };
    int lo = 0;
    for (int stage = 0; stage < nb_stages; stage++)
    {
        int half = 1 << (nb_stages - stage - 1);
        bool left = any_in(lo, lo + half);
        bool right = any_in(lo + half, lo + 2 * half);
        if (!left || (right && ((out->axi_cnt[ch] >> stage) & 1))) lo += half;
    }
    return leaf_input[lo];
}

bool RouterBeat::reelects(InputPort *in, int ch)
{
    if (this->axi_nb_leaves == 0 || this->cfg.axi_id_ordering || this->cfg.shared_rw_channel
        || in->queue[ch].pending.empty())
    {
        return false;
    }
    vp::IoReq *beat = in->queue[ch].pending.front().req;
    return !beat->get_is_write() && beat->is_first && beat->is_last;
}

int RouterBeat::input_index(InputPort *in)
{
    for (int j = 0; j < (int)this->inputs.size(); j++)
    {
        if (this->inputs[j] == in) return j;
    }
    return -1;
}

// Take the write addresses waiting for this output, as an AXI node does while
// the data of an earlier burst is still going through: it grants the address
// of the next bursts, round-robin, up to the depth of its write-data routing
// FIFO, and their data then follows in that order. An input which is sending
// a burst is taken to have the address of its next one out already (a DMA
// issues them ahead of the data), so that a burst arriving meanwhile from
// another input goes behind it when the FIFO had room for it.
void RouterBeat::update_write_order(OutputPort *out, int64_t now)
{
    int ch = this->channel_of(true);
    int n = (int)this->inputs.size();
    auto &order = out->write_order;

    // The input a virtual entry stood for sends nothing more
    while (!order.empty() && order.front().virt &&
        !this->is_candidate(this->inputs[order.front().input], out, ch, now, true))
    {
        order.pop_front();
    }

    while ((int)order.size() < this->cfg.write_order_depth)
    {
        int granted = -1;
        bool virt = false;
        int best = -1;
        for (int j = 0; j < n; j++)
        {
            int rank = this->rr_rank(out, ch, j);
            if (granted != -1 && rank >= best) continue;
            bool waiting = false;
            for (auto &entry : order)
            {
                waiting |= entry.input == j && !entry.started;
            }
            if (waiting) continue;

            InputPort *in = this->inputs[j];
            if (this->is_candidate(in, out, ch, now, true) &&
                in->queue[ch].pending.front().req->is_first)
            {
                granted = j;
                virt = false;
                best = rank;
            }
            else if (!order.empty() && order.front().input == j && order.front().started)
            {
                granted = j;
                virt = true;
                best = rank;
            }
        }
        if (granted == -1) break;
        order.push_back({granted, false, virt});
        this->rr_grant(out, ch, granted);
    }
}

vp::IoReqStatus RouterBeat::accept_write_addr(InputPort *in, vp::IoReq *req)
{
    // The router keeps no pointer to the request, which stays its master's:
    // only the address is needed, to elect it on its output (AW channel).
    // It is not forwarded: the outputs see the burst from its first beat.
    // An accepted address is an outstanding write burst of the input: over
    // the input's budget, it is denied and the master retried when a burst
    // of the input completes.
    int ch = this->channel_of(true);
    if (this->max_pending_per_input > 0 &&
        in->nb_outstanding_bursts[ch] + in->write_addrs_ahead >= this->max_pending_per_input)
    {
        this->trace.msg(vp::Trace::LEVEL_TRACE,
            "Write address denied, input at its burst budget (input: %d, addr: 0x%lx)\n",
            in->id, req->get_addr());
        in->denied_upstream = true;
        return vp::IO_REQ_DENIED;
    }
    this->trace.msg(vp::Trace::LEVEL_TRACE,
        "Write address ahead (input: %d, addr: 0x%lx, size: %lu, burst_id: %ld)\n",
        in->id, req->get_addr(), req->get_size(), (long)req->burst_id);
    in->uses_write_addr = true;
    in->write_addrs.push_back(req->get_addr());
    in->write_addrs_ahead++;
    this->write_addrs_used = true;
    this->schedule_fsm(true);
    return vp::IO_REQ_GRANTED;
}

OutputPort *RouterBeat::write_addr_output(InputPort *in)
{
    if (in->write_addrs.empty()) return nullptr;
    vp::MappingTreeEntry *mapping = this->mapping_tree.get(in->write_addrs.front(), 1, true);
    if (!mapping || mapping->id == this->error_id || !this->entries[mapping->id]->bus.is_bound())
    {
        return nullptr;
    }
    return this->entries[mapping->id];
}

// The write addresses given ahead of their data are taken in order, one per
// cycle and output (its AW channel). With single_id_outputs, an address takes
// the ID of the output for its burst as the burst's first beat would: it waits
// while another input has bursts in flight there, keeping the output when it
// is elected (lock-in), and from then on the bursts of the other inputs wait
// for it. An address going nowhere is dropped: its burst gets the error
// answer of its first beat, which is decoded before anything else.
void RouterBeat::take_write_addrs(std::vector<bool> &aw_used, int64_t now)
{
    int ch = this->channel_of(true);
    for (int i = 0; i < (int)this->inputs.size(); i++)
    {
        InputPort *in = this->inputs[i];
        if (in->write_addrs.empty()) continue;
        OutputPort *out = this->write_addr_output(in);
        if (out == nullptr)
        {
            // Its first beat takes the error path, which does not look at it
            in->write_addrs.pop_front();
            continue;
        }
        if (aw_used[out->id]) continue;
        if (this->single_id_held(in, out, ch)) continue;
        if (this->single_id_blocked(in, out, ch))
        {
            this->fair_lock_update(out, ch, in, now);
            if (out->single_id_waiting[ch] == nullptr && this->wins_election(i, out, ch, now,
                true))
            {
                // The slots requesting before it holds the output
                this->fair_lock(out, ch, in, now);
                out->single_id_waiting[ch] = in;
            }
            continue;
        }
        aw_used[out->id] = true;
        this->trace.msg(vp::Trace::LEVEL_TRACE, "Write address taken (input: %d, addr: 0x%lx)\n",
            i, in->write_addrs.front());
        in->write_addrs.pop_front();
        in->write_addrs_taken++;
        if (this->cfg.single_id_outputs)
        {
            out->single_id_input[ch] = in;
            out->single_id_initiator[ch] = nullptr;
            out->single_id_count[ch]++;
            if (out->single_id_waiting[ch] == in) out->single_id_waiting[ch] = nullptr;
        }
        this->rr_grant(out, ch, i);
    }
}

int RouterBeat::rr_rank(OutputPort *out, int ch, int i)
{
    int slot = this->arb_slot[i];
    int size = this->arb_slot_size[slot];
    if (this->cfg.arb_fair_tree)
    {
        // Each node of the binary tree of the slots takes its right child
        // when the bit of the pointer for its level is set (and it requests),
        // its left one otherwise: the order is the slot XOR the pointer. The
        // same within the slot, for the tree of the mux merging its inputs.
        return (slot ^ out->rr_next[ch]) * (int)this->inputs.size() +
            (this->arb_member[i] ^ out->rr_inner[ch][slot]);
    }
    int rank = (slot - out->rr_next[ch] + this->arb_nb_slots) % this->arb_nb_slots;
    return rank * (int)this->inputs.size() +
        (this->arb_member[i] - out->rr_inner[ch][slot] + size) % size;
}

uint64_t RouterBeat::requesting_inputs(OutputPort *out, int ch, int64_t now)
{
    uint64_t inputs = 0;
    for (int j = 0; j < (int)this->inputs.size(); j++)
    {
        InputPort *in = this->inputs[j];
        // The burst holding the channel for its beats does not stop the
        // others from requesting the address channel
        if (this->is_candidate(in, out, ch, now, true, true) ||
            (ch == this->channel_of(true) && this->write_addr_output(in) == out &&
             !this->single_id_held(in, out, ch)))
        {
            inputs |= (uint64_t)1 << j;
        }
    }
    return inputs;
}

void RouterBeat::fair_lock(OutputPort *out, int ch, InputPort *in, int64_t now)
{
    if (!this->cfg.arb_fair_tree) return;
    out->fair_lock_input[ch] = in;
    out->fair_lock_inputs[ch] = this->requesting_inputs(out, ch, now) |
        ((uint64_t)1 << this->input_index(in));
    // Elected in the cycle of a grant, the RTL arbiter is not locked yet: it
    // locks the next cycle (its output valid, not ready) and registers the
    // requests of that cycle
    out->fair_lock_refresh[ch] = out->fair_grant_cycle[ch] == now ? now + 1 : -1;
}

void RouterBeat::fair_lock_update(OutputPort *out, int ch, InputPort *in, int64_t now)
{
    if (out->fair_lock_input[ch] != in || out->fair_lock_refresh[ch] != now) return;
    out->fair_lock_refresh[ch] = -1;
    // The others are not candidates while an input holds the output: look at
    // them as if it did not
    InputPort *held = out->single_id_waiting[ch];
    out->single_id_waiting[ch] = nullptr;
    out->fair_lock_inputs[ch] = this->requesting_inputs(out, ch, now) |
        ((uint64_t)1 << this->input_index(in));
    out->single_id_waiting[ch] = held;
}

// The first one after `cur` in `set` (bit k for k), else the lowest one, as
// the RTL rr_arb_tree with FairArb moves its pointer; `cur` if the set is empty
static int fair_next(uint64_t set, int cur, int n)
{
    for (int k = cur + 1; k < n; k++)
    {
        if (set & ((uint64_t)1 << k)) return k;
    }
    for (int k = 0; k <= cur && k < n; k++)
    {
        if (set & ((uint64_t)1 << k)) return k;
    }
    return cur;
}

void RouterBeat::rr_grant(OutputPort *out, int ch, int i)
{
    int slot = this->arb_slot[i];
    if (this->cfg.arb_fair_tree)
    {
        // The pointers go to the first requesting slot after them, and within
        // the slot to its first requesting input after it: the inputs
        // requesting now, or, for an input the output kept while blocked
        // (lock-in), those requesting when it was elected. An input granted
        // alone, or elected alone while blocked, keeps the priority.
        uint64_t inputs;
        if (out->fair_lock_input[ch] == this->inputs[i])
        {
            inputs = out->fair_lock_inputs[ch];
        }
        else
        {
            inputs = this->requesting_inputs(out, ch, this->clock.get_cycles()) |
                ((uint64_t)1 << i);
        }
        out->fair_lock_input[ch] = nullptr;
        out->fair_lock_refresh[ch] = -1;
        out->fair_grant_cycle[ch] = this->clock.get_cycles();
        uint64_t slots = 0, members = 0;
        for (int j = 0; j < (int)this->inputs.size(); j++)
        {
            if (!(inputs & ((uint64_t)1 << j))) continue;
            slots |= (uint64_t)1 << this->arb_slot[j];
            if (this->arb_slot[j] == slot) members |= (uint64_t)1 << this->arb_member[j];
        }
        int cur = out->rr_next[ch];
        out->rr_next[ch] = fair_next(slots, cur, this->arb_nb_slots);
        out->rr_inner[ch][slot] = fair_next(members, out->rr_inner[ch][slot],
            this->arb_slot_size[slot]);
        this->trace.msg(vp::Trace::LEVEL_DEBUG, "Fair grant (input: %d, channel: %d, inputs: "
            "0x%lx, pointer: %d -> %d, inner: %d)\n", i, ch, inputs, cur, out->rr_next[ch],
            out->rr_inner[ch][slot]);
        return;
    }
    out->rr_next[ch] = (slot + 1) % this->arb_nb_slots;
    out->rr_inner[ch][slot] = (this->arb_member[i] + 1) % this->arb_slot_size[slot];
}

bool RouterBeat::wins_election(int input_idx, OutputPort *out, int ch, int64_t now,
    bool for_id)
{
    int n = (int)this->inputs.size();
    int rank = this->rr_rank(out, ch, input_idx);
    for (int j = 0; j < n; j++)
    {
        if (j == input_idx) continue;
        // With single_id_outputs, the inputs another ID blocks request the
        // mux in front of the ID remapper too (the AR or AW mux): one of them
        // elected keeps the output until it goes (lock-in). The data beats of
        // a burst whose address went ahead are not on that mux.
        if (this->rr_rank(out, ch, j) < rank &&
            (this->is_candidate(this->inputs[j], out, ch, now, false,
                for_id && this->cfg.single_id_outputs) ||
             (ch == this->channel_of(true) && this->write_addr_output(this->inputs[j]) == out &&
              !this->single_id_blocked(this->inputs[j], out, ch) &&
              !this->single_id_held(this->inputs[j], out, ch))))
        {
            return false;
        }
    }
    return true;
}

void RouterBeat::fsm_handler(vp::Block *__this, vp::ClockEvent *event)
{
    RouterBeat *_this = (RouterBeat *)__this;
    int64_t now = _this->clock.get_cycles();
    int n = (int)_this->inputs.size();

    _this->in_election = true;
    _this->election_cycle = now;

    // Per-(output, channel) "already used this cycle" tracker. With
    // shared_rw_channel=false an output can carry one R beat AND one W beat
    // per cycle (entries [0] and [1]); with shared_rw_channel=true only [0]
    // is touched for both directions.
    std::vector<std::array<bool, NB_CHANNELS>> output_used(
        _this->entries.size(), {false, false});

    bool write_order = _this->cfg.write_order_depth > 0 && !_this->cfg.shared_rw_channel;
    if (write_order)
    {
        for (OutputPort *out : _this->entries)
        {
            _this->update_write_order(out, now);
        }
    }

    for (int iq = 0; iq < n * NB_CHANNELS; iq++)
    {
        // The head of each channel of each input
        int i = iq / NB_CHANNELS;
        InputPort *in = _this->inputs[i];
        InputPort::Queue &queue = in->queue[iq % NB_CHANNELS];
        if (queue.pending.empty()) continue;

        InputPort::PendingBeat head = queue.pending.front();
        vp::IoReq *beat = head.req;

        // ClockedSignal gate: head must have been committed to a prior cycle.
        // Combinational mode: a beat may go in the cycle it arrived.
        if (!_this->cfg.combinational)
        {
            if (queue.head_cycle.get() >= now) continue;
        }
        else
        {
            if (queue.head_cycle_now > now) continue;
        }
        BurstEntry *slot_idx = head.slot_idx;
        BurstEntry &slot = (*slot_idx);

        // First time the fsm sees this burst: decode the mapping.
        if (slot.output_id == -1)
        {
            vp::MappingTreeEntry *mapping = _this->mapping_tree.get(
                beat->get_addr(), beat->get_size(), beat->get_is_write());
            bool straddles = mapping && mapping->size != 0 &&
                beat->get_addr() + beat->get_size() > mapping->base + mapping->size;

            if (!mapping || mapping->id == _this->error_id || straddles ||
                !_this->entries[mapping->id]->bus.is_bound())
            {
                _this->stat_errors++;
                _this->take_presented(in, beat);
                bool err_is_pure_write = beat->get_opcode() == vp::WRITE;
                bool err_is_last = beat->is_last;
                uint64_t err_size = beat->get_size();
                queue.pending.pop_front();
                // Mirror the directional accounting from req_muxed.
                in->pending_reads -= beat->get_is_write() ? 0 : 1;
                in->pending_bytes -= beat->get_is_write() ? err_size : 0;
                if (queue.pending.empty()) queue.set_head_cycle(INT64_MAX);

                if (!err_is_pure_write)
                {
                    // Reads / atomics: round-trip the master's request as a
                    // single INVALID response, as before.
                    beat->set_resp_status(vp::IO_RESP_INVALID);
                    // Free the burst (it never actually got routed).
                    _this->free_burst_slot(slot_idx);
                    // If this beat opened a multi-beat burst that's now
                    // dead, also clear the input's in-progress tracker so a
                    // future multi-beat burst can start.
                    if (in->active_multi_beat_slot == slot_idx)
                    {
                        in->active_multi_beat_slot = nullptr;
                    }
                    in->itf.resp(beat);
                }
                else
                {
                    // Pure write beat: consume it (the router owns granted
                    // beats), latch the error, and complete the burst with
                    // an INVALID ack once its last beat has been consumed.
                    // The slot stays alive (output_id remains -1) so the
                    // burst's remaining beats drain through this same path.
                    slot.status = vp::IO_RESP_INVALID;
                    slot.total_bytes += err_size;
                    if (err_is_last)
                    {
                        // The ack is a dedicated data-less request; the
                        // consumed beat goes back to its own pool
                        vp::IoReq *ack = vp::io_v2_write_ack(beat);
                        ack->set_addr(slot.base_addr);
                        ack->set_size(slot.total_bytes);
                        ack->burst_id = slot.original_burst_id;
                        ack->set_resp_status(vp::IO_RESP_INVALID);
                        _this->synth_acks.push_back(SynthAck{ack, slot_idx,
                            now + 1});
                        _this->schedule_resp_fsm();
                    }
                    else
                    {
                        beat->free();
                    }
                }
                _this->wake_denied_masters();
                continue;
            }
            slot.output_id = mapping->id;
        }

        OutputPort *out = _this->entries[slot.output_id];
        int ch = slot.channel;

        // Write addresses ahead: the address of the burst is not taken yet
        if (_this->write_addr_pending(in, beat, slot)) continue;
        // Write addresses ahead: its address was taken, with the ID
        bool addr_taken = _this->write_addr_taken(in, beat, slot);
        // These come before the checks of the channel the data beats lock: the
        // address of a burst is elected on its own channel (AW), while the
        // beats of another burst are going.
        // Another input elected while blocked holds the output
        if (beat->is_first && !addr_taken && _this->single_id_held(in, out, ch)) continue;
        // Another input's bursts are in flight on the output: wait for them.
        // Elected anyway, the input holds the output until they are done, as
        // the RTL AXI mux keeps its elected request in front of the ID
        // remapper: the other inputs only finish the bursts they have in flight
        if (beat->is_first && !addr_taken && _this->single_id_blocked(in, out, ch))
        {
            _this->fair_lock_update(out, ch, in, now);
            if (out->single_id_waiting[ch] == nullptr && !_this->cfg.rr_arb_tree &&
                _this->axi_nb_leaves == 0 && !(write_order && ch == _this->channel_of(true)) &&
                _this->wins_election(i, out, ch, now, true))
            {
                _this->trace.msg(vp::Trace::LEVEL_TRACE, "Elected while the output is held by "
                    "another ID (input: %d, output: %d, addr: 0x%lx)\n", i, out->id,
                    beat->get_addr());
                // The slots requesting before it holds the output
                _this->fair_lock(out, ch, in, now);
                out->single_id_waiting[ch] = in;
            }
            continue;
        }

        if (out->stalled[ch]) continue;
        if (out->elected_input[ch] != nullptr && out->elected_input[ch] != in) continue;
        if (output_used[slot.output_id][ch]) continue;
        // The downstream has no room for another transaction on this channel:
        // nobody opens a burst on it until one completes (resp path schedules
        // the FSM again). Continuation beats of an already-counted burst pass.
        if (beat->is_first && _this->out_full(out, ch, now)) continue;
        // Same ID to another output: wait for the bursts in flight
        if (beat->is_first && _this->cfg.axi_id_ordering && in->id_count[ch] > 0 &&
            in->id_output[ch] != slot.output_id) continue;
        bool ordered = write_order && ch == _this->channel_of(true);
        bool axi_arb = _this->axi_nb_leaves > 0 && !ordered;
        if (axi_arb && _this->axi_node_winner(out, ch, now) != i) continue;
        std::vector<bool> rr_req;
        if (_this->cfg.rr_arb_tree && !ordered)
        {
            if (_this->rr_tree_winner(out, ch, now, rr_req) != i) continue;
            if (beat->is_first && _this->dir_blocked(out, slot.is_write))
            {
                // Elected but the output cannot take it in its direction: with
                // lock-in, it keeps the output until it can go
                if (_this->cfg.lock_in) out->locked_input[ch] = i;
                continue;
            }
        }
        else if (!ordered && beat->is_first && _this->dir_blocked(out, slot.is_write))
        {
            continue;
        }
        if (ordered)
        {
            // The write addresses were taken in an order: only the first one
            // sends its data.
            if (out->write_order.empty() || out->write_order.front().input != i) continue;
        }
        // Several inputs want this channel: the round-robin elects one.
        else if (!_this->cfg.rr_arb_tree && !axi_arb &&
            !_this->wins_election(i, out, ch, now, beat->is_first && !addr_taken)) continue;
        bool opens_burst = beat->is_first && !ordered;

        // Lock the output channel to this input for the beats of a burst, so
        // another input's beats cannot interleave with them: the W channel of
        // a write burst, and the exotic multi-request form of a read burst. A
        // read carried by a single data-less request takes no lock: its
        // response beats are correlated by burst, and holding the output until
        // they returned would serialise every input's reads behind it (an AXI
        // AR channel arbitrates per transaction; what the downstream accepts is
        // the mapping's max_pending_bursts). With shared_rw_channel the single
        // channel is a bus (OBI-like) and every burst locks it.
        if (beat->is_first &&
            (beat->get_is_write() || !beat->is_last || _this->cfg.shared_rw_channel))
        {
            out->elected_input[ch] = in;
            out->elected_slot[ch] = slot_idx;
        }

        // Forward the committed beat. On success mark the output-channel used
        // this cycle and wake any FIFO-denied masters; on DENIED stall the
        // output and remember this input so retry() can re-issue the beat
        // synchronously without re-arbitrating.
        if (beat->is_first && _this->cfg.axi_id_ordering)
        {
            in->id_output[ch] = slot.output_id;
            in->id_count[ch]++;
            slot.counted_on_id = true;
        }
        if (addr_taken)
        {
            // Counted on the ID when its address was taken
            in->write_addrs_taken--;
            slot.counted_on_single_id = _this->cfg.single_id_outputs;
        }
        else if (beat->is_first && _this->cfg.single_id_outputs)
        {
            out->single_id_input[ch] = in;
            out->single_id_initiator[ch] = in->id_by_initiator ? beat->initiator : nullptr;
            out->single_id_count[ch]++;
            slot.counted_on_single_id = true;
            if (out->single_id_waiting[ch] == in) out->single_id_waiting[ch] = nullptr;
        }
        if (beat->is_first)
        {
            _this->trace.msg(vp::Trace::LEVEL_TRACE, "Burst opens (input: %d, output: %d, "
                "addr: 0x%lx, size: %lu, write: %d)\n", i, out->id, beat->get_addr(),
                beat->get_size(), beat->get_is_write());
        }
        // ar_handshake: the read goes, the master has it accepted now
        _this->take_presented(in, beat);
        vp::IoReqStatus st = _this->forward_beat(in, out, slot_idx, beat);
        if (st == vp::IO_REQ_GRANTED)
        {
            output_used[slot.output_id][ch] = true;
            _this->wake_denied_masters();
        }
        else // IO_REQ_DENIED
        {
            out->stalled[ch] = true;
            out->stalled_input[ch] = in;
        }
        // The input got its transaction (a denied one is re-sent on the retry
        // without another election): the others go first next time.
        if (opens_burst)
        {
            // arb_fair_tree: the address of the burst got the turn when it
            // was taken (AW), its data does not go through the arbiter
            if (!(_this->cfg.arb_fair_tree && addr_taken)) _this->rr_grant(out, ch, i);
            if (axi_arb && st == vp::IO_REQ_GRANTED)
            {
                out->axi_cnt[ch] = (out->axi_cnt[ch] + 1) % _this->axi_nb_leaves;
            }
            if (_this->cfg.rr_arb_tree)
            {
                // rr_arb_tree: the pointer goes to the first requesting input
                // after it, or the lowest one
                out->locked_input[ch] = -1;
                int next = -1;
                for (int k = 1; k <= n && next == -1; k++)
                {
                    int j = (out->rr_q[ch] + k) % n;
                    if (j == i || rr_req[j]) next = j;
                }
                out->rr_q[ch] = next;
            }
        }
    }

    // The write addresses sent ahead, after the beats, so that a burst
    // arriving this cycle on another input competes with them
    if (_this->write_addrs_used)
    {
        std::vector<bool> aw_used(_this->entries.size(), false);
        _this->take_write_addrs(aw_used, now);
    }

    _this->in_election = false;

    bool any_pending = false;
    for (auto *in : _this->inputs)
    {
        if (!in->write_addrs.empty()) { any_pending = true; break; }
        for (InputPort::Queue &queue : in->queue)
        {
            if (!queue.pending.empty()) { any_pending = true; break; }
        }
        if (any_pending) break;
    }
    if (any_pending)
    {
        _this->schedule_fsm();
    }
}


//
// Response path
//
// The framework auto-inserts an IoV2BeatAdapter on the downstream side when
// the slave's signature is IoV2BigPacket. Either way, the resp() arriving here
// already carries per-response-beat is_first/is_last/data/size/status; only
// the master's per-forward is_last is reconstructed from the slot's pending
// FIFO (see BurstEntry::pending_master_is_last).
//

vp::IoRespAck RouterBeat::resp_muxed(vp::Block *__this, vp::IoReq *req, int port)
{
    RouterBeat *_this = (RouterBeat *)__this;
    OutputPort *self = _this->entries[port];

    // The forward path stashed slot_idx in req->burst_id. The downstream
    // adapter (when present) snapshots burst_id at schedule time and restores
    // it per beat, so this is robust across cascaded beat-aware routers.
    BurstEntry *slot_idx = (BurstEntry *)(intptr_t)req->burst_id;
    BurstEntry &slot = (*slot_idx);
    InputPort *in = slot.input;
    int ch = slot.channel;
    int64_t now = _this->clock.get_cycles();

    // Per-input response arbitration: a master's response channel accepts one
    // beat per cycle. If this input has already forwarded a beat on this channel
    // this cycle, back-pressure the downstream — return IO_RESP_DENIED so the
    // downstream holds the beat, and we re-send it from the response FSM on a
    // later cycle. We must do this *before* touching any burst state (pop, free,
    // log) so nothing is consumed for a beat that was not delivered.
    //
    // Only arbitrate outputs whose downstream actually supports the response
    // back-pressure handshake (registered a resp_retry handler): a clock bridge
    // or a legacy beat slave that does not would neither hold a denied beat nor
    // accept a resp_retry(). For those we forward the beat as-is (no per-cycle
    // arbitration), matching the pre-arbitration behaviour — still setting
    // resp_used_cycle below so any *supporting* sibling output is arbitrated
    // against it.
    //
    // Several outputs with a beat for the input are served in round robin, as
    // the RTL response arbiter does: a beat yields to a stalled one of an
    // output ahead of it, which the response FSM re-drives. Without this, the
    // first output to send in a cycle (one streaming from its own clock event)
    // would take the channel on every cycle and starve a stalled one.
    if ((in->resp_used_cycle[ch] == now || !in->held_resps[ch].empty()
         || _this->resp_yields(in, ch, self))
        && self->bus.is_resp_retry_bound())
    {
        self->resp_stalled[ch] = true;
        self->resp_stalled_in[ch] = in;
        _this->schedule_resp_fsm();
        return vp::IO_RESP_DENIED;
    }

    // Past the gate we are committed to consuming this beat from the
    // downstream, so do the burst bookkeeping now — before the forward —
    // exactly as the pre-arbitration code did. In particular the slot is freed
    // before resp() so a master that reentrantly issues a new request from its
    // resp callback can reuse it. The channel is only marked used once the
    // master has really taken the beat (below).

    // A pure write response is the burst's single data-less ack (AXI B
    // semantics): it completes the burst unconditionally. Reads and atomics
    // keep the per-response-beat accounting: is_last (from the adapter or a
    // native beat slave) tells us whether the current in-flight request's
    // response stream is complete, and the master's per-forward is_last
    // (slot.pending_master_is_last) whether the burst itself is done.
    bool is_write_ack = req->get_opcode() == vp::WRITE;
    bool burst_done;
    if (is_write_ack)
    {
        vp_assert(req->is_last, &_this->trace,
            "write burst ack must carry is_last\n");
        vp_assert(req->get_data() == nullptr, &_this->trace,
            "write burst ack must be data-less\n");
        burst_done = true;
    }
    else
    {
        bool resp_is_last_of_chunk = req->is_last;
        bool master_is_last;
        if (resp_is_last_of_chunk)
        {
            master_is_last = slot.pending_master_is_last.front();
            slot.pending_master_is_last.pop_front();
        }
        else
        {
            master_is_last = slot.pending_master_is_last.front();
        }
        burst_done = resp_is_last_of_chunk && master_is_last;
    }

    // Restore burst_id to the master's original (everything else — data,
    // size, is_first, is_last, status — is already the per-beat value the
    // upstream master expects).
    req->burst_id = slot.original_burst_id;
    // Merge any error latched on the forward path (escape-hatch rejected
    // beat) into the burst ack's status.
    if (is_write_ack && slot.status == vp::IO_RESP_INVALID)
    {
        req->set_resp_status(vp::IO_RESP_INVALID);
    }

    if (burst_done)
    {
        if (self->elected_slot[slot.channel] == slot_idx)
        {
            self->elected_input[slot.channel] = nullptr;
            self->elected_slot[slot.channel] = nullptr;
        }
        // The input's in-progress tracker (active_multi_beat_slot) was
        // already cleared by req_muxed at queue-time on the master's is_last
        // beat — the input could start a new multi-beat burst before this
        // response even came back, AXI-style. So nothing to clear here.
        _this->free_burst_slot(slot_idx);
    }

    // Reads only: writes don't get a per-beat response stream — they finish
    // inline on the forward. Reverse-translate addr back to master coord so
    // the resp/* trace lines up with req/* in the GUI.
    if (!req->get_is_write())
    {
        uint64_t master_addr =
            req->get_addr() - self->add_offset + self->remove_offset;
        self->log_resp(master_addr, req->get_size(),
                       req->is_first, req->is_last);
    }

    // A downstream which cannot be denied (no resp_retry handler) may deliver
    // while the master still holds an earlier beat: queue behind it to keep
    // the channel in order.
    vp::IoRespAck st;
    if (!in->held_resps[ch].empty())
    {
        st = vp::IO_RESP_DENIED;
    }
    else
    {
        st = in->itf.resp(req);
    }

    // The upstream master back-pressures its response channel (a width
    // adapter unpacking wide beats does): the bookkeeping is done and the
    // downstream is done with the beat, so hold it here and re-send it on the
    // master's resp_retry(), symmetrically to the gate case above.
    // The beat is taken from the output either way: its turn in the round robin
    // is used
    in->resp_rr_last[ch] = self->id;
    if (st == vp::IO_RESP_DENIED)
    {
        _this->trace.msg(vp::Trace::LEVEL_TRACE,
            "Upstream master denied a response beat, holding it (input: %d)\n", in->id);
        in->held_resps[ch].push_back(req);
        _this->schedule_resp_fsm();
    }
    else
    {
        in->resp_used_cycle[ch] = now;
    }
    (void)st;

    // No need to restore req->burst_id between beats: the downstream adapter
    // (or beat-aware slave) resets it from its per-beat snapshot before the
    // next resp() fires.

    if (burst_done)
    {
        _this->wake_denied_masters();
        _this->schedule_fsm();
    }

    return vp::IO_RESP_ACCEPTED;
}

void RouterBeat::resp_retry_in_muxed(vp::Block *__this, int port,
                                     vp::IoRetryChannel channel)
{
    RouterBeat *_this = (RouterBeat *)__this;
    InputPort *in = _this->inputs[port];
    int64_t now = _this->clock.get_cycles();

    // An upstream master signalled its response channel is ready again. First
    // re-send the beats we hold for it, in order and one per channel per
    // cycle (synchronously, as the retry contract requires).
    for (int ch = 0; ch < NB_CHANNELS; ch++)
    {
        if (channel != vp::IO_RETRY_ANY && (int)channel != ch)
        {
            continue;
        }
        while (!in->held_resps[ch].empty() && in->resp_used_cycle[ch] != now)
        {
            vp::IoReq *req = in->held_resps[ch].front();
            if (in->itf.resp(req) == vp::IO_RESP_DENIED)
            {
                break;
            }
            in->held_resps[ch].pop_front();
            in->resp_used_cycle[ch] = now;
        }
        if (!in->held_resps[ch].empty())
        {
            // Still holding: try again next cycle
            _this->schedule_resp_fsm();
        }
    }

    // Then the beats which live in the downstream producers: re-drive every
    // stalled output now: the one targeting this input will forward, the rest
    // re-stall harmlessly.
    _this->drive_stalled_resps();
}

void RouterBeat::drive_stalled_resps()
{
    // Snapshot which outputs are stalled, clear them, then ask each to re-send.
    // bus.resp_retry() makes the downstream re-issue resp() synchronously, which
    // re-enters resp_muxed: it either forwards (input's channel now free) or
    // re-stalls (still busy this cycle), setting resp_stalled again for the next
    // tick. Snapshotting first keeps a re-stall from being revisited this pass.
    int n = (int)this->entries.size();
    if (n == 0) return;
    bool any_retry = false;
    int start = this->resp_round_robin_next;
    for (int k = 0; k < n; k++)
    {
        OutputPort *out = this->entries[(start + k) % n];
        for (int ch = 0; ch < NB_CHANNELS; ch++)
        {
            if (!out->resp_stalled[ch]) continue;
            out->resp_stalled[ch] = false;
            any_retry = true;
            out->bus.resp_retry(this->retry_channel_of(ch));
        }
    }
    this->resp_round_robin_next = (this->resp_round_robin_next + 1) % n;
    // If anything re-stalled, drain it on the next cycle (one beat/cycle/input).
    if (any_retry)
    {
        for (int i = 0; i < n; i++)
        {
            if (this->entries[i]->resp_stalled[0] || this->entries[i]->resp_stalled[1])
            {
                this->schedule_resp_fsm();
                break;
            }
        }
    }
}

void RouterBeat::deliver_synth_acks()
{
    int64_t now = this->clock.get_cycles();
    bool pending_left = false;

    for (auto it = this->synth_acks.begin(); it != this->synth_acks.end(); )
    {
        if (it->ready > now)
        {
            pending_left = true;
            ++it;
            continue;
        }
        BurstEntry &slot = (*it->slot_idx);
        InputPort *in = slot.input;
        int ch = slot.channel;
        // Same per-(input, channel) one-beat-per-cycle pacing as resp_muxed.
        if (in->resp_used_cycle[ch] == now)
        {
            pending_left = true;
            ++it;
            continue;
        }
        in->resp_used_cycle[ch] = now;

        vp::IoReq *ack = it->ack;
        BurstEntry *slot_idx = it->slot_idx;
        it = this->synth_acks.erase(it);

        if (slot.output_id >= 0 &&
            this->entries[slot.output_id]->elected_slot[ch] == slot_idx)
        {
            this->entries[slot.output_id]->elected_input[ch] = nullptr;
            this->entries[slot.output_id]->elected_slot[ch] = nullptr;
        }
        this->free_burst_slot(slot_idx);

        vp::IoRespAck st = in->held_resps[ch].empty() ? in->itf.resp(ack) : vp::IO_RESP_DENIED;
        if (st == vp::IO_RESP_DENIED)
        {
            in->held_resps[ch].push_back(ack);
        }

        this->wake_denied_masters();
        this->schedule_fsm();
    }

    if (pending_left)
    {
        this->schedule_resp_fsm();
    }
}

void RouterBeat::resp_fsm_handler(vp::Block *__this, vp::ClockEvent * /*event*/)
{
    RouterBeat *_this = (RouterBeat *)__this;
    _this->resend_held_resps();
    _this->drive_stalled_resps();
    _this->deliver_synth_acks();
}

void RouterBeat::resend_held_resps()
{
    // Beats an upstream master denied: offer them again, one per channel
    // per cycle, until the master takes them
    int64_t now = this->clock.get_cycles();
    for (InputPort *in: this->inputs)
    {
        for (int ch = 0; ch < NB_CHANNELS; ch++)
        {
            if (in->held_resps[ch].empty())
            {
                continue;
            }
            // The input forwards at most one response beat per cycle. When it
            // already used this cycle we cannot offer a beat now, but the queue
            // must still be re-armed for the next one: the master only calls
            // resp_retry() for the single beat it remembers, so once that one
            // is taken nothing else would ever come back for the rest.
            if (in->resp_used_cycle[ch] != now)
            {
                vp::IoReq *req = in->held_resps[ch].front();
                if (in->itf.resp(req) != vp::IO_RESP_DENIED)
                {
                    in->held_resps[ch].pop_front();
                    in->resp_used_cycle[ch] = now;
                }
            }
            if (!in->held_resps[ch].empty())
            {
                this->schedule_resp_fsm();
            }
        }
    }
}

void RouterBeat::retry_muxed(vp::Block *__this, int port, vp::IoRetryChannel channel)
{
    RouterBeat *_this = (RouterBeat *)__this;
    OutputPort *self = _this->entries[port];

    _this->trace.msg(vp::Trace::LEVEL_TRACE,
        "Output unstalled by downstream retry (output: %d, channel: %d)\n",
        self->id, (int)channel);

    // io_v2 requires retry() to be serviced synchronously: re-issue the beat(s)
    // that were denied on this output *now*, in the same call, not on a later
    // FSM tick. Some downstream slaves (e.g. log_ico_v2) only keep their
    // inline-forward window open for the duration of this retry() call, so
    // deferring the re-issue would deadlock.
    //
    // The retry names a channel (READ/WRITE/ANY); we re-issue only the stalled
    // channels it covers. At most one beat is stalled per (output, channel) and
    // it is exactly that channel's owner input front beat, so no re-arbitration
    // is needed — the rest of the queue resumes on the next FSM tick.
    int chans[NB_CHANNELS];
    int nb = _this->channels_for(channel, chans);
    for (int k = 0; k < nb; k++)
    {
        int c = chans[k];
        if (!self->stalled[c]) continue;
        self->stalled[c] = false;
        InputPort *in = self->stalled_input[c];
        self->stalled_input[c] = nullptr;
        // axi_node_arb: the denied read address did not get the output, whose
        // tree grants an address only when the downstream takes it; elect
        // again among the addresses waiting now.
        bool reelect = _this->reelects(in, c);
        if (reelect)
        {
            int winner = _this->axi_node_winner(self, c, _this->clock.get_cycles());
            if (winner >= 0 && _this->reelects(_this->inputs[winner], c))
            {
                in = _this->inputs[winner];
            }
        }
        // Copy the head: forward_beat pops the front on success.
        InputPort::PendingBeat head = in->queue[c].pending.front();
        if ((*head.slot_idx).output_id == -1)
        {
            (*head.slot_idx).output_id = self->id;
        }
        vp::IoReqStatus st = _this->forward_beat(in, self, head.slot_idx, head.req);
        if (reelect && st == vp::IO_REQ_GRANTED)
        {
            self->axi_cnt[c] = (self->axi_cnt[c] + 1) % _this->axi_nb_leaves;
            _this->rr_grant(self, c, _this->input_index(in));
        }
        if (st == vp::IO_REQ_DENIED)
        {
            // Slave filled up again between retry() and our re-send; stay
            // stalled on this channel and wait for the next retry().
            self->stalled[c] = true;
            self->stalled_input[c] = in;
        }
        else
        {
            // Accepted: a FIFO byte may have freed, so let denied masters back in.
            _this->wake_denied_masters();
        }
    }
    // Resume normal 1-beat/cycle pacing for whatever else is queued (other
    // inputs that were blocked on this output, the next beats).
    _this->schedule_fsm();
}


//
// Proxy command path
//

int RouterBeat::debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
    bool is_write)
{
    if (!this->debug_map.is_built())
    {
        this->debug_map.build(this);
    }
    return this->debug_map.access(addr, data, size, is_write);
}

void RouterBeat::debug_mem_regions(std::vector<vp::DebugMemRegion> &regions,
    uint64_t local_base, uint64_t window_size, uint64_t entry_base, int depth)
{
    vp_router_v2_debug::collect_regions(this->cfg, this->error_id,
        [this](int id) -> vp::MasterPort * { return &this->entries[id]->bus; },
        regions, local_base, window_size, entry_base, depth);
}

std::string RouterBeat::handle_command(gv::GvProxy *proxy, FILE *req_file,
    FILE *reply_file, std::vector<std::string> args, std::string cmd_req)
{
    return vp_router_v2_proxy::handle_proxy_command(
        proxy, req_file, reply_file, args, cmd_req, this);
}

extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new RouterBeat(config);
}
