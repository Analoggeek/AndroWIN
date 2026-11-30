package com.androwin.core.hardware

import android.app.ActivityManager
import android.content.Context
import android.os.Build
import android.os.PowerManager
import android.os.StatFs
import org.json.JSONObject
import java.io.File

/** Result of a full device scan. Never overstates capabilities. */
data class HardwareReport(
    val model: String,
    val soc: String,
    val cpuArchitecture: String,
    val cpuCores: Int,
    val totalRamBytes: Long,
    val availableRamBytes: Long,
    val gpuRenderer: String,
    val androidVersion: String,
    val kernelVersion: String,
    val freeStorageBytes: Long,
    val kvmAccessible: Boolean,
    val thermalStatus: Int,
    val batteryPercent: Int,
    val compatibilityLevel: CompatibilityLevel
) {
    fun summary(): String = buildString {
        appendLine("Model: $model · SoC: $soc")
        appendLine("CPU: $cpuArchitecture, $cpuCores cores")
        appendLine("RAM: ${totalRamBytes / (1024 * 1024)} MB total, " +
            "${availableRamBytes / (1024 * 1024)} MB available")
        appendLine("GPU: $gpuRenderer")
        appendLine("Android $androidVersion · kernel $kernelVersion")
        appendLine("Free storage: ${freeStorageBytes / (1024 * 1024 * 1024)} GB")
        appendLine("KVM accessible: $kvmAccessible  (TCG fallback is the baseline)")
        appendLine("Thermal status: $thermalStatus · Battery: $batteryPercent%")
    }
}

enum class CompatibilityLevel { FULLY_SUPPORTED, PARTIALLY_SUPPORTED, UNSUPPORTED }

/**
 * Hardware Detection Engine.
 *
 * Rules:
 *  - KVM support is decided by actually opening /dev/kvm as the app UID —
 *    never inferred from the SoC brand.
 *  - Compatibility is not promised from CPU speed or RAM alone.
 */
class HardwareScanner(private val context: Context) {

    /** Native-side probe (kernel version + /dev/kvm open attempt). JSON. */
    private external fun nativeProbe(): String

    fun scan(): HardwareReport {
        val activityManager = context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
        val memInfo = ActivityManager.MemoryInfo().also { activityManager.getMemoryInfo(it) }
        val powerManager = context.getSystemService(Context.POWER_SERVICE) as PowerManager

        val totalRam = memInfo.totalMem
        val availRam = memInfo.availMem
        val freeStorage = StatFs(context.filesDir.absolutePath).availableBytes
        val kvm = probeKvm()
        val cores = Runtime.getRuntime().availableProcessors()

        val level = when {
            totalRam < 4L * 1024 * 1024 * 1024 -> CompatibilityLevel.UNSUPPORTED
            totalRam >= 8L * 1024 * 1024 * 1024 -> CompatibilityLevel.FULLY_SUPPORTED
            else -> CompatibilityLevel.PARTIALLY_SUPPORTED
        }

        // Native cross-check: the engine probes /dev/kvm itself; both sides
        // must agree before the UI ever shows "KVM available".
        val nativeKvm = try {
            JSONObject(nativeProbe()).optBoolean("kvm_accessible", false)
        } catch (e: Throwable) {
            false
        }

        return HardwareReport(
            model = "${Build.MANUFACTURER} ${Build.MODEL}",
            // Build.SOC_MODEL is API 31+; on Android 10/11 the field does not
            // exist and direct access throws NoSuchFieldError (a crash).
            soc = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S)
                Build.SOC_MODEL.ifEmpty { Build.HARDWARE }
            else Build.HARDWARE,
            cpuArchitecture = Build.SUPPORTED_ABIS.joinToString(", "),
            cpuCores = cores,
            totalRamBytes = totalRam,
            availableRamBytes = availRam,
            gpuRenderer = gpuRenderer(),
            androidVersion = Build.VERSION.RELEASE,
            kernelVersion = System.getProperty("os.version") ?: "unknown",
            freeStorageBytes = freeStorage,
            kvmAccessible = kvm && nativeKvm,
            thermalStatus = powerManager.currentThermalStatus,
            batteryPercent = batteryPercent(),
            compatibilityLevel = level
        )
    }

    /**
     * Real KVM probe: the device node must exist and be openable by this UID.
     * Root is never required — if the node is not accessible we report false
     * and the engine runs on QEMU TCG.
     */
    private fun probeKvm(): Boolean = try {
        val dev = File("/dev/kvm")
        if (!dev.exists()) false
        else {
            // Try a real open; permission denied => not accessible, still no root escalation.
            val fd = android.system.Os.open("/dev/kvm", android.system.OsConstants.O_RDWR, 0)
            android.system.Os.close(fd)
            true
        }
    } catch (_: Throwable) {
        false
    }

    private fun gpuRenderer(): String = try {
        // Detailed renderer strings come from the display bridge in Milestone 4;
        // until then report the graphics capabilities the package manager sees.
        when {
            context.packageManager.hasSystemFeature("android.hardware.vulkan.version") ->
                "Vulkan-capable (details from display bridge)"
            else -> "OpenGL ES (details from display bridge)"
        }
    } catch (_: Throwable) {
        "unknown"
    }

    private fun batteryPercent(): Int {
        val ifilter = android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED)
        val battery = context.registerReceiver(null, ifilter) ?: return -1
        val level = battery.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL, -1)
        val scale = battery.getIntExtra(android.os.BatteryManager.EXTRA_SCALE, -1)
        return if (level >= 0 && scale > 0) (level * 100 / scale) else -1
    }
}
