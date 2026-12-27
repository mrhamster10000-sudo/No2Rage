#pragma once

#include <chrono>
#include <optional>
#include <stop_token>
#include <string>
#include <system_error>

namespace mnm {
using ProbeLatency = std::chrono::steady_clock::duration;
enum class ProbeStatus { Success, Timeout, Error, Cancelled };

struct ProbeRequest {
    std::string target;
    std::chrono::milliseconds timeout{1000};
};

struct ProbeResult {
    ProbeResult(std::string target_id, ProbeStatus outcome,
                std::optional<ProbeLatency> measured = {}, std::error_code failure = {});

    const std::string target;
    const ProbeStatus status;
    const std::optional<ProbeLatency> latency;
    const std::error_code error;

    [[nodiscard]] bool counts_as_attempt() const noexcept { return status != ProbeStatus::Cancelled; }
};

class ProbeSource {
public:
    virtual ~ProbeSource() = default;
    [[nodiscard]] virtual ProbeResult probe(const ProbeRequest&, std::stop_token = {}) const = 0;
};

class SimulatedProbeSource final : public ProbeSource {
public:
    explicit SimulatedProbeSource(ProbeStatus outcome) : outcome_(outcome) {}
    [[nodiscard]] ProbeResult probe(const ProbeRequest&, std::stop_token = {}) const override;
private:
    ProbeStatus outcome_;
};
}
