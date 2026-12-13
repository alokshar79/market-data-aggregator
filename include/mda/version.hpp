#pragma once

#include <string_view>

namespace mda {

/// Version string of the library, e.g. "0.1.0".
std::string_view version() noexcept;

} // namespace mda
