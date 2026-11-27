#include "devices/ControllerRegistry.h"

#include "betop/BetopController.h"
#include "flydigi/FlydigiController.h"

namespace asb::devices {

std::span<const ControllerFamily> registeredControllerFamilies() {
    // One line per family. Order decides the 'list' index and which family
    // answers first when several controllers are connected.
    static const ControllerFamily families[] = {
        flydigi::controllerFamily(),
        betop::controllerFamily(),
    };
    return families;
}

} // namespace asb::devices
