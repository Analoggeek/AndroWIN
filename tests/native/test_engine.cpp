// AndroWIN native engine — host-side unit tests.
//
// Covers the real logic that ships in the APK:
//   1. json.h parser/writer (config + QMP messages depend on it)
//   2. VmConfig validation + per-architecture QEMU argument builder
//   3. QmpClient against a real AF_UNIX fake QEMU QMP server (forked child)
//
// Build & run:  tests/native/run_tests.sh   (needs g++, no Android SDK)

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <signal.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <chrono>

#include "../../android-app/src/main/cpp/json.h"
#include "../../android-app/src/main/cpp/vm_config.h"
#include "../../android-app/src/main/cpp/qmp_client.h"
#include "../../android-app/src/main/cpp/iso_inspector.h"
#include "../../android-app/src/main/cpp/vm_snapshot.h"

using namespace androwin;

static int failures = 0;
static int checks = 0;

#define CHECK(cond) do { \
    ++checks; \
    if (!(cond)) { \
        ++failures; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ(a, b) do { \
    ++checks; \
    auto va = (a); auto vb = (b); \
    if (!(va == vb)) { \
        ++failures; \
        fprintf(stderr, "FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a, #b); \
    } \
} while (0)

#define CHECK_THROWS(expr) do { \
    ++checks; \
    bool threw = false; \
    try { (void)(expr); } catch (const std::exception&) { threw = true; } \
    if (!threw) { ++failures; fprintf(stderr, "FAIL %s:%d: expected throw: %s\n", __FILE__, __LINE__, #expr); } \
} while (0)

// ---------------------------------------------------------------------------
// 1. JSON tests
// ---------------------------------------------------------------------------
static void testJson() {
    auto v = json::Value::parse(R"({"a": 1, "b": [true, null, "x\ny"], "c": {"d": -2.5}})");
    CHECK(v.isObject());
    CHECK_EQ(v["a"].asLong(), 1L);
    CHECK(v["b"].isArray());
    CHECK_EQ(v["b"].asArray().size(), size_t(3));
    CHECK(v["b"].asArray()[0].asBool());
    CHECK(v["b"].asArray()[1].isNull());
    CHECK_EQ(v["b"].asArray()[2].asString(), std::string("x\ny"));
    CHECK_EQ(v["c"]["d"].asNumber(), -2.5);

    // roundtrip
    auto reparsed = json::Value::parse(v.dump());
    CHECK_EQ(reparsed["c"]["d"].asNumber(), -2.5);

    // escapes
    auto s = json::Value::parse(R"("q\"\\\/")");
    CHECK_EQ(s.asString(), std::string("q\"\\/"));

    // errors
    CHECK_THROWS(json::Value::parse("{"));
    CHECK_THROWS(json::Value::parse("[1,]"));
    CHECK_THROWS(json::Value::parse("\"unterminated"));
    CHECK_THROWS(json::Value::parse("tru"));
    CHECK_THROWS(json::Value::parse("{} extra"));
}

// ---------------------------------------------------------------------------
// 2. VmConfig tests
// ---------------------------------------------------------------------------
static const char* kArmConfig = R"({
    "vm_id": "vm-1",
    "name": "Win11 ARM",
    "architecture": "arm64",
    "cpu_cores": 4,
    "ram_bytes": 4294967296,
    "disk_path": "/data/vms/vm-1.qcow2",
    "iso_path": "/data/iso/win11arm.iso",
    "firmware_path": "/data/fw/QEMU_EFI.fd",
    "qmp_socket_path": "/data/vms/vm-1.qmp",
    "backend": "auto",
    "kvm_available": false
})";

static void testVmConfig() {
    auto cfg = VmConfig::fromJson(kArmConfig);
    CHECK_EQ(cfg.emulatorName(), std::string("qemu-system-aarch64"));
    CHECK_EQ(cfg.effectiveBackend(), std::string("tcg")); // no KVM claimed

    // New schema fields: explicit engine binary path + virtual disk size.
    CHECK(cfg.emulatorPath.empty());
    CHECK_EQ(cfg.diskBytes, 0L); // absent => engine falls back to 64 GiB
    {
        auto engCfg = VmConfig::fromJson(R"({
            "vm_id":"vm-e","architecture":"arm64","cpu_cores":2,"ram_mb":1024,
            "disk_path":"/d.img","disk_bytes":10737418240,
            "firmware_path":"/QEMU_EFI.fd","qmp_socket_path":"/e.qmp",
            "emulator_path":"/data/u/files/engine/components/qemu-system-aarch64"
        })");
        CHECK_EQ(engCfg.emulatorPath,
                 std::string("/data/u/files/engine/components/qemu-system-aarch64"));
        CHECK_EQ(engCfg.diskBytes, 10737418240L);
        // argv[0] stays the plain emulator name even with emulator_path set.
        CHECK_EQ(engCfg.buildArgs()[0], std::string("qemu-system-aarch64"));
    }

    auto args = cfg.buildArgs();
    auto has = [&](const std::string& needle) {
        for (const auto& a : args) if (a.find(needle) != std::string::npos) return true;
        return false;
    };
    CHECK(has("virt,gic-version=3"));
    CHECK(has("tcg,thread=multi"));
    CHECK(has("unix:/data/vms/vm-1.qmp,server=on,wait=off"));
    CHECK(has("file=/data/vms/vm-1.qcow2,format=raw,if=none,id=disk0"));
    CHECK(has("QEMU_EFI.fd"));
    CHECK(has("/data/iso/win11arm.iso"));   // -cdrom install media
    CHECK(has("virtio-gpu-pci"));
    CHECK(has("user,model=virtio-net-pci"));
    CHECK_EQ(args[0], std::string("qemu-system-aarch64"));

    // The RFB endpoint is ALWAYS served (the app's only display path);
    // a config without vnc_display defaults to display 0 (port 5900).
    bool hasVnc = false;
    for (const auto& a : args) if (a.rfind("127.0.0.1:", 0) == 0) hasVnc = true;
    CHECK(hasVnc);

    // With vnc_display set, the loopback RFB endpoint appears
    auto vncCfg = VmConfig::fromJson(R"({
        "vm_id":"vm-vnc","architecture":"arm64","cpu_cores":2,"ram_mb":1024,
        "disk_path":"/d.qcow2","firmware_path":"/QEMU_EFI.fd",
        "qmp_socket_path":"/vm-vnc.qmp","vnc_display":1
    })");
    auto vncArgs = vncCfg.buildArgs();
    bool vncOk = false;
    for (size_t i = 0; i + 1 < vncArgs.size(); ++i)
        if (vncArgs[i] == "-vnc" && vncArgs[i + 1] == "127.0.0.1:1") vncOk = true;
    CHECK(vncOk);

    // audio devices per architecture
    bool virtioSound = false, hda = false, audNone = false;
    for (const auto& a : args) {
        if (a.rfind("virtio-sound-pci", 0) == 0) virtioSound = true;
        if (a == "intel-hda") hda = true;
        if (a == "none,id=aud0") audNone = true;
    }
    CHECK(virtioSound); CHECK(!hda); CHECK(audNone);
    {
        auto xa2 = VmConfig::fromJson(R"({
            "vm_id":"vm-a","architecture":"x64","cpu_cores":2,"ram_mb":1024,
            "disk_path":"/d.qcow2","firmware_path":"/OVMF.fd",
            "qmp_socket_path":"/q.sock","audio_backend":"wav",
            "audio_wav_path":"/tmp/audio.wav"
        })").buildArgs();
        bool wav = false, hda2 = false;
        for (const auto& a : xa2) {
            if (a == "wav,id=aud0,path=/tmp/audio.wav") wav = true;
            if (a == "hda-duplex,audiodev=aud0") hda2 = true;
        }
        CHECK(wav); CHECK(hda2);
    }
    {
        // x86/x64 boot chain: i440FX machine + the Limbo-proven IDE CD formula
        auto xb = VmConfig::fromJson(R"({
            "vm_id":"vm-b","architecture":"x64","cpu_cores":2,"ram_mb":1024,
            "disk_path":"/d.img","iso_path":"/win.iso",
            "firmware_path":"/fw/OVMF.fd","qmp_socket_path":"/q2.sock",
            "backend":"tcg","kvm_available":false
        })").buildArgs();
        auto hasb = [&](const std::string& needle) {
            for (const auto& a : xb) if (a.find(needle) != std::string::npos) return true;
            return false;
        };
        CHECK(hasb("index=0,if=ide,media=disk,format=raw,file=/d.img"));
        CHECK(hasb("index=2,if=ide,media=cdrom,format=raw,file=/win.iso"));
        CHECK(hasb("order=d"));
        bool pcMachine = false;
        for (size_t i = 0; i + 1 < xb.size(); ++i)
            if (xb[i] == "-machine" && xb[i + 1] == "pc") pcMachine = true;
        CHECK(pcMachine);
    }

    // Windows 7 x86 BIOS install: i386 QEMU must use the bundled SeaBIOS
    // ROM and must not depend on the 64-bit OVMF firmware package.
    {
        auto x86Bios = VmConfig::fromJson(R"({
            "vm_id":"vm-win7-x86","architecture":"x86","cpu_cores":2,"ram_mb":1024,
            "disk_path":"/d.img","iso_path":"/win7-x86.iso","iso_boot":"bios",
            "firmware_path":"/data/fw/OVMF.fd","qmp_socket_path":"/x86.qmp",
            "emulator_path":"/data/engine/components/qemu-system-i386",
            "backend":"tcg","kvm_available":false
        })").buildArgs();
        bool i386 = false, seaBios = false, ideCd = false, cdFirst = false;
        for (size_t i = 0; i < x86Bios.size(); ++i) {
            if (i == 0 && x86Bios[i] == "qemu-system-i386") i386 = true;
            if (x86Bios[i] == "-bios" && i + 1 < x86Bios.size() &&
                x86Bios[i + 1] == "/data/engine/components/pc-bios/bios.bin") seaBios = true;
            if (x86Bios[i] == "-drive" && i + 1 < x86Bios.size() &&
                x86Bios[i + 1].find("index=2,if=ide,media=cdrom,format=raw,file=/win7-x86.iso") != std::string::npos)
                ideCd = true;
            if (x86Bios[i] == "-boot" && i + 1 < x86Bios.size() &&
                x86Bios[i + 1] == "order=d") cdFirst = true;
        }
        CHECK(i386); CHECK(seaBios); CHECK(ideCd); CHECK(cdFirst);
    }

    // SMB share -> -netdev user,smb=... (Windows reaches \\10.0.2.4\qemu)
    {
        auto smbArgs = VmConfig::fromJson(R"({
            "vm_id":"vm-s","architecture":"arm64","cpu_cores":2,"ram_mb":1024,
            "disk_path":"/d.qcow2","firmware_path":"/QEMU_EFI.fd",
            "qmp_socket_path":"/q.sock","smb_share_path":"/data/share"
        })").buildArgs();
        bool smb = false, virtioNet = false;
        for (size_t i = 0; i + 1 < smbArgs.size(); ++i) {
            if (smbArgs[i] == "-netdev" && smbArgs[i + 1] == "user,id=net0,smb=/data/share") smb = true;
            if (smbArgs[i] == "-device" && smbArgs[i + 1] == "virtio-net-pci,netdev=net0") virtioNet = true;
        }
        CHECK(smb); CHECK(virtioNet);
    }

    // KVM becomes honest when the probe says so
    auto kvmCfg = VmConfig::fromJson(kArmConfig);
    kvmCfg.kvmAvailable = true;
    CHECK_EQ(kvmCfg.effectiveBackend(), std::string("kvm"));
    auto kvmArgs = kvmCfg.buildArgs();
    bool accelKvm = false;
    for (size_t i = 0; i + 1 < kvmArgs.size(); ++i)
        if (kvmArgs[i] == "-accel" && kvmArgs[i + 1] == "kvm") accelKvm = true;
    CHECK(accelKvm);

    // x64 config
    auto x64 = VmConfig::fromJson(R"({
        "vm_id": "vm-2", "name": "Win10 x64", "architecture": "x64",
        "cpu_cores": 2, "ram_mb": 2048,
        "disk_path": "/d.qcow2", "firmware_path": "/OVMF.fd",
        "qmp_socket_path": "/vm-2.qmp"
    })");
    CHECK_EQ(x64.emulatorName(), std::string("qemu-system-x86_64"));
    auto xa = x64.buildArgs();
    bool pcMach = false, e1000e = false, ovmf = false;
    for (const auto& a : xa) {
        if (a == "pc") pcMach = true;
        if (a.find("e1000e") != std::string::npos) e1000e = true;
        if (a == "/OVMF.fd") ovmf = true;
    }
    CHECK(pcMach); CHECK(e1000e); CHECK(ovmf);

    // validation failures
    CHECK_THROWS(VmConfig::fromJson(R"({"vm_id":"x","architecture":"arm64",
        "cpu_cores":2,"disk_path":"/d","firmware_path":"/f","qmp_socket_path":"/q",
        "ram_mb":128})")); // below 512 MB minimum
    CHECK_THROWS(VmConfig::fromJson(R"({"vm_id":"x","architecture":"risc-v",
        "cpu_cores":2,"disk_path":"/d","firmware_path":"/f","qmp_socket_path":"/q",
        "ram_mb":1024})")); // unknown arch
    CHECK_THROWS(VmConfig::fromJson(R"({"vm_id":"","architecture":"arm64",
        "cpu_cores":2,"disk_path":"/d","firmware_path":"/f","qmp_socket_path":"/q",
        "ram_mb":1024})")); // missing vm_id
    CHECK_THROWS(VmConfig::fromJson(R"({"vm_id":"x","architecture":"arm64",
        "cpu_cores":99,"disk_path":"/d","firmware_path":"/f","qmp_socket_path":"/q",
        "ram_mb":1024})")); // cores out of range
}

