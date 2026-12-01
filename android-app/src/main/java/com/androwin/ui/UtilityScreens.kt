package com.androwin.ui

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
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import com.androwin.core.engine.NativeEngine
import com.androwin.core.hardware.HardwareReport
import com.androwin.core.perf.PerformanceMonitor
import com.androwin.core.storage.StorageManager
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import org.json.JSONObject
import java.io.File

/** Version name of the installed APK — always in sync with the release. */
internal fun appVersion(context: android.content.Context): String = try {
    @Suppress("DEPRECATION")
    context.packageManager.getPackageInfo(context.packageName, 0).versionName ?: "?"
} catch (t: Throwable) {
    "?"
}

// ---------------------------------------------------------------------------
// Performance dashboard — live host/VM telemetry, honest backend labels.
// ---------------------------------------------------------------------------
@Composable
fun PerformanceMonitorScreen(report: HardwareReport?) {
    val monitor = remember { PerformanceMonitor() }
    var hostSample by remember { mutableStateOf<JSONObject?>(null) }
    var note by remember { mutableStateOf("") }

    LaunchedEffect(Unit) {
        while (isActive) {
            hostSample = monitor.hostSample()
            delay(1000)
        }
    }

    Column(
        Modifier.fillMaxWidth().padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Text("Performance monitor", style = MaterialTheme.typography.headlineSmall)

        Card {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text("Host resources", style = MaterialTheme.typography.titleMedium)
                val s = hostSample
                if (s == null) {
                    Text("Sampling…")
                } else {
                    Text("CPU: ${"%.1f".format(s.optDouble("host_cpu_percent"))}%")
                    val total = s.optLong("mem_total_kb")
                    val avail = s.optLong("mem_available_kb")
                    if (total > 0) {
                        val usedFraction = 1f - avail.toFloat() / total
                        LinearProgressIndicator(
                            progress = { usedFraction },
                            modifier = Modifier.fillMaxWidth()
                        )
                        Text("RAM: ${(total - avail) / 1024} MB used of ${total / 1024} MB")
                    }
                    val thermal = s.optDouble("thermal_c", -1.0)
                    Text("Thermal: ${if (thermal >= 0) "%.1f °C".format(thermal) else "n/a"}")
                }
                if (report != null) {
                    Text("KVM: ${if (report.kvmAccessible) "available" else "unavailable — TCG emulation"}")
                }
            }
        }

        Card {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text("Active profile", style = MaterialTheme.typography.titleMedium)
                Text(
                    PerformanceProfileLabel.current,
                    style = MaterialTheme.typography.bodySmall
                )
                Text(note, style = MaterialTheme.typography.bodySmall)
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    Button(onClick = {
                        note = monitor.recommend(
                            monitor.snapshot(0),
                            hostSample?.optDouble("thermal_c", -1.0)?.toInt() ?: -1,
                            hostSample?.let {
                                it.optLong("mem_total_kb") > 0 &&
                                    it.optLong("mem_available_kb") < it.optLong("mem_total_kb") / 8
                            } ?: false
                        )
                    }) { Text("Recommendation") }
                }
            }
        }
    }
}

object PerformanceProfileLabel {
    var current: String = "balanced — created with the VM; adjust in Settings."
}

// ---------------------------------------------------------------------------
// Settings — persistent app preferences (real SharedPreferences).
// ---------------------------------------------------------------------------
@Composable
fun SettingsScreen() {
    val context = LocalContext.current
    val prefs = remember {
        context.getSharedPreferences("androwin_settings", 0)
    }
    var batterySaver by remember { mutableStateOf(prefs.getBoolean("battery_saver", false)) }
    var showFps by remember { mutableStateOf(prefs.getBoolean("show_fps", false)) }
    var confirmDelete by remember { mutableStateOf(prefs.getBoolean("confirm_delete", true)) }

    Column(
        Modifier.fillMaxWidth().padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Text("Settings", style = MaterialTheme.typography.headlineSmall)

        Card {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                SettingToggle("Battery saver", "Suspends VMs earlier under battery pressure.",
                    batterySaver) {
                    batterySaver = it
                    prefs.edit().putBoolean("battery_saver", it).apply()
                }
                SettingToggle("Show FPS overlay", "Displays live FPS in the desktop viewer.",
                    showFps) {
                    showFps = it
                    prefs.edit().putBoolean("show_fps", it).apply()
                }
                SettingToggle("Confirm VM deletion", "Ask before deleting a VM and its disk.",
                    confirmDelete) {
                    confirmDelete = it
                    prefs.edit().putBoolean("confirm_delete", it).apply()
                }
            }
        }

        Card {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text("About", style = MaterialTheme.typography.titleMedium)
                Text("AndroWIN v${appVersion(context)} — local Windows virtualization for Android.")
                Text(
                    "QEMU is GPL-2.0: corresponding source is published with releases. " +
                        "Windows ISOs are never bundled — you supply your own licensed media.",
                    style = MaterialTheme.typography.bodySmall
                )
            }
        }
    }
}

@Composable
private fun SettingToggle(
    title: String,
    description: String,
    value: Boolean,
    onChange: (Boolean) -> Unit
) {
    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
        Column(Modifier.weight(1f)) {
            Text(title, style = MaterialTheme.typography.titleSmall)
            Text(description, style = MaterialTheme.typography.bodySmall)
        }
        Switch(checked = value, onCheckedChange = onChange)
    }
}

