#include <jni.h>

#include <string>

#include "qemu_controller.h"
#include "iso_inspector.h"
#include "manifest_verifier.h"
#include "perf_sampler.h"

namespace {

std::string jstringToStd(JNIEnv* env, jstring value) {
    if (value == nullptr) return {};
    const char* chars = env->GetStringUTFChars(value, nullptr);
    std::string out(chars);
    env->ReleaseStringUTFChars(value, chars);
    return out;
}

} // namespace

extern "C" {

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_initializeEngine(JNIEnv*, jobject) {
    // Validate native engine availability, load configuration, init logging.
    // Real QEMU engine linkage lands in Milestone 1 (docs/ROADMAP.md).
    return 0;
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_startVm(JNIEnv* env, jobject, jstring configPath) {
    return androwin::QemuController::instance().startVm(jstringToStd(env, configPath));
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_stopVm(JNIEnv*, jobject, jint vmId) {
    return androwin::QemuController::instance().stopVm(vmId);
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_pauseVm(JNIEnv*, jobject, jint vmId) {
    return androwin::QemuController::instance().pauseVm(vmId);
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_resumeVm(JNIEnv*, jobject, jint vmId) {
    return androwin::QemuController::instance().resumeVm(vmId);
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_forceKillVm(JNIEnv*, jobject, jint vmId) {
    return androwin::QemuController::instance().forceKillVm(vmId);
}

JNIEXPORT jstring JNICALL
Java_com_androwin_core_engine_NativeEngine_getVmStatus(JNIEnv* env, jobject, jint vmId) {
    return env->NewStringUTF(androwin::QemuController::instance().statusJson(vmId).c_str());
}

JNIEXPORT jstring JNICALL
Java_com_androwin_core_engine_NativeEngine_getPerformanceData(JNIEnv* env, jobject, jint vmId) {
    return env->NewStringUTF(androwin::QemuController::instance().performanceJson(vmId).c_str());
}

JNIEXPORT jstring JNICALL
Java_com_androwin_core_engine_NativeEngine_getEngineCapabilities(JNIEnv* env, jobject) {
    return env->NewStringUTF(androwin::QemuController::instance().capabilitiesJson().c_str());
}

JNIEXPORT jstring JNICALL
Java_com_androwin_core_engine_NativeEngine_inspectIso(JNIEnv* env, jobject, jstring path) {
    auto inspection = androwin::IsoInspector::inspect(jstringToStd(env, path));
    return env->NewStringUTF(inspection.toJson().c_str());
}

JNIEXPORT jstring JNICALL
Java_com_androwin_core_engine_NativeEngine_verifyEnginePackage(
    JNIEnv* env, jobject, jstring manifestPath, jstring packageDir) {
    auto result = androwin::ManifestVerifier::verify(
        jstringToStd(env, manifestPath), jstringToStd(env, packageDir));
    return env->NewStringUTF(result.toJson().c_str());
}

JNIEXPORT jstring JNICALL
Java_com_androwin_core_engine_NativeEngine_samplePerformance(
    JNIEnv* env, jobject, jint vmPid) {
    static androwin::PerfSampler sampler;
    return env->NewStringUTF(sampler.sample(vmPid).toJson().c_str());
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_sendTouch(
    JNIEnv*, jobject, jint vmId, jfloat x, jfloat y, jint viewW, jint viewH,
    jboolean down, jboolean isMove) {
    return androwin::QemuController::instance().sendTouch(
        vmId, x, y, viewW, viewH, down == JNI_TRUE, isMove == JNI_TRUE);
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_sendKey(
    JNIEnv*, jobject, jint vmId, jint androidKeycode, jboolean down) {
    return androwin::QemuController::instance().sendKey(
        vmId, androidKeycode, down == JNI_TRUE);
}

} // extern "C"
