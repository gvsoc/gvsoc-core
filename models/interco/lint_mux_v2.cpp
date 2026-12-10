// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)
//
// N-to-1 mux with one outstanding request on the io_v2 protocol, the PULP
// lint_mux (ips/lint_components/rtl/lint_mux.sv): a round-robin arbiter
// grants one input, the mux forwards its request and takes no other until
// the response comes back. The next request is taken in the cycle of that
// response, so the inputs share one request per round trip.
//
// Forward path, in the deny / elect pattern of log_ico_v2:
//   1. A request arriving outside an election records its input in
//      pending_mask, arms the election and is DENIED.
//   2. The election, when the mux is free, picks the winner round robin and
//      retries it; its synchronous re-issue is forwarded to the output.
//   3. The output answers:
//      - DONE with a latency: the response is due that many cycles later
//        (at least one), the mux is busy until then.
//      - GRANTED: the mux is busy until the output's resp(), relayed to the
//        input, after which the next election runs in the same cycle.
//      - DENIED: the input keeps the mux (the RTL keep_req) and is retried
//        first when the output retries.

#include <vector>
#include <memory>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/debug_mem.hpp>
#include <interco/lint_mux_v2/lint_mux_config.hpp>


class LintMux;

struct LintMuxInput
{
    LintMuxInput(LintMux *top, int id);
    LintMux *top;
    int id;
    vp::IoSlave itf;
};


class LintMux : public vp::Component, public vp::DebugMemIf
{
    friend struct LintMuxInput;

public:
    LintMux(vp::ComponentConf &conf);
    void reset(bool active) override;

    vp::DebugMemIf *debug_mem_if() override { return this; }
    int debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
        bool is_write) override;
    void debug_mem_regions(std::vector<vp::DebugMemRegion> &regions,
        uint64_t local_base, uint64_t window_size, uint64_t entry_base,
        int depth) override;

    LintMuxConfig cfg;
    vp::Trace trace;

private:
    static vp::IoReqStatus input_req   (vp::Block *__this, vp::IoReq *req, int id);
    static vp::IoRespAck   output_resp (vp::Block *__this, vp::IoReq *req);
    static void            output_retry(vp::Block *__this, vp::IoRetryChannel);
    static void            fsm_handler (vp::Block *__this, vp::ClockEvent *event);

    // Arms the election for the cycle the mux is free again
    void arm();
    vp::DebugMemIf *output_debug_mem();

    std::vector<std::unique_ptr<LintMuxInput>> inputs;
    vp::IoMaster out{&LintMux::output_retry, &LintMux::output_resp};
    vp::ClockEvent fsm_event;

    // Bit i: input i has a denied request waiting for the mux
    uint64_t pending_mask = 0;
    // Round-robin scan start
    int rr_next = 0;
    // Input whose request the mux holds: denied by the output (stalled) or
    // granted and waiting for its response (outstanding). -1 when none.
    int owner = -1;
    bool stalled = false;
    bool outstanding = false;
    // First cycle the mux takes a request again, after a DONE
    int64_t free_cycle = 0;
    // Input being retried by the election or by an output retry, the only
    // one whose request is forwarded
    int elected = -1;
};


LintMuxInput::LintMuxInput(LintMux *top, int id)
    : top(top), id(id), itf(id, &LintMux::input_req)
{
}


LintMux::LintMux(vp::ComponentConf &config)
    : vp::Component(config, this->cfg),
      fsm_event(this, &LintMux::fsm_handler)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    int nb = (int)this->cfg.nb_inputs;
    vp_assert_always(nb > 0 && nb <= 64, &this->trace,
        "nb_inputs must be in (0, 64], got %d\n", nb);

    this->new_master_port("output", &this->out);
    for (int i = 0; i < nb; i++)
    {
        auto in = std::make_unique<LintMuxInput>(this, i);
        this->new_slave_port("input_" + std::to_string(i), &in->itf);
        this->inputs.push_back(std::move(in));
    }
}

void LintMux::reset(bool active)
{
    if (active)
    {
        this->pending_mask = 0;
        this->rr_next = 0;
        this->owner = -1;
        this->stalled = false;
        this->outstanding = false;
        this->free_cycle = 0;
        this->elected = -1;
    }
}

void LintMux::arm()
{
    if (this->owner != -1 || this->pending_mask == 0)
    {
        return;
    }
    int64_t now = this->clock.get_cycles();
    this->fsm_event.enqueue(this->free_cycle > now ? this->free_cycle - now : 0);
}

