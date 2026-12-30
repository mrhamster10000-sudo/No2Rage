#pragma once

#include <string_view>

namespace mnm {
inline constexpr std::string_view application_name = "No2Rage";
[[nodiscard]] std::string_view version() noexcept;
}
