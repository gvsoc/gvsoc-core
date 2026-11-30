// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

// Routes the edges of a HyperBus / OctoSPI bus to the device whose chip select
// is low. Purely combinational.

#include <vp/vp.hpp>
#include <vp/itf/hyper.hpp>
#include <memory>
#include <vector>
#include <devices/hyperbus/hyper_cs_demux/hyper_cs_demux_config.hpp>


class HyperCsDemux : public vp::Component
{
public:
    HyperCsDemux(vp::ComponentConf &config);
    void reset(bool active) override;

private:
    static void cs_sync(vp::Block *__this, int cs, int active);
    static void sync_cycle(vp::Block *__this, int data);
    static void device_sync_cycle(vp::Block *__this, int data);

    HyperCsDemuxConfig cfg;
    vp::HyperSlave in;
    std::vector<std::unique_ptr<vp::HyperMaster>> out;
    vp::HyperMaster *selected = nullptr;
};


HyperCsDemux::HyperCsDemux(vp::ComponentConf &config)
    : vp::Component(config, this->cfg)
{
    this->in.set_cs_sync_meth(&HyperCsDemux::cs_sync);
    this->in.set_sync_cycle_meth(&HyperCsDemux::sync_cycle);
    this->new_slave_port("input", &this->in);

    for (int i = 0; i < this->cfg.nb_cs; i++)
    {
        this->out.push_back(std::make_unique<vp::HyperMaster>());
        this->out[i]->set_sync_cycle_meth(&HyperCsDemux::device_sync_cycle);
        this->new_master_port("cs_" + std::to_string(i), this->out[i].get());
    }
}


void HyperCsDemux::reset(bool active)
{
    if (active)
    {
        this->selected = nullptr;
    }
}


void HyperCsDemux::cs_sync(vp::Block *__this, int cs, int active)
{
    HyperCsDemux *_this = (HyperCsDemux *)__this;

    _this->selected = nullptr;
    if (cs >= 0 && cs < (int)_this->out.size() && _this->out[cs]->vp::Port::is_bound)
    {
        _this->out[cs]->cs_sync(cs, active);
        if (active)
        {
            _this->selected = _this->out[cs].get();
        }
    }
}


void HyperCsDemux::sync_cycle(vp::Block *__this, int data)
{
    HyperCsDemux *_this = (HyperCsDemux *)__this;

    if (_this->selected)
    {
        _this->selected->sync_cycle(data);
    }
}


void HyperCsDemux::device_sync_cycle(vp::Block *__this, int data)
{
    ((HyperCsDemux *)__this)->in.sync_cycle(data);
}


extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new HyperCsDemux(config);
}
