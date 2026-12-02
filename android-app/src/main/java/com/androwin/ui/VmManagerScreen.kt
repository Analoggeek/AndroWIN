package com.androwin.ui

import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import android.content.Intent
import com.androwin.core.engine.NativeEngine
import com.androwin.core.installer.IsoDetector
import com.androwin.core.installer.classifyBootMode
import com.androwin.core.storage.StorageManager
import com.androwin.core.vm.VmConfigStore
import com.androwin.core.vm.VmController
import com.androwin.core.vm.VmEntry
import com.androwin.core.vm.VmRegistry
import com.androwin.service.VmForegroundService
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject
import java.io.File

/**
 * Virtual machine manager: the real VM registry (created configurations),
 * live engine state, start/stop/delete per VM, snapshots and the desktop
 * viewer entry. Every button acts on real state — no placeholder rows.
 */
/** Tail of the engine log, formatted for error messages ("" when empty). */
private fun engineLogTail(): String = try {
    val tail = NativeEngine.engineLogTail().trim()
    if (tail.isEmpty()) "" else "\n\nEngine log:\n$tail"
} catch (t: Throwable) {
    ""
}

@Composable
fun VmManagerScreen(vmController: VmController, onShowDesktop: () -> Unit = {}) {
    val context = LocalContext.current
    val storage = remember { StorageManager(context) }
    val registry = remember { VmRegistry(File(storage.vmRoot, "configs")) }

    var entries by remember { mutableStateOf(registry.list()) }
    var lastResult by remember { mutableStateOf("") }
    var capabilities by remember { mutableStateOf("") }
    var snapshotTag by remember { mutableStateOf("checkpoint-1") }
    // config path -> engine VM id (>= 0 while running in this session)
    val running = remember { mutableStateMapOf<String, Int>() }
    val scope = rememberCoroutineScope()
    var busy by remember { mutableStateOf(false) }

    fun refresh() { entries = registry.list() }

    // Attach install media to an existing VM — pick, import (private copy +
    // bootability inspection), then write the ISO path into the VM config.
    val isoDetector = remember { IsoDetector(context) }
    var pendingIsoVm by remember { mutableStateOf<VmEntry?>(null) }
    val isoPicker = rememberLauncherForActivityResult(
        ActivityResultContracts.OpenDocument()
    ) { uri ->
        val target = pendingIsoVm
        pendingIsoVm = null
        if (uri != null && target != null) {
            val vm = target
            scope.launch(Dispatchers.IO) {
                val info = try {
                    isoDetector.importAndInspect(uri, File(storage.vmRoot, "iso"))
                } catch (t: Throwable) {
                    null
                }
                val outcome = when {
                    info == null || !info.bootable || info.privateCopy == null ->
                        "Import failed — the file is not a bootable ISO."
                    else -> {
                        val vmArch = when {
                            vm.architecture.contains("arm", true) -> "ARM64"
                            vm.architecture.equals("x86", true) -> "X86"
                            else -> "X64"
                        }
                        val mode = info.bootModeFor(vmArch)
                        if (mode == "unsupported") {
                            "This ISO (${info.architecture.name} media) cannot boot on the " +
                                "$vmArch VM '${vm.name}' — create a ${info.architecture.name} VM " +
                                "in the wizard with the same ISO."
                        } else if (VmConfigStore.attachIso(File(vm.configPath), info.privateCopy!!.absolutePath, mode)) {
                            "Install media '${info.displayName}' attached to '${vm.name}' — " +
                                "Stop and Start the VM to boot it."
                        } else {
                            "Could not update the VM configuration."
                        }
                    }
                }
                withContext(Dispatchers.Main) {
                    lastResult = outcome
                    refresh()
                }
            }
        }
    }

    Column(
        modifier = Modifier
            .fillMaxWidth()
            
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Text("Virtual machines", style = MaterialTheme.typography.headlineSmall)

        // ---- VM registry ------------------------------------------------
        Card {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text("My VMs (${entries.size})", style = MaterialTheme.typography.titleMedium)
                if (entries.isEmpty()) {
                    Text(
                        "No VMs yet. Use “Install Windows…” in the dashboard to create one.",
                        style = MaterialTheme.typography.bodySmall
                    )
                }
                entries.forEach { vm ->
                    VmRow(
                        vm = vm,
                        engineVmId = running[vm.configPath],
                        installMedia = VmConfigStore.isoPath(File(vm.configPath)),
                        bootModeText = run {
                            val cfg = File(vm.configPath)
                            if (VmConfigStore.isoBootManual(cfg)) {
                                bootModeLabel(VmConfigStore.isoBoot(cfg))
                            } else "Auto"
                        },
                        onCycleBootMode = {
                            // Manual boot-mode pin: Auto -> BIOS -> UEFI x64 ->
                            // UEFI x86 -> Auto. The pin is never auto-restamped.
                            val cfg = File(vm.configPath)
                            val manual = VmConfigStore.isoBootManual(cfg)
                            val cur = VmConfigStore.isoBoot(cfg)
                            val next = when {
                                !manual -> "bios"
                                cur == "bios" -> "uefi64"
                                cur == "uefi64" -> "uefi32"
                                else -> ""
                            }
                            if (next.isEmpty()) {
                                VmConfigStore.setIsoBootManual(cfg, false)
                                lastResult = "'${vm.name}': boot mode = Auto (re-chosen at Start from the ISO)."
                            } else {
                                VmConfigStore.stampIsoBoot(cfg, next)
                                VmConfigStore.setIsoBootManual(cfg, true)
                                lastResult = "'${vm.name}': boot mode = " +
                                    "${bootModeLabel(next)} (manual pin). Tap again to change."
                            }
                        },
                        onAttachIso = {
                            pendingIsoVm = vm
                            isoPicker.launch(arrayOf("*/*"))
                        },
                        onStart = {
                            // Bring older configs up to the current schema
                            // (emulator_path / vnc_display / disk_bytes).
                            VmConfigStore.migrate(
                                File(vm.configPath),
                                File(storage.engineRoot, "components")
                            )
                            // Older configs carry media but no boot-mode hint:
                            // inspect once and stamp it so the right firmware
                            // (SeaBIOS / OVMF32 / OVMF) is chosen at spawn.
                            // Media that can never boot this VM is refused
                            // LOUDLY here instead of "No bootable device".
                            val cfgFile = File(vm.configPath)
                            val isoNow = VmConfigStore.isoPath(cfgFile)
                            var mediaError: String? = null
                            // Manual boot-mode pins are never auto-restamped.
                            if (isoNow.isNotEmpty() && !VmConfigStore.isoBootManual(cfgFile)) {
                                try {
                                    val j = org.json.JSONObject(NativeEngine.inspectIso(isoNow))
                                    val vmArch2 = when {
                                        vm.architecture.contains("arm", true) -> "ARM64"
                                        vm.architecture.equals("x86", true) -> "X86"
                                        else -> "X64"
                                    }
                                    val mode = classifyBootMode(
                                        vmArch2,
                                        j.optBoolean("bios_bootable", false),
                                        j.optBoolean("efi_bootable", false),
                                        j.optString("boot_loader", "")
                                    )
                                    if (mode == "unsupported") {
                                        val isoArch = j.optString("architecture", "unknown").uppercase()
                                        mediaError = "This ISO ($isoArch media) cannot boot on the " +
                                            "$vmArch2 VM '${vm.name}'. Delete this VM, then create a " +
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
                            val firmwareName = if (arch.contains("ARM")) "QEMU_EFI.fd" else "OVMF.fd"
                            val missing = mutableListOf<String>()
                            val engineBin = File(storage.engineRoot, "components/$qemuName")
                            if (!engineBin.exists()) {
                                missing += "QEMU engine binary ($qemuName) — install the engine " +
                                    "package via \"Engine setup\" (see docs/BUILD.md)"
                            }
                            val firmwareFile = File(storage.firmwareRoot, firmwareName)
                            if (!firmwareFile.exists()) {
                                missing += "UEFI firmware ($firmwareName) — install it via " +
                                    "\"Engine setup\" (built by scripts/build-firmware.sh)"
                            }
                            if (!File(vm.configPath).exists()) {
                                missing += "VM config (${vm.configPath}) — recreate the VM in the wizard"
                            }
                            if (mediaError != null) {
                                lastResult = mediaError!!
                            } else if (missing.isNotEmpty()) {
                                lastResult = "Cannot start '${vm.name}' yet — missing components:\n" +
                                    missing.joinToString("\n") { "• $it" }
                            } else if (!busy) {
                                // Engine start can take seconds (spawn + QMP
                                // negotiation) — never run it on the UI thread.
                                busy = true
                                lastResult = "Starting '${vm.name}'…"
                                scope.launch(Dispatchers.IO) {
                                    val result = try {
                                        val vmId = vmController.start(vm.configPath)
                                        when {
                                            vmId >= 0 -> {
                                                running[vm.configPath] = vmId
                                                // Keep the engine alive under
                                                // Android background-execution
                                                // rules until the user stops it.
                                                context.startForegroundService(
                                                    Intent(context, VmForegroundService::class.java)
                                                        .putExtra(VmForegroundService.EXTRA_VM_ID, vmId)
                                                )
                                                val media = VmConfigStore.isoPath(File(vm.configPath))
                                                "'${vm.name}' started (VM #$vmId)." +
                                                    if (media.isEmpty()) {
                                                        " No install media attached — tap 'Attach ISO' to boot Windows setup."
                                                    } else {
                                                        val cfg = File(vm.configPath)
                                                        val mode = VmConfigStore.isoBoot(cfg)
                                                        val pinned = VmConfigStore.isoBootManual(cfg)
                                                        " Booting '${media.substringAfterLast('/')}' with " +
                                                            bootModeLabel(mode) +
                                                            (if (pinned) " (pinned)" else " (auto)") + "."
                                                    }
                                            }
                                            vmId == -2 -> "Config invalid — ${vm.configPath} is missing " +
                                                "required fields (vm_id, qmp_socket_path, firmware_path, " +
                                                "disk_path). Recreate the VM in the wizard."
                                            vmId == -3 -> "Engine failed to launch ($qemuName) — the " +
                                                "binary exists but would not start." + engineLogTail()
                                            vmId == -4 -> "QMP channel failed — the engine started but " +
                                                "its control socket did not respond. Press Stop, then Start again." +
                                                engineLogTail()
                                            vmId == -5 -> "Could not create the virtual disk — the device " +
                                                "may be out of storage. Free some space and retry."
                                            vmId == -6 -> "The engine exited before its control socket " +
                                                "came up." + engineLogTail()
                                            else -> "Start of '${vm.name}' failed (code $vmId)."
                                        }
                                    } catch (t: Throwable) {
                                        "Start of '${vm.name}' failed: ${t.message}"
                                    }
                                    withContext(Dispatchers.Main) {
                                        lastResult = result
                                        busy = false
                                    }
                                }
                            }
                        },
                        onStop = {
                            val vmId = running[vm.configPath]
                            if (vmId == null) {
                                lastResult = "'${vm.name}' is not running."
                            } else if (!busy) {
                                // Shutdown waits for ACPI powerdown — background thread.
                                busy = true
                                scope.launch(Dispatchers.IO) {
                                    val result = try {
                                        if (vmController.shutdown(vmId)) {
                                            running.remove(vm.configPath)
                                            if (running.isEmpty()) {
                                                context.stopService(
                                                    Intent(context, VmForegroundService::class.java)
                                                )
                                            }
                                            "'${vm.name}' shut down."
                                        } else {
                                            "'${vm.name}' did not shut down cleanly."
                                        }
                                    } catch (t: Throwable) {
                                        "Shutdown of '${vm.name}' failed: ${t.message}"
                                    }
                                    withContext(Dispatchers.Main) {
                                        lastResult = result
                                        busy = false
                                    }
                                }
                            }
                        },
                        onDelete = {
                            // Kill a running engine first — deleting the config
                            // under a live engine leaves an orphan holding the
                            // disk write-lock.
                            running.remove(vm.configPath)?.let { vmController.forceKill(it) }
                            registry.delete(vm.vmId)
                            if (running.isEmpty()) {
                                context.stopService(Intent(context, VmForegroundService::class.java))
                            }
                            refresh()
                            lastResult = "'${vm.name}' deleted."
                        }
                    )
                }
                OutlinedButton(onClick = { refresh() }) { Text("Refresh") }
            }
        }

        // ---- Engine capabilities ---------------------------------------
        Card {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text("Engine capabilities", style = MaterialTheme.typography.titleMedium)
                Text(
                    capabilities.ifEmpty {
                        "Not queried yet. The engine reports real KVM access and compiled guest targets."
                    },
                    style = MaterialTheme.typography.bodySmall
                )
                Button(onClick = {
                    capabilities = try {
                        NativeEngine.getEngineCapabilities()
                    } catch (e: Throwable) {
                        "Engine not loaded: ${e.message}"
                    }
                }) { Text("Query engine") }
                Button(onClick = onShowDesktop) {
                    Text("Desktop viewer (live VM display)")
                }
            }
        }

        // ---- Snapshots -------------------------------------------------
        Card {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text("Snapshots", style = MaterialTheme.typography.titleMedium)
                OutlinedTextField(
                    value = snapshotTag,
                    onValueChange = { snapshotTag = it },
                    label = { Text("Snapshot name") },
                    modifier = Modifier.fillMaxWidth()
                )
                Row(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    modifier = Modifier.horizontalScroll(rememberScrollState())
                ) {
                    Button(onClick = {
                        val state = File(storage.vmRoot, "$snapshotTag.state").absolutePath
                        val rc = NativeEngine.vmSnapshotSave(0, snapshotTag, state)
                        lastResult = if (rc == 0) "Snapshot '$snapshotTag' saved."
                        else "Save failed (code $rc) — is the VM running?"
                    }) { Text("Save") }
                    OutlinedButton(onClick = {
                        val state = File(storage.vmRoot, "$snapshotTag.state").absolutePath
                        val rc = NativeEngine.vmSnapshotLoad(0, snapshotTag, state)
                        lastResult = if (rc == 0) "Snapshot '$snapshotTag' restored."
                        else "Restore failed (code $rc)."
                    }) { Text("Restore") }
                    OutlinedButton(onClick = {
                        lastResult = "Snapshots: ${NativeEngine.vmSnapshotList(0)}"
                    }) { Text("List") }
                    OutlinedButton(onClick = {
                        val rc = NativeEngine.vmSnapshotDelete(0, snapshotTag)
                        lastResult = if (rc == 0) "Snapshot '$snapshotTag' deleted."
                        else "Delete failed (code $rc)."
                    }) { Text("Delete") }
                }
            }
        }

        if (lastResult.isNotEmpty()) {
            Text(lastResult, style = MaterialTheme.typography.bodySmall)
        }
    }
}

