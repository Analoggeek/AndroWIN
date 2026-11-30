package com.androwin.core.storage

import android.content.Context
import android.os.StatFs
import java.io.File

/**
 * Storage manager for VM assets.
 *
 * Rules:
 *  - VM disks and firmware live in app-private storage by default.
 *  - Import/export uses the Storage Access Framework (see IsoDetector) —
 *    no blanket storage permission is ever requested.
 *  - Physical Android storage is never erased or repartitioned.
 */
class StorageManager(private val context: Context) {

    val vmRoot: File get() = File(context.filesDir, "vms").also { it.mkdirs() }
    val firmwareRoot: File get() = File(context.filesDir, "firmware").also { it.mkdirs() }
    val engineRoot: File get() = File(context.filesDir, "engine").also { it.mkdirs() }

    fun diskFile(vmId: String): File = File(vmRoot, "$vmId.qcow2")

    fun freeBytes(): Long = StatFs(context.filesDir.absolutePath).availableBytes

    fun totalBytes(): Long = StatFs(context.filesDir.absolutePath).totalBytes

    /**
     * Check whether a new virtual disk of [requestedBytes] (max QCOW2 size) can
     * be created safely, keeping an Android storage reserve.
     */
    fun canAllocateDisk(requestedBytes: Long): Boolean {
        val reserveBytes = 2L * 1024 * 1024 * 1024 // keep 2 GB free for Android
        return freeBytes() - reserveBytes > requestedBytes / 4 // sparse: check headroom, not full size
    }

    /** Low-storage warning threshold for the dashboard. */
    fun isLowOnStorage(): Boolean = freeBytes() < LOW_STORAGE_THRESHOLD_BYTES

    fun usageSummary(): String =
        "Free: ${freeBytes() / gb} GB / Total: ${totalBytes() / gb} GB" +
            if (isLowOnStorage()) "  ⚠ low storage" else ""

    /** Snapshot listing for a VM (QCOW2 internal snapshots managed by the engine). */
    fun listSnapshots(vmId: String): List<String> {
        val snapDir = File(vmRoot, "$vmId.snapshots")
        return snapDir.listFiles()?.map { it.name }?.sorted() ?: emptyList()
    }

    companion object {
        private const val LOW_STORAGE_THRESHOLD_BYTES = 4L * 1024 * 1024 * 1024
        private const val gb = 1024L * 1024 * 1024
    }
}
