#include <jni.h>
#include <string>
#include <fstream>
#include <unistd.h>
#include <fcntl.h>

namespace {

/**
 * Real KVM probe: /dev/kvm must exist AND be openable by this app UID.
 * Never infer virtualization support from the SoC brand. Root is not required
 * and never assumed — an inaccessible node simply means TCG fallback.
 */
bool probeKvm() {
    int fd = ::open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    ::close(fd);
    return true;
}

std::string kernelVersion() {
    std::ifstream in("/proc/version");
    std::string line;
    if (in && std::getline(in, line)) return line;
    return "unknown";
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_androwin_core_hardware_HardwareScanner_nativeProbe(JNIEnv* env, jobject) {
    std::string json = std::string("{\"kvm_accessible\":") + (probeKvm() ? "true" : "false") +
        ",\"kernel\":\"" + kernelVersion() + "\"}";
    return env->NewStringUTF(json.c_str());
}