/** Human label for a boot mode value ("bios"/"uefi64"/"uefi32"/other). */
private fun bootModeLabel(mode: String): String = when (mode) {
    "bios" -> "BIOS (SeaBIOS)"
    "uefi32" -> "UEFI x86 (OVMF32)"
    "uefi64" -> "UEFI x64 (OVMF)"
    else -> "Auto"
}

@Composable
private fun VmRow(
    vm: VmEntry,
    engineVmId: Int?,
    installMedia: String,
    bootModeText: String,
    onAttachIso: () -> Unit,
    onStart: () -> Unit,
    onStop: () -> Unit,
    onDelete: () -> Unit,
    onCycleBootMode: () -> Unit
) {
    Card {
        Column(Modifier.padding(10.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
            Text(vm.name, style = MaterialTheme.typography.titleSmall)
            Text(
                "${vm.architecture.uppercase()} · ${if (engineVmId != null) "running (VM #$engineVmId)" else "stopped"}",
                style = MaterialTheme.typography.bodySmall
            )
            Text(
                if (installMedia.isEmpty()) "Install media: none — VM has nothing to boot"
                else "Install media: ${installMedia.substringAfterLast('/')}",
                style = MaterialTheme.typography.bodySmall
            )
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                if (engineVmId == null) {
                    Button(onClick = onStart) { Text("Start") }
                } else {
                    Button(onClick = onStop) { Text("Shut down") }
                }
                if (installMedia.isEmpty()) {
                    OutlinedButton(onClick = onAttachIso) { Text("Attach ISO") }
                } else {
                    OutlinedButton(onClick = onCycleBootMode) { Text("Boot: $bootModeText") }
                }
                OutlinedButton(onClick = onDelete) { Text("Delete") }
            }
        }
    }
}
