package com.androwin.core.engine

/**
 * JNI facade over the native AndroWIN engine (`libandrowin.so`).
 *
 * The native side embeds/invokes QEMU, owns per-VM QMP connections and reports
 * live telemetry. All functions return 0 on success or a negative error code,
 * except [getVmStatus] / [getPerformanceData] which return JSON documents.
 */
object NativeEngine {

    init {
        System.loadLibrary("androwin")
    }

    /** Validate engine availability, load configuration, init logging. */
    external fun initializeEngine(): Int

    /**
     * Start a VM from a validated configuration file.
     * @return the VM identifier (>= 0) or a negative error code.
     */
    external fun startVm(configPath: String): Int

    /** Controlled shutdown (QMP system_powerdown) with timeout handling. */
    external fun stopVm(vmId: Int): Int

    external fun pauseVm(vmId: Int): Int

    external fun resumeVm(vmId: Int): Int

    /** Kill a hung VM as a last resort. */
    external fun forceKillVm(vmId: Int): Int

    /** JSON: state (off/booting/running/paused/saved/crashed), uptime, backend (kvm/tcg). */
    external fun getVmStatus(vmId: Int): String

    /** JSON: vCPU %, RAM, disk I/O, network, FPS, guest uptime. */
    external fun getPerformanceData(vmId: Int): String

    /** JSON: probe results (KVM node access, supported guest targets, engine version). */
    external fun getEngineCapabilities(): String

    /**
     * Inspect a Windows installation ISO (app-private copy): ISO 9660 validity,
     * El Torito bootability, guest architecture and PE machine type.
     * Returns a JSON document — see IsoInspector.
     */
    external fun inspectIso(path: String): String

    /**
     * Verify the stage-2 engine package against its SHA-256 manifest.
     * Returns a JSON document; "ok" is true only when every required component
     * is present and untampered. Tampered packages are rejected.
     */
    external fun verifyEnginePackage(manifestPath: String, packageDir: String): String

    /** Host telemetry sample (JSON): CPU %, memory, VM process CPU, thermal. */
    external fun samplePerformance(vmPid: Int): String

    /** Inject a touch as QMP input events. Returns 0 or a negative error code. */
    external fun sendTouch(
        vmId: Int, x: Float, y: Float, viewWidth: Int, viewHeight: Int,
        down: Boolean, isMove: Boolean
    ): Int

    /** Inject an Android keycode (0 = success, unmapped keys are ignored). */
    external fun sendKey(vmId: Int, androidKeycode: Int, down: Boolean): Int
}
