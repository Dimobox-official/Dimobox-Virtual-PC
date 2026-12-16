package com.dimobox

import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.IBinder
import androidx.core.app.NotificationCompat
import androidx.core.content.ContextCompat

// Служба переднего плана на время работы машины: с ней Android не выгружает эмулятор (гигабайты ОЗУ гостя),
// когда его свернули, — и успевает записаться снимок приостановки (горячий старт). Сама ничего не делает,
// только держит уведомление «машина работает»; касание — вернуться в окно машины
class EmulatorService : Service() {
    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val manager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        if (android.os.Build.VERSION.SDK_INT >= 26) {
            manager.createNotificationChannel(NotificationChannel(CHANNEL,
                T.t("Running machine", "Работающая машина", "Працююча машина"), NotificationManager.IMPORTANCE_LOW))
        }
        val open = Intent(this, EmulatorActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP)
        intent?.getStringExtra("vm")?.let { open.putExtra("vm", it) }
        val tap = PendingIntent.getActivity(this, 0, open,
            PendingIntent.FLAG_UPDATE_CURRENT or (if (android.os.Build.VERSION.SDK_INT >= 23) PendingIntent.FLAG_IMMUTABLE else 0))
        val notification = NotificationCompat.Builder(this, CHANNEL)
            .setSmallIcon(R.mipmap.ic_launcher)
            .setContentTitle("Dimobox")
            .setContentText(T.t("The virtual machine is running", "Виртуальная машина работает", "Віртуальна машина працює"))
            .setContentIntent(tap)
            .setOngoing(true)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .build()
        if (android.os.Build.VERSION.SDK_INT >= 29) {
            startForeground(ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)
        } else {
            startForeground(ID, notification)
        }
        LegacyAudio.start()
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        LegacyAudio.stop()
        super.onDestroy()
    }

    companion object {
        private const val CHANNEL = "machine"
        private const val ID = 1

        fun start(ctx: Context, vmDir: String) {
            try {
                ContextCompat.startForegroundService(ctx, Intent(ctx, EmulatorService::class.java).putExtra("vm", vmDir))
            } catch (_: Exception) {
                // запрет системы (например, запуск не с переднего плана) — машина работает и без службы
            }
        }

        fun stop(ctx: Context) {
            ctx.stopService(Intent(ctx, EmulatorService::class.java))
        }
    }
}
