package com.androwin.ui

import android.net.Uri
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Slider
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import com.androwin.core.hardware.HardwareReport
import com.androwin.core.installer.DetectedArchitecture
import com.androwin.core.installer.IsoDetector
import com.androwin.core.installer.IsoInfo
import com.androwin.core.storage.StorageManager
import com.androwin.core.vm.ExecutionBackend
import com.androwin.core.vm.GuestArchitecture
import com.androwin.core.vm.PerformanceProfile
import com.androwin.core.vm.VmConfigStore
import com.androwin.core.vm.VmConfiguration
import java.io.File

/**
 * Windows installation wizard (docs/ARCHITECTURE.md §9).
 *
 * Every step performs real work: hardware numbers come from [HardwareReport],
 * the ISO is imported and inspected by the native engine, resource sliders are
 * clamped to safe limits, and "Create" persists a validated [VmConfiguration]
 * the native engine can boot. Nothing here simulates a Windows install.
 */
@Composable
fun InstallationWizard(
    report: HardwareReport?,
    onFinished: (vmConfigPath: String) -> Unit,
    onCancel: () -> Unit
) {
    val context = LocalContext.current
    val storage = remember { StorageManager(context) }
    val isoDetector = remember { IsoDetector(context) }

    var step by remember { mutableStateOf(0) }
    var selectedArch by remember { mutableStateOf(GuestArchitecture.ARM64) }
    var isoInfo by remember { mutableStateOf<IsoInfo?>(null) }
    var vmName by remember { mutableStateOf("Windows VM") }

    val maxRam = report?.totalRamBytes ?: (4L * 1024 * 1024 * 1024)
    var ramBytes by remember { mutableStateOf(VmConfiguration.recommendedRam(maxRam)) }
    var cpuCores by remember {
        mutableStateOf(VmConfiguration.recommendedCores(report?.cpuCores ?: 4))
    }
    var diskGb by remember { mutableStateOf(64) }
    var profile by remember { mutableStateOf(PerformanceProfile.BALANCED) }
    var sharePath by remember { mutableStateOf("") }
    var createError by remember { mutableStateOf<String?>(null) }

    val isoPicker = rememberLauncherForActivityResult(
        ActivityResultContracts.OpenDocument()
    ) { uri: Uri? ->
        if (uri != null) {
            isoInfo = isoDetector.importAndInspect(uri, File(storage.vmRoot, "iso"))
            // Auto-select architecture from the real PE inspection when known.
            isoInfo?.let {
                when (it.architecture) {
                    DetectedArchitecture.ARM64 -> selectedArch = GuestArchitecture.ARM64
                    DetectedArchitecture.X64 -> selectedArch = GuestArchitecture.X64
                    DetectedArchitecture.X86 -> selectedArch = GuestArchitecture.X86
                    DetectedArchitecture.UNKNOWN -> Unit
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
        Text("Windows installation wizard", style = MaterialTheme.typography.headlineSmall)
        LinearProgressIndicator(progress = { (step + 1) / 5f }, modifier = Modifier.fillMaxWidth())
        Text("Step ${step + 1} of 5", style = MaterialTheme.typography.labelMedium)

        when (step) {
            // ---- 1: compatibility ---------------------------------------
            0 -> {
                Card {
                    Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        Text("Device compatibility", style = MaterialTheme.typography.titleMedium)
                        if (report == null) {
                            Text("Run the hardware scan first (Dashboard).")
                        } else {
                            Text(report.summary())
                            Text(
                                "KVM: ${if (report.kvmAccessible) "available" else "not available — QEMU TCG emulation will be used"}",
                                style = MaterialTheme.typography.bodySmall
                            )
                        }
                    }
                }
            }

            // ---- 2: Windows version / architecture ----------------------
            1 -> {
                Text("Select Windows architecture", style = MaterialTheme.typography.titleMedium)
                ArchOption(GuestArchitecture.ARM64, selectedArch, "Windows 11/10 ARM64 — primary target, best performance") { selectedArch = it }
                ArchOption(GuestArchitecture.X64, selectedArch, "Windows 11/10 x64 — TCG emulation, slower") { selectedArch = it }
                ArchOption(GuestArchitecture.X86, selectedArch, "Windows 7 / older x86 — TCG emulation, lighter guests") { selectedArch = it }
            }

            // ---- 3: ISO import -----------------------------------------
            2 -> {
                Text("Windows installation media", style = MaterialTheme.typography.titleMedium)
                Text(
                    "Import your legally obtained Windows ISO. AndroWIN never " +
                        "bundles or downloads Windows images.",
                    style = MaterialTheme.typography.bodySmall
                )
                Button(onClick = { isoPicker.launch(arrayOf("*/*")) }) {
                    Text("Import ISO…")
                }
                isoInfo?.let { iso ->
                    Card {
                        Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                            Text(iso.displayName, style = MaterialTheme.typography.titleSmall)
                            Text("Size: ${iso.sizeBytes / (1024 * 1024)} MB")
                            Text("SHA-256: ${iso.sha256.take(16)}…")
                            Text("Valid ISO: ${iso.validIso} · Bootable: ${iso.bootable}")
                            Text("Detected: ${iso.architecture} · PE machine: ${iso.peMachine.ifEmpty { "n/a" }}")
                            if (iso.bootLoader.isNotEmpty()) Text("Boot loader: ${iso.bootLoader}")
                        }
                    }
                }
            }

            // ---- 4: resources ------------------------------------------
            3 -> {
                Text("Virtual machine resources", style = MaterialTheme.typography.titleMedium)

                Text("vCPU cores: $cpuCores")
                Slider(
                    value = cpuCores.toFloat(),
                    onValueChange = { cpuCores = it.toInt() },
                    valueRange = 1f..(report?.cpuCores ?: 4).coerceAtMost(8).toFloat()
                )

                Text("RAM: ${ramBytes / (1024 * 1024)} MB (Android keeps its reserved budget)")
                Slider(
                    value = ramBytes.toFloat(),
                    onValueChange = { ramBytes = it.toLong() },
                    valueRange = (512L * 1024 * 1024).toFloat()..(maxRam / 2).toFloat()
                )

                Text("Virtual disk (raw sparse — thin-provisioned): $diskGb GB")
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    VmConfiguration.DISK_PRESETS_GB.forEach { preset ->
                        OutlinedButton(onClick = { diskGb = preset }) { Text("$preset GB") }
                    }
                }

                Text("Performance profile")
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    PerformanceProfile.entries.forEach { p ->
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            RadioButton(selected = profile == p, onClick = { profile = p })
                            Text(p.name.lowercase().replace('_', ' '))
                        }
                    }
                }

                Text("Shared folder (optional) — Windows accesses it as \\\\10.0.2.4\\qemu")
                androidx.compose.material3.OutlinedTextField(
                    value = sharePath,
                    onValueChange = { sharePath = it },
                    placeholder = { Text("Host folder path to share with Windows") },
                    modifier = Modifier.fillMaxWidth()
                )
            }

            // ---- 5: create ---------------------------------------------
            4 -> {
                Text("Create virtual machine", style = MaterialTheme.typography.titleMedium)
                val firmwareName = if (selectedArch == GuestArchitecture.ARM64) "QEMU_EFI.fd" else "OVMF.fd"
                val isoArchName = isoInfo?.architecture?.name ?: "UNKNOWN"
                // Media-vs-VM compatibility via the boot classifier (covers
                // UEFI-only media, dual media and arch mismatches alike).
                val archMismatch = isoInfo != null &&
                    isoInfo.bootModeFor(selectedArch.name) == "unsupported"
                val ready = isoInfo?.bootable == true && !archMismatch &&
                    storage.canAllocateDisk(diskGb.toLong() * 1024 * 1024 * 1024)

                Card {
                    Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Text("Name: $vmName")
                        Text("Architecture: $selectedArch")
                        Text("vCPUs: $cpuCores · RAM: ${ramBytes / (1024 * 1024)} MB · Disk: $diskGb GB")
                        Text("Firmware: $firmwareName")
                        Text("Install media: ${isoInfo?.displayName ?: "—"}")
                        Text("Backend: ${if (report?.kvmAccessible == true) "KVM" else "TCG emulation"}")
                        Text("Storage: ${storage.usageSummary()}")
                    }
                }

                if (!ready) {
                    Text(
                        "Cannot create yet: " + when {
                            archMismatch ->
                                "the ISO is $isoArchName but the VM is $selectedArch — select $isoArchName in step 2"
                            isoInfo?.bootable != true ->
                                "a bootable ISO must be imported and verified (step 3)"
                            else -> "not enough free storage"
                        },
                        color = MaterialTheme.colorScheme.error
                    )
                }

                createError?.let {
                    Text(it, color = MaterialTheme.colorScheme.error)
                }

                Button(
                    enabled = ready,
                    onClick = {
                        val vmId = "vm-" + System.currentTimeMillis()
                        val diskBytes = diskGb * 1024L * 1024L * 1024L
                        val qemuName = when (selectedArch) {
                            GuestArchitecture.ARM64 -> "qemu-system-aarch64"
                            GuestArchitecture.X64 -> "qemu-system-x86_64"
                            GuestArchitecture.X86 -> "qemu-system-i386"
                        }
                        val emulatorFile = File(storage.engineRoot, "components/$qemuName")
                        createError = try {
                            // Materialise the sparse virtual disk up front so
                            // "Create" really creates everything the VM needs.
                            java.io.RandomAccessFile(storage.diskFile(vmId), "rw").use {
                                it.setLength(diskBytes)
                            }
                            val config = VmConfiguration(
                                vmId = vmId,
                                name = vmName,
                                architecture = selectedArch,
                                cpuCores = cpuCores,
                                ramBytes = ramBytes,
                                diskPath = storage.diskFile(vmId).absolutePath,
                                diskBytes = diskBytes,
                                isoPath = isoInfo?.privateCopy?.absolutePath,
                                firmwarePath = File(storage.firmwareRoot, firmwareName).absolutePath,
                                qmpSocketPath = File(storage.vmRoot, "$vmId.qmp").absolutePath,
                                emulatorPath = emulatorFile.absolutePath,
                                profile = profile,
                                requestedBackend = null, // auto: KVM when genuinely available
                                smbSharePath = sharePath.trim()
                            )
                            val configFile = VmConfigStore.write(config, File(storage.vmRoot, "configs"))
                            isoInfo?.let { iso ->
                                if (iso.privateCopy != null) {
                                    VmConfigStore.attachIso(
                                        configFile, iso.privateCopy.absolutePath,
                                        iso.bootModeFor(selectedArch.name)
                                    )
                                }
                            }
                            onFinished(configFile.absolutePath)
                            null
                        } catch (t: Throwable) {
                            "Could not create the VM: ${t.message}"
                        }
                    }
                ) {
                    Text("Create VM & continue")
                }
            }
        }

        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            if (step > 0) OutlinedButton(onClick = { step-- }) { Text("Back") }
            if (step < 4) Button(onClick = { step++ }) { Text("Next") }
            OutlinedButton(onClick = onCancel) { Text("Cancel") }
        }
    }
}

@Composable
private fun ArchOption(
    arch: GuestArchitecture,
    selected: GuestArchitecture,
    description: String,
    onSelect: (GuestArchitecture) -> Unit
) {
    Row(verticalAlignment = Alignment.CenterVertically) {
        RadioButton(selected = selected == arch, onClick = { onSelect(arch) })
        Column {
            Text(arch.name)
            Text(description, style = MaterialTheme.typography.bodySmall)
        }
    }
}
