package com.androwin.core.vm

import org.json.JSONObject
import java.io.File

/**
 * Persistent registry of created virtual machines. Each VM is one validated
 * JSON configuration in [configDir] (written by the installation wizard via
 * [VmConfigStore]); the registry adds listing, rename and safe deletion.
 */
data class VmEntry(
    val vmId: String,
    val name: String,
    val architecture: String,
    val configPath: String,
    val diskPath: String,
    val hasInstallMedia: Boolean
)

class VmRegistry(private val configDir: File) {

    fun list(): List<VmEntry> {
        val files = configDir.listFiles { f -> f.isFile && f.name.endsWith(".json") } ?: return emptyList()
        return files.mapNotNull { file ->
            try {
                val json = JSONObject(file.readText())
                VmEntry(
                    vmId = json.optString("vm_id", file.nameWithoutExtension),
                    name = json.optString("name", file.nameWithoutExtension),
                    architecture = json.optString("architecture", "unknown"),
                    configPath = file.absolutePath,
                    diskPath = json.optString("disk_path", ""),
                    hasInstallMedia = !json.isNull("iso_path") && json.optString("iso_path").isNotEmpty()
                )
            } catch (e: Exception) {
                null // a corrupt config is skipped, never crashes the list
            }
        }.sortedBy { it.name.lowercase() }
    }

    fun find(vmId: String): VmEntry? = list().find { it.vmId == vmId }

    /** Rename a VM (rewrites the display name in its config). */
    fun rename(vmId: String, newName: String): Boolean {
        val entry = find(vmId) ?: return false
        return try {
            val file = File(entry.configPath)
            val json = JSONObject(file.readText())
            json.put("name", newName)
            file.writeText(json.toString(2))
            true
        } catch (e: Exception) {
            false
        }
    }

    /**
     * Delete a VM's configuration and its virtual disk. Never touches
     * anything outside the VM's own files (disk, state, qmp socket).
     */
    fun delete(vmId: String): Boolean {
        val entry = find(vmId) ?: return false
        return try {
            File(entry.configPath).delete()
            if (entry.diskPath.isNotEmpty()) File(entry.diskPath).delete()
            val state = File(entry.diskPath.removeSuffix(".qcow2") + ".state")
            state.delete()
            val qmp = File(entry.diskPath.removeSuffix(".qcow2") + ".qmp")
            qmp.delete()
            true
        } catch (e: Exception) {
            false
        }
    }
}
