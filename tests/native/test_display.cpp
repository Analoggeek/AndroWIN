// AndroWIN display bridge — RFB/VNC client tests against a real fake server.
//
// The fake server (fake_vnc_server.py) speaks RFB 3.8 over TCP exactly like
// QEMU's -vnc endpoint: security None, raw frames, copyrect, desktop resize.
// This validates the full display path the Windows desktop will travel.
//
// Usage: test_display <normal_port> <shift_port>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <chrono>

#include "../../android-app/src/main/cpp/rfb_client.h"

using namespace androwin;

static int failures = 0;
static int checks = 0;

#define CHECK(cond) do { \
    ++checks; \
    if (!(cond)) { ++failures; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

#define CHECK_EQ(a, b) do { \
    ++checks; \
    auto va = (a); auto vb = (b); \
    if (!(va == vb)) { \
        ++failures; \
        fprintf(stderr, "FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a, #b); \
    } \
} while (0)

// Must match pattern_pixel() in fake_vnc_server.py
static uint32_t patternPixel(int x, int y) {
    uint32_t r = (x * 7 + 13) & 0xFF;
    uint32_t g = (y * 5 + 29) & 0xFF;
    uint32_t b = (x ^ y) & 0xFF;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void testRawFrame(int port) {
    RfbClient client;
    CHECK(client.connect("127.0.0.1", port, 3000));
    CHECK_EQ(client.width(), 64);
    CHECK_EQ(client.height(), 48);

    // Full frame request -> one raw rectangle with the test pattern
    CHECK(client.requestUpdate(false));
    std::vector<RfbRect> dirty;
    CHECK(client.processServerMessages(3000, dirty));
    CHECK_EQ(dirty.size(), size_t(1));
    CHECK_EQ(dirty[0].w, 64);
    CHECK_EQ(dirty[0].h, 48);

    // Every pixel must match the deterministic pattern
    const auto& fb = client.framebuffer();
    CHECK_EQ(fb.size(), size_t(64 * 48));
    bool allMatch = true;
    for (int y = 0; y < 48 && allMatch; ++y) {
        for (int x = 0; x < 64; ++x) {
            if (fb[(size_t)y * 64 + x] != patternPixel(x, y)) {
                fprintf(stderr, "  pixel mismatch at (%d,%d): %08x != %08x\n",
                        x, y, fb[(size_t)y * 64 + x], patternPixel(x, y));
                allMatch = false;
                break;
            }
        }
    }
    CHECK(allMatch);

    // Incremental request with no changes -> zero rectangles, no dirty
    CHECK(client.requestUpdate(true));
    std::vector<RfbRect> none;
    CHECK(client.processServerMessages(3000, none));
    CHECK_EQ(none.size(), size_t(0));

    // Input messages must not break the connection
    CHECK(client.sendPointer(10, 20, 0x01));
    CHECK(client.sendKey(true, 'a'));
    CHECK(client.sendKey(false, 'a'));
    CHECK(client.isConnected());

    // Clipboard loopback: ClientCutText -> (fake server echoes) -> ServerCutText
    CHECK(!client.hasClipboardUpdate());
    CHECK(client.sendClipboardText("hello androwin"));
    std::vector<RfbRect> clipDirty;
    CHECK(client.processServerMessages(2000, clipDirty));
    CHECK(client.hasClipboardUpdate());
    CHECK_EQ(client.takeClipboard(), std::string("hello androwin"));
    CHECK(!client.hasClipboardUpdate()); // takeClipboard clears the flag

    // Unicode-safe roundtrip (UTF-8 bytes pass through untouched)
    CHECK(client.sendClipboardText("namaste \xE0\xA4\xA8\xE0\xA4\xAE\xE0\xA4\xB8\xE0\xA5\x8D\xE0\xA4\xA4\xE0\xA5\x87"));
    CHECK(client.processServerMessages(2000, clipDirty));
    CHECK_EQ(client.takeClipboard(),
             std::string("namaste \xE0\xA4\xA8\xE0\xA4\xAE\xE0\xA4\xB8\xE0\xA5\x8D\xE0\xA4\xA4\xE0\xA5\x87"));

    // A timeout with no server data is a clean non-fatal return
    std::vector<RfbRect> timeoutDirty;
    CHECK(!client.processServerMessages(150, timeoutDirty));
    CHECK(client.isConnected());
}

static void testCopyRectAndResize(int port) {
    RfbClient client;
    CHECK(client.connect("127.0.0.1", port, 3000));

    // Frame 0: full raw pattern
    CHECK(client.requestUpdate(false));
    std::vector<RfbRect> d0;
    CHECK(client.processServerMessages(3000, d0));
    CHECK_EQ(d0.size(), size_t(1));

    // Frame 1: CopyRect shifts everything one pixel right
    CHECK(client.requestUpdate(true));
    std::vector<RfbRect> d1;
    CHECK(client.processServerMessages(3000, d1));
    CHECK_EQ(d1.size(), size_t(1));
    CHECK_EQ(d1[0].x, 1);

    const auto& fb = client.framebuffer();
    CHECK_EQ(fb[1], patternPixel(0, 0));   // old (0,0) now at (1,0)
    CHECK_EQ(fb[2], patternPixel(1, 0));   // old (1,0) now at (2,0)
    CHECK_EQ(fb[(size_t)1 * 64 + 1], patternPixel(0, 1));

    // Frame 2: DesktopSize to 32x24
    CHECK(client.requestUpdate(true));
    std::vector<RfbRect> d2;
    CHECK(client.processServerMessages(3000, d2));
    CHECK_EQ(client.width(), 32);
    CHECK_EQ(client.height(), 24);
    CHECK_EQ(client.framebuffer().size(), size_t(32 * 24));
}

static void testBadConnect() {
    RfbClient client;
    // nothing listens here — must fail cleanly, no crash
    CHECK(!client.connect("127.0.0.1", 59999, 300));
    CHECK(!client.isConnected());
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: test_display <normal_port> <shift_port>\n");
        return 2;
    }
    printf("AndroWIN display bridge tests (RFB client)\n");
    printf("-----------------------------------------\n");
    testRawFrame(atoi(argv[1]));
    testCopyRectAndResize(atoi(argv[2]));
    testBadConnect();
    printf("-----------------------------------------\n");
    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