// ---------------------------------------------------------------------------
// 3. QMP client vs fake QEMU server
// ---------------------------------------------------------------------------
static pid_t startFakeQmpServer(const std::string& sockPath) {
    pid_t pid = ::fork();
    if (pid != 0) return pid;

    // Child: minimal QMP server
    int srv = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path) - 1);
    ::unlink(sockPath.c_str());
    if (::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) ::_exit(1);
    ::listen(srv, 1);

    int cli = ::accept(srv, nullptr, nullptr);
    if (cli < 0) ::_exit(2);

    auto sendAll = [&](const std::string& s) {
        size_t sent = 0;
        while (sent < s.size()) {
            ssize_t n = ::write(cli, s.data() + sent, s.size() - sent);
            if (n <= 0) ::_exit(3);
            sent += (size_t)n;
        }
    };

    sendAll("{\"QMP\":{\"version\":{\"qemu\":{\"major\":10,\"minor\":2}},\"capabilities\":[]}}\n");

    // Read line-delimited commands
    std::string buf;
    char tmp[512];
    while (true) {
        ssize_t n = ::read(cli, tmp, sizeof tmp);
        if (n <= 0) ::_exit(0);
        buf.append(tmp, (size_t)n);
        size_t nl;
        while ((nl = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (line.find("qmp_capabilities") != std::string::npos) {
                sendAll("{\"return\":{}}\n");
            } else if (line.find("system_powerdown") != std::string::npos) {
                sendAll("{\"return\":{}}\n");
                sendAll("{\"event\":\"SHUTDOWN\",\"data\":{\"guest\":true,\"reason\":\"guest-pulled-acpi\"},\"timestamp\":{\"seconds\":1,\"microseconds\":0}}\n");
            } else if (line.find("query-status") != std::string::npos) {
                sendAll("{\"return\":{\"status\":\"running\",\"running\":true}}\n");
            } else if (line.find("system-reset") != std::string::npos) {
                // Event BEFORE the reply — exercises the client's event queue.
                sendAll("{\"event\":\"RESET\",\"data\":{\"reason\":\"system-reset\"},\"timestamp\":{\"seconds\":2,\"microseconds\":0}}\n");
                sendAll("{\"return\":{}}\n");
            } else if (line.find("\"stop\"") != std::string::npos) {
                sendAll("{\"return\":{}}\n");
            } else if (line.find("\"cont\"") != std::string::npos) {
                sendAll("{\"return\":{}}\n");
            } else if (line.find("snapshot-save") != std::string::npos ||
                       line.find("snapshot-load") != std::string::npos ||
                       line.find("snapshot-delete") != std::string::npos) {
                sendAll("{\"return\":{}}\n");
                sendAll("{\"event\":\"JOB_COMPLETED\",\"data\":{\"id\":\"snap-job\"},\"timestamp\":{\"seconds\":3,\"microseconds\":0}}\n");
            } else if (line.find("job-wait") != std::string::npos) {
                sendAll("{\"return\":{}}\n");
            } else if (line.find("human-monitor-command") != std::string::npos) {
                sendAll("{\"return\":\"Snapshot list: VM state\\r\\n"
                        "ID        TAG               VM SIZE        DATE           VM CLOCK\\r\\n"
                        "1         first                0 2026-11-30 10:00:00   00:00:05.123\\r\\n"
                        "2         after-update            12M 2026-11-30 11:30:00   00:15:40.500\\r\\n\"}\n");
            } else if (line.find("quit") != std::string::npos) {
                sendAll("{\"return\":{}}\n");
                ::_exit(0);
            } else {
                sendAll("{\"error\":{\"class\":\"CommandNotFound\",\"desc\":\"no\"}}\n");
            }
        }
    }
}

