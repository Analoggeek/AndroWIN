package com.androwin.core.vm

import org.json.JSONObject
import java.io.File

/** Guest CPU architecture — maps 1:1 to a QEMU system-emulation target. */
enum class GuestArchitecture(val qemuTarget: String) {
    ARM64("aarch64-softmmu"),
    X64("x86_64-softmmu"),
    X86("i386-softmmu")
}

/** How the VM executes: honest labels, never claim acceleration we don't have. */
enum class ExecutionBackend { KVM, TCG }

enum class PerformanceProfile { BATTERY_SAVER, BALANCED, MAXIMUM }

/**
 * Validated VM configuration. Written as JSON for the native engine.
 * Resource limits are enforced here — Android always keeps a reserved budget.
 */
data class VmConfiguration(
    val vmId: String,
    val name: String,
    val architecture: GuestArchitecture,
    val cpuCores: Int,
    val ramBytes: Long,
    val diskPath: String,
    val isoPath: String?,
    val firmwarePath: String,
    val qmpSocketPath: String,
    val profile: PerformanceProfile,
    val requestedBackend: ExecutionBackend?, // null = auto-select best available
    val smbSharePath: String = "",   // shared folder: guest sees \\10.0.2.4\qemu
    val audioBackend: String = "none" // "none" | "wav"
) {
    init {
        require(cpuCores in 1..8) { "cpuCores out of safe range" }
        require(ramBytes >= 512L * 1024 * 1024) { "RAM below minimum (512 MB)" }
        require(name.isNotBlank()) { "VM name must not be blank" }
    }

    fun toJson(): JSONObject = JSONObject().apply {
        put("vm_id", vmId)
        put("name", name)
        put("architecture", architecture.name.lowercase())
        put("qemu_target", architecture.qemuTarget)
        put("cpu_cores", cpuCores)
        put("ram_bytes", ramBytes)
        put("disk_path", diskPath)
        put("iso_path", isoPath ?: JSONObject.NULL)
        put("firmware_path", firmwarePath)
        put("qmp_socket_path", qmpSocketPath)
        put("smb_share_path", smbSharePath)
        put("audio_backend", audioBackend)
        put("profile", profile.name.lowercase())
        put("backend", requestedBackend?.name?.lowercase() ?: "auto")
    }

    companion object {
        /**
         * Conservative starting recommendations — the app recalculates from live
         * available resources before creating a VM. Never allocates all RAM/cores.
         */
        fun recommendedRam(totalDeviceRam: Long): Long = when {
            totalDeviceRam <= 4L * gb -> 1 * gb
            totalDeviceRam <= 6L * gb -> (1.5 * gb).toLong()
            totalDeviceRam <= 8L * gb -> 2 * gb
            totalDeviceRam <= 12L * gb -> 4 * gb
            totalDeviceRam <= 16L * gb -> 6 * gb
            else -> 8 * gb
        }

        fun recommendedCores(totalCores: Int): Int =
            (totalCores / 2).coerceIn(2, 4)

        /** Virtual disk presets (QCOW2 sparse — not immediately allocated). */
        val DISK_PRESETS_GB = listOf(64, 128, 256, 512)

        private const val gb = 1024L * 1024 * 1024
    }
}

/** Serializes a configuration to the app-private config directory. */
object VmConfigStore {
    fun write(config: VmConfiguration, configDir: File): File {
        configDir.mkdirs()
        val file = File(configDir, "${config.vmId}.json")
        file.writeText(config.toJson().toString(2))
        return file
    }
}
