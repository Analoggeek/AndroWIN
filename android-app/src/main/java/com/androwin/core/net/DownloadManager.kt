package com.androwin.core.net

import android.util.Log
import com.androwin.core.engine.NativeEngine
import org.json.JSONObject
import java.io.File
import java.io.FileInputStream
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import java.util.zip.GZIPInputStream

/**
 * Stage-2 engine package download manager.
 *
 * Security policy (enforced):
 *  - Every downloaded component is SHA-256 verified against the manifest
 *    via the native ManifestVerifier before it may be used.
 *  - Tampered or incomplete packages are deleted and rejected — the engine
 *    never loads unverified binaries.
 *  - Archive entries are path-sanitised (no absolute paths, no "..").
 *  - Windows ISOs are NEVER downloaded by this class; users import their own.
 */
class DownloadManager {

    data class EnginePackageStatus(
        val ok: Boolean,
        val engineVersion: String,
        val details: String
    )

    /**
     * Download [packageUrl] (a .tar.gz staged by the release pipeline) into
     * [targetDir], extract it (components/ + firmware/), verify every listed
     * component against [manifestFile], and only then install firmware files
     * into [firmwareDir].
     *
     * The manifest lists names relative to [targetDir] (for example
     * "components/qemu-system-x86_64", "firmware/OVMF.fd").
     *
     * @return status with the native verifier's full JSON report.
     */
    fun downloadAndVerifyEngine(
        packageUrl: String,
        manifestFile: File,
        targetDir: File,
        firmwareDir: File
    ): EnginePackageStatus {
        targetDir.mkdirs()

        val archive = File(targetDir, "engine-package.bin")
        try {
            // java.net.URLConnection is not AutoCloseable on Android — close
            // the connection explicitly instead of using the use{} scope.
            val conn = URL(packageUrl).openConnection() as HttpURLConnection
            try {
                conn.connectTimeout = 15_000
                conn.readTimeout = 120_000
                if (conn.responseCode != 200) {
                    return EnginePackageStatus(false, "", "download failed: HTTP ${conn.responseCode}")
                }
                conn.inputStream.use { input ->
                    archive.outputStream().use { output -> input.copyTo(output) }
                }
            } finally {
                conn.disconnect()
            }
        } catch (e: Throwable) {
            Log.e(TAG, "engine download failed", e)
            return EnginePackageStatus(false, "", "download failed: ${e.message}")
        }

        // Extract the ustar .tar.gz staged by scripts/build-engine-package.sh.
        try {
            extractTarGz(archive, targetDir)
        } catch (e: Throwable) {
            Log.e(TAG, "engine extraction failed", e)
            archive.delete()
            File(targetDir, "components").deleteRecursively()
            File(targetDir, "firmware").deleteRecursively()
            return EnginePackageStatus(false, "", "extraction failed: ${e.message}")
        }

        val reportJson = NativeEngine.verifyEnginePackage(
            manifestFile.absolutePath,
            targetDir.absolutePath
        )
        val report = JSONObject(reportJson)
        val ok = report.optBoolean("ok", false)

        if (!ok) {
            // Reject: never keep unverified engine binaries around.
            File(targetDir, "components").deleteRecursively()
            File(targetDir, "firmware").deleteRecursively()
            archive.delete()
            Log.w(TAG, "engine package rejected: $reportJson")
        } else {
            // Verified — install guest firmware where the VM configs expect it.
            archive.delete()
            // Belt and braces: engine binaries must be executable even if the
            // archive carried no usable mode bits.
            File(targetDir, "components").listFiles()?.forEach {
                if (it.isFile) it.setExecutable(true, false)
            }
            val fwSource = File(targetDir, "firmware")
            firmwareDir.mkdirs()
            fwSource.listFiles()?.forEach { fw ->
                fw.copyTo(File(firmwareDir, fw.name), overwrite = true)
            }
        }

        return EnginePackageStatus(
            ok = ok,
            engineVersion = report.optString("engine_version", ""),
            details = reportJson
        )
    }

    /**
     * Minimal ustar tar extractor (regular files + directories). Entries with
     * absolute paths or ".." components are rejected.
     */
    internal fun extractTarGz(archive: File, destDir: File) {
        GZIPInputStream(FileInputStream(archive)).use { gz ->
            val header = ByteArray(512)
            while (true) {
                var filled = 0
                while (filled < 512) {
                    val n = gz.read(header, filled, 512 - filled)
                    if (n < 0) break
                    filled += n
                }
                if (filled == 0 || header.all { it == 0.toByte() }) break
                if (filled < 512) throw IOException("truncated tar header")

                var name = header.stringField(0, 100)
                val prefix = header.stringField(345, 155)
                if (prefix.isNotEmpty()) name = "$prefix/$name"
                if (name.startsWith("./")) name = name.removePrefix("./")
                val size = header.stringField(124, 12).trim().toLongOrNull(8) ?: 0L
                val typeFlag = header[156].toInt().toChar()

                val dataBlocks = ((size + 511) / 512).toInt()
                when (typeFlag) {
                    '0', '\u0000' -> {
                        val safe = sanitiseEntry(name)
                        val out = File(destDir, safe)
                        out.parentFile?.mkdirs()
                        out.outputStream().use { o ->
                            var remaining = size
                            val buf = ByteArray(8192)
                            while (remaining > 0) {
                                val want = minOf(buf.size.toLong(), remaining).toInt()
                                val n = gz.read(buf, 0, want)
                                if (n < 0) throw IOException("truncated tar entry: $name")
                                o.write(buf, 0, n)
                                remaining -= n
                            }
                        }
                        // Honour the tar mode field so engine binaries keep
                        // their executable bit (default umask perms are 0600).
                        val mode = header.stringField(100, 8).trim().toLongOrNull(8)
                        out.setReadable(true, true)
                        out.setWritable(true, true)
                        val executable =
                            mode?.let { (it and 0x49L) != 0L } // 0o111: any exec bit
                                ?: safe.startsWith("components/")
                        if (executable) out.setExecutable(true, false)
                        // The entry data was consumed above — skip only the
                        // padding to the next 512-byte boundary (skipping the
                        // full data blocks again would desync the stream).
                        skipBytes(gz, dataBlocks * 512L - size)
                    }
                    '5' -> {
                        val safe = sanitiseEntry(name)
                        File(destDir, safe).mkdirs()
                        skipBlocks(gz, dataBlocks)
                    }
                    else -> skipBlocks(gz, dataBlocks)
                }
            }
        }
    }

    private fun sanitiseEntry(name: String): String {
        if (name.isEmpty() || name.startsWith("/") || name.contains("..")) {
            throw IOException("unsafe tar entry rejected: $name")
        }
        return name
    }

    private fun skipBlocks(gz: GZIPInputStream, blocks: Int) {
        skipBytes(gz, blocks * 512L)
    }

    /** Skips `bytes` of decompressed stream (longer than [GZIPInputStream.skip] alone handles). */
    private fun skipBytes(gz: GZIPInputStream, bytes: Long) {
        var remaining = bytes
        while (remaining > 0) {
            val n = gz.skip(remaining)
            if (n <= 0) {
                if (gz.read() < 0) break
                remaining -= 1
            } else {
                remaining -= n
            }
        }
    }

    private fun ByteArray.stringField(offset: Int, len: Int): String {
        var end = offset
        val limit = offset + len
        while (end < limit && this[end] != 0.toByte()) end++
        return String(this, offset, end - offset, Charsets.US_ASCII)
    }

    companion object {
        private const val TAG = "AndroWinDownloads"
    }
}