static void testQmpClient() {
    std::string sock = "/tmp/androwin-qmp-test-" + std::to_string(::getpid()) + ".sock";
    pid_t server = startFakeQmpServer(sock);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    QmpClient client;
    CHECK(client.connect(sock, 3000));
    CHECK(client.isConnected());

    std::string state, err;
    CHECK(client.queryStatus(state, err));
    CHECK_EQ(state, std::string("running"));

    std::string reply, err2;
    CHECK(client.execute("stop", "", reply, err2));
    CHECK(client.execute("cont", "", reply, err2));

    // Event that arrives BEFORE its command reply must be queued, not lost.
    CHECK(client.execute("system-reset", "", reply, err2));
    std::string resetData;
    CHECK(client.waitEvent("RESET", 1000, resetData));
    CHECK(resetData.find("system-reset") != std::string::npos);

    // powerdown + SHUTDOWN event
    CHECK(client.powerDown(err));
    std::string data;
    CHECK(client.waitEvent("SHUTDOWN", 3000, data));
    CHECK(data.find("guest-pulled-acpi") != std::string::npos);

    // unknown command surfaces an error, not a hang
    CHECK(!client.execute("definitely-not-a-command", "", reply, err2));
    CHECK(err2.find("CommandNotFound") != std::string::npos);

    // connection failure on a dead socket
    QmpClient dead;
    CHECK(!dead.connect("/tmp/androwin-no-such.sock", 300));

    client.disconnect();
    ::kill(server, SIGKILL);
    ::waitpid(server, nullptr, 0);
    ::unlink(sock.c_str());
}

