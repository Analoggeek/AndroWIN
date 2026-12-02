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
    val diskBytes: Long = 0L,        // virtual disk size (raw sparse image)
    val isoPath: String?,
    val firmwarePath: String,
    val qmpSocketPath: String,
    val emulatorPath: String = "",   // full path to the engine's qemu-system-*
    val vncDisplay: Int = 0,         // loopback RFB on 127.0.0.1:(5900+N)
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
        put("disk_bytes", diskBytes)
        put("iso_path", isoPath ?: JSONObject.NULL)
        put("firmware_path", firmwarePath)
        put("qmp_socket_path", qmpSocketPath)
        put("emulator_path", emulatorPath)
        put("vnc_display", vncDisplay)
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

        /** Virtual disk presets (raw sparse — thin-provisioned, not pre-allocated). */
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

    /**
     * Inject fields introduced after a config was written (emulator_path,
     * vnc_display, disk_bytes) so VMs created by older versions stay startable.
     * Rewrites the file only when something was missing.
     */
    fun migrate(file: File, engineComponentsDir: File): Boolean = try {
        val json = org.json.JSONObject(file.readText())
        var changed = false
        if (json.optString("emulator_path").isEmpty()) {
            val arch = json.optString("architecture", "arm64")
            val qemuName = when {
                arch.contains("arm") -> "qemu-system-aarch64"
                arch == "x86" || arch.contains("i386") -> "qemu-system-i386"
                else -> "qemu-system-x86_64"
            }
            json.put("emulator_path", File(engineComponentsDir, qemuName).absolutePath)
            changed = true
        }
        if (json.opt("vnc_display") !is Number) {
            // Missing OR a non-number (null/string) — the engine skips -vnc
            // for non-numeric values, which blacks out the viewer while the
            // VM runs. Normalize to display 0 (loopback port 5900).
            json.put("vnc_display", 0)
            changed = true
        }
        if (!json.has("disk_bytes")) {
            json.put("disk_bytes", 0L) // 0 = engine default (64 GiB virtual)
            changed = true
        }
        if (changed) file.writeText(json.toString(2))
        true
    } catch (t: Throwable) {
        false
    }

    /** True when the user pinned the boot mode manually (never auto-restamp). */
    fun isoBootManual(configFile: File): Boolean = try {
        org.json.JSONObject(configFile.readText()).optBoolean("iso_boot_manual", false)
    } catch (t: Throwable) {
        false
    }

    /** Pin (manual = true) or unpin (manual = false) the boot mode. */
    fun setIsoBootManual(configFile: File, manual: Boolean): Boolean = try {
        val json = org.json.JSONObject(configFile.readText())
        json.put("iso_boot_manual", manual)
        configFile.writeText(json.toString(2))
        true
    } catch (t: Throwable) {
        false
    }

    /** Attach install media to an existing VM config (true on success). */
    fun attachIso(configFile: File, isoPath: String, isoBoot: String): Boolean = try {
        val json = org.json.JSONObject(configFile.readText())
        json.put("iso_path", isoPath)
        json.put("iso_boot", isoBoot)
        json.put("iso_boot_manual", false) // classifier-chosen; user can pin later
        configFile.writeText(json.toString(2))
        true
    } catch (t: Throwable) {
        false
    }

    /** Current install media path ("" when none is attached). */
    fun isoPath(configFile: File): String = try {
        val v = org.json.JSONObject(configFile.readText()).opt("iso_path")
        if (v == null || v == org.json.JSONObject.NULL) "" else v.toString()
    } catch (t: Throwable) {
        ""
    }

    /** How the attached media boots: "bios", "uefi32", "uefi64" ("" unknown). */
    fun isoBoot(configFile: File): String = try {
        val v = org.json.JSONObject(configFile.readText()).opt("iso_boot")
        if (v == null || v == org.json.JSONObject.NULL) "" else v.toString()
    } catch (t: Throwable) {
        ""
    }

    /** Record how the media boots (used to pick SeaBIOS vs OVMF firmware). */
    fun stampIsoBoot(configFile: File, isoBoot: String): Boolean = try {
        val json = org.json.JSONObject(configFile.readText())
        json.put("iso_boot", isoBoot)
        configFile.writeText(json.toString(2))
        true
    } catch (t: Throwable) {
        false
    }
}
