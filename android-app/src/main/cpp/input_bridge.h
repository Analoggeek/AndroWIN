#pragma once

// Input bridge: translate Android input into QEMU QMP input-send-event
// documents. Pure logic — fully unit-testable on the host.
//
// QMP input-send-event schema:
//   {"execute":"input-send-event","arguments":{"events":[ ... ]}}
//   {"type":"abs","data":{"axis":"x"|"y","value":0..32767}}
//   {"type":"btn","data":{"down":true,"button":"left"|"right"|"middle"|"side"|"extra"}}
//   {"type":"rel","data":{"axis":"dx"|"dy","value":N}}
//   {"type":"key","data":{"down":true,"key":"<qkeycode>"}}

#include <string>
#include <vector>

namespace androwin {

struct TouchPoint {
    int id = 0;
    float x = 0;        // view coordinates
    float y = 0;
    int viewWidth = 1;
    int viewHeight = 1;
    bool down = false;  // true = press/move, false = release
    bool isMove = false;
};

class InputBridge {
public:
    // Single-touch -> absolute pointer (BTN_LEFT) QMP events JSON array text.
    // Coordinates are normalized to the QEMU absolute axis range [0, 32767].
    static std::string touchToQmpEvents(const TouchPoint& p);

    // Two-finger drag -> scroll wheel (btn 4/5 press+release pairs).
    static std::string scrollWheelToQmpEvents(int dxSteps, int dySteps);

    // Android KeyEvent keycode (android.view.KeyEvent.KEYCODE_*) ->
    // QEMU QKeyCode name ("" when unmapped).
    static std::string androidKeycodeToQkey(int androidKeycode);

    // Build a key press/release pair as QMP events JSON array text.
    static std::string keyToQmpEvents(int androidKeycode, bool down);

    // The full QMP command with the events array embedded.
    static std::string wrapInputCommand(const std::string& eventsArrayJson);
};

} // namespace androwin