// ---------------------------------------------------------------------------
// 3b. Snapshot manager vs fake QEMU server
// ---------------------------------------------------------------------------
static void testSnapshots() {
    std::string sock = "/tmp/androwin-qmp-snap-" + std::to_string(::getpid()) + ".sock";
    pid_t server = startFakeQmpServer(sock);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    QmpClient client;
    CHECK(client.connect(sock, 3000));

    std::string err;

    // save / load / delete roundtrip — each drives its job to completion
    CHECK(SnapshotManager::save(client, "first", "/data/vms/vm.state", err));
    CHECK(SnapshotManager::load(client, "first", "/data/vms/vm.state", err));
    CHECK(SnapshotManager::remove(client, "first", err));

    // empty tag rejected before any protocol traffic
    CHECK(!SnapshotManager::save(client, "", "/x", err));
    CHECK(!err.empty());

    // listing parses the HMP "info snapshots" output
    std::vector<SnapshotInfo> snaps;
    CHECK(SnapshotManager::list(client, snaps, err));
    CHECK_EQ(snaps.size(), size_t(2));
    if (snaps.size() == 2) {
        CHECK_EQ(snaps[0].tag, std::string("first"));
        CHECK_EQ(snaps[1].tag, std::string("after-update"));
        CHECK_EQ(snaps[1].vmSizeKb, 12L * 1024);       // "12M" -> KB
        CHECK_EQ(snaps[1].date, std::string("2026-11-30 11:30:00"));
    }

    // parser sanity on canned output variants
    auto parsed = SnapshotManager::parseInfoSnapshots(
        "Snapshot list: VM state\nID TAG VM SIZE DATE VM CLOCK\n");
    CHECK_EQ(parsed.size(), size_t(0));

    client.disconnect();
    ::kill(server, SIGKILL);
    ::waitpid(server, nullptr, 0);
    ::unlink(sock.c_str());
}

