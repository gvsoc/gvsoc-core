// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)
//
// Logarithmic (bank-interleaved) crossbar on the io_v2 protocol with
// round-robin arbitration. M masters -> N banks. The crossbar never
// queues request pointers: an incoming request is DENIED in the normal
// (idle) state and the master is expected to retry it later. The
// crossbar only remembers *which* input wants to talk to *which* bank
// in one bit per (input, bank) pair.
//
// Forward path:
//   1. Master M calls req() for bank B. We decode B from the address,
//      set bit M in banks[B].pending_mask, schedule the FSM (0 delay),
//      and return DENIED.
//   2. The FSM iterates the banks. For each bank with pending bits it
//      picks a single winner via round-robin (find-first-set on a
//      rotated bitmask), clears the bit, and calls retry() on that
//      master. The FSM raises an "in_election" flag for the whole
//      iteration: while it is set, any request landing on input_req is
//      forwarded inline to its bank instead of being denied -- so the
//      master's synchronous retry handler just re-issues and the
//      crossbar serves it within the same tick.
//
//      This relies on the io_v2 synchronous-retry constraint: a master
//      MUST re-issue inside its retry() callback (same cycle), not defer
//      it. The in_election window is open only for the duration of the
//      retry() call here; a master that re-sends a cycle later misses it
//      and live-locks. See vp/itf/io_v2.hpp (IoSlave::retry) and
//      interfaces/io_v2.rst.
//   3. The bank is IoV2Sync and answers DONE inline, so input_req
//      returns DONE to the re-issuing master. By the time retry()
//      returns to the FSM the bank has already been hit this cycle.
//   4. If any bank still has bits after the iteration, the FSM re-arms
//      for the next cycle so each bank serves at most one master per
//      cycle.
//
// With one_access_per_input, an input is also granted at most one bank
// per cycle, as a hardware master port presenting one request per cycle:
// an input already granted in this cycle is skipped by the election of
// the other banks, and during the election only the re-issue of the
// elected input for the elected bank goes through. Any other request
// (e.g. a second master merged on the same input and woken by the same
// retry) is recorded as pending and denied, for a later cycle.
//
// With multicast_width, a bank grant also serves, in the same cycle, every
// other input waiting on that bank for the same 1 << multicast_width byte
// block (the PULP icache interconnect: one TCPM read hands the line to all
// the cores fetching it). The address of each pending request is kept for
// that comparison.
//
// With rr_arb_tree, a bank elects as the common_cells rr_arb_tree with
// FairArb (the PULP tcdm_interconnect xbar of the SoC L2): a binary tree whose
// node choices are the bits of a priority index, moved on every grant to the
// first request above it, or else to the lowest one. Unlike the plain
// round-robin, an input granted alone keeps the priority: a master hitting a
// bank every other cycle wins it against any other that arrives meanwhile.
//
// Output side (IoV2Sync): the bank must answer inline with
// IO_REQ_DONE and never drives resp()/retry(). Bind only to a sync
// slave such as memory.memory_v3.
//
// Address decoding: the input address is expected to be in
// ``[0, nb_slaves * <bank_size>)`` (the upstream router or remapper
// strips any region base before reaching the crossbar):
//
//     bank_id     = (addr >> interleaving_width) & (nb_slaves - 1)
//     bank_offset = ((addr >> (slave_bits + interleaving_width)) << interleaving_width)
//                   | (addr & ((1 << interleaving_width) - 1))

#include <climits>
#include <memory>
#include <vector>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/debug_mem.hpp>
#include <interco/log_ico_v2/log_ico_config.hpp>

// Pulse a GUI signal to `v` now (+`delay` sub-cycle offset) and back to high-Z
// one cycle later, so each bank access shows as a one-cycle marker in the GUI.
static inline void gui_pulse(vp::Signal<uint64_t> &s, uint64_t v,
                             int64_t delay, int64_t period)
{
    s.set(v, (int64_t)0, delay);
    s.release(0, delay + period);
}


class LogIco;

// One per master input port. Just a thin wrapper around its IoSlave --
// the crossbar keeps no per-input state in the new design.
struct InputState
{
    InputState(LogIco *top, int id);
    LogIco *top;
    int id;
    vp::IoSlave itf;
    // one_access_per_input: last cycle this input was granted a bank.
    int64_t granted_cycle = -1;
};

