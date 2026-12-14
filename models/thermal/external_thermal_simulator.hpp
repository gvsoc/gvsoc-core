// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cerrno>
#include <stdexcept>
#include <unistd.h>
#include "thermal_simulator.hpp"

// Private, same-host connection to the launching process. Only that process
// handles plugin discovery, protocol encoding, timeouts and child processes.
// Blocking until the reply keeps feedback ordered in simulated time.
class ExternalThermalSimulator final : public ThermalSimulator
{
public:
    ExternalThermalSimulator(int samples, int feedback) : samples(samples), feedback(feedback) {}

    void update(int64_t duration_ps, const std::vector<ThermalPower> &power_w,
        std::vector<double> &temp_c, bool final) override
    {
        static_assert(sizeof(ThermalPower) == 3 * sizeof(double));
        // Native byte order, matching struct.Struct("=qq") in the launcher.
        int64_t header[] = {duration_ps, final};
        write_all(header, sizeof(header));
        if (duration_ps > 0)
            write_all(power_w.data(), power_w.size() * sizeof(ThermalPower));

        // A final reply confirms successful delivery, but is never applied.
        transfer([&](size_t offset, size_t n) {
            return read(feedback, reinterpret_cast<char *>(temp_c.data()) + offset, n);
        }, temp_c.size() * sizeof(double));
    }

private:
    int samples, feedback;

    void write_all(const void *data, size_t size)
    {
        transfer([&](size_t offset, size_t n) {
            return write(samples, static_cast<const char *>(data) + offset, n);
        }, size);
    }

    template<typename Operation>
    static void transfer(Operation op, size_t size)
    {
        size_t offset = 0;
        while (offset < size)
        {
            ssize_t n = op(offset, size - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) throw std::runtime_error("launcher connection closed");
            offset += n;
        }
    }
};