// ---------------------------------------------------------------------------
// 4. ISO inspector tests (synthetic ISOs generated by make_test_iso.py)
// ---------------------------------------------------------------------------
static void testIsoInspector(const std::string& isoDir) {
    auto check = [&](const std::string& file, bool valid, bool bootable,
                     const std::string& arch, const std::string& machine,
                     bool bios, bool efi) {
        auto r = IsoInspector::inspect(isoDir + "/" + file);
        fprintf(stderr, "  iso %-22s valid=%d bootable=%d bios=%d efi=%d arch=%s pe=%s\n",
                file.c_str(), r.validIso, r.bootable, r.biosBootable,
                r.efiBootable, r.architecture.c_str(), r.peMachine.c_str());
        CHECK_EQ(r.validIso, valid);
        CHECK_EQ(r.bootable, bootable);
        CHECK_EQ(r.biosBootable, bios);
        CHECK_EQ(r.efiBootable, efi);
        CHECK_EQ(r.architecture, arch);
        if (!machine.empty()) CHECK_EQ(r.peMachine, machine);
    };

    // PE machine type is authoritative
    check("arm64.iso", true, true, "arm64", "AA64", false, true);
    check("x64.iso", true, true, "x64", "8664", false, true);
    check("x86.iso", true, true, "x86", "014C", false, true);
    // name fallback: loader named BOOTAA64.EFI with a bogus machine code
    check("namefallback.iso", true, true, "arm64", "", false, true);
    // El Torito catalog present but no loader file
    check("noloader.iso", true, true, "unknown", "", false, true);
    // BIOS-only catalog
    check("bios-only.iso", true, true, "x86", "", true, false);
    // Dual-media: BIOS default entry + EFI section
    check("dual.iso", true, true, "x64", "8664", true, true);
    // No default image (initial entry 0x00) but an EFI section follows —
    // the catalog does NOT end at the initial entry
    check("efi-sectioned.iso", true, true, "unknown", "", false, true);
    // not an ISO at all
    check("garbage.iso", false, false, "unknown", "", false, false);

    // JSON schema sanity
    auto r = IsoInspector::inspect(isoDir + "/arm64.iso");
    auto v = json::Value::parse(r.toJson());
    CHECK_EQ(v["architecture"].asString(), std::string("arm64"));
    CHECK(v["bootable"].asBool());
    CHECK(v["valid_iso"].asBool());
    CHECK(v["efi_bootable"].asBool());
    CHECK(!v["bios_bootable"].asBool());
}

int main(int argc, char** argv) {
    printf("AndroWIN native engine tests\n");
    printf("----------------------------\n");
    testJson();
    testVmConfig();
    testQmpClient();
    testSnapshots();
    if (argc > 1) {
        testIsoInspector(argv[1]);
    } else {
        fprintf(stderr, "NOTE: no ISO dir given, skipping ISO inspector tests\n");
    }
    printf("----------------------------\n");
    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
