package com.androwin.ui

import androidx.compose.foundation.Image
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.material3.Button
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import android.view.KeyEvent as AndroidKeyEvent
import com.androwin.core.engine.NativeEngine
import com.androwin.core.vm.VmEntry
import androidx.compose.ui.input.key.onPreviewKeyEvent
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

// X11 keysyms (the RFB wire format).
private const val KEY_ESC = 0xFF1B
private const val KEY_TAB = 0xFF09
private const val KEY_CTRL = 0xFFE3
private const val KEY_SHIFT = 0xFFE1
private const val KEY_ALT = 0xFFE9
private const val KEY_SUPER = 0xFFEB
private const val KEY_DEL = 0xFFFF
private const val KEY_LEFT = 0xFF51
private const val KEY_UP = 0xFF52
private const val KEY_RIGHT = 0xFF53
private const val KEY_DOWN = 0xFF54
private const val KEY_SPACE = 0x20
private const val KEY_ENTER = 0xFF0D

/**
 * Windows desktop viewer: renders the guest framebuffer and translates touch
 * into absolute pointer events. The keyboard toolbar provides sticky
 * modifiers (tap Ctrl once to hold it) plus system keys that a phone
 * keyboard cannot send. Real render loop over the RFB display session.
 */
@Composable
fun DesktopViewerScreen(
    session: DisplaySession,
    onExit: () -> Unit,
    vms: List<VmEntry> = emptyList(),
    onStartVm: suspend (VmEntry) -> String = { "VM start unavailable — use the VM manager." }
) {
    val context = LocalContext.current
    var frame by remember { mutableStateOf<ImageBitmap?>(null) }
    var viewSize by remember { mutableStateOf(IntSize.Zero) }
    var status by remember { mutableStateOf("Connecting to VM display…") }
    val lastKeySyms = remember { mutableStateMapOf<Int, Int>() }

    DisposableEffect(Unit) {
        onDispose { session.close() }
    }

    // Fullscreen: the viewer owns the display — hide the system bars and give
    // the guest screen the whole window (landscape shows it full-bleed).
    DisposableEffect(Unit) {
        var ctx: android.content.Context? = context
        var activity: android.app.Activity? = ctx as? android.app.Activity
        while (activity == null && ctx is android.content.ContextWrapper) {
            ctx = ctx.baseContext
            activity = ctx as? android.app.Activity
        }
        val window = activity?.window
        val controller = window?.let {
            androidx.core.view.WindowCompat.setDecorFitsSystemWindows(it, false)
            androidx.core.view.WindowInsetsControllerCompat(it, it.decorView)
        }
        controller?.hide(androidx.core.view.WindowInsetsCompat.Type.systemBars())
        controller?.systemBarsBehavior =
            androidx.core.view.WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        onDispose {
            controller?.show(androidx.core.view.WindowInsetsCompat.Type.systemBars())
            if (window != null) {
                androidx.core.view.WindowCompat.setDecorFitsSystemWindows(window, true)
            }
        }
    }

    // Render loop: request updates, pull frames, and sync the clipboard in
    // both directions (Android <-> guest) while the screen is visible.
    LaunchedEffect(Unit) {
        val clipManager = context.getSystemService(android.content.Context.CLIPBOARD_SERVICE)
            as android.content.ClipboardManager
        var incremental = false
        var lastSynced = ""

        // Connect the RFB bridge to the VM's loopback VNC endpoint. The native
        // client does a blocking TCP + handshake — keep it off the UI thread.
        // The VM may still be starting (or start after this screen opened), so
        // keep retrying until the display endpoint answers — a one-shot attempt
        // used to latch a stale "start the VM first" error forever.
        var connected = false
        var autoStarted = false
        var startNote = "" // sticky: the last start-flow result, never clobbered
        while (isActive && !connected) {
            // The RFB endpoint lives on 5900 + vnc_display — probe the small
            // display-number range instead of assuming display 0 forever.
            for (p in 5900..5903) {
                if (!isActive) break
                status = "Waiting for the VM display on 127.0.0.1:$p…"
                connected = withContext(Dispatchers.IO) {
                    session.connect(host = "127.0.0.1", port = p)
                }
                if (connected) break
            }
            if (!connected) {
                // One-tap recovery: with a single VM, just start it. The
                // engine's RFB listener answers within a second of spawn, so
                // the probe above picks it up on the next cycle.
                if (vms.size == 1 && !autoStarted) {
                    autoStarted = true
                    status = "VM not running — starting '${vms[0].name}'…"
                    startNote = onStartVm(vms[0])
                }
                // Full diagnostics. The per-VM engine logs are FILES (they
                // survive app restarts) and carry QEMU's own startup errors —
                // the in-process tail only sees spawns from this session.
                val filesDir = context.filesDir
                val engineOk = listOf(
                    "qemu-system-x86_64", "qemu-system-i386", "qemu-system-aarch64"
                ).any { java.io.File(filesDir, "engine/components/$it").exists() }
                val fwOk = java.io.File(filesDir, "firmware/OVMF.fd").exists() ||
                    java.io.File(filesDir, "firmware/QEMU_EFI.fd").exists()
                // Distinguish "nothing is listening" (VM not running / no VNC)
                // from "listening but the RFB handshake failed".
                val portState = withContext(Dispatchers.IO) {
                    try {
                        java.net.Socket().use { s ->
                            s.connect(java.net.InetSocketAddress("127.0.0.1", 5900), 800)
                            "OPEN — something is listening (if this persists it is an RFB problem)"
                        }
                    } catch (e: Exception) {
                        "closed — QEMU is not serving a display (VM not running)"
                    }
                }
                // Engine liveness: a live QEMU always answers on its QMP unix
                // socket. ALIVE + port closed = the engine runs WITHOUT -vnc;
                // DEAD = it exited after start (see its log below).
                val qmpState = withContext(Dispatchers.IO) {
                    val qmp = vms.firstOrNull()?.let { vm ->
                        try {
                            org.json.JSONObject(java.io.File(vm.configPath).readText())
                                .optString("qmp_socket_path", "")
                        } catch (t: Throwable) {
                            ""
                        }
                    }
                    if (qmp.isNullOrEmpty()) {
                        "(no VM config)"
                    } else {
                        try {
                            android.net.LocalSocket().use { s ->
                                s.connect(
                                    android.net.LocalSocketAddress(
                                        qmp,
                                        android.net.LocalSocketAddress.Namespace.FILESYSTEM
                                    )
                                )
                                "ALIVE — the engine process IS running"
                            }
                        } catch (e: Exception) {
                            "DEAD — the engine exited after start (check the log below)"
                        }
                    }
                }
                val vmLogs = buildString {
                    vms.take(2).forEach { vm ->
                        try {
                            val json = org.json.JSONObject(java.io.File(vm.configPath).readText())
                            val qmp = json.optString("qmp_socket_path", "")
                            val lf = if (qmp.isEmpty()) null else java.io.File("$qmp.log")
                            if (lf != null && lf.exists()) {
                                append("— engine log (${vm.name}) —\n")
                                append(lf.readText().takeLast(700).ifEmpty { "(empty file)" })
                                append("\n\n")
                            }
                        } catch (t: Throwable) {
                        }
                    }
                }
                val procTail = try {
                    NativeEngine.engineLogTail().trim()
                } catch (t: Throwable) {
                    ""
                }
                status = buildString {
                    append("VM display not up yet (tried 127.0.0.1:5900-5903) — retrying…\n")
                    if (startNote.isNotEmpty()) {
                        append("Start result: $startNote\n")
                    } else if (vms.isEmpty()) {
                        append("No VMs found — tap Exit → Wizard to create one first.\n")
                    } else {
                        append("Tap a Start button below (or Exit → VM manager → Start).\n")
                    }
                    append("\nVMs: " + (vms.joinToString(", ") { it.name }.ifEmpty { "(none)" }) + "\n")
                    append("Engine installed: " +
                        if (engineOk) "yes" else "NO — open Engine setup → Download & verify engine")
                    append("\nUEFI firmware: " +
                        if (fwOk) "yes" else "NO — re-run Install engine package")
                    append("\nPort 5900: $portState")
                    append("\nEngine process (QMP): $qmpState")
                    append("\n\n" + (vmLogs.ifEmpty {
                        procTail.takeLast(700).ifEmpty { "(no engine log yet)" }
                    }))
                }
                delay(2500)
            }
        }
        if (!connected) return@LaunchedEffect

        while (isActive) {
            session.requestUpdate(incremental)
            val bmp = session.frame()
            if (bmp != null) {
                frame = bmp.asImageBitmap()
                status = "Live — ${session.frameWidth()}x${session.frameHeight()}"
                incremental = true
            }

            // Guest -> app (RFB ServerCutText)
            val fromGuest = session.takeClipboard()
            if (fromGuest.isNotEmpty() && fromGuest != lastSynced) {
                lastSynced = fromGuest
                clipManager.setPrimaryClip(
                    android.content.ClipData.newPlainText("AndroWIN", fromGuest)
                )
            }

            // App -> guest (RFB ClientCutText)
            val clip = clipManager.primaryClip
            val localText = if (clip != null && clip.itemCount > 0) {
                clip.getItemAt(0).coerceToText(context).toString()
            } else ""
            if (localText.isNotEmpty() && localText != lastSynced) {
                lastSynced = localText
                session.setClipboard(localText)
            }

            delay(33) // ~30 FPS target; real frames only
        }
    }

    Column(
        Modifier
            .fillMaxSize()
            .padding(8.dp)
            // Physical keyboards (Bluetooth/USB) type straight into the guest.
            .onPreviewKeyEvent { ev ->
                val nke = ev.nativeKeyEvent
                when (nke.keyCode) {
                    AndroidKeyEvent.KEYCODE_BACK,
                    AndroidKeyEvent.KEYCODE_HOME,
                    AndroidKeyEvent.KEYCODE_VOLUME_UP,
                    AndroidKeyEvent.KEYCODE_VOLUME_DOWN,
                    AndroidKeyEvent.KEYCODE_POWER -> return@onPreviewKeyEvent false
                }
                val action = nke.action
                if (action != AndroidKeyEvent.ACTION_DOWN && action != AndroidKeyEvent.ACTION_UP)
                    return@onPreviewKeyEvent false
                val down = action == AndroidKeyEvent.ACTION_DOWN
                val sym = if (down) {
                    val ch = nke.unicodeChar
                    when {
                        ch == 0x20 || (ch in 0x21..0x7E) -> ch
                        ch in 0xA0..0xFF -> ch
                        ch > 0 -> 0x01000000 or ch   // Unicode keysym convention
                        else -> androidKeyToKeysym(nke.keyCode)
                    }
                } else {
                    lastKeySyms[nke.keyCode] ?: androidKeyToKeysym(nke.keyCode)
                }
                if (sym == 0) return@onPreviewKeyEvent false
                if (down) lastKeySyms[nke.keyCode] = sym else lastKeySyms.remove(nke.keyCode)
                session.key(down, sym)
                true
            }
    ) {
        Row(
            Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween
        ) {
            Text("Windows desktop", style = MaterialTheme.typography.titleMedium)
            Button(onClick = onExit) { Text("Exit") }
        }
        Text(status, style = MaterialTheme.typography.bodySmall)
        // Recovery buttons: with the display down, start any VM directly
        // from here — no screen-hopping needed.
        if (frame == null && vms.isNotEmpty()) {
            val scope = androidx.compose.runtime.rememberCoroutineScope()
            Row(
                Modifier.horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(8.dp)
            ) {
                vms.take(4).forEach { vm ->
                    OutlinedButton(onClick = {
                        scope.launch {
                            status = "Starting '${vm.name}'…"
                            status = onStartVm(vm)
                        }
                    }) { Text("Start ${vm.name}") }
                }
            }
        }

        KeyboardToolbar(session)

        Box(
            Modifier
                .fillMaxWidth()
                .weight(1f)
                .onSizeChanged { viewSize = it }
                .pointerInput(Unit) {
                    detectTapGestures { offset ->
                        val w = session.frameWidth()
                        val h = session.frameHeight()
                        if (w > 0 && h > 0 && viewSize.width > 0) {
                            val gx = (offset.x * w / viewSize.width).toInt()
                            val gy = (offset.y * h / viewSize.height).toInt()
                            session.pointer(gx, gy, 0x01)  // press
                            session.pointer(gx, gy, 0x00)  // release
                        }
                    }
                }
                .pointerInput(Unit) {
                    detectDragGestures(
                        onDragStart = { offset ->
                            val w = session.frameWidth()
                            val h = session.frameHeight()
                            if (w > 0 && h > 0 && viewSize.width > 0) {
                                session.pointer(
                                    (offset.x * w / viewSize.width).toInt(),
                                    (offset.y * h / viewSize.height).toInt(),
                                    0x01
                                )
                            }
                        },
                        onDrag = { change, _ ->
                            val w = session.frameWidth()
                            val h = session.frameHeight()
                            if (w > 0 && h > 0 && viewSize.width > 0) {
                                session.pointer(
                                    (change.position.x * w / viewSize.width).toInt(),
                                    (change.position.y * h / viewSize.height).toInt(),
                                    0x01
                                )
                            }
                        },
                        onDragEnd = {
                            session.pointer(0, 0, 0x00)
                        }
                    )
                }
                // Mouse: scroll wheel -> RFB wheel buttons (8 = up, 16 = down),
                // hover (no button) -> keep the remote cursor under the pointer.
                .pointerInput(Unit) {
                    awaitPointerEventScope {
                        while (true) {
                            val ev = awaitPointerEvent()
                            val c = ev.changes[0]
                            val w = session.frameWidth()
                            val h = session.frameHeight()
                            if (w > 0 && h > 0 && viewSize.width > 0) {
                                val gx = (c.position.x * w / viewSize.width).toInt()
                                val gy = (c.position.y * h / viewSize.height).toInt()
                                if (c.scrollDelta.y != 0f) {
                                    val btn = if (c.scrollDelta.y > 0) 0x08 else 0x10
                                    session.pointer(gx, gy, btn)
                                    session.pointer(gx, gy, 0x00)
                                } else if (!c.pressed) {
                                    session.pointer(gx, gy, 0x00)
                                }
                            }
                        }
                    }
                }
        ) {
            frame?.let {
                Image(
                    bitmap = it,
                    contentDescription = "Windows desktop",
                    modifier = Modifier.fillMaxSize()
                )
            }
        }
    }
}

