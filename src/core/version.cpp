#include "mnm/core/version_config.h"
#include "mnm/core/version.hpp"

namespace mnm {
std::string_view version() noexcept {
    return MNM_APP_VERSION;
}
}  // namespace mnm
