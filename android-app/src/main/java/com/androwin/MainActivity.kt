package com.androwin

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import com.androwin.core.hardware.HardwareScanner
import com.androwin.core.hardware.HardwareReport

/**
 * AndroWIN main entry point.
 *
 * Milestone-1 UI shell: hardware compatibility scanner + honest status panel.
 * The installation wizard, VM manager and desktop viewer screens are added in
 * later milestones (see docs/ROADMAP.md) — nothing here fakes a Windows desktop.
 */
class MainActivity : ComponentActivity() {

    private val scanner by lazy { HardwareScanner(this) }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            MaterialTheme {
                Surface(modifier = Modifier.fillMaxSize()) {
                    AndroWinApp(scanner)
                }
            }
        }
    }
}

@Composable
fun AndroWinApp(scanner: HardwareScanner) {
    var report by remember { mutableStateOf<HardwareReport?>(null) }

    Scaffold { padding ->
        Column(
            modifier = Modifier
                .padding(padding)
                .padding(16.dp)
                .fillMaxSize()
                .verticalScroll(rememberScrollState()),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            Text("AndroWIN", style = MaterialTheme.typography.headlineLarge)
            Text(
                "Local Windows virtualization for Android — real QEMU VMs, " +
                    "no fake boot screens. See docs/LIMITATIONS.md for platform limits.",
                style = MaterialTheme.typography.bodyMedium
            )

            HardwarePanel(
                report = report,
                onScan = { report = scanner.scan() }
            )
        }
    }
}

@Composable
fun HardwarePanel(report: HardwareReport?, onScan: () -> Unit) {
    androidx.compose.material3.Button(onClick = onScan) {
        Text(if (report == null) "Scan device hardware" else "Re-scan")
    }

    if (report != null) {
        Text("Compatibility: ${report.compatibilityLevel}", style = MaterialTheme.typography.titleMedium)
        Text(report.summary(), style = MaterialTheme.typography.bodySmall)
    }
}