/**
 * Android hardware keycode -> X11 keysym, for keys that carry no unicodeChar
 * (arrows, function keys, modifiers, punctuation). 0 = unmapped.
 */
private fun androidKeyToKeysym(keyCode: Int): Int = when (keyCode) {
    AndroidKeyEvent.KEYCODE_DPAD_LEFT -> 0xFF51
    AndroidKeyEvent.KEYCODE_DPAD_UP -> 0xFF52
    AndroidKeyEvent.KEYCODE_DPAD_RIGHT -> 0xFF53
    AndroidKeyEvent.KEYCODE_DPAD_DOWN -> 0xFF54
    AndroidKeyEvent.KEYCODE_ENTER,
    AndroidKeyEvent.KEYCODE_NUMPAD_ENTER -> 0xFF0D
    AndroidKeyEvent.KEYCODE_DEL -> 0xFF08            // Backspace
    AndroidKeyEvent.KEYCODE_FORWARD_DEL -> 0xFFFF   // Delete
    AndroidKeyEvent.KEYCODE_TAB -> 0xFF09
    AndroidKeyEvent.KEYCODE_ESCAPE -> 0xFF1B
    AndroidKeyEvent.KEYCODE_SHIFT_LEFT -> 0xFFE1
    AndroidKeyEvent.KEYCODE_SHIFT_RIGHT -> 0xFFE2
    AndroidKeyEvent.KEYCODE_CTRL_LEFT -> 0xFFE3
    AndroidKeyEvent.KEYCODE_CTRL_RIGHT -> 0xFFE4
    AndroidKeyEvent.KEYCODE_ALT_LEFT -> 0xFFE9
    AndroidKeyEvent.KEYCODE_ALT_RIGHT -> 0xFFEA
    AndroidKeyEvent.KEYCODE_META_LEFT -> 0xFFEB
    AndroidKeyEvent.KEYCODE_META_RIGHT -> 0xFFEC
    AndroidKeyEvent.KEYCODE_SPACE -> 0x20
    in AndroidKeyEvent.KEYCODE_F1..AndroidKeyEvent.KEYCODE_F12 ->
        0xFFBE + (keyCode - AndroidKeyEvent.KEYCODE_F1)
    in AndroidKeyEvent.KEYCODE_A..AndroidKeyEvent.KEYCODE_Z ->
        0x61 + (keyCode - AndroidKeyEvent.KEYCODE_A)   // a..z
    in AndroidKeyEvent.KEYCODE_0..AndroidKeyEvent.KEYCODE_9 ->
        0x30 + (keyCode - AndroidKeyEvent.KEYCODE_0)   // 0..9
    AndroidKeyEvent.KEYCODE_MINUS -> 0x2D
    AndroidKeyEvent.KEYCODE_EQUALS -> 0x3D
    AndroidKeyEvent.KEYCODE_LEFT_BRACKET -> 0x5B
    AndroidKeyEvent.KEYCODE_RIGHT_BRACKET -> 0x5D
    AndroidKeyEvent.KEYCODE_BACKSLASH -> 0x5C
    AndroidKeyEvent.KEYCODE_SEMICOLON -> 0x3B
    AndroidKeyEvent.KEYCODE_APOSTROPHE -> 0x27
    AndroidKeyEvent.KEYCODE_GRAVE -> 0x60
    AndroidKeyEvent.KEYCODE_COMMA -> 0x2C
    AndroidKeyEvent.KEYCODE_PERIOD -> 0x2E
    AndroidKeyEvent.KEYCODE_SLASH -> 0x2F
    else -> 0
}