// ---------------------------------------------------------------------------
// Troubleshooting center — native diagnostics with real environment checks.
// ---------------------------------------------------------------------------
@Composable
fun TroubleshootingScreen() {
    val context = LocalContext.current
    val storage = remember { StorageManager(context) }
    var reportJson by remember { mutableStateOf("") }

    fun runChecks() {
        reportJson = try {
            NativeEngine.runDiagnostics(
                // Package root — the manifest's component names (components/…,
                // firmware/…) resolve relative to this directory.
                storage.engineRoot.absolutePath,
                storage.firmwareRoot.absolutePath,
                context.filesDir.absolutePath,
                File(storage.engineRoot, "manifest.json").absolutePath
            )
        } catch (e: Throwable) {
            "{\"error\":\"Native engine not loaded: ${e.message}\"}"
        }
    }

    Column(
        Modifier.fillMaxWidth().padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Text("Troubleshooting center", style = MaterialTheme.typography.headlineSmall)
        Text(
            "Real environment checks — engine, firmware, storage, KVM and " +
                "package verification.",
            style = MaterialTheme.typography.bodySmall
        )
        Button(onClick = { runChecks() }) { Text("Run diagnostics") }

        if (reportJson.isNotEmpty()) {
            val report = JSONObject(reportJson)
            if (report.has("error")) {
                Text(report.getString("error"), color = MaterialTheme.colorScheme.error)
            } else {
                val summary = report.optJSONObject("summary")
                Text(
                    "Results: ${summary?.optInt("ok", 0)} ok · " +
                        "${summary?.optInt("warn", 0)} warnings · " +
                        "${summary?.optInt("fail", 0)} failures",
                    style = MaterialTheme.typography.titleSmall
                )
                val checks = report.optJSONArray("checks")
                for (i in 0 until (checks?.length() ?: 0)) {
                    val c = checks!!.getJSONObject(i)
                    DiagnosticRow(
                        id = c.getString("id"),
                        status = c.getString("status"),
                        message = c.getString("message")
                    )
                }
            }
        }
    }
}

@Composable
private fun DiagnosticRow(id: String, status: String, message: String) {
    Card {
        Column(Modifier.padding(10.dp), verticalArrangement = Arrangement.spacedBy(2.dp)) {
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                Text(
                    status.uppercase(),
                    color = when (status) {
                        "ok" -> MaterialTheme.colorScheme.primary
                        "fail" -> MaterialTheme.colorScheme.error
                        else -> MaterialTheme.colorScheme.tertiary
                    },
                    style = MaterialTheme.typography.labelLarge
                )
                Text(id, style = MaterialTheme.typography.labelLarge)
            }
            Text(message, style = MaterialTheme.typography.bodySmall)
        }
    }
}

// ---------------------------------------------------------------------------
// ISO library — imported installation media with hashes and architectures.
// ---------------------------------------------------------------------------
@Composable
fun IsoLibraryScreen() {
    val context = LocalContext.current
    val storage = remember { StorageManager(context) }
    var isoDir by remember { mutableStateOf(File(storage.vmRoot, "iso")) }

    Column(
        Modifier.fillMaxWidth().padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Text("ISO library", style = MaterialTheme.typography.headlineSmall)
        Text(
            "Imported installation media (app-private). Windows ISOs are never " +
                "downloaded by AndroWIN — use the wizard to import your own.",
            style = MaterialTheme.typography.bodySmall
        )

        val isos = isoDir.listFiles { f -> f.isFile }?.sortedBy { it.name } ?: emptyList()
        if (isos.isEmpty()) {
            Text("No ISOs imported yet.", style = MaterialTheme.typography.bodySmall)
        }
        isos.forEach { file ->
            Card {
                Column(Modifier.padding(10.dp), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                    Text(file.name, style = MaterialTheme.typography.titleSmall)
                    Text("${file.length() / (1024 * 1024)} MB", style = MaterialTheme.typography.bodySmall)
                    val info = remember(file.absolutePath) {
                        try {
                            JSONObject(NativeEngine.inspectIso(file.absolutePath))
                        } catch (e: Throwable) {
                            JSONObject()
                        }
                    }
                    if (info.has("architecture")) {
                        Text(
                            "Architecture: ${info.optString("architecture")} · " +
                                "Bootable: ${info.optBoolean("bootable")} · " +
                                "PE: ${info.optString("pe_machine").ifEmpty { "n/a" }}",
                            style = MaterialTheme.typography.bodySmall
                        )
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        OutlinedButton(onClick = { file.delete() }) { Text("Remove") }
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Storage manager — real usage numbers and VM disk listing.
// ---------------------------------------------------------------------------
@Composable
fun StorageScreen() {
    val context = LocalContext.current
    val storage = remember { StorageManager(context) }

    Column(
        Modifier.fillMaxWidth().padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Text("Storage", style = MaterialTheme.typography.headlineSmall)

        Card {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text("App storage", style = MaterialTheme.typography.titleMedium)
                Text(storage.usageSummary())
                if (storage.isLowOnStorage()) {
                    Text(
                        "Low storage — free up space before creating large VM disks.",
                        color = MaterialTheme.colorScheme.error
                    )
                }
            }
        }

        Card {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Text("Virtual disks", style = MaterialTheme.typography.titleMedium)
                val disks = storage.vmRoot.listFiles { f ->
                    f.isFile && (f.name.endsWith(".qcow2") || f.name.endsWith(".img"))
                }?.sortedBy { it.name } ?: emptyList()
                if (disks.isEmpty()) {
                    Text("No virtual disks yet.", style = MaterialTheme.typography.bodySmall)
                }
                disks.forEach { disk ->
                    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
                        Text(disk.name)
                        Text("${disk.length() / (1024 * 1024)} MB on disk")
                    }
                }
            }
        }
    }
}
