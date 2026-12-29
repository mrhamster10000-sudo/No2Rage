#pragma once

#include <chrono>
#include <string>

namespace mnm {
// Result of one HTTPS GET. Network failures are reported in-band so callers
// can decide whether a retry is sensible without knowing the HTTP backend.
struct HttpGetResponse {
    int status_code = 0;
    std::string body;
    bool network_error = false;
    bool timed_out = false;
    std::string error;
    std::chrono::seconds retry_after{0};
};

// Narrow blocking HTTP client used only by the background Connection
// Information worker. Implementations must honor the supplied timeout.
class HttpClient {
public:
    virtual ~HttpClient() = default;
    virtual HttpGetResponse get(const std::string& url, std::chrono::milliseconds timeout) = 0;
};
}  // namespace mnm