/**
 * Sticky-modifier keyboard toolbar. Tapping Ctrl/Shift/Alt/Win latches the
 * modifier down until tapped again (touch keyboards have no chorded keys).
 * "Ctrl+Alt+Del" sends the full sequence for Windows security screens.
 */
@Composable
private fun KeyboardToolbar(session: DisplaySession) {
    val latched = remember { mutableStateMapOf("ctrl" to false, "shift" to false, "alt" to false, "win" to false) }

    fun tap(label: String, keysym: Int) {
        val now = !(latched[label] ?: false)
        latched[label] = now
        session.key(now, keysym)
    }

    Column {
        Row(
            Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(4.dp)
        ) {
            listOf(
                "Ctrl" to KEY_CTRL, "Shift" to KEY_SHIFT, "Alt" to KEY_ALT, "Win" to KEY_SUPER
            ).forEach { (label, sym) ->
                val key = label.lowercase()
                Button(onClick = { tap(key, sym) }) {
                    Text(if (latched[key] == true) "$label ●" else label)
                }
            }
            OutlinedButton(onClick = {
                session.key(true, KEY_CTRL); session.key(true, KEY_ALT)
                session.key(true, KEY_DEL); session.key(false, KEY_DEL)
                session.key(false, KEY_ALT); session.key(false, KEY_CTRL)
                latched["ctrl"] = false; latched["alt"] = false
            }) { Text("Ctrl+Alt+Del") }
        }
        Row(
            Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(4.dp)
        ) {
            OutlinedButton(onClick = { session.key(true, KEY_ESC); session.key(false, KEY_ESC) }) { Text("Esc") }
            OutlinedButton(onClick = { session.key(true, KEY_TAB); session.key(false, KEY_TAB) }) { Text("Tab") }
            OutlinedButton(onClick = { session.key(true, KEY_ENTER); session.key(false, KEY_ENTER) }) { Text("Enter") }
            OutlinedButton(onClick = { session.key(true, KEY_SPACE); session.key(false, KEY_SPACE) }) { Text("Space") }
            OutlinedButton(onClick = { session.key(true, KEY_DEL); session.key(false, KEY_DEL) }) { Text("Del") }
            OutlinedButton(onClick = { session.key(true, KEY_LEFT); session.key(false, KEY_LEFT) }) { Text("←") }
            OutlinedButton(onClick = { session.key(true, KEY_UP); session.key(false, KEY_UP) }) { Text("↑") }
            OutlinedButton(onClick = { session.key(true, KEY_DOWN); session.key(false, KEY_DOWN) }) { Text("↓") }
            OutlinedButton(onClick = { session.key(true, KEY_RIGHT); session.key(false, KEY_RIGHT) }) { Text("→") }
            (1..12).forEach { n ->
                OutlinedButton(onClick = {
                    val sym = 0xFFBE + (n - 1)
                    session.key(true, sym); session.key(false, sym)
                }) { Text("F$n") }
            }
        }
    }
}
