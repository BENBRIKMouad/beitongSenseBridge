#pragma once

#include "devices/ControllerSelection.h"

#include <span>

namespace asb::devices {

// Every controller family the bridge can drive, in enumeration order.
[[nodiscard]] std::span<const ControllerFamily> registeredControllerFamilies();

} // namespace asb::devices
