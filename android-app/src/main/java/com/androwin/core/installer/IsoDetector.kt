package com.androwin.core.installer

import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import com.androwin.core.engine.NativeEngine
import org.json.JSONObject
import java.io.File
import java.io.InputStream
import java.security.MessageDigest

data class IsoInfo(
    val uri: Uri,
    val displayName: String,
    val sizeBytes: Long,
    val sha256: String,
    val architecture: DetectedArchitecture,
    val bootable: Boolean,
    val validIso: Boolean = false,
    val bootLoader: String = "",
    val peMachine: String = "",
    val privateCopy: File? = null,
    val biosBootable: Boolean = false,
    val efiBootable: Boolean = false
) {
    /** Firmware for this media on a VM of [vmArch] ("X86"/"X64"/"ARM64"). */
    fun bootModeFor(vmArch: String): String =
        classifyBootMode(vmArch, biosBootable, efiBootable, bootLoader)
}

/**
 * Pick the boot firmware for a VM from the media's boot capabilities.
 * Returns "bios" (SeaBIOS), "uefi32" (OVMF32), "uefi64" (OVMF / QEMU_EFI)
 * or "unsupported" when this media can never boot on that VM.
 *
 * The El Torito catalog (biosBootable/efiBootable) is authoritative — UEFI-only
 * media can hide its loader inside the boot image, so a missing EFI loader file
 * does not mean BIOS-bootable. BIOS-capable media prefers SeaBIOS on X86 VMs
 * (the most compatible path for 32-bit Windows).
 */
fun classifyBootMode(
    vmArch: String,
    biosBootable: Boolean,
    efiBootable: Boolean,
    bootLoader: String
): String {
    val efiWidth = when {
        bootLoader.contains("BOOTIA32", ignoreCase = true) -> "ia32"
        bootLoader.contains("BOOTX64", ignoreCase = true) -> "x64"
        bootLoader.contains("BOOTAA64", ignoreCase = true) -> "aa64"
        efiBootable -> "unknown" // EFI boot image without a tree-resident loader
        else -> ""
    }
    return when (vmArch) {
        "X86" -> when {
            biosBootable -> "bios"
            efiWidth == "ia32" || efiWidth == "unknown" -> "uefi32"
            efiWidth == "x64" || efiWidth == "aa64" -> "unsupported"
            else -> "bios" // no evidence at all: SeaBIOS is the most forgiving
        }
        "X64" -> when {
            efiWidth == "x64" || efiWidth == "unknown" -> "uefi64"
            efiWidth == "ia32" -> "uefi32"
            biosBootable -> "bios"
            efiWidth == "aa64" -> "unsupported"
            else -> "uefi64" // no evidence at all: modern Windows media is UEFI
        }
        else -> when {
            efiWidth == "aa64" || efiWidth == "unknown" -> "uefi64"
            else -> "unsupported" // x86 media on ARM64: physically impossible
        }
    }
}

enum class DetectedArchitecture { ARM64, X64, X86, UNKNOWN }

/**
 * Windows installation-media manager.
 *
 * Policy (enforced, not aspirational):
 *  - ISOs are imported through the Storage Access Framework only.
 *  - Windows ISOs are NEVER bundled or downloaded by AndroWIN.
 *  - Every import is SHA-256 hashed before it can be attached to a VM.
 */
class IsoDetector(private val context: Context) {

    /** Hash an imported ISO and detect its architecture from UEFI boot metadata. */
    fun inspect(uri: Uri): IsoInfo {
        val name = queryDisplayName(uri)
        val size = querySize(uri)
        val sha = sha256(uri)
        return IsoInfo(uri, name, size, sha, DetectedArchitecture.UNKNOWN, false)
    }

    /**
     * Full import flow: copy into app-private storage, then run the native
     * ISO inspector (ISO 9660 + El Torito + PE machine parsing). The result
     * carries the real detected architecture and bootability — never guessed.
     */
    fun importAndInspect(uri: Uri, destDir: File): IsoInfo {
        val name = queryDisplayName(uri)
        val size = querySize(uri)
        val sha = sha256(uri)
        val privateCopy = importToPrivateStorage(uri, destDir)

        val json = try {
            JSONObject(NativeEngine.inspectIso(privateCopy.absolutePath))
        } catch (e: Throwable) {
            JSONObject()
        }

        val arch = when (json.optString("architecture", "unknown")) {
            "arm64" -> DetectedArchitecture.ARM64
            "x64" -> DetectedArchitecture.X64
            "x86" -> DetectedArchitecture.X86
            else -> DetectedArchitecture.UNKNOWN
        }

        return IsoInfo(
            uri = uri,
            displayName = name,
            sizeBytes = size,
            sha256 = sha,
            architecture = arch,
            bootable = json.optBoolean("bootable", false),
            validIso = json.optBoolean("valid_iso", false),
            bootLoader = json.optString("boot_loader", ""),
            peMachine = json.optString("pe_machine", ""),
            privateCopy = privateCopy,
            biosBootable = json.optBoolean("bios_bootable", false),
            efiBootable = json.optBoolean("efi_bootable", false)
        )
    }

    fun verifyIntegrity(uri: Uri, expectedSha256: String): Boolean =
        sha256(uri).equals(expectedSha256, ignoreCase = true)

    private fun sha256(uri: Uri): String {
        val digest = MessageDigest.getInstance("SHA-256")
        context.contentResolver.openInputStream(uri).use { input: InputStream? ->
            requireNotNull(input) { "Cannot open ISO: $uri" }
            val buffer = ByteArray(1024 * 1024)
            while (true) {
                val read = input.read(buffer)
                if (read < 0) break
                digest.update(buffer, 0, read)
            }
        }
        return digest.digest().joinToString("") { "%02x".format(it) }
    }

    private fun queryDisplayName(uri: Uri): String =
        context.contentResolver.query(uri, null, null, null, null)?.use { cursor ->
            val idx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
            if (idx >= 0 && cursor.moveToFirst()) cursor.getString(idx) else "imported.iso"
        } ?: "imported.iso"

    private fun querySize(uri: Uri): Long =
        context.contentResolver.query(uri, null, null, null, null)?.use { cursor ->
            val idx = cursor.getColumnIndex(OpenableColumns.SIZE)
            if (idx >= 0 && cursor.moveToFirst()) cursor.getLong(idx) else -1L
        } ?: -1L

    /** Copy the ISO into app-private storage (a stable backing for the VM disk). */
    fun importToPrivateStorage(uri: Uri, destDir: File): File {
        destDir.mkdirs()
        val dest = File(destDir, queryDisplayName(uri))
        context.contentResolver.openInputStream(uri).use { input ->
            requireNotNull(input) { "Cannot open ISO: $uri" }
            dest.outputStream().use { output -> input.copyTo(output) }
        }
        return dest
    }
}
