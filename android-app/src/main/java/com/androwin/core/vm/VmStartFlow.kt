package com.androwin.core.vm

import android.content.Context
import com.androwin.core.engine.NativeEngine
import com.androwin.core.installer.classifyBootMode
import com.androwin.core.storage.StorageManager
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.File

/** Human label for a boot mode value ("bios"/"uefi64"/"uefi32"/other). */
fun bootModeLabel(mode: String): String = when (mode) {
    "bios" -> "BIOS (SeaBIOS)"
    "uefi32" -> "UEFI x86 (OVMF32)"
    "uefi64" -> "UEFI x64 (OVMF)"
    else -> "Auto"
}

private fun flowEngineLogTail(): String = try {
    val tail = NativeEngine.engineLogTail().trim()
    if (tail.isEmpty()) "" else "\n\nEngine log:\n$tail"
} catch (t: Throwable) {
    ""
}

/**
 * The one true VM start flow, shared by the VM manager and the desktop
 * viewer: schema migration, boot-mode stamp/refusal, component pre-flight,
 * engine spawn and keep-alive service. Returns the user-facing status
 * message. Runs its I/O on Dispatchers.IO.
 */
suspend fun startVmFlow(
    context: Context,
    vmController: VmController,
    storage: StorageManager,
    vm: VmEntry,
    onStarted: (Int) -> Unit = {}
): String = withContext(Dispatchers.IO) {
    // Bring older configs up to the current schema
    // (emulator_path / vnc_display / disk_bytes).
    VmConfigStore.migrate(
        File(vm.configPath),
        File(storage.engineRoot, "components")
    )
    // Older configs carry media but no boot-mode hint: inspect once and stamp
    // it so the right firmware (SeaBIOS / OVMF32 / OVMF) is chosen at spawn.
    // Media that can never boot this VM is refused LOUDLY here instead of a
    // dead "No bootable device" screen.
    val cfgFile = File(vm.configPath)
    val isoNow = VmConfigStore.isoPath(cfgFile)
    var mediaError: String? = null
    // Manual boot-mode pins are never auto-restamped.
    if (isoNow.isNotEmpty() && !VmConfigStore.isoBootManual(cfgFile)) {
        try {
            val j = org.json.JSONObject(NativeEngine.inspectIso(isoNow))
            val vmArch = when {
                vm.architecture.contains("arm", true) -> "ARM64"
                vm.architecture.equals("x86", true) -> "X86"
                else -> "X64"
            }
            val mode = classifyBootMode(
                vmArch,
                j.optBoolean("bios_bootable", false),
                j.optBoolean("efi_bootable", false),
                j.optString("boot_loader", "")
            )
            if (mode == "unsupported") {
                val isoArch = j.optString("architecture", "unknown").uppercase()
                mediaError = "This ISO ($isoArch media) cannot boot on the " +
                    "$vmArch VM '${vm.name}'. Delete this VM, then create a " +
                    "${isoArch} VM in the wizard with the same ISO."
            } else if (VmConfigStore.isoBoot(cfgFile) != mode) {
                VmConfigStore.stampIsoBoot(cfgFile, mode)
            }
        } catch (t: Throwable) {
        }
    }
    // Pre-flight: tell the user exactly what is missing before spawning.
    val arch = vm.architecture.uppercase()
    val qemuName = when {
        arch.contains("ARM") -> "qemu-system-aarch64"
        arch == "X86" -> "qemu-system-i386"
        else -> "qemu-system-x86_64"
    }
    val isoBootMode = VmConfigStore.isoBoot(cfgFile)
    // BIOS guests use the SeaBIOS ROM bundled with the QEMU engine, not OVMF.
    // Requiring OVMF.fd for an x86 BIOS install incorrectly blocks Windows 7
    // x86 before QEMU can launch. x86 only uses OVMF for 32-bit UEFI media.
    val needsSeaBios = (arch == "X86" && isoBootMode != "uefi32") ||
        (arch != "X86" && !arch.contains("ARM") && isoBootMode == "bios")
    val firmwareName = when {
        arch.contains("ARM") -> "QEMU_EFI.fd"
        arch == "X86" && isoBootMode == "uefi32" -> "OVMF32.fd"
        arch != "X86" && !arch.contains("ARM") && isoBootMode == "uefi32" -> "OVMF32.fd"
        needsSeaBios -> null
        else -> "OVMF.fd"
    }
    val missing = mutableListOf<String>()
    val engineBin = File(storage.engineRoot, "components/$qemuName")
    if (!engineBin.exists()) {
        missing += "QEMU engine binary ($qemuName) — install the engine " +
            "package via \"Engine setup\" (see docs/BUILD.md)"
    }
    if (needsSeaBios) {
        val biosFile = File(storage.engineRoot, "components/pc-bios/bios.bin")
        if (!biosFile.exists()) {
            missing += "SeaBIOS ROM (components/pc-bios/bios.bin) — reinstall the engine " +
                "package via \"Engine setup\""
        }
    } else if (firmwareName != null) {
        val firmwareFile = File(storage.firmwareRoot, firmwareName)
        if (!firmwareFile.exists()) {
            missing += "UEFI firmware ($firmwareName) — install it via " +
                "\"Engine setup\" (built by scripts/build-firmware.sh)"
        }
    }
    if (!cfgFile.exists()) {
        missing += "VM config (${vm.configPath}) — recreate the VM in the wizard"
    }
    if (mediaError != null) return@withContext mediaError!!
    if (missing.isNotEmpty()) {
        return@withContext "Cannot start '${vm.name}' yet — missing components:\n" +
            missing.joinToString("\n") { "• $it" }
    }
    try {
        val vmId = vmController.start(vm.configPath)
        when {
            vmId >= 0 -> {
                onStarted(vmId)
                val media = VmConfigStore.isoPath(cfgFile)
                "'${vm.name}' started (VM #$vmId)." +
                    if (media.isEmpty()) {
                        " No install media attached — tap 'Attach ISO' to boot Windows setup."
                    } else {
                        val mode = VmConfigStore.isoBoot(cfgFile)
                        val pinned = VmConfigStore.isoBootManual(cfgFile)
                        " Booting '${media.substringAfterLast('/')}' with " +
                            bootModeLabel(mode) +
                            (if (pinned) " (pinned)" else " (auto)") + "."
                    }
            }
            vmId == -2 -> "Config invalid — ${vm.configPath} is missing " +
                "required fields (vm_id, qmp_socket_path, firmware_path, " +
                "disk_path). Recreate the VM in the wizard."
            vmId == -3 -> "Engine failed to launch ($qemuName) — the " +
                "binary exists but would not start." + flowEngineLogTail()
            vmId == -4 -> "QMP channel failed — the engine started but " +
                "its control socket did not respond. Press Stop, then Start again." +
                flowEngineLogTail()
            vmId == -5 -> "Could not create the virtual disk — the device " +
                "may be out of storage. Free some space and retry."
            vmId == -6 -> "The engine exited before its control socket " +
                "came up." + flowEngineLogTail()
            else -> "Start of '${vm.name}' failed (code $vmId)."
        }
    } catch (t: Throwable) {
        "Start of '${vm.name}' failed: ${t.message}"
    }
}
