package com.androwin.core.vm

import android.util.Log
import com.androwin.core.engine.NativeEngine
import org.json.JSONObject

enum class VmState { OFF, BOOTING, RUNNING, PAUSED, SAVED, CRASHED }

/**
 * High-level VM lifecycle manager. All execution goes through [NativeEngine];
 * this class adds state tracking, safe defaults and crash detection.
 */
class VmController {

    private val running = mutableMapOf<Int, VmState>()

    /**
     * Start a VM from a persisted configuration file.
     * @return the VM id (>= 0) on success, or the engine's negative error code
     * unchanged (-2 config, -3 spawn, -4 QMP, -5 disk) so callers can show an
     * actionable message. -1 only when the engine itself is unavailable.
     */
    fun start(configPath: String): Int {
        val vmId = try {
            NativeEngine.startVm(configPath)
        } catch (t: Throwable) {
            Log.e(TAG, "startVm threw", t)
            return -1
        }
        return if (vmId >= 0) {
            running[vmId] = VmState.BOOTING
            vmId
        } else {
            Log.e(TAG, "startVm failed with code $vmId for $configPath")
            vmId
        }
    }

    fun shutdown(vmId: Int): Boolean {
        val rc = NativeEngine.stopVm(vmId)
        if (rc == 0) running[vmId] = VmState.OFF
        return rc == 0
    }

    fun pause(vmId: Int): Boolean {
        if (NativeEngine.pauseVm(vmId) != 0) return false
        running[vmId] = VmState.PAUSED
        return true
    }

    fun resume(vmId: Int): Boolean {
        if (NativeEngine.resumeVm(vmId) != 0) return false
        running[vmId] = VmState.RUNNING
        return true
    }

    /** Last resort for hung VMs — prefer [shutdown]. */
    fun forceKill(vmId: Int) {
        NativeEngine.forceKillVm(vmId)
        running[vmId] = VmState.CRASHED
    }

    /** Live status from the native engine (JSON). */
    fun status(vmId: Int): JSONObject = try {
        JSONObject(NativeEngine.getVmStatus(vmId))
    } catch (e: Throwable) {
        Log.e(TAG, "status query failed", e)
        JSONObject().put("state", "unknown")
    }

    fun isRunning(vmId: Int): Boolean =
        running[vmId] in setOf(VmState.BOOTING, VmState.RUNNING)

    companion object {
        private const val TAG = "VmController"
    }
}
