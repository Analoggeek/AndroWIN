package com.androwin.core.perf

import com.androwin.core.engine.NativeEngine
import org.json.JSONObject

/**
 * Resource Governor — keeps total host utilisation inside a fixed budget
 * (default 85%) so the phone stays responsive while Windows runs: the
 * device must not hang, the app must not hang, and the guest stays smooth.
 *
 * Two real QEMU mechanisms, no fakery:
 *  - CPU: HMP "cpu_throttle" slows all vCPUs when host CPU runs hot
 *    (stepped, and released again the moment the load eases).
 *  - Memory: virtio-balloon shrinks guest RAM when host free memory drops
 *    below 15%, and returns it when pressure clears.
 *
 * All inputs are real measurements from the /proc-based PerfSampler.
 */
class ResourceGovernor(
    private val budgetPercent: Double = 85.0,
    private val minGuestMb: Long = 512
) {

    data class State(
        val throttlePercent: Int = 0,
        val balloonMb: Long = 0,          // 0 = no ballooning (full guest RAM)
        val hostCpuPercent: Double = 0.0,
        val vmCpuPercent: Double = 0.0,
        val memAvailablePercent: Double = 100.0,
        val thermalC: Double = -1.0,
        val budgetPercent: Int = 85,
        val note: String = "idle"
    ) {
        val active: Boolean get() = throttlePercent > 0 || balloonMb > 0

        fun summary(): String = when {
            active && throttlePercent > 0 ->
                "perf guard: throttle $throttlePercent% ($note)"
            active -> "perf guard: balloon -${balloonMb}MB ($note)"
            else -> "perf guard: within ${budgetPercent.toInt()}% budget"
        }
    }

    @Volatile
    var state: State = State()
        private set

    /**
     * One governance step (call every ~5 s while the VM runs). Reads real
     * host + VM telemetry and applies only the deltas — each QMP call has
     * a cost, so unchanged targets are never re-sent. Returns new state.
     */
    fun tick(vmId: Int, vmRamMb: Long): State {
        val host = try {
            JSONObject(NativeEngine.samplePerformance(-1))
        } catch (e: Throwable) { JSONObject() }
        val vm = try {
            JSONObject(NativeEngine.getPerformanceData(vmId))
        } catch (e: Throwable) { JSONObject() }

        val hostCpu = host.optDouble("host_cpu_percent", 0.0)
        val memTotal = host.optLong("mem_total_kb", 1).coerceAtLeast(1)
        val memAvail = host.optLong("mem_available_kb", memTotal)
        val thermal = host.optDouble("thermal_c", -1.0)
        val vmCpu = vm.optDouble("vcpu_percent", 0.0)

        val memAvailPct = memAvail * 100.0 / memTotal
        val cpuLoad = maxOf(hostCpu, vmCpu)

        var throttle = state.throttlePercent
        var balloon = if (state.balloonMb > 0) state.balloonMb else vmRamMb
        val notes = mutableListOf<String>()

        // --- CPU budget: total load stays under the budget line ---------
        if (cpuLoad > budgetPercent || thermal >= 45.0) {
            if (throttle < 60) {
                throttle = minOf(60, throttle + 15)
                notes += "cpu ${"%.0f".format(cpuLoad)}% > budget"
            }
        } else if (cpuLoad < budgetPercent - 20 && throttle > 0) {
            throttle = maxOf(0, throttle - 15)
            notes += "load eased"
        }

        // --- Memory budget: keep >= 15% of host RAM free ----------------
        if (memAvailPct < 15.0) {
            val target = maxOf(minGuestMb, (vmRamMb * 3) / 4)
            if (balloon > target) {
                balloon = target
                notes += "memory pressure ${"%.0f".format(memAvailPct)}% free"
            }
        } else if (memAvailPct > 30.0 && balloon < vmRamMb) {
            balloon = minOf(vmRamMb, balloon + vmRamMb / 4)
            notes += "memory released"
        }

        // --- Apply deltas only ------------------------------------------
        if (throttle != state.throttlePercent) {
            NativeEngine.vmSetCpuThrottle(vmId, throttle)
        }
        if (balloon != state.balloonMb) {
            if (balloon < vmRamMb) {
                NativeEngine.vmSetBalloon(vmId, balloon)
            } else if (state.balloonMb > 0) {
                NativeEngine.vmSetBalloon(vmId, vmRamMb) // release fully
            }
        }

        state = State(
            throttlePercent = throttle,
            balloonMb = if (balloon < vmRamMb) balloon else 0L,
            hostCpuPercent = hostCpu,
            vmCpuPercent = vmCpu,
            memAvailablePercent = memAvailPct,
            thermalC = thermal,
            budgetPercent = budgetPercent.toInt(),
            note = if (notes.isEmpty()) "within budget" else notes.joinToString("; ")
        )
        return state
    }
}
