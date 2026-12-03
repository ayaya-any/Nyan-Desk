#include "input/InputInjector.h"
#include "core/Logger.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace nyandesk {

namespace {

void sendKeyCombo(const std::vector<WORD>& vks) {
    std::vector<INPUT> inputs;
    inputs.reserve(vks.size() * 2);

    for (WORD vk : vks) {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
        inputs.push_back(in);
    }
    for (auto it = vks.rbegin(); it != vks.rend(); ++it) {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = *it;
        in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(*it, MAPVK_VK_TO_VSC));
        in.ki.dwFlags = KEYEVENTF_KEYUP;
        inputs.push_back(in);
    }

    SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
}

} // namespace

void InputInjector::injectMouse(const MouseEventMsg& msg, const MonitorInfo& activeMonitor) {
    const double nx = std::clamp(msg.normX, 0.0, 1.0);
    const double ny = std::clamp(msg.normY, 0.0, 1.0);

    const int monW = std::max(1, static_cast<int>(activeMonitor.width));
    const int monH = std::max(1, static_cast<int>(activeMonitor.height));

    const double targetScreenX = static_cast<double>(activeMonitor.x) + nx * static_cast<double>(monW - 1);
    const double targetScreenY = static_cast<double>(activeMonitor.y) + ny * static_cast<double>(monH - 1);

    const int virtX = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int virtY = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int virtW = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    const int virtH = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));

    const LONG absX = static_cast<LONG>(std::llround(((targetScreenX - virtX) * 65535.0) / std::max(1, virtW - 1)));
    const LONG absY = static_cast<LONG>(std::llround(((targetScreenY - virtY) * 65535.0) / std::max(1, virtH - 1)));

    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = std::clamp<LONG>(absX, 0, 65535);
    in.mi.dy = std::clamp<LONG>(absY, 0, 65535);

    switch (msg.action) {
        case MouseAction::Move:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            break;
        case MouseAction::LeftDown:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_LEFTDOWN;
            break;
        case MouseAction::LeftUp:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_LEFTUP;
            break;
        case MouseAction::RightDown:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_RIGHTDOWN;
            break;
        case MouseAction::RightUp:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_RIGHTUP;
            break;
        case MouseAction::MiddleDown:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MIDDLEDOWN;
            break;
        case MouseAction::MiddleUp:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MIDDLEUP;
            break;
        case MouseAction::X1Down:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_XDOWN;
            in.mi.mouseData = XBUTTON1;
            break;
        case MouseAction::X1Up:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_XUP;
            in.mi.mouseData = XBUTTON1;
            break;
        case MouseAction::X2Down:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_XDOWN;
            in.mi.mouseData = XBUTTON2;
            break;
        case MouseAction::X2Up:
            in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_XUP;
            in.mi.mouseData = XBUTTON2;
            break;
        case MouseAction::WheelVertical:
            in.mi.dwFlags = MOUSEEVENTF_WHEEL;
            in.mi.mouseData = static_cast<DWORD>(msg.wheelDelta);
            break;
        case MouseAction::WheelHorizontal:
            in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
            in.mi.mouseData = static_cast<DWORD>(msg.wheelDelta);
            break;
    }

    SendInput(1, &in, sizeof(INPUT));
}

void InputInjector::injectKey(const KeyEventMsg& msg) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;

    if (msg.scanCode != 0) {
        in.ki.wScan = msg.scanCode;
        in.ki.dwFlags = KEYEVENTF_SCANCODE;
        if (msg.isExtended) {
            in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        }
        if (!msg.isDown) {
            in.ki.dwFlags |= KEYEVENTF_KEYUP;
        }
    } else if (msg.virtualKey != 0) {
        in.ki.wVk = static_cast<WORD>(msg.virtualKey);
        if (msg.isExtended) {
            in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        }
        if (!msg.isDown) {
            in.ki.dwFlags |= KEYEVENTF_KEYUP;
        }
    } else {
        return;
    }

    SendInput(1, &in, sizeof(INPUT));
}

void InputInjector::injectSpecialAction(SpecialKeyAction action) {
    switch (action) {
        case SpecialKeyAction::CtrlAltDel: {
            using SendSasFn = VOID(WINAPI*)(BOOL);
            HMODULE sasMod = LoadLibraryW(L"sas.dll");
            if (sasMod) {
                auto fn = reinterpret_cast<SendSasFn>(GetProcAddress(sasMod, "SendSAS"));
                if (fn) {
                    fn(FALSE);
                }
                FreeLibrary(sasMod);
            } else {
                NYAN_LOG_WARN("Input", QStringLiteral("SendSAS requires elevated service privileges on Windows."));
            }
            break;
        }
        case SpecialKeyAction::TaskManager:
            sendKeyCombo({VK_CONTROL, VK_SHIFT, VK_ESCAPE});
            break;
        case SpecialKeyAction::LockWorkstation:
            LockWorkStation();
            break;
        case SpecialKeyAction::ShowDesktop:
            sendKeyCombo({VK_LWIN, 'D'});
            break;
        case SpecialKeyAction::AltTab:
            sendKeyCombo({VK_MENU, VK_TAB});
            break;
    }
}

} // namespace nyandesk
