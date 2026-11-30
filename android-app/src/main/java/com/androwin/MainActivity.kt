package com.androwin

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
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
import com.androwin.core.vm.VmController
import com.androwin.ui.DesktopViewerScreen
import com.androwin.ui.DisplaySession
import com.androwin.ui.EngineSetupScreen
import com.androwin.ui.InstallationWizard
import com.androwin.ui.IsoLibraryScreen
import com.androwin.ui.PerformanceMonitorScreen
import com.androwin.ui.SettingsScreen
import com.androwin.ui.StorageScreen
import com.androwin.ui.TroubleshootingScreen
import com.androwin.ui.VmManagerScreen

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
            com.androwin.ui.theme.AndroWinTheme {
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
    var screen by remember { mutableStateOf(Screen.DASHBOARD) }
    val vmController = remember { VmController() }
    val displaySession = remember { DisplaySession() }

    Scaffold { padding ->
        Column(
            modifier = Modifier
                .padding(padding)
                .padding(16.dp)
                .fillMaxSize()
                .verticalScroll(rememberScrollState()),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            when (screen) {
                Screen.DASHBOARD -> {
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

                    Text("Manage", style = MaterialTheme.typography.titleMedium)
                    MenuButton("Install Windows…") { screen = Screen.WIZARD }
                    MenuButton("Virtual machines") { screen = Screen.VMS }
                    MenuButton("Desktop viewer") { screen = Screen.DESKTOP }
                    Text("Monitor & maintain", style = MaterialTheme.typography.titleMedium)
                    MenuButton("Engine setup (download & verify)") { screen = Screen.ENGINE }
                    MenuButton("Performance monitor") { screen = Screen.PERF }
                    MenuButton("Storage") { screen = Screen.STORAGE }
                    MenuButton("ISO library") { screen = Screen.ISOS }
                    MenuButton("Troubleshooting center") { screen = Screen.TROUBLE }
                    MenuButton("Settings") { screen = Screen.SETTINGS }
                }

                Screen.WIZARD -> InstallationWizard(
                    report = report,
                    onFinished = { screen = Screen.VMS },
                    onCancel = { screen = Screen.DASHBOARD }
                )

                Screen.VMS -> {
                    VmManagerScreen(vmController, onShowDesktop = { screen = Screen.DESKTOP })
                    androidx.compose.material3.Button(onClick = { screen = Screen.DASHBOARD }) {
                        Text("Back to dashboard")
                    }
                }

                Screen.DESKTOP -> {
                    DesktopViewerScreen(
                        session = displaySession,
                        onExit = { screen = Screen.VMS }
                    )
                }

                Screen.PERF -> {
                    PerformanceMonitorScreen(report)
                    MenuButton("Back to dashboard") { screen = Screen.DASHBOARD }
                }

                Screen.STORAGE -> {
                    StorageScreen()
                    MenuButton("Back to dashboard") { screen = Screen.DASHBOARD }
                }

                Screen.ISOS -> {
                    IsoLibraryScreen()
                    MenuButton("Back to dashboard") { screen = Screen.DASHBOARD }
                }

                Screen.TROUBLE -> {
                    TroubleshootingScreen()
                    MenuButton("Back to dashboard") { screen = Screen.DASHBOARD }
                }

                Screen.SETTINGS -> {
                    SettingsScreen()
                    MenuButton("Back to dashboard") { screen = Screen.DASHBOARD }
                }

                Screen.ENGINE -> {
                    EngineSetupScreen()
                    MenuButton("Back to dashboard") { screen = Screen.DASHBOARD }
                }
            }
        }
    }
}

private enum class Screen {
    DASHBOARD, WIZARD, VMS, DESKTOP, PERF, STORAGE, ISOS, TROUBLE, SETTINGS, ENGINE
}

@Composable
private fun MenuButton(label: String, onClick: () -> Unit) {
    androidx.compose.material3.Button(onClick = onClick, modifier = Modifier.fillMaxWidth()) {
        Text(label)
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