struct BankState
{
    BankState(LogIco *top, int id);
    LogIco *top;
    int id;
    vp::IoMaster itf;
    // Bit i set means input i has a pending (denied) request to this bank.
    uint64_t pending_mask = 0;
    // Next round-robin scan start (in [0, nb_masters)).
    int rr_next = 0;
    // nb_masters_ch0: channel flipped on every grant, and the grant counter of
    // each channel.
    bool ch_flag = false;
    int ch_counter[2] = {0, 0};
    // rr_arb_tree: the priority index of the tree (rr_q of the RTL).
    int rr_prio = 0;
    // test_and_set_bit: cycle the bank stores the lock of a test-and-set read
    // in, granting nothing.
    int64_t busy_cycle = -1;
    // multicast_width: address of the pending request of each input.
    std::vector<uint64_t> pending_addr;
    // GUI trace: the address of the access currently served by this bank.
    vp::Signal<uint64_t> gui_addr;
};


class LogIco : public vp::Component, public vp::DebugMemIf
{
    friend struct InputState;
    friend struct BankState;

public:
    LogIco(vp::ComponentConf &conf);
    void reset(bool active) override;

    // Backdoor debug access (vp/debug_mem.hpp). The default
    // debug_mem_regions() is kept: a flat region cannot express the bank
    // interleaving, so the crossbar advertises itself as a terminal and
    // debug_mem_access() redoes the bank math per granule chunk.
    vp::DebugMemIf *debug_mem_if() override { return this; }
    int debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
        bool is_write) override;

    LogIcoConfig cfg;
    vp::Trace trace;

private:
    static vp::IoReqStatus input_req   (vp::Block *__this, vp::IoReq *req, int id);
    static vp::IoRespAck   output_resp (vp::Block *__this, vp::IoReq *req, int id);
    static void            output_retry(vp::Block *__this, int id, vp::IoRetryChannel);
    static void            fsm_handler (vp::Block *__this, vp::ClockEvent *event);

    int       decode_bank   (uint64_t offset) const;
    uint64_t  decode_offset (uint64_t offset) const;
    // GUI: pulse the bank's address trace and the top-level activity strip.
    void      gui_log_bank  (int bank_id, uint64_t addr);
    // Find the first set bit at or after `rr_next` in a `nb`-wide mask,
    // wrapping. Returns the bit index in [0, nb); precondition: mask != 0.
    int       pick_winner   (uint64_t mask, int rr_next, int nb) const;
    // nb_masters_ch0: election of the two-channel logint_xbar, updating the
    // bank's channel flag and counters.
    int       pick_winner_2ch(BankState *bank, uint64_t mask);
    // rr_arb_tree: election of the common_cells rr_arb_tree (FairArb).
    int       pick_winner_rr_tree(BankState *bank, uint64_t mask);

    int slave_bits = 0;
    std::vector<std::unique_ptr<InputState>> inputs;
    std::vector<std::unique_ptr<BankState>>  banks;
    // True while the FSM is calling retry() on the elected winners.
    // Any incoming request seen during this window is forwarded inline.
    bool in_election = false;
    // one_access_per_input: input and bank being served by the retry() in
    // progress, and whether a denied request must re-arm the next cycle.
    int elected_input = -1;
    int elected_bank = -1;
    bool rearm = false;

    // Per-bank backdoor targets, resolved on first debug access through the
    // bank output ports' final bindings. nullptr where the bank component
    // does not support backdoor accesses.
    std::vector<vp::DebugMemIf *> bank_debug_mem;
    bool bank_debug_mem_resolved = false;

    vp::ClockEvent fsm_event;

    // --- GUI traces (visible in the model-graph / timeline) ---
    vp::Signal<uint64_t> gui_active;
    int64_t gui_last_cycle = -1;
    int     gui_nb_same_cycle = 0;
};


static int ceil_log2_u(unsigned int n)
{
    if (n <= 1) return 0;
    return 32 - __builtin_clz(n - 1);
}


//
// Per-port state ctors
//

InputState::InputState(LogIco *top, int id)
    : top(top), id(id),
      itf(id, &LogIco::input_req)
{
}

BankState::BankState(LogIco *top, int id)
    : top(top), id(id),
      itf(id, &LogIco::output_retry, &LogIco::output_resp),
      gui_addr(*(vp::Block *)top, "output_" + std::to_string(id) + "/addr", 64,
               vp::SignalCommon::ResetKind::HighZ)
{
}