vp::IoReqStatus LintMux::input_req(vp::Block *__this, vp::IoReq *req, int id)
{
    LintMux *_this = (LintMux *)__this;

    if (id != _this->elected)
    {
        _this->trace.msg(vp::Trace::LEVEL_DEBUG,
            "Req arrived, denying (input: %d, addr: 0x%llx, size: 0x%llx, write: %d)\n",
            id, (unsigned long long)req->get_addr(),
            (unsigned long long)req->get_size(), req->get_is_write() ? 1 : 0);
        _this->pending_mask |= 1ULL << id;
        _this->arm();
        return vp::IO_REQ_DENIED;
    }

    _this->elected = -1;
    _this->trace.msg(vp::Trace::LEVEL_DEBUG,
        "Forwarding (input: %d, addr: 0x%llx, size: 0x%llx, write: %d)\n",
        id, (unsigned long long)req->get_addr(),
        (unsigned long long)req->get_size(), req->get_is_write() ? 1 : 0);

    int64_t before = req->get_full_latency();
    vp::IoReqStatus st = _this->out.req(req);

    if (st == vp::IO_REQ_DONE)
    {
        // The response comes back after the latency the output added, the
        // mux takes the next request in that cycle
        int64_t latency = req->get_full_latency() - before;
        _this->owner = -1;
        _this->stalled = false;
        _this->free_cycle = _this->clock.get_cycles() + (latency > 1 ? latency : 1);
        _this->arm();
    }
    else if (st == vp::IO_REQ_GRANTED)
    {
        _this->owner = id;
        _this->stalled = false;
        _this->outstanding = true;
    }
    else
    {
        _this->owner = id;
        _this->stalled = true;
    }
    return st;
}

vp::IoRespAck LintMux::output_resp(vp::Block *__this, vp::IoReq *req)
{
    LintMux *_this = (LintMux *)__this;
    vp_assert_always(_this->outstanding, &_this->trace,
        "Response with no outstanding request\n");

    vp::IoRespAck ack = _this->inputs[_this->owner]->itf.resp(req);
    if (ack == vp::IO_RESP_ACCEPTED)
    {
        _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Response (input: %d)\n", _this->owner);
        _this->owner = -1;
        _this->outstanding = false;
        _this->free_cycle = _this->clock.get_cycles();
        _this->arm();
    }
    return ack;
}

void LintMux::output_retry(vp::Block *__this, vp::IoRetryChannel)
{
    LintMux *_this = (LintMux *)__this;
    if (!_this->stalled)
    {
        return;
    }
    // The input which kept the mux re-issues first
    _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Output retry (input: %d)\n", _this->owner);
    int id = _this->owner;
    _this->stalled = false;
    _this->owner = -1;
    _this->elected = id;
    _this->inputs[id]->itf.retry();
    if (_this->elected == id)
    {
        // Not re-issued: the mux is free again
        _this->elected = -1;
        _this->arm();
    }
}

void LintMux::fsm_handler(vp::Block *__this, vp::ClockEvent *event)
{
    LintMux *_this = (LintMux *)__this;
    if (_this->owner != -1 || _this->pending_mask == 0)
    {
        return;
    }
    int64_t now = _this->clock.get_cycles();
    if (now < _this->free_cycle)
    {
        _this->arm();
        return;
    }

    int nb = (int)_this->cfg.nb_inputs;
    uint64_t valid = nb == 64 ? ~0ULL : ((1ULL << nb) - 1);
    uint64_t mask = _this->pending_mask & valid;
    uint64_t rotated = _this->rr_next == 0 ? mask :
        ((mask >> _this->rr_next) | (mask << (nb - _this->rr_next))) & valid;
    int winner = (_this->rr_next + __builtin_ctzll(rotated)) % nb;
    _this->rr_next = (winner + 1) % nb;
    _this->pending_mask &= ~(1ULL << winner);

    _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Grant (input: %d, pending: 0x%llx)\n",
        winner, (unsigned long long)_this->pending_mask);

    _this->elected = winner;
    _this->inputs[winner]->itf.retry();
    if (_this->elected == winner)
    {
        _this->elected = -1;
    }
    // Requests left for the next free cycle (the forward re-armed it when
    // it completed inline)
    _this->arm();
}

vp::DebugMemIf *LintMux::output_debug_mem()
{
    std::vector<vp::SlavePort *> finals = this->out.get_final_ports();
    if (finals.empty() || finals[0]->get_owner() == nullptr)
    {
        return nullptr;
    }
    return finals[0]->get_owner()->debug_mem_if();
}

int LintMux::debug_mem_access(uint64_t addr, uint8_t *data, uint64_t size,
    bool is_write)
{
    vp::DebugMemIf *child = this->output_debug_mem();
    return child == nullptr ? -1 : child->debug_mem_access(addr, data, size, is_write);
}

void LintMux::debug_mem_regions(std::vector<vp::DebugMemRegion> &regions,
    uint64_t local_base, uint64_t window_size, uint64_t entry_base, int depth)
{
    if (depth >= vp::DebugMemIf::MAX_DEPTH)
    {
        return;
    }
    vp::DebugMemIf *child = this->output_debug_mem();
    if (child != nullptr)
    {
        child->debug_mem_regions(regions, local_base, window_size, entry_base,
            depth + 1);
    }
}


extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new LintMux(config);
}
