package com.dimobox

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import androidx.core.content.ContextCompat
import java.util.UUID

// Системный ответ — только сигнал к проверке. Устройство и доступ заново
// запрашиваются у UsbManager, данные из присланного Intent не используются.
internal class UsbPermission(private val ctx: Context, private val manager: UsbManager) {
    private val ui = Handler(Looper.getMainLooper())
    private var receiver: BroadcastReceiver? = null
    private var token: PendingIntent? = null

    fun cancel() {
        ui.removeCallbacksAndMessages(null)
        receiver?.let { ctx.unregisterReceiver(it) }
        receiver = null
        token?.cancel()
        token = null
    }

    fun request(device: UsbDevice, granted: (UsbDevice) -> Unit, failed: (String) -> Unit) {
        cancel()
        val selected = device.profile()
        val action = ctx.packageName + ".USB_PERMISSION." + UUID.randomUUID()

        fun checkAccess() {
            cancel()
            val live = try {
                manager.deviceList[selected.path]?.takeIf { it.profile() == selected }
            } catch (_: RuntimeException) { null }
            when {
                live == null -> failed(T.t("USB device disconnected or changed mode. Select it again.",
                    "USB-устройство отключилось или сменило режим. Выберите его заново.",
                    "USB-пристрій від’єднано або він змінив режим. Виберіть його повторно."))
                try { manager.hasPermission(live) } catch (_: RuntimeException) { false } -> granted(live)
                else -> failed(T.t("Android did not grant USB access.", "Android не предоставил доступ к USB.",
                    "Android не надав доступ до USB."))
            }
        }

        if (try { manager.hasPermission(device) } catch (_: RuntimeException) { false }) {
            checkAccess()
            return
        }
        val reply = object : BroadcastReceiver() {
            override fun onReceive(context: Context, intent: Intent) {
                if (receiver === this && intent.action == action) checkAccess()
            }
        }
        try {
            ContextCompat.registerReceiver(ctx, reply, IntentFilter(action), ContextCompat.RECEIVER_NOT_EXPORTED)
            receiver = reply
            val flags = PendingIntent.FLAG_ONE_SHOT or
                (if (Build.VERSION.SDK_INT >= 23) PendingIntent.FLAG_IMMUTABLE else 0)
            val pending = PendingIntent.getBroadcast(ctx, 0, Intent(action).setPackage(ctx.packageName), flags)
            token = pending
            manager.requestPermission(device, pending)
            ui.postDelayed({
                if (receiver === reply) {
                    cancel()
                    failed(T.t("USB permission timed out. Select the device again.",
                        "Время запроса доступа к USB истекло. Выберите устройство заново.",
                        "Час запиту доступу до USB минув. Виберіть пристрій повторно."))
                }
            }, 90_000)
        } catch (_: RuntimeException) {
            cancel()
            failed(T.t("Cannot request USB permission from Android.", "Не удалось запросить доступ к USB у Android.",
                "Не вдалося запросити доступ до USB в Android."))
        }
    }
}