//
// LogIco
//

LogIco::LogIco(vp::ComponentConf &config)
    : vp::Component(config, this->cfg),
      fsm_event(this, &LogIco::fsm_handler),
      gui_active(*this, "active", 1, vp::SignalCommon::ResetKind::HighZ)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    int nb_masters = (int)this->cfg.nb_masters;
    int nb_slaves  = (int)this->cfg.nb_slaves;
    this->slave_bits = ceil_log2_u((unsigned int)nb_slaves);

    vp_assert_always(nb_masters > 0 && nb_masters <= 64, &this->trace,
        "nb_masters must be in (0, 64], got %d\n", nb_masters);
    vp_assert_always(this->cfg.nb_masters_ch0 >= 0 && this->cfg.nb_masters_ch0 < nb_masters,
        &this->trace, "nb_masters_ch0 must be in [0, nb_masters), got %d\n",
        (int)this->cfg.nb_masters_ch0);
    vp_assert_always(!this->cfg.rr_arb_tree || this->cfg.nb_masters_ch0 == 0, &this->trace,
        "rr_arb_tree and nb_masters_ch0 are exclusive\n");

    this->banks.reserve(nb_slaves);
    for (int i = 0; i < nb_slaves; i++)
    {
        std::string name = "output_" + std::to_string(i);
        auto b = std::make_unique<BankState>(this, i);
        b->pending_addr.resize(nb_masters, 0);
        this->new_master_port(name, &b->itf);
        this->banks.push_back(std::move(b));
    }

    this->inputs.reserve(nb_masters);
    for (int i = 0; i < nb_masters; i++)
    {
        std::string name = "input_" + std::to_string(i);
        auto in = std::make_unique<InputState>(this, i);
        this->new_slave_port(name, &in->itf);
        this->inputs.push_back(std::move(in));
    }
}

void LogIco::reset(bool active)
{
    if (active)
    {
        this->in_election = false;
        this->elected_input = -1;
        this->elected_bank = -1;
        this->rearm = false;
        for (auto &in : this->inputs)
        {
            in->granted_cycle = -1;
        }
        for (auto &b : this->banks)
        {
            b->pending_mask = 0;
            b->rr_next = 0;
            b->ch_flag = false;
            b->ch_counter[0] = b->ch_counter[1] = 0;
            b->rr_prio = 0;
            b->busy_cycle = -1;
        }
    }
}


void LogIco::gui_log_bank(int bank_id, uint64_t addr)
{
    int64_t cycles = this->clock.get_cycles();
    if (cycles > this->gui_last_cycle)
    {
        this->gui_nb_same_cycle = 0;
        this->gui_last_cycle = cycles;
    }
    int64_t period = this->clock.get_period();
    int64_t delay = this->gui_nb_same_cycle > 0
        ? period - (period >> this->gui_nb_same_cycle) : 0;
    this->gui_nb_same_cycle++;

    gui_pulse(this->banks[bank_id]->gui_addr, addr, delay, period);
    gui_pulse(this->gui_active, 1, delay, period);
}


int LogIco::decode_bank(uint64_t offset) const
{
    if (this->slave_bits == 0) return 0;
    int mask = (1 << this->slave_bits) - 1;
    return (int)((offset >> this->cfg.interleaving_width) & (uint64_t)mask);
}

uint64_t LogIco::decode_offset(uint64_t offset) const
{
    uint64_t iw = (uint64_t)this->cfg.interleaving_width;
    uint64_t iw_mask  = (iw == 0) ? 0 : ((((uint64_t)1) << iw) - 1);
    uint64_t hi_shift = (uint64_t)this->slave_bits + iw;
    return ((offset >> hi_shift) << iw) | (offset & iw_mask);
}

