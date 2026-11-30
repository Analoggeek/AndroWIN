#pragma once

// RFB/VNC client (display path for the Windows desktop).
//
// AndroWIN runs QEMU with a local VNC server (-vnc 127.0.0.1:N) and renders
// the guest framebuffer in the Android app through this client. Input goes
// through the QMP path (input_bridge) by default; the RFB input messages are
// also implemented for robustness.
//
// Protocol: RFB 3.8, security types None (and VNC-auth rejected cleanly).
// Encodings: Raw (0), CopyRect (1), DesktopSize (-223).
// Pixel path: guest -> RGB32 framebuffer (0x00RRGGBB), ready for Bitmap.

#include <cstdint>
#include <string>
#include <vector>

namespace androwin {

struct RfbRect {
    int x = 0, y = 0, w = 0, h = 0;
};

class RfbClient {
public:
    ~RfbClient() { close(); }

    // TCP connect + full RFB 3.8 handshake (version, security, init).
    // Returns true when ServerInit has been received and the framebuffer
    // is allocated. Any protocol failure closes the connection.
    bool connect(const std::string& host, int port, int timeoutMs = 5000);
    void close();
    bool isConnected() const { return fd_ >= 0; }

    int width() const { return width_; }
    int height() const { return height_; }

    // Request a framebuffer update. incremental=true requests only changes
    // since the last request (delta), false requests a full refresh.
    bool requestUpdate(bool incremental);

    // Process incoming server messages for up to timeoutMs. Populates the
    // framebuffer and fills [dirty] with changed rectangles.
    // Returns false on timeout/error; connection state says which.
    bool processServerMessages(int timeoutMs, std::vector<RfbRect>& dirty);

    // Raw RGB32 framebuffer, row-major, width()*height() pixels, 0x00RRGGBB.
    const std::vector<uint32_t>& framebuffer() const { return fb_; }

    // RFB input (optional path; QMP input is the primary one).
    bool sendPointer(int x, int y, uint8_t buttonMask);
    bool sendKey(bool down, uint32_t keysym);

    // Clipboard bridge: ClientCutText (app -> guest) and ServerCutText
    // capture (guest -> app). takeClipboard() clears the update flag.
    bool sendClipboardText(const std::string& text);
    bool hasClipboardUpdate() const { return clipboardDirty_; }
    std::string takeClipboard();

    // RFB keysym helpers (X11 keysyms used by RFB).
    static uint32_t keysymFromUnicode(uint32_t codepoint);

private:
    bool sendAll(const void* data, size_t len);
    bool recvAll(void* data, size_t len);
    bool handshake();
    bool handleFramebufferUpdate(std::vector<RfbRect>& dirty);

    int fd_ = -1;
    int width_ = 0;
    int height_ = 0;
    std::vector<uint32_t> fb_;
    std::string clipboard_;
    bool clipboardDirty_ = false;
};

} // namespace androwin
