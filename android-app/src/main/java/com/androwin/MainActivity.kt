package com.androwin

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import com.androwin.core.hardware.HardwareReport
import com.androwin.core.hardware.HardwareScanner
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
 * Design: dark slate + boot-green brand system (com.androwin.ui.theme),
 * dashboard grid navigation, and a screen-level error boundary so a failing
 * screen shows an honest error card instead of killing the app.
 */
class MainActivity : ComponentActivity() {

    private val scanner by lazy { HardwareScanner(this) }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            com.androwin.ui.theme.AndroWinTheme {
                Surface(
                    modifier = Modifier.fillMaxSize(),
                    color = MaterialTheme.colorScheme.background
                ) {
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
        Column(Modifier.padding(padding).fillMaxSize()) {

            AppHeader(
                title = if (screen == Screen.DASHBOARD) "AndroWIN" else screen.title,
                showBack = screen != Screen.DASHBOARD,
                onBack = { screen = Screen.DASHBOARD }
            )

            // The desktop viewer owns the whole surface (no scroll — it is a
            // live pointer/keyboard surface). Every other screen scrolls.
            if (screen == Screen.DESKTOP) {
                ScreenBoundary {
                    DesktopViewerScreen(
                        session = displaySession,
                        onExit = { screen = Screen.VMS }
                    )
                }
            } else {
                Column(
                    modifier = Modifier
                        .fillMaxSize()
                        .verticalScroll(rememberScrollState())
                        .padding(horizontal = 16.dp, vertical = 12.dp),
                    verticalArrangement = Arrangement.spacedBy(12.dp)
                ) {
                    ScreenBoundary {
                        when (screen) {
                            Screen.DASHBOARD -> Dashboard(
                                report = report,
                                onScan = { report = scanner.scan() },
                                onNavigate = { screen = it }
                            )

                            Screen.WIZARD -> InstallationWizard(
                                report = report,
                                onFinished = { screen = Screen.VMS },
                                onCancel = { screen = Screen.DASHBOARD }
                            )

                            Screen.VMS -> VmManagerScreen(
                                vmController,
                                onShowDesktop = { screen = Screen.DESKTOP }
                            )

                            Screen.PERF -> PerformanceMonitorScreen(report)
                            Screen.STORAGE -> StorageScreen()
                            Screen.ISOS -> IsoLibraryScreen()
                            Screen.TROUBLE -> TroubleshootingScreen()
                            Screen.SETTINGS -> SettingsScreen()
                            Screen.ENGINE -> EngineSetupScreen()
                            Screen.DESKTOP -> Unit // handled above
                        }
                    }
                }
            }
        }
    }
}

// ── Error boundary ─────────────────────────────────────────────────────────

/**
 * Screens run inside this boundary: any Throwable during composition or
 * handlers renders an honest error card instead of terminating the app.
 */
@Composable
private fun ScreenBoundary(content: @Composable () -> Unit) {
    var error by remember { mutableStateOf<Throwable?>(null) }
    val failure = error
    if (failure != null) {
        ErrorCard(failure)
    } else {
        try {
            content()
        } catch (t: Throwable) {
            error = t
        }
    }
}

@Composable
private fun ErrorCard(t: Throwable) {
    Card(
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.errorContainer
        ),
        modifier = Modifier.fillMaxWidth()
    ) {
        Column(Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Text("Screen error", style = MaterialTheme.typography.titleMedium)
            Text(
                "This screen failed: ${t.javaClass.simpleName}: ${t.message ?: "no message"}. " +
                    "The app stays open — go back and try another screen.",
                style = MaterialTheme.typography.bodyMedium
            )
        }
    }
}

// ── Header ────────────────────────────────────────────────────────────────

@Composable
private fun AppHeader(title: String, showBack: Boolean, onBack: () -> Unit) {
    Surface(color = MaterialTheme.colorScheme.surface) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 16.dp, vertical = 14.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            if (showBack) {
                OutlinedButton(onClick = onBack) { Text("← Back") }
            } else {
                Box(
                    Modifier
                        .size(34.dp)
                        .background(MaterialTheme.colorScheme.primary, CircleShape),
                    contentAlignment = Alignment.Center
                ) {
                    Text("W", color = MaterialTheme.colorScheme.onPrimary,
                        style = MaterialTheme.typography.titleMedium)
                }
            }
            Column(Modifier.weight(1f)) {
                Text(title, style = MaterialTheme.typography.titleLarge)
                Text(
                    "local Windows virtualization · engineering preview",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
        }
    }
}

