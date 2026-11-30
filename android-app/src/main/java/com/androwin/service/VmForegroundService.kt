package com.androwin.service

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Intent
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import com.androwin.core.perf.ResourceGovernor
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch

/**
 * Foreground service that keeps a running VM alive under Android's
 * background-execution rules. The VM continues only while this service is
 * active with a visible notification — compliant with platform policy.
 */
class VmForegroundService : Service() {

    private var wakeLock: PowerManager.WakeLock? = null
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val governor = ResourceGovernor()
    private var governorJob: Job? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val vmId = intent?.getIntExtra(EXTRA_VM_ID, -1) ?: -1
        val vmRamMb = intent?.getLongExtra(EXTRA_VM_RAM_MB, 4096L) ?: 4096L
        createChannel()
        startForeground(NOTIFICATION_ID, buildNotification(vmId))
        acquireWakeLock()
        // Resource governance: hold host utilisation inside the 85% budget
        // (CPU throttle + memory balloon) for as long as the VM runs.
        governorJob?.cancel()
        if (vmId >= 0) {
            governorJob = scope.launch {
                while (isActive) {
                    val st = governor.tick(vmId, vmRamMb)
                    val nm = getSystemService(NotificationManager::class.java)
                    nm.notify(NOTIFICATION_ID, buildNotification(vmId, st.summary()))
                    delay(5000)
                }
            }
        }
        // VM start/stop is driven by VmController; this service owns process priority.
        return START_STICKY
    }

    override fun onDestroy() {
        governorJob?.cancel()
        scope.cancel()
        wakeLock?.let { if (it.isHeld) it.release() }
        super.onDestroy()
    }

    private fun acquireWakeLock() {
        val pm = getSystemService(POWER_SERVICE) as PowerManager
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "androwin:vm").apply {
            acquire(10 * 60 * 60L * 1000) // 10h max, then auto-release
        }
    }

    private fun createChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val channel = NotificationChannel(
                CHANNEL_ID,
                "Virtual machine",
                NotificationManager.IMPORTANCE_LOW
            ).apply { description = "Keeps the Windows VM running" }
            getSystemService(NotificationManager::class.java).createNotificationChannel(channel)
        }
    }

    private fun buildNotification(vmId: Int, governor: String = "perf guard: watching"): Notification =
        Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("AndroWIN VM running")
            .setContentText("VM #$vmId is active — $governor")
            .setSmallIcon(android.R.drawable.ic_menu_manage)
            .setOngoing(true)
            .build()

    companion object {
        const val CHANNEL_ID = "androwin_vm"
        const val NOTIFICATION_ID = 1
        const val EXTRA_VM_ID = "vm_id"
        const val EXTRA_VM_RAM_MB = "vm_ram_mb"
    }
}