int LogIco::pick_winner_2ch(BankState *bank, uint64_t mask)
{
    // RTL logint_RequestBlock2CH: an arbitration tree per channel
    // (logint_ArbitrationTree, its node choices from logint_RR_Flag_Req), then
    // logint_MUX2_REQ between the two channels.
    int n[2];
    n[0] = (int)this->cfg.nb_masters_ch0;
    n[1] = (int)this->cfg.nb_masters - n[0];
    uint64_t ch_mask[2];
    ch_mask[0] = mask & ((1ULL << n[0]) - 1);
    ch_mask[1] = (mask >> n[0]) & (n[1] == 64 ? ~0ULL : ((1ULL << n[1]) - 1));

    // Both channels requesting: the flag picks channel 1 when set.
    int ch;
    if (ch_mask[0] && ch_mask[1])
        ch = bank->ch_flag ? 1 : 0;
    else
        ch = ch_mask[0] ? 0 : 1;

    // Tree over the inputs of the channel, padded to a power of two. At each
    // node where both halves request, the counter bit of the level (most
    // significant at the root) picks the upper half.
    uint64_t m = ch_mask[ch];
    int levels = ceil_log2_u((unsigned int)n[ch]);
    int counter = bank->ch_counter[ch];
    int lo = 0;
    for (int bit = levels - 1; bit >= 0; bit--)
    {
        int half = 1 << bit;
        uint64_t lower = (m >> lo) & ((1ULL << half) - 1);
        uint64_t upper = (m >> (lo + half)) & ((1ULL << half) - 1);
        if (lower && upper)
        {
            if ((counter >> bit) & 1) lo += half;
        }
        else if (upper)
        {
            lo += half;
        }
    }

    // The flag flips on every grant of the bank, the counter of the channel
    // on every grant of the channel, wrapping after its last input.
    bank->ch_flag = !bank->ch_flag;
    bank->ch_counter[ch] = counter < n[ch] - 1 ? counter + 1 : 0;

    return ch * n[0] + lo;
}

int LogIco::pick_winner_rr_tree(BankState *bank, uint64_t mask)
{
    // common_cells rr_arb_tree, FairArb, no LockIn effect (the banks always
    // grant). Tree over the inputs, padded to a power of two: at each node
    // where both halves request, the bit of the priority index of the level
    // (most significant at the root) picks the upper half.
    int nb = (int)this->cfg.nb_masters;
    int levels = ceil_log2_u((unsigned int)nb);
    int prio = bank->rr_prio;
    int lo = 0;
    for (int bit = levels - 1; bit >= 0; bit--)
    {
        int half = 1 << bit;
        uint64_t lower = (mask >> lo) & ((1ULL << half) - 1);
        uint64_t upper = half >= 64 ? 0 : (mask >> (lo + half)) & ((1ULL << half) - 1);
        if (upper && (!lower || ((prio >> bit) & 1)))
        {
            lo += half;
        }
    }

    // The index moves to the first request above it, or else to the lowest
    // one (the requests of the cycle, the winner's included).
    uint64_t above = prio >= 63 ? 0 : mask & ~((2ULL << prio) - 1);
    bank->rr_prio = __builtin_ctzll(above ? above : mask);

    return lo;
}

int LogIco::pick_winner(uint64_t mask, int rr_next, int nb) const
{
    // Valid-bit mask so an over-wide rotation doesn't pull stale bits in.
    uint64_t valid = (nb == 64) ? ~0ULL : ((1ULL << nb) - 1);
    mask &= valid;

    // Rotate the mask right by rr_next so the scan start lands at bit 0,
    // then ctz gives the offset of the first set bit at-or-after rr_next.
    uint64_t rotated;
    if (rr_next == 0)
    {
        rotated = mask;
    }
    else
    {
        rotated = ((mask >> rr_next) | (mask << (nb - rr_next))) & valid;
    }
    int rel = __builtin_ctzll(rotated);
    return (rr_next + rel) % nb;
}


//
// Forward path
//

