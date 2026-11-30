package com.androwin.core.audio

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import com.androwin.core.engine.NativeEngine
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Android audio playback path: a dedicated thread drains the native audio
 * ring (fed by the QEMU audio backend) into an [AudioTrack] stream.
 * Underruns play silence — the ring's oldest-drops-first policy keeps the
 * live path current (see audio_pipe.h).
 */
class AudioPlayback(
    private val sampleRate: Int = 48000,
    private val channels: Int = 2
) {
    private val running = AtomicBoolean(false)
    private var thread: Thread? = null
    private var track: AudioTrack? = null

    val isRunning: Boolean get() = running.get()

    fun start() {
        if (running.getAndSet(true)) return

        NativeEngine.audioConfigure(sampleRate, channels)

        val channelMask = if (channels == 1) AudioFormat.CHANNEL_OUT_MONO
                          else AudioFormat.CHANNEL_OUT_STEREO
        val minBuf = AudioTrack.getMinBufferSize(
            sampleRate, channelMask, AudioFormat.ENCODING_PCM_16BIT
        )
        track = AudioTrack.Builder()
            .setAudioAttributes(
                AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                    .build()
            )
            .setAudioFormat(
                AudioFormat.Builder()
                    .setSampleRate(sampleRate)
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                    .setChannelMask(channelMask)
                    .build()
            )
            .setBufferSizeInBytes(minBuf * 2)
            .setTransferMode(AudioTrack.MODE_STREAM)
            .build()

        thread = Thread({
            val out = ShortArray(1024 * channels)
            track?.play()
            while (running.get()) {
                val frames = try {
                    NativeEngine.audioPullFrames(out)
                } catch (e: Throwable) {
                    0
                }
                if (frames > 0) {
                    track?.write(out, 0, frames * channels)
                } else {
                    // Nothing buffered — sleep briefly instead of spinning.
                    try { Thread.sleep(10) } catch (e: InterruptedException) { break }
                }
            }
            track?.stop()
        }, "androwin-audio").also { it.start() }
    }

    fun stop() {
        running.set(false)
        thread?.join(1000)
        thread = null
        track?.release()
        track = null
    }
}
