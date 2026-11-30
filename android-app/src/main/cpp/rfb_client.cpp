#include "rfb_client.h"

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <netdb.h>
#include <cerrno>
#include <cstring>
#include <cstdio>

namespace androwin {

namespace {

// RFB multi-byte values are big-endian.
inline void put16(uint8_t* p, uint16_t v) { p[0] = v >> 8; p[1] = v & 0xFF; }
inline void put32(uint8_t* p, uint32_t v) {
    p[0] = v >> 24; p[1] = (v >> 16) & 0xFF; p[2] = (v >> 8) & 0xFF; p[3] = v & 0xFF;
}
inline uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
inline uint32_t get32(const uint8_t* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

constexpr uint8_t MSG_FRAMEBUFFER_UPDATE = 0;
constexpr uint8_t MSG_BELL = 2;
constexpr uint8_t MSG_SERVER_CUT_TEXT = 3;

constexpr int32_t ENC_RAW = 0;
constexpr int32_t ENC_COPYRECT = 1;
constexpr int32_t ENC_DESKTOP_SIZE = -223;

constexpr int MAX_DIM = 8192; // sanity bound for hostile/misbehaving servers

} // namespace

void RfbClient::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool RfbClient::sendAll(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::write(fd_, p + sent, len - sent);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

bool RfbClient::recvAll(void* data, size_t len) {
    uint8_t* p = static_cast<uint8_t*>(data);
    size_t got = 0;
    while (got < len) {
        ssize_t n = ::read(fd_, p + got, len - got);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

bool RfbClient::connect(const std::string& host, int port, int timeoutMs) {
    close();

    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return false;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        // resolve localhost aliases only; the display path is on-device
        hostent* he = gethostbyname(host.c_str());
        if (!he) { close(); return false; }
        std::memcpy(&addr.sin_addr, he->h_addr, (size_t)he->h_length);
    }

    // simple non-blocking connect with timeout
    int flags = fcntl(fd_, F_GETFL, 0);
    fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    int rc = ::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc != 0) {
        if (errno != EINPROGRESS) { close(); return false; }
        pollfd pfd{fd_, POLLOUT, 0};
        if (::poll(&pfd, 1, timeoutMs) <= 0) { close(); return false; }
        int err = 0;
        socklen_t errLen = sizeof err;
        ::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &errLen);
        if (err != 0) { close(); return false; }
    }
    fcntl(fd_, F_SETFL, flags);

    int one = 1;
    ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    return handshake();
}

bool RfbClient::handshake() {
    // 1) Protocol version
    char serverVer[13] = {0};
    if (!recvAll(serverVer, 12)) { close(); return false; }
    if (std::strncmp(serverVer, "RFB ", 4) != 0) { close(); return false; }

    const char* clientVer = "RFB 003.008\n";
    if (!sendAll(clientVer, 12)) { close(); return false; }

    // 2) Security: pick None (1); refuse VNC auth (2) honestly.
    uint8_t nTypes = 0;
    if (!recvAll(&nTypes, 1)) { close(); return false; }
    if (nTypes == 0) {
        // failure: server sends reason string
        close();
        return false;
    }
    std::vector<uint8_t> types(nTypes);
    if (!recvAll(types.data(), nTypes)) { close(); return false; }

    bool hasNone = false;
    for (uint8_t t : types) if (t == 1) hasNone = true;
    if (!hasNone) {
        // No unauthenticated path (e.g. only VNC-auth offered). Refuse cleanly.
        close();
        return false;
    }
    uint8_t pick = 1;
    if (!sendAll(&pick, 1)) { close(); return false; }

    // SecurityResult (3.8+: always sent, even for None)
    uint8_t result[4];
    if (!recvAll(result, 4)) { close(); return false; }
    if (get32(result) != 0) { close(); return false; }

    // 3) ClientInit: shared flag
    uint8_t shared = 1;
    if (!sendAll(&shared, 1)) { close(); return false; }

    // 4) ServerInit
    uint8_t init[24];
    if (!recvAll(init, 24)) { close(); return false; }
    width_ = get16(init);
    height_ = get16(init + 2);
    uint32_t nameLen = get32(init + 20);
    if (width_ <= 0 || height_ <= 0 || width_ > MAX_DIM || height_ > MAX_DIM) {
        close();
        return false;
    }
    if (nameLen > 0) {
        std::vector<uint8_t> name(nameLen);
        if (!recvAll(name.data(), nameLen)) { close(); return false; }
    }

    fb_.assign((size_t)width_ * height_, 0xFF000000);

    // 5) Prefer 32bpp RGB (little-endian, 0x00RRGGBB after byte swap).
    uint8_t spf[20] = {0};
    spf[0] = 0; // message-type SetPixelFormat
    spf[4] = 32; // bits-per-pixel
    spf[5] = 24; // depth
    spf[6] = 0;  // little-endian
    spf[7] = 1;  // true-colour
    put16(spf + 8, 255);  // red-max
    put16(spf + 10, 255); // green-max
    put16(spf + 12, 255); // blue-max
    spf[14] = 16; // red-shift
    spf[15] = 8;  // green-shift
    spf[16] = 0;  // blue-shift
    if (!sendAll(spf, 20)) { close(); return false; }

    // 6) SetEncodings: Raw, CopyRect, DesktopSize
    uint8_t se[8 + 12] = {0};
    se[0] = 2; // SetEncodings
    put16(se + 2, 3); // number-of-encodings
    put32(se + 4, (uint32_t)ENC_RAW);
    put32(se + 8, (uint32_t)ENC_COPYRECT);
    put32(se + 12, (uint32_t)ENC_DESKTOP_SIZE);
    if (!sendAll(se, 16)) { close(); return false; }

    return true;
}

bool RfbClient::requestUpdate(bool incremental) {
    if (fd_ < 0) return false;
    uint8_t req[10] = {0};
    req[0] = 3; // FramebufferUpdateRequest
    req[1] = incremental ? 1 : 0;
    put16(req + 2, 0);
    put16(req + 4, 0);
    put16(req + 6, (uint16_t)width_);
    put16(req + 8, (uint16_t)height_);
    return sendAll(req, 10);
}

bool RfbClient::handleFramebufferUpdate(std::vector<RfbRect>& dirty) {
    uint8_t header[3]; // pad(1) + count(2) — msg type already consumed
    if (!recvAll(header, 3)) return false;
    uint16_t count = get16(header + 1);

    for (uint16_t i = 0; i < count; ++i) {
        uint8_t rh[12];
        if (!recvAll(rh, 12)) return false;
        RfbRect r;
        r.x = get16(rh);
        r.y = get16(rh + 2);
        r.w = get16(rh + 4);
        r.h = get16(rh + 6);
        int32_t enc = (int32_t)get32(rh + 8);

        if (r.x < 0 || r.y < 0 || r.w < 0 || r.h < 0 ||
            r.x + r.w > width_ || r.y + r.h > height_) {
            return false; // protocol violation — drop the connection
        }

        if (enc == ENC_RAW) {
            std::vector<uint8_t> row((size_t)r.w * 4);
            for (int y = 0; y < r.h; ++y) {
                if (!recvAll(row.data(), row.size())) return false;
                uint32_t* dst = &fb_[(size_t)(r.y + y) * width_ + r.x];
                for (int x = 0; x < r.w; ++x) {
                    // little-endian 32bpp: bytes B,G,R,X -> 0x00RRGGBB
                    const uint8_t* px = row.data() + (size_t)x * 4;
                    dst[x] = 0xFF000000u | ((uint32_t)px[2] << 16) |
                             ((uint32_t)px[1] << 8) | px[0];
                }
            }
            dirty.push_back(r);
        } else if (enc == ENC_COPYRECT) {
            uint8_t src[4];
            if (!recvAll(src, 4)) return false;
            int sx = get16(src);
            int sy = get16(src + 2);
            if (sx + r.w > width_ || sy + r.h > height_) return false;
            for (int y = 0; y < r.h; ++y) {
                const uint32_t* s = &fb_[(size_t)(sy + y) * width_ + sx];
                uint32_t* d = &fb_[(size_t)(r.y + y) * width_ + r.x];
                std::memmove(d, s, (size_t)r.w * sizeof(uint32_t));
            }
            dirty.push_back(r);
        } else if (enc == ENC_DESKTOP_SIZE) {
            // no payload; resize
            if (r.w > MAX_DIM || r.h > MAX_DIM || r.w <= 0 || r.h <= 0) return false;
            width_ = r.w;
            height_ = r.h;
            fb_.assign((size_t)width_ * height_, 0xFF000000);
            dirty.push_back(RfbRect{0, 0, width_, height_});
        } else {
            // Unsupported encoding — the server was told our encoding list;
            // treat as fatal rather than silently corrupting the frame.
            return false;
        }
    }
    return true;
}

bool RfbClient::processServerMessages(int timeoutMs, std::vector<RfbRect>& dirty) {
    if (fd_ < 0) return false;
    bool handledAny = false;

    while (true) {
        pollfd pfd{fd_, POLLIN, 0};
        int pr = ::poll(&pfd, 1, timeoutMs);
        if (pr <= 0) break; // timeout — return what we have

        uint8_t msgType;
        if (!recvAll(&msgType, 1)) {
            close();
            return false;
        }
        switch (msgType) {
            case MSG_FRAMEBUFFER_UPDATE:
                if (!handleFramebufferUpdate(dirty)) {
                    close();
                    return false;
                }
                handledAny = true;
                break;
            case MSG_BELL:
                break;
            case MSG_SERVER_CUT_TEXT: {
                uint8_t hdr[7];
                if (!recvAll(hdr, 7)) { close(); return false; }
                uint32_t len = get32(hdr + 3);
                if (len > 1u << 24) { close(); return false; }
                std::vector<uint8_t> text(len);
                if (len && !recvAll(text.data(), len)) { close(); return false; }
                clipboard_.assign(text.begin(), text.end());
                clipboardDirty_ = true;
                handledAny = true; // new data arrived (guest clipboard)
                break;
            }
            default:
                close();
                return false;
        }
        timeoutMs = 0; // drain without blocking after the first message
    }
    return handledAny;
}

bool RfbClient::sendPointer(int x, int y, uint8_t buttonMask) {
    if (fd_ < 0) return false;
    uint8_t ev[6] = {0};
    ev[0] = 5; // PointerEvent
    ev[1] = buttonMask;
    put16(ev + 2, (uint16_t)(x < 0 ? 0 : x));
    put16(ev + 4, (uint16_t)(y < 0 ? 0 : y));
    return sendAll(ev, 6);
}

bool RfbClient::sendKey(bool down, uint32_t keysym) {
    if (fd_ < 0) return false;
    uint8_t ev[8] = {0};
    ev[0] = 4; // KeyEvent
    ev[1] = down ? 1 : 0;
    put32(ev + 4, keysym);
    return sendAll(ev, 8);
}

uint32_t RfbClient::keysymFromUnicode(uint32_t codepoint) {
    // For Latin-1 and ASCII the keysym equals the codepoint (X11 convention).
    if (codepoint >= 0x20 && codepoint <= 0xFF) return codepoint;
    return 0; // unmapped
}

bool RfbClient::sendClipboardText(const std::string& text) {
    if (fd_ < 0) return false;
    if (text.size() > (1u << 24)) return false;
    uint8_t hdr[8] = {0};
    hdr[0] = 6; // ClientCutText
    put32(hdr + 4, (uint32_t)text.size());
    return sendAll(hdr, 8) && sendAll(text.data(), text.size());
}

std::string RfbClient::takeClipboard() {
    clipboardDirty_ = false;
    return clipboard_;
}

} // namespace androwin