vp::IoReqStatus LogIco::input_req(vp::Block *__this, vp::IoReq *req, int id)
{
    LogIco *_this = (LogIco *)__this;

    uint64_t addr   = req->get_addr();
    int bank_id    = _this->decode_bank(addr);

    // The whole request is routed to ONE bank: an access crossing an aligned
    // interleaving granule would silently land in a single bank and alias a
    // different global address (bank-local addresses are compressed). Masters
    // wider than the granule must be chopped upstream — by construction (the
    // lane splitters), or by the auto-inserted IoV2SingleReqWidthAdapter when
    // the binding declares widths. Checked in asserts builds.
    //
    // With a single slave (slave_bits == 0) there is no interleaving: the
    // offset is passed through uncompressed and every access lands in bank 0,
    // so no aliasing is possible and any access width is legal.
    _this->traces.assert(
        _this->slave_bits == 0 ||
        (addr & ((1ULL << _this->cfg.interleaving_width) - 1)) + req->get_size()
            <= (1ULL << _this->cfg.interleaving_width),
        "access straddles the interleaving granule (input: %d, addr: 0x%lx, "
        "size: %lu, granule: %lu)",
        id, addr, req->get_size(), 1UL << _this->cfg.interleaving_width);

    if (_this->in_election && _this->cfg.one_access_per_input)
    {
        int64_t cycle = _this->clock.get_cycles();
        if (id != _this->elected_input || bank_id != _this->elected_bank ||
            _this->inputs[id]->granted_cycle == cycle)
        {
            // Not the access being elected: it competes from the next cycle.
            _this->trace.msg(vp::Trace::LEVEL_DEBUG,
                "Req arrived during election, denying (input: %d, addr: 0x%llx, bank: %d)\n",
                id, (unsigned long long)addr, bank_id);
            _this->banks[bank_id]->pending_mask |= (1ULL << id);
            _this->rearm = true;
            return vp::IO_REQ_DENIED;
        }
        _this->inputs[id]->granted_cycle = cycle;
    }

    if (_this->in_election)
    {
        // FSM is dispatching retries; any request arriving in this
        // window (typically the re-issue triggered by the retry call
        // we just made) is forwarded inline to the IoV2Sync bank.
        uint64_t bank_offset = _this->decode_offset(addr);

        _this->trace.msg(vp::Trace::LEVEL_DEBUG,
            "Forwarding (input: %d, addr: 0x%llx -> bank %d bank_addr: 0x%llx)\n",
            id,
            (unsigned long long)addr,
            bank_id,
            (unsigned long long)bank_offset);

        _this->gui_log_bank(bank_id, addr);

        req->set_addr(bank_offset);
        vp::IoReqStatus st = _this->banks[bank_id]->itf.req(req);
        vp_assert_always(st == vp::IO_REQ_DONE, &_this->trace,
            "IoV2Sync output returned a non-DONE status (%d)\n", (int)st);

        if (_this->cfg.test_and_set_bit >= 0 && !req->get_is_write() &&
            ((addr >> _this->cfg.test_and_set_bit) & 1))
        {
            // The bank stores the lock in the next cycle
            _this->banks[bank_id]->busy_cycle = _this->clock.get_cycles() + 1;
        }
        return vp::IO_REQ_DONE;
    }

    // Idle state: record that this input wants this bank, schedule the
    // arbiter, and tell the master to retry later.
    _this->trace.msg(vp::Trace::LEVEL_DEBUG,
        "Req arrived, denying (input: %d, addr: 0x%llx, size: 0x%llx, write: %d, bank: %d)\n",
        id,
        (unsigned long long)addr,
        (unsigned long long)req->get_size(),
        req->get_is_write() ? 1 : 0,
        bank_id);

    _this->banks[bank_id]->pending_mask |= (1ULL << id);
    _this->banks[bank_id]->pending_addr[id] = addr;
    _this->fsm_event.enqueue(0);
    return vp::IO_REQ_DENIED;
}

