package com.androwin.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import com.androwin.core.net.DownloadManager
import com.androwin.core.storage.StorageManager
import java.io.File

/**
 * Stage-2 engine setup (first launch): download the QEMU engine package and
 * verify it against its SHA-256 manifest before anything runs. A tampered or
 * incomplete package is rejected and deleted — the engine never loads
 * unverified binaries. Windows ISOs are NOT part of this flow.
 */
// Default engine package locations (release pipeline assets — see
// scripts/build-engine-package.sh). Users may override both fields.
private const val DEFAULT_PACKAGE_URL =
    "https://github.com/Analoggeek/AndroWIN/releases/latest/download/engine.tar.gz"
private const val DEFAULT_MANIFEST_URL =
    "https://github.com/Analoggeek/AndroWIN/releases/latest/download/engine-manifest.json"

@Composable
fun EngineSetupScreen() {
    val context = LocalContext.current
    val storage = remember { StorageManager(context) }
    val downloads = remember { DownloadManager() }

    var packageUrl by remember { mutableStateOf(DEFAULT_PACKAGE_URL) }
    var manifestUrl by remember { mutableStateOf(DEFAULT_MANIFEST_URL) }
    var busy by remember { mutableStateOf(false) }
    var result by remember { mutableStateOf("") }

    Column(
        Modifier.fillMaxWidth().padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp)
    ) {
        Text("Engine setup", style = MaterialTheme.typography.headlineSmall)
        Text(
            "The AndroWIN engine (QEMU + UEFI firmware) is downloaded once and " +
                "verified against its signed SHA-256 manifest. Everything runs " +
                "locally afterwards.",
            style = MaterialTheme.typography.bodySmall
        )

        val components = File(storage.engineRoot, "components")
        val manifest = File(storage.engineRoot, "manifest.json")
        Card {
            Column(Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                Text("Current state", style = MaterialTheme.typography.titleMedium)
                Text("Engine components: ${if (components.isDirectory && (components.list()?.isNotEmpty() == true)) "installed" else "not installed"}")
                Text("Manifest: ${if (manifest.exists()) "present" else "missing"}")
                Text("Firmware: " + listOf("QEMU_EFI.fd", "OVMF.fd").joinToString("  ") { f ->
                    "$f ${if (File(storage.firmwareRoot, f).exists()) "✓" else "✗"}"
                })
            }
        }

        OutlinedTextField(
            value = manifestUrl,
            onValueChange = { manifestUrl = it },
            label = { Text("Manifest URL (signed)") },
            modifier = Modifier.fillMaxWidth()
        )
        OutlinedTextField(
            value = packageUrl,
            onValueChange = { packageUrl = it },
            label = { Text("Engine package URL") },
            modifier = Modifier.fillMaxWidth()
        )

        Button(
            enabled = !busy && packageUrl.isNotBlank(),
            onClick = {
                busy = true
                result = "Downloading and verifying…"
                Thread {
                    // Manifest download first (tiny), then the package.
                    val manifestFile = File(storage.engineRoot, "manifest.json")
                    try {
                        if (manifestUrl.isNotBlank()) {
                            java.net.URL(manifestUrl).openStream().use { input ->
                                manifestFile.outputStream().use { out -> input.copyTo(out) }
                            }
                        }
                        val status = downloads.downloadAndVerifyEngine(
                            packageUrl, manifestFile, storage.engineRoot,
                            storage.firmwareRoot
                        )
                        result = if (status.ok) {
                            "Engine ${status.engineVersion} installed and verified."
                        } else {
                            "REJECTED — package failed verification and was removed.\n${status.details}"
                        }
                    } catch (e: Throwable) {
                        result = "Engine setup failed: ${e.message}"
                    }
                    busy = false
                }.start()
            }
        ) { Text("Download & verify engine") }

        if (busy) {
            LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
        }
        if (result.isNotEmpty()) {
            Text(result, style = MaterialTheme.typography.bodySmall)
        }

        Text(
            "Tip: run “Troubleshooting center → Run diagnostics” afterwards to " +
                "confirm every component check is green.",
            style = MaterialTheme.typography.bodySmall
        )
    }
}
