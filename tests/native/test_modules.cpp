// AndroWIN native modules — host-side unit tests.
//
//   1. SHA-256 against FIPS 180-4 vectors + a Python-hashlib cross-check blob
//   2. Engine manifest verifier (generate, verify, tamper, missing files)
//   3. Input bridge (touch->QMP pointer, Android keycode -> QEMU QKeyCode)
//   4. Perf sampler (/proc + thermal, schema and sanity)
//
// Usage: test_modules <workdir>
//   workdir/testblob.bin   random blob written by run_tests.sh
//   workdir/testblob.sha256 its expected hash from python3 hashlib

#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <chrono>

#include "../../android-app/src/main/cpp/sha256.h"
#include "../../android-app/src/main/cpp/manifest_verifier.h"
#include "../../android-app/src/main/cpp/input_bridge.h"
#include "../../android-app/src/main/cpp/perf_sampler.h"
#include "../../android-app/src/main/cpp/json.h"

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

// ---------------------------------------------------------------------------
static void testSha256() {
    CHECK_EQ(Sha256::hexOf("", 0),
             std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(Sha256::hexOf("abc", 3),
             std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    const char* m56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK_EQ(Sha256::hexOf(m56, 56),
             std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    const char* m112 =
        "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnop"
        "jklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    CHECK_EQ(Sha256::hexOf(m112, 112),
             std::string("cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"));

    // 1,000,000 x 'a' — exercises multi-block + padding boundary
    {
        Sha256 h;
        std::string chunk(1000, 'a');
        for (int i = 0; i < 1000; ++i) h.update(chunk);
        CHECK_EQ(h.hexDigest(),
                 std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    }

    // streaming vs one-shot consistency
    {
        Sha256 h;
        h.update("ab");
        h.update("c");
        CHECK_EQ(h.hexDigest(), Sha256::hexOf("abc", 3));
    }
}

static void testSha256AgainstPython(const std::string& workdir) {
    std::ifstream blob(workdir + "/testblob.bin", std::ios::binary);
    std::ifstream exp(workdir + "/testblob.sha256");
    if (!blob || !exp) {
        fprintf(stderr, "NOTE: python cross-check blob missing, skipping\n");
        return;
    }
    std::string content((std::istreambuf_iterator<char>(blob)),
                        std::istreambuf_iterator<char>());
    std::string expected;
    std::getline(exp, expected);

    CHECK_EQ(Sha256::hexOf(content.data(), content.size()), expected);
    CHECK_EQ(Sha256::hexOfFile(workdir + "/testblob.bin"), expected);
}

// ---------------------------------------------------------------------------
static void writeFile(const std::string& path, const std::string& content) {
    std::ofstream f(path, std::ios::binary);
    f << content;
}

static void testManifestVerifier(const std::string& workdir) {
    std::string pkg = workdir + "/engine-pkg";
    mkdir(pkg.c_str(), 0755);
    writeFile(pkg + "/qemu-system-aarch64", "fake engine binary v1");
    writeFile(pkg + "/QEMU_EFI.fd", "fake firmware v1");

    // 1) generate + verify roundtrip
    auto manifest = ManifestVerifier::generate(pkg, "AndroWIN", "0.1.0");
    writeFile(workdir + "/manifest.json", manifest);

    auto r = ManifestVerifier::verify(workdir + "/manifest.json", pkg);
    CHECK(r.ok);
    CHECK_EQ(r.components.size(), size_t(2));
    CHECK_EQ(r.error, std::string(""));

    // 2) tampered component must be rejected
    writeFile(pkg + "/qemu-system-aarch64", "fake engine binary v1 TAMPERED");
    auto r2 = ManifestVerifier::verify(workdir + "/manifest.json", pkg);
    CHECK(!r2.ok);
    bool foundMismatch = false;
    for (const auto& c : r2.components) {
        if (c.name == "qemu-system-aarch64") {
            CHECK(c.present);
            CHECK(!c.hashMatches);
            foundMismatch = true;
        }
    }
    CHECK(foundMismatch);

    // 3) missing required component must be rejected
    unlink((pkg + "/QEMU_EFI.fd").c_str());
    auto r3 = ManifestVerifier::verify(workdir + "/manifest.json", pkg);
    CHECK(!r3.ok);

    // 4) placeholder hashes (pre-release template) verify on presence
    writeFile(pkg + "/qemu-system-aarch64", "anything");
    writeFile(pkg + "/QEMU_EFI.fd", "anything");
    writeFile(workdir + "/manifest-placeholder.json",
              "{\"product\":\"AndroWIN\",\"engine_version\":\"0.1.0\",\"components\":["
              "{\"name\":\"qemu-system-aarch64\",\"required\":true,"
              "\"sha256\":\"GENERATED_AT_RELEASE\"},"
              "{\"name\":\"QEMU_EFI.fd\",\"required\":true,"
              "\"sha256\":\"GENERATED_AT_RELEASE\"},"
              "{\"name\":\"missing-optional\",\"required\":false,"
              "\"sha256\":\"GENERATED_AT_RELEASE\"}]}");
    auto r4 = ManifestVerifier::verify(workdir + "/manifest-placeholder.json", pkg);
    CHECK(r4.ok); // optional missing is fine; placeholders pass on presence

    // 5) unreadable manifest reports an error, never crashes
    auto r5 = ManifestVerifier::verify(workdir + "/no-such-manifest.json", pkg);
    CHECK(!r5.ok);
    CHECK(!r5.error.empty());

    // JSON schema sanity
    auto v = json::Value::parse(r.toJson());
    CHECK(v.has("components"));
    CHECK(v["engine_version"].asString() == "0.1.0");
}

// ---------------------------------------------------------------------------
static void testInputBridge() {
    // Touch: center of a 1000x500 view, press
    TouchPoint p;
    p.x = 500; p.y = 250; p.viewWidth = 1000; p.viewHeight = 500; p.down = true;
    auto events = InputBridge::touchToQmpEvents(p);
    auto arr = json::Value::parse(events);
    CHECK(arr.isArray());
    CHECK_EQ(arr.asArray().size(), size_t(3)); // x, y, button
    CHECK_EQ(arr.asArray()[0]["data"]["value"].asLong(), 16383L); // 32767/2
    CHECK_EQ(arr.asArray()[1]["data"]["value"].asLong(), 16383L);
    CHECK(arr.asArray()[2]["data"]["down"].asBool());

    // Move: no button events
    p.isMove = true;
    auto moveEvents = json::Value::parse(InputBridge::touchToQmpEvents(p));
    CHECK_EQ(moveEvents.asArray().size(), size_t(2));

    // Release: button up
    p.isMove = false; p.down = false;
    auto relEvents = json::Value::parse(InputBridge::touchToQmpEvents(p));
    CHECK(!relEvents.asArray()[2]["data"]["down"].asBool());

    // Clamping: out-of-view coordinates stay inside the axis range
    TouchPoint q;
    q.x = -50; q.y = 9999; q.viewWidth = 100; q.viewHeight = 100; q.isMove = true;
    auto clamped = json::Value::parse(InputBridge::touchToQmpEvents(q));
    CHECK_EQ(clamped.asArray()[0]["data"]["value"].asLong(), 0L);
    CHECK_EQ(clamped.asArray()[1]["data"]["value"].asLong(), 32767L);

    // Scroll wheel: 2 up steps -> 4 btn events (press+release each)
    auto scroll = json::Value::parse(InputBridge::scrollWheelToQmpEvents(0, 2));
    CHECK_EQ(scroll.asArray().size(), size_t(4));
    CHECK_EQ(scroll.asArray()[0]["data"]["button"].asString(), std::string("up"));

    // Keycode mapping
    CHECK_EQ(InputBridge::androidKeycodeToQkey(29), std::string("a"));   // KEYCODE_A
    CHECK_EQ(InputBridge::androidKeycodeToQkey(54), std::string("z"));   // KEYCODE_Z
    CHECK_EQ(InputBridge::androidKeycodeToQkey(7), std::string("0"));    // KEYCODE_0
    CHECK_EQ(InputBridge::androidKeycodeToQkey(16), std::string("9"));   // KEYCODE_9
    CHECK_EQ(InputBridge::androidKeycodeToQkey(66), std::string("ret")); // ENTER
    CHECK_EQ(InputBridge::androidKeycodeToQkey(67), std::string("backspace"));
    CHECK_EQ(InputBridge::androidKeycodeToQkey(131), std::string("f1"));
    CHECK_EQ(InputBridge::androidKeycodeToQkey(142), std::string("f12"));
    CHECK_EQ(InputBridge::androidKeycodeToQkey(19), std::string("up"));
    CHECK_EQ(InputBridge::androidKeycodeToQkey(22), std::string("right"));
    CHECK_EQ(InputBridge::androidKeycodeToQkey(144), std::string("kp_1"));
    CHECK_EQ(InputBridge::androidKeycodeToQkey(153), std::string("kp_0"));
    CHECK_EQ(InputBridge::androidKeycodeToQkey(113), std::string("ctrl"));
    CHECK_EQ(InputBridge::androidKeycodeToQkey(999), std::string(""));   // unmapped

    // Key events + full command shape
    auto keyEvents = json::Value::parse(InputBridge::keyToQmpEvents(29, true));
    CHECK_EQ(keyEvents.asArray()[0]["data"]["key"].asString(), std::string("a"));
    CHECK(keyEvents.asArray()[0]["data"]["down"].asBool());
    CHECK_EQ(InputBridge::keyToQmpEvents(999, true), std::string("[]"));

    auto cmd = json::Value::parse(InputBridge::wrapInputCommand(events));
    CHECK_EQ(cmd["execute"].asString(), std::string("input-send-event"));
    CHECK(cmd["arguments"]["events"].isArray());
}

// ---------------------------------------------------------------------------
static void testPerfSampler() {
    PerfSampler sampler;
    auto s1 = sampler.sample(-1);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    auto s2 = sampler.sample(-1);

    CHECK(s2.memTotalKb > 0);
    CHECK(s2.memAvailableKb > 0);
    CHECK(s2.memAvailableKb <= s2.memTotalKb);
    CHECK(s2.hostCpuPercent >= 0.0 && s2.hostCpuPercent <= 100.0);
    CHECK(s2.timestampMs > s1.timestampMs);
    CHECK(s2.thermalC >= -1.0);

    // VM-side sampling against our own process (real /proc/<pid>/stat path)
    auto v1 = sampler.sample(getpid());
    CHECK_EQ(v1.vmPid, (long)getpid());
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    // burn a little CPU so the delta is measurable
    double sink = 0;
    for (int i = 0; i < 2000000; ++i) sink += i * 0.5;
    if (sink < 0) fprintf(stderr, "unreachable\n");
    auto v2 = sampler.sample(getpid());
    CHECK(v2.vmPid == getpid());
    CHECK(v2.vmCpuPercent >= 0.0);

    auto parsed = json::Value::parse(v2.toJson());
    CHECK(parsed.has("host_cpu_percent"));
    CHECK(parsed.has("mem_available_kb"));
    CHECK(parsed.has("thermal_c"));
    CHECK(parsed.has("vm_cpu_percent"));
}

int main(int argc, char** argv) {
    std::string workdir = argc > 1 ? argv[1] : "/tmp";
    printf("AndroWIN native module tests\n");
    printf("----------------------------\n");
    testSha256();
    testSha256AgainstPython(workdir);
    testManifestVerifier(workdir);
    testInputBridge();
    testPerfSampler();
    printf("----------------------------\n");
    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