void LogIco::fsm_handler(vp::Block *__this, vp::ClockEvent *event)
{
    LogIco *_this = (LogIco *)__this;
    int nb = (int)_this->cfg.nb_masters;
    bool any_remaining = false;
    int64_t cycle = _this->clock.get_cycles();

    _this->in_election = true;
    _this->rearm = false;
    for (auto &bank : _this->banks)
    {
        if (bank->pending_mask == 0) continue;

        if (bank->busy_cycle == cycle)
        {
            // Storing the lock of a test-and-set: its requests wait a cycle
            any_remaining = true;
            continue;
        }

        uint64_t candidates = bank->pending_mask;
        if (_this->cfg.one_access_per_input)
        {
            // Inputs already granted a bank in this cycle wait for the next.
            for (int i = 0; i < nb; i++)
            {
                if (_this->inputs[i]->granted_cycle == cycle)
                {
                    candidates &= ~(1ULL << i);
                }
            }
            if (candidates == 0)
            {
                any_remaining = true;
                continue;
            }
        }

        int winner;
        if (_this->cfg.nb_masters_ch0 > 0)
        {
            winner = _this->pick_winner_2ch(bank.get(), candidates);
        }
        else if (_this->cfg.rr_arb_tree)
        {
            winner = _this->pick_winner_rr_tree(bank.get(), candidates);
        }
        else
        {
            winner = _this->pick_winner(candidates, bank->rr_next, nb);
            bank->rr_next = (winner + 1) % nb;
        }
        bank->pending_mask &= ~(1ULL << winner);

        _this->trace.msg(vp::Trace::LEVEL_DEBUG,
            "Round-robin pick (bank: %d, winner: %d, remaining_mask: 0x%llx)\n",
            bank->id, winner,
            (unsigned long long)bank->pending_mask);

        // Retry runs the master's retry handler synchronously: the
        // master re-issues, input_req (with in_election=true) forwards
        // inline to the bank and returns DONE.
        _this->elected_input = winner;
        _this->elected_bank = bank->id;
        _this->inputs[winner]->itf.retry();
        _this->elected_input = -1;
        _this->elected_bank = -1;
        if (_this->cfg.multicast_width > 0)
        {
            // The other inputs waiting for the same block take the same
            // grant (in input order, as the bank answers them all at once).
            int width = (int)_this->cfg.multicast_width;
            uint64_t block = bank->pending_addr[winner] >> width;
            uint64_t others = candidates & bank->pending_mask;
            for (int i = 0; i < nb; i++)
            {
                if (!((others >> i) & 1) || (bank->pending_addr[i] >> width) != block)
                    continue;
                bank->pending_mask &= ~(1ULL << i);
                _this->trace.msg(vp::Trace::LEVEL_DEBUG,
                    "Multicast (bank: %d, input: %d, with: %d)\n", bank->id, i, winner);
                _this->elected_input = i;
                _this->elected_bank = bank->id;
                _this->inputs[i]->itf.retry();
                _this->elected_input = -1;
                _this->elected_bank = -1;
            }
        }

        if (bank->pending_mask != 0) any_remaining = true;
    }
    _this->in_election = false;
    if (_this->rearm) any_remaining = true;

    if (any_remaining)
    {
        // Re-arm next cycle so each bank serves at most one master per
        // cycle.
        _this->fsm_event.enqueue(1);
    }
}


//
// Response path: the IoV2Sync bank must never drive these.
//

vp::IoRespAck LogIco::output_resp(vp::Block *__this, vp::IoReq * /*req*/, int id)
{
    LogIco *_this = (LogIco *)__this;
    _this->trace.fatal("Unexpected async resp() from IoV2Sync bank %d "
                       "(the synchronous sub-protocol forbids it)\n", id);
    return vp::IO_RESP_ACCEPTED;
}

void LogIco::output_retry(vp::Block *__this, int id, vp::IoRetryChannel)
{
    LogIco *_this = (LogIco *)__this;
    _this->trace.fatal("Unexpected retry() from IoV2Sync bank %d "
                       "(the synchronous sub-protocol forbids it)\n", id);
}


//
// Backdoor debug access
//

int LogIco::debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
    bool is_write)
{
    if (!this->bank_debug_mem_resolved)
    {
        this->bank_debug_mem_resolved = true;
        this->bank_debug_mem.assign(this->banks.size(), nullptr);
        for (size_t i = 0; i < this->banks.size(); i++)
        {
            std::vector<vp::SlavePort *> finals =
                this->banks[i]->itf.get_final_ports();
            if (!finals.empty() && finals[0]->get_owner() != nullptr)
            {
                this->bank_debug_mem[i] = finals[0]->get_owner()->debug_mem_if();
            }
        }
    }

    // Walk the access one interleaving granule at a time, each chunk going
    // to its bank at the bank-local offset.
    uint64_t granule = 1ULL << this->cfg.interleaving_width;
    while (size > 0)
    {
        int bank = this->decode_bank(addr);
        uint64_t chunk = granule - (addr & (granule - 1));
        if (chunk > size)
        {
            chunk = size;
        }

        if (this->bank_debug_mem[bank] == nullptr ||
            this->bank_debug_mem[bank]->debug_mem_access(
                this->decode_offset(addr), data, chunk, is_write))
        {
            return -1;
        }

        addr += chunk;
        data += chunk;
        size -= chunk;
    }

    return 0;
}


extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new LogIco(config);
}
