#pragma once

#include "mnm/infrastructure/http_client.hpp"

namespace mnm {
// WinHTTP implementation used by the desktop app. Synchronous and therefore
// only called from the Connection Information worker thread. HTTPS
// certificates are validated by WinHTTP with the system trust store.
class WinHttpClient final : public HttpClient {
public:
    HttpGetResponse get(const std::string& url, std::chrono::milliseconds timeout) override;
};
}  // namespace mnm
