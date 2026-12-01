#include <jni.h>

#include <string>

#include "qemu_controller.h"
#include "iso_inspector.h"
#include "manifest_verifier.h"
#include "perf_sampler.h"
#include "rfb_client.h"
#include "audio_pipe.h"
#include "diagnostics.h"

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
Java_com_androwin_core_engine_NativeEngine_engineLogTail(JNIEnv* env, jobject) {
    return env->NewStringUTF(androwin::QemuController::instance().engineLogTail().c_str());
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

JNIEXPORT jstring JNICALL
Java_com_androwin_core_engine_NativeEngine_runDiagnostics(
    JNIEnv* env, jobject, jstring engineDir, jstring firmwareDir,
    jstring dataDir, jstring manifestFile) {
    return env->NewStringUTF(androwin::Diagnostics::runToJson(
        jstringToStd(env, engineDir), jstringToStd(env, firmwareDir),
        jstringToStd(env, dataDir), jstringToStd(env, manifestFile)).c_str());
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

// ---- Resource governance (85% budget) -------------------------------------
JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_vmSetBalloon(
    JNIEnv*, jobject, jint vmId, jlong megabytes) {
    return androwin::QemuController::instance().vmSetBalloon(vmId, (long)megabytes);
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_vmSetCpuThrottle(
    JNIEnv*, jobject, jint vmId, jint percent) {
    return androwin::QemuController::instance().vmSetCpuThrottle(vmId, percent);
}

// ---- Snapshots -------------------------------------------------------------
JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_vmSnapshotSave(
    JNIEnv* env, jobject, jint vmId, jstring tag, jstring stateFile) {
    std::string err;
    return androwin::QemuController::instance().saveSnapshot(
        vmId, jstringToStd(env, tag), jstringToStd(env, stateFile), err);
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_vmSnapshotLoad(
    JNIEnv* env, jobject, jint vmId, jstring tag, jstring stateFile) {
    std::string err;
    return androwin::QemuController::instance().loadSnapshot(
        vmId, jstringToStd(env, tag), jstringToStd(env, stateFile), err);
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_vmSnapshotDelete(
    JNIEnv* env, jobject, jint vmId, jstring tag) {
    std::string err;
    return androwin::QemuController::instance().deleteSnapshot(
        vmId, jstringToStd(env, tag), err);
}

JNIEXPORT jstring JNICALL
Java_com_androwin_core_engine_NativeEngine_vmSnapshotList(
    JNIEnv* env, jobject, jint vmId) {
    return env->NewStringUTF(
        androwin::QemuController::instance().listSnapshotsJson(vmId).c_str());
}

// ---------------------------------------------------------------------------
// Audio pipe: QEMU audio backend -> ring -> AudioTrack playback thread.
// ---------------------------------------------------------------------------
static androwin::AudioRing g_audioRing(8192);

JNIEXPORT void JNICALL
Java_com_androwin_core_engine_NativeEngine_audioConfigure(
    JNIEnv*, jobject, jint sampleRate, jint channels) {
    g_audioRing.configure(sampleRate, channels);
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_audioRingAvailable(JNIEnv*, jobject) {
    return (jint)g_audioRing.available();
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_audioPullFrames(
    JNIEnv* env, jobject, jshortArray out) {
    jsize len = env->GetArrayLength(out);
    int channels = g_audioRing.channels();
    if (channels <= 0) return 0;
    size_t frames = (size_t)len / channels;
    std::vector<int16_t> tmp(frames * channels);
    size_t got = g_audioRing.read(tmp.data(), frames);
    if (got > 0) {
        env->SetShortArrayRegion(out, 0, (jsize)(got * channels), tmp.data());
    }
    return (jint)got;
}

// ---------------------------------------------------------------------------
// Display bridge: one active RFB session at a time (the visible VM desktop).
// ---------------------------------------------------------------------------
static androwin::RfbClient g_display;

JNIEXPORT jboolean JNICALL
Java_com_androwin_core_engine_NativeEngine_displayConnect(
    JNIEnv* env, jobject, jstring host, jint port) {
    return g_display.connect(jstringToStd(env, host), port, 5000) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_androwin_core_engine_NativeEngine_displayClose(JNIEnv*, jobject) {
    g_display.close();
}

JNIEXPORT jboolean JNICALL
Java_com_androwin_core_engine_NativeEngine_displayRequestUpdate(
    JNIEnv*, jobject, jboolean incremental) {
    return g_display.requestUpdate(incremental == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_androwin_core_engine_NativeEngine_displayPoll(JNIEnv*, jobject) {
    std::vector<androwin::RfbRect> dirty;
    return g_display.processServerMessages(16, dirty) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_displayWidth(JNIEnv*, jobject) {
    return g_display.width();
}

JNIEXPORT jint JNICALL
Java_com_androwin_core_engine_NativeEngine_displayHeight(JNIEnv*, jobject) {
    return g_display.height();
}

JNIEXPORT jboolean JNICALL
Java_com_androwin_core_engine_NativeEngine_displayGetFrame(
    JNIEnv* env, jobject, jintArray out) {
    const auto& fb = g_display.framebuffer();
    jsize len = env->GetArrayLength(out);
    if ((size_t)len != fb.size()) return JNI_FALSE;
    env->SetIntArrayRegion(out, 0, len, reinterpret_cast<const jint*>(fb.data()));
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_androwin_core_engine_NativeEngine_displayPointer(
    JNIEnv*, jobject, jint x, jint y, jbyte buttons) {
    return g_display.sendPointer(x, y, (uint8_t)buttons) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_androwin_core_engine_NativeEngine_displayKey(
    JNIEnv*, jobject, jboolean down, jint keysym) {
    return g_display.sendKey(down == JNI_TRUE, (uint32_t)keysym) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_androwin_core_engine_NativeEngine_displayClipboardSet(
    JNIEnv* env, jobject, jstring text) {
    return g_display.sendClipboardText(jstringToStd(env, text)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL
Java_com_androwin_core_engine_NativeEngine_displayClipboardTake(JNIEnv* env, jobject) {
    std::string text;
    if (g_display.hasClipboardUpdate()) {
        text = g_display.takeClipboard();
    }
    return env->NewStringUTF(text.c_str());
}

} // extern "C"
