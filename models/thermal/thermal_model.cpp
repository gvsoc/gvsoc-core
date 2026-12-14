// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)
//
// Closed-loop thermal model.
//
// Periodically samples the power consumed at each configured sync point
// (a component path whose top power trace covers the whole subtree),
// hands the powers to a thermal simulator (see thermal_simulator.hpp), and applies the returned temperatures
// back onto the power sources so that temperature-dependent power tables
// are re-evaluated.
//
// Power is sampled through the never-reset total energy counters of the
// power traces, by taking deltas, so any number of consumers (this model,
// --power report captures, proxy reports) can observe power without
// interfering with each other.

#include <memory>
#include <string>
#include <vector>

#include <vp/vp.hpp>
#include <thermal/thermal_model/thermal_model_config.hpp>

#include "thermal_simulator.hpp"
#include "external_thermal_simulator.hpp"

class ThermalModel : public vp::Component
{
public:
    ThermalModel(vp::ComponentConf &config);

    ThermalModelConfig cfg;

private:
    struct SyncPoint
    {
        std::string name;
        std::string path;
        vp::Block *block = NULL;
        vp::Trace temp_trace;
        // Power sampled at each update (W), exposed as a child of the
        // temperature trace ("temp_<name>/power")
        vp::Trace power_trace;
        double prev_dynamic = 0.0;
        double prev_leakage = 0.0;
    };

    void start() override;
    void reset(bool active) override;
    void stop() override;
    void sample(bool final);
    int64_t last_sample_ps = 0;
    static void event_handler(vp::Block *__this, vp::TimeEvent *event);

    static std::vector<std::string> split_path(const std::string &path);

    vp::TimeEvent event;
    vp::Trace trace;
    std::unique_ptr<ThermalSimulator> simulator;
    std::vector<SyncPoint *> sync_points;
    std::vector<ThermalPower> power_w;
    std::vector<double> temp_c;
    // False when power modeling is disabled, in which case the model stays
    // fully inert (no periodic event)
    bool enabled = false;
};



ThermalModel::ThermalModel(vp::ComponentConf &config)
    : vp::Component(config, this->cfg), event(this, &ThermalModel::event_handler)
{
    traces.new_trace("trace", &this->trace, vp::DEBUG);

    std::vector<double> rth, tau;
    for (size_t i = 0; i < this->cfg.sync_points_count; i++)
    {
        const ThermalSyncPointConfig &point_cfg = this->cfg.sync_points[i];

        SyncPoint *point = new SyncPoint();
        point->name = point_cfg.name;
        point->path = point_cfg.component_path;
        traces.new_trace_event_real("temp_" + point->name, &point->temp_trace);
        double initial = this->cfg.sample_fd >= 0 ? point_cfg.initial_c : this->cfg.temp_init;
        this->temp_c.push_back(initial);
        point->temp_trace.event_real(initial);
        // The sampled power, as a child of the temperature trace so both
        // show up together in the GUI trace tree
        traces.new_trace_event_real("temp_" + point->name + "/power",
            &point->power_trace);
        point->power_trace.event_real(0.0);
        this->sync_points.push_back(point);

        rth.push_back(point_cfg.rth);
        tau.push_back(point_cfg.tau);
    }

    if (this->cfg.sample_fd >= 0)
        this->simulator = std::make_unique<ExternalThermalSimulator>(this->cfg.sample_fd, this->cfg.feedback_fd);
    else if (!this->sync_points.empty())
        this->simulator = std::make_unique<RcThermalSimulator>(
            this->cfg.temp_ambient, std::move(rth), std::move(tau));
    this->power_w.resize(this->sync_points.size());
}



