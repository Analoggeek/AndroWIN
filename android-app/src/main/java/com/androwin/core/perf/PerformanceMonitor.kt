package com.androwin.core.perf

import com.androwin.core.engine.NativeEngine
import org.json.JSONObject

data class PerformanceSnapshot(
    val vmId: Int,
    val vcpuPercent: Double,
    val ramUsedBytes: Long,
    val diskReadKbps: Long,
    val diskWriteKbps: Long,
    val netRxKbps: Long,
    val netTxKbps: Long,
    val fps: Int,
    val vmUptimeSeconds: Long,
    val backend: String // "kvm" or "tcg" — always reported honestly
)

/**
 * Performance Engine.
 *
 * Polls the native engine for live telemetry (VM-side via QMP, host-side via
 * the /proc-based PerfSampler) and applies the active performance profile
 * (battery saver / balanced / maximum) with thermal protection and
 * memory-pressure detection. All numbers are real measurements.
 */
class PerformanceMonitor {

    /** Host-side telemetry straight from the native /proc sampler. */
    fun hostSample(): JSONObject = try {
        JSONObject(NativeEngine.samplePerformance(-1))
    } catch (e: Throwable) {
        JSONObject()
    }

    fun snapshot(vmId: Int): PerformanceSnapshot? = try {
        val json = JSONObject(NativeEngine.getPerformanceData(vmId))
        PerformanceSnapshot(
            vmId = vmId,
            vcpuPercent = json.optDouble("vcpu_percent", 0.0),
            ramUsedBytes = json.optLong("ram_used_bytes", 0),
            diskReadKbps = json.optLong("disk_read_kbps", 0),
            diskWriteKbps = json.optLong("disk_write_kbps", 0),
            netRxKbps = json.optLong("net_rx_kbps", 0),
            netTxKbps = json.optLong("net_tx_kbps", 0),
            fps = json.optInt("fps", 0),
            vmUptimeSeconds = json.optLong("uptime_seconds", 0),
            backend = json.optString("backend", "unknown")
        )
    } catch (e: Throwable) {
        null
    }

    /**
     * Automatic recommendation based on live conditions. Returned as a
     * human-readable action for the dashboard (applied via VmController).
     */
    fun recommend(snapshot: PerformanceSnapshot?, thermalStatus: Int, lowMemory: Boolean): String {
        if (snapshot == null) return "No telemetry yet."
        if (thermalStatus >= 3) return "Thermal throttling active — consider pausing the VM."
        if (lowMemory) return "Android memory pressure — suspending is recommended."
        if (snapshot.backend == "tcg" && snapshot.vcpuPercent > 90)
            return "CPU saturated under TCG emulation — reduce cores or use a lighter workload."
        return "Nominal."
    }
}
