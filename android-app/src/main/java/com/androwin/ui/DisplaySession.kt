package com.androwin.ui

import android.graphics.Bitmap
import com.androwin.core.engine.NativeEngine

/**
 * Display session for the Windows desktop viewer.
 *
 * Renders the guest framebuffer from QEMU's loopback RFB endpoint through the
 * native RFB client into an Android [Bitmap]. Poll [frame] from a render loop;
 * input goes through [pointer] (RFB) or the QMP input bridge (primary path).
 */
class DisplaySession {

    private var pixels: IntArray = IntArray(0)
    private var bitmap: Bitmap? = null

    val connected: Boolean get() = try { NativeEngine.displayWidth() > 0 } catch (e: Throwable) { false }

    fun frameWidth(): Int = try { NativeEngine.displayWidth() } catch (e: Throwable) { 0 }
    fun frameHeight(): Int = try { NativeEngine.displayHeight() } catch (e: Throwable) { 0 }

    fun connect(host: String = "127.0.0.1", port: Int): Boolean =
        try { NativeEngine.displayConnect(host, port) } catch (e: Throwable) { false }

    fun close() {
        try { NativeEngine.displayClose() } catch (e: Throwable) { }
        bitmap = null
        pixels = IntArray(0)
    }

    /** Request a framebuffer update (incremental after the first full frame). */
    fun requestUpdate(incremental: Boolean) {
        try { NativeEngine.displayRequestUpdate(incremental) } catch (e: Throwable) { }
    }

    /**
     * Poll once and render into a bitmap sized to the guest resolution.
     * Returns the bitmap, or null when no frame is available yet.
     */
    fun frame(): Bitmap? {
        return try {
            val w = NativeEngine.displayWidth()
            val h = NativeEngine.displayHeight()
            if (w <= 0 || h <= 0) return null

            if (pixels.size != w * h) {
                pixels = IntArray(w * h)
                bitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888)
            }
            NativeEngine.displayPoll()
            val bmp = bitmap ?: return null
            if (NativeEngine.displayGetFrame(pixels)) {
                bmp.setPixels(pixels, 0, w, 0, 0, w, h)
                bmp
            } else {
                null
            }
        } catch (e: Throwable) {
            null
        }
    }

    fun pointer(x: Int, y: Int, buttons: Int) {
        try { NativeEngine.displayPointer(x, y, buttons.toByte()) } catch (e: Throwable) { }
    }

    fun key(down: Boolean, keysym: Int) {
        try { NativeEngine.displayKey(down, keysym) } catch (e: Throwable) { }
    }

    /** Send the Android clipboard to the guest (RFB ClientCutText). */
    fun setClipboard(text: String) {
        try { NativeEngine.displayClipboardSet(text) } catch (e: Throwable) { }
    }

    /** Take pending guest clipboard text ("" when nothing new arrived). */
    fun takeClipboard(): String {
        return try { NativeEngine.displayClipboardTake() } catch (e: Throwable) { "" }
    }
}