void ThermalModel::start()
{
    // Stay silently dormant when no sync point is configured, so that
    // targets can embed a thermal model which is only activated when a
    // sync points file is given through the 'file' parameter
    if (this->sync_points.empty())
    {
        return;
    }

    this->enabled = this->power.get_engine()->is_enabled();
    if (!this->enabled)
    {
        this->trace.force_warning_no_error(
            "Thermal model is inactive since power modeling is disabled (use --power)\n");
        return;
    }

    vp::Block *top = this;
    while (top->get_parent())
    {
        top = top->get_parent();
    }

    if (this->cfg.period <= 0)
        this->trace.fatal("Thermal sampling period must be positive\n");

    for (size_t i = 0; i < this->sync_points.size(); ++i)
    {
        SyncPoint *point = this->sync_points[i];
        point->block = top->get_block_from_path(split_path(point->path));
        if (point->block == NULL)
        {
            this->trace.fatal("Could not resolve thermal sync point (path: %s)\n",
                point->path.c_str());
            return;
        }

        double voltage = this->cfg.sync_points[i].voltage_v;
        if (this->cfg.sample_fd >= 0 && voltage > 0.0)
            point->block->power.voltage_set_all(voltage);
        point->block->power.temperature_set_all(this->temp_c[i]);
        point->block->power.get_total_energy(&point->prev_dynamic, &point->prev_leakage);
    }
}



void ThermalModel::reset(bool active)
{
    if (!active && this->time.get_time() == 0 && this->enabled)
    {
        this->event.enqueue(this->cfg.period);
    }
}



void ThermalModel::event_handler(vp::Block *__this, vp::TimeEvent *event)
{
    ThermalModel *_this = (ThermalModel *)__this;

    _this->sample(false);
    // A sampler alone must not keep an otherwise idle platform running.
    if (_this->cfg.sample_fd < 0 || _this->time.get_engine()->next_event_time_get() >= 0)
        event->enqueue(_this->cfg.period);
}


void ThermalModel::stop()
{
    if (this->enabled && this->cfg.sample_fd >= 0)
    {
        this->enabled = false;
        this->event.cancel();
        this->sample(true);
    }
}


void ThermalModel::sample(bool final)
{
    int64_t now = this->time.get_time();
    int64_t elapsed = now - this->last_sample_ps;
    this->last_sample_ps = now;

    // Take every snapshot before applying any temperature. Termination at
    // an exact boundary still notifies the solver but carries no samples.
    if (elapsed > 0)
    {
        for (size_t i = 0; i < this->sync_points.size(); ++i)
        {
            SyncPoint *point = this->sync_points[i];
            double dynamic, leakage;
            point->block->power.get_total_energy(&dynamic, &leakage);
            this->power_w[i] = {(dynamic - point->prev_dynamic) / elapsed,
                                (leakage - point->prev_leakage) / elapsed,
                                point->block->power.get_temperature()};
            point->prev_dynamic = dynamic;
            point->prev_leakage = leakage;
        }
    }

    try
    {
        this->simulator->update(elapsed, this->power_w, this->temp_c, final);
    }
    catch (const std::exception &error)
    {
        this->trace.fatal("Thermal simulator failed: %s\n", error.what());
    }
    if (final) return;

    for (size_t i = 0; i < this->sync_points.size(); i++)
    {
        SyncPoint *point = this->sync_points[i];

        point->block->power.temperature_set_all(this->temp_c[i]);
        point->temp_trace.event_real(this->temp_c[i]);
        point->power_trace.event_real(this->power_w[i].total());

        this->trace.msg(vp::TraceLevel::DEBUG,
            "Updated sync point (name: %s, power: %f W, temp: %f C)\n",
            point->name.c_str(), this->power_w[i].total(), this->temp_c[i]);

        if (this->cfg.verbose)
        {
            printf("[%ld] thermal %s power_w=%.9f temp_c=%.3f\n",
                this->time.get_time(), point->name.c_str(), this->power_w[i].total(),
                this->temp_c[i]);
        }
    }

}



std::vector<std::string> ThermalModel::split_path(const std::string &path)
{
    std::vector<std::string> result;
    std::string current;
    for (char c : path)
    {
        if (c == '/')
        {
            if (!current.empty())
            {
                result.push_back(current);
                current.clear();
            }
        }
        else
        {
            current += c;
        }
    }
    if (!current.empty())
    {
        result.push_back(current);
    }
    return result;
}



extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new ThermalModel(config);
}
