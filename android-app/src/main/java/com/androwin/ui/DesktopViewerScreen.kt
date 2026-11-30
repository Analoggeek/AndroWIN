package com.androwin.ui

import androidx.compose.foundation.Image
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive

/**
 * Windows desktop viewer: renders the guest framebuffer and translates touch
 * into absolute pointer events. This is a real render loop over the RFB
 * display session — no screenshots, no simulated desktop.
 */
@Composable
fun DesktopViewerScreen(session: DisplaySession, onExit: () -> Unit) {
    var frame by remember { mutableStateOf<ImageBitmap?>(null) }
    var viewSize by remember { mutableStateOf(IntSize.Zero) }
    var status by remember { mutableStateOf("Connecting to VM display…") }

    DisposableEffect(Unit) {
        onDispose { session.close() }
    }

    // Render loop: request updates and pull frames while the screen is visible.
    LaunchedEffect(Unit) {
        var incremental = false
        while (isActive) {
            session.requestUpdate(incremental)
            val bmp = session.frame()
            if (bmp != null) {
                frame = bmp.asImageBitmap()
                status = "Live — ${session.connected}"
                incremental = true
            }
            delay(33) // ~30 FPS target; real frames only
        }
    }

    Column(Modifier.fillMaxSize().padding(8.dp)) {
        Text("Windows desktop", style = MaterialTheme.typography.titleMedium)
        Text(status, style = MaterialTheme.typography.bodySmall)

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
                            val gx = offset.x * w / viewSize.width
                            val gy = offset.y * h / viewSize.height
                            session.pointer(gx.toInt(), gy.toInt(), 0x01)  // press
                            session.pointer(gx.toInt(), gy.toInt(), 0x00)  // release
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
                            val w = session.frameWidth()
                            val h = session.frameHeight()
                            if (w > 0 && h > 0 && viewSize.width > 0) {
                                session.pointer(0, 0, 0x00)
                            }
                        }
                    )
                }
        ) {
            frame?.let {
                Image(
                    bitmap = it,
                    contentDescription = "Windows desktop",
                    modifier = Modifier
                        .fillMaxSize()
                        .graphicsLayer { alpha = 0.999f }
                )
            }
        }
    }
}
