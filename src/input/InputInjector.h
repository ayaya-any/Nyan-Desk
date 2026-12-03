#pragma once

#include "core/Protocol.h"

namespace nyandesk {

class InputInjector {
public:
    static void injectMouse(const MouseEventMsg& msg, const MonitorInfo& activeMonitor);
    static void injectKey(const KeyEventMsg& msg);
    static void injectSpecialAction(SpecialKeyAction action);
};

} // namespace nyandesk
