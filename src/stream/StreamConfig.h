#pragma once

#include "core/Modeline.h"
#include "core/StreamTypes.h"
#include "input/ControllerReceiver.h"

#include <string>

namespace mistercast {

struct StreamConfig {
    std::string host;
    bool audioEnabled{};
    Modeline modeline;
    ModeEpoch modeEpoch;
    bool controllerEnabled{};
    std::string mpvIpcPath;
    bool systemGamepads{};
    std::string networkAdapter{};
    DesktopForwarding desktop{};
};

} // namespace mistercast
