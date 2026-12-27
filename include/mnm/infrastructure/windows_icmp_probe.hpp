#pragma once

#include "mnm/core/probe.hpp"

namespace mnm {
// Synchronous: a stop requested after IcmpSendEcho starts cannot interrupt it.
class WindowsIcmpProbeSource final : public ProbeSource {
public:
    [[nodiscard]] ProbeResult probe(const ProbeRequest&, std::stop_token = {}) const override;
};
}
