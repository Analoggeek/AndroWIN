package com.androwin.core.engine

/**
 * JNI facade over the native AndroWIN engine (`libandrowin.so`).
 *
 * The native side embeds/invokes QEMU, owns per-VM QMP connections and reports
 * live telemetry. All functions return 0 on success or a negative error code,
 * except [getVmStatus] / [getPerformanceData] which return JSON documents.
 */
object NativeEngine {

    /**
     * True when libandrowin.so loaded successfully. When false every native
     * call throws — callers must catch [Throwable] (Errors such as
     * UnsatisfiedLinkError are not Exceptions).
     */
    val available: Boolean

    init {
        available = try {
            System.loadLibrary("androwin")
            true
        } catch (t: Throwable) {
            false
        }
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

    /** Tail of the most recent engine (QEMU) log — for actionable start errors. */
    external fun engineLogTail(): String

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

    /** Run environment diagnostics (JSON checks with ok/warn/fail status). */
    external fun runDiagnostics(
        engineDir: String, firmwareDir: String, dataDir: String, manifestFile: String
    ): String

    /** Inject a touch as QMP input events. Returns 0 or a negative error code. */
    external fun sendTouch(
        vmId: Int, x: Float, y: Float, viewWidth: Int, viewHeight: Int,
        down: Boolean, isMove: Boolean
    ): Int

    /** Inject an Android keycode (0 = success, unmapped keys are ignored). */
    external fun sendKey(vmId: Int, androidKeycode: Int, down: Boolean): Int

    // ---- Snapshots (QMP snapshot-save/load/delete + info snapshots) ----
    external fun vmSnapshotSave(vmId: Int, tag: String, stateFile: String): Int
    external fun vmSnapshotLoad(vmId: Int, tag: String, stateFile: String): Int
    external fun vmSnapshotDelete(vmId: Int, tag: String): Int
    external fun vmSnapshotList(vmId: Int): String

    // Resource governance: balloon guest RAM (MB) / throttle vCPU (0-99 %).
    external fun vmSetBalloon(vmId: Int, megabytes: Long): Int
    external fun vmSetCpuThrottle(vmId: Int, percent: Int): Int

    // ---- Audio pipe (QEMU audio -> ring -> AudioTrack) ----
    external fun audioConfigure(sampleRate: Int, channels: Int)
    external fun audioRingAvailable(): Int
    /** Pull interleaved PCM frames into [out]; returns frames read. */
    external fun audioPullFrames(out: ShortArray): Int

    // ---- Display bridge (RFB client -> QEMU -vnc 127.0.0.1:N) ----
    /** Connect the RFB display session. One active session at a time. */
    external fun displayConnect(host: String, port: Int): Boolean
    external fun displayClose()
    external fun displayRequestUpdate(incremental: Boolean): Boolean
    /** Process server messages for a frame; true when new data arrived. */
    external fun displayPoll(): Boolean
    external fun displayWidth(): Int
    external fun displayHeight(): Int
    /** Copy the RGB32 framebuffer into [out] as 0xFFRRGGBB ints (size w*h). */
    external fun displayGetFrame(out: IntArray): Boolean
    external fun displayPointer(x: Int, y: Int, buttons: Byte): Boolean
    external fun displayKey(down: Boolean, keysym: Int): Boolean

    /** Clipboard bridge: app -> guest (RFB ClientCutText). */
    external fun displayClipboardSet(text: String): Boolean
    /** Guest -> app: returns the pending ServerCutText, "" when none. */
    external fun displayClipboardTake(): String
}