// ── Dashboard ─────────────────────────────────────────────────────────────

private data class DashItem(
    val emoji: String,
    val title: String,
    val subtitle: String,
    val screen: Screen
)

@Composable
private fun Dashboard(
    report: HardwareReport?,
    onScan: () -> Unit,
    onNavigate: (Screen) -> Unit
) {
    // Compatibility hero card
    Card(
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.primaryContainer
        ),
        modifier = Modifier.fillMaxWidth()
    ) {
        Column(Modifier.padding(18.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            Text(
                "Windows on Android — real QEMU VMs",
                style = MaterialTheme.typography.headlineSmall
            )
            Text(
                "No fake boot screens. You supply your own licensed Windows media; " +
                    "the engine reports real KVM/TCG status only.",
                style = MaterialTheme.typography.bodyMedium
            )
            if (report != null) {
                Text(report.summary(), style = MaterialTheme.typography.bodySmall)
            }
            Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                Button(onClick = onScan) {
                    Text(if (report == null) "Scan device hardware" else "Re-scan hardware")
                }
            }
        }
    }

    val setup = listOf(
        DashItem("🪟", "Install Windows", "Guided ISO import & VM setup", Screen.WIZARD),
        DashItem("⚙️", "Engine setup", "Download & verify the QEMU engine", Screen.ENGINE),
        DashItem("💿", "ISO library", "Inspect installation media", Screen.ISOS)
    )
    val run = listOf(
        DashItem("🖥️", "Virtual machines", "Create, boot, snapshot VMs", Screen.VMS),
        DashItem("📱", "Desktop viewer", "Live guest display & input", Screen.DESKTOP)
    )
    val maintain = listOf(
        DashItem("📊", "Performance", "Telemetry & the 85% budget", Screen.PERF),
        DashItem("🗄️", "Storage", "Disks, snapshots, free space", Screen.STORAGE),
        DashItem("🧰", "Troubleshooting", "Diagnostics & recovery", Screen.TROUBLE),
        DashItem("🔧", "Settings", "Preferences & safety", Screen.SETTINGS)
    )

    DashSection("Set up", setup, onNavigate)
    DashSection("Run", run, onNavigate)
    DashSection("Monitor & maintain", maintain, onNavigate)

    Text(
        "AndroWIN is GPL-2.0 open source. Windows is never bundled — " +
            "see docs/LIMITATIONS.md for platform limits.",
        style = MaterialTheme.typography.bodySmall,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
        textAlign = TextAlign.Start
    )
}

@Composable
private fun DashSection(
    heading: String,
    items: List<DashItem>,
    onNavigate: (Screen) -> Unit
) {
    Text(
        heading,
        style = MaterialTheme.typography.labelMedium,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
        modifier = Modifier.padding(top = 6.dp)
    )
    items.chunked(2).forEach { rowItems ->
        Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
            rowItems.forEach { item ->
                DashCard(item, Modifier.weight(1f), onNavigate)
            }
            if (rowItems.size == 1) {
                Box(Modifier.weight(1f)) { }
            }
        }
    }
}

@Composable
private fun DashCard(item: DashItem, modifier: Modifier, onNavigate: (Screen) -> Unit) {
    Card(
        modifier = modifier.height(116.dp),
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.surfaceContainer
        ),
        onClick = { onNavigate(item.screen) }
    ) {
        Column(
            Modifier
                .fillMaxSize()
                .padding(14.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp)
        ) {
            Box(
                Modifier
                    .size(34.dp)
                    .background(MaterialTheme.colorScheme.surfaceVariant, CircleShape),
                contentAlignment = Alignment.Center
            ) {
                Text(item.emoji)
            }
            Text(item.title, style = MaterialTheme.typography.titleSmall)
            Text(
                item.subtitle,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
    }
}

private enum class Screen(val title: String) {
    DASHBOARD("AndroWIN"),
    WIZARD("Install Windows"),
    VMS("Virtual machines"),
    DESKTOP("Desktop viewer"),
    PERF("Performance"),
    STORAGE("Storage"),
    ISOS("ISO library"),
    TROUBLE("Troubleshooting"),
    SETTINGS("Settings"),
    ENGINE("Engine setup")
}

@Composable
private fun MenuButton(label: String, onClick: () -> Unit) {
    Button(onClick = onClick, modifier = Modifier.fillMaxWidth()) {
        Text(label)
    }
}
