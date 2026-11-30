#include "input_bridge.h"

#include <cstdio>

namespace androwin {

namespace {

std::string number(int v) { return std::to_string(v); }

// QEMU absolute pointer axis range.
constexpr int ABS_MAX = 32767;

} // namespace

std::string InputBridge::touchToQmpEvents(const TouchPoint& p) {
    // Clamp to the view and normalize.
    float x = p.x < 0 ? 0 : (p.x > p.viewWidth ? (float)p.viewWidth : p.x);
    float y = p.y < 0 ? 0 : (p.y > p.viewHeight ? (float)p.viewHeight : p.y);
    int absX = p.viewWidth > 0 ? (int)(x * ABS_MAX / p.viewWidth) : 0;
    int absY = p.viewHeight > 0 ? (int)(y * ABS_MAX / p.viewHeight) : 0;
    if (absX > ABS_MAX) absX = ABS_MAX;
    if (absY > ABS_MAX) absY = ABS_MAX;

    std::string events = "[";
    events += "{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + number(absX) + "}},";
    events += "{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + number(absY) + "}}";

    if (!p.isMove) {
        events += ",{\"type\":\"btn\",\"data\":{\"down\":" + std::string(p.down ? "true" : "false") +
                  ",\"button\":\"left\"}}";
    }
    events += "]";
    return events;
}

std::string InputBridge::scrollWheelToQmpEvents(int dxSteps, int dySteps) {
    // Wheel buttons: "up"/"down" (btn 4/5), "left"/"right" (btn 6/7).
    // Convention: dySteps > 0 scrolls up, dxSteps > 0 scrolls left.
    std::string events = "[";
    bool first = true;
    auto emit = [&](const char* button) {
        if (!first) events += ",";
        first = false;
        events += std::string("{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"") +
                  button + "\"}},";
        events += std::string("{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"") +
                  button + "\"}}";
    };

    int ay = dySteps < 0 ? -dySteps : dySteps;
    for (int i = 0; i < ay; ++i) emit(dySteps > 0 ? "up" : "down");
    int ax = dxSteps < 0 ? -dxSteps : dxSteps;
    for (int i = 0; i < ax; ++i) emit(dxSteps > 0 ? "left" : "right");

    events += "]";
    return events;
}

std::string InputBridge::androidKeycodeToQkey(int k) {
    // Android KeyEvent.KEYCODE_* -> QEMU QKeyCode names (qcode.json).
    // Letters: KEYCODE_A(29) .. KEYCODE_Z(54) -> "a" .. "z"
    if (k >= 29 && k <= 54) {
        return std::string(1, (char)('a' + (k - 29)));
    }
    // Digits: KEYCODE_0(7) .. KEYCODE_9(16) -> "0" .. "9"
    if (k >= 7 && k <= 16) {
        return std::string(1, (char)('0' + (k - 7)));
    }
    // Function keys: KEYCODE_F1(131) .. KEYCODE_F12(142)
    if (k >= 131 && k <= 142) {
        return "f" + number(k - 130);
    }
    // Keypad: KEYCODE_NUMPAD_1(144) .. NUMPAD_9(152), NUMPAD_0(153)
    if (k >= 144 && k <= 152) {
        return "kp_" + number(k - 143);
    }
    switch (k) {
        case 67: return "backspace";
        case 66: return "ret";
        case 61: return "tab";
        case 111: return "esc";
        case 62: return "spc";
        case 59: return "shift";
        case 60: return "shift_r";
        case 113: return "ctrl";
        case 114: return "ctrl_r";
        case 57: return "alt";
        case 58: return "alt_r";
        case 117: return "caps_lock";
        case 55: return "comma";
        case 56: return "dot";
        case 76: return "slash";
        case 74: return "semicolon";
        case 75: return "apostrophe";
        case 73: return "grave_accent";
        case 69: return "minus";
        case 70: return "equal";
        case 71: return "left_bracket";
        case 72: return "right_bracket";
        case 78: return "backslash";
        case 112: return "delete";
        case 122: return "home";
        case 123: return "end";
        case 92: return "pgup";
        case 93: return "pgdn";
        case 19: return "up";
        case 20: return "down";
        case 21: return "left";
        case 22: return "right";
        case 124: return "insert";
        case 153: return "kp_0";
        case 154: return "kp_add";
        case 155: return "kp_divide";
        case 156: return "kp_multiply";
        case 157: return "kp_subtract";
        case 158: return "kp_decimal";
        case 159: return "kp_equals";
        case 160: return "kp_enter";
        case 161: return "sysrq";
        case 87: return "stop";
        case 88: return "again";
        case 120: return "print";
        default: return "";
    }
}

std::string InputBridge::keyToQmpEvents(int androidKeycode, bool down) {
    std::string qkey = androidKeycodeToQkey(androidKeycode);
    if (qkey.empty()) return "[]";
    return "[{\"type\":\"key\",\"data\":{\"down\":" + std::string(down ? "true" : "false") +
           ",\"key\":\"" + qkey + "\"}}]";
}

std::string InputBridge::wrapInputCommand(const std::string& eventsArrayJson) {
    return "{\"execute\":\"input-send-event\",\"arguments\":{\"events\":" +
           eventsArrayJson + "}}";
}

} // namespace androwin
