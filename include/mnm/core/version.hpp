#pragma once

#include <string_view>

namespace mnm {
inline constexpr std::string_view application_name = "MOBIN NETWORK MONITOR";
[[nodiscard]] std::string_view version() noexcept;
}
