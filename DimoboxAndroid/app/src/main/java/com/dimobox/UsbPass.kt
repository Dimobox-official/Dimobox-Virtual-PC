package com.dimobox

import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.widget.Toast
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import com.google.android.material.dialog.MaterialAlertDialogBuilder

// Разрешение Android открывает устройство приложению. Передача всей
// периферии гостю требует отдельного выбора для каждого подключения.
class UsbPass(private val act: AppCompatActivity) {
    private val usb = act.getSystemService(Context.USB_SERVICE) as? UsbManager
    private val access = usb?.let { UsbPermission(act, it) }
    private val ui = Handler(Looper.getMainLooper())
    private val inventory = UsbInventory()
    private val inVm = mutableMapOf<String, Pair<Int, UsbDeviceConnection>>()
    private var started = false
    private var waiting: UsbProfile? = null
    private var asking: AlertDialog? = null
    private var askingFor: UsbProfile? = null
    // Не предлагать флешку, подключённую как жёсткий диск.
    var exclude: (UsbDevice) -> Boolean = { false }

    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (!started) return
            if (intent.action == UsbManager.ACTION_USB_DEVICE_DETACHED) {
                @Suppress("DEPRECATION")
                val device: UsbDevice? = if (Build.VERSION.SDK_INT >= 33)
                    intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
                else intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
                device?.let { inventory.remove(it.profile()) }?.let { disconnected(it) }
            } else if (intent.action == UsbManager.ACTION_USB_DEVICE_ATTACHED) refresh(true)
        }
    }

    fun start() {
        if (started || usb == null) return
        val filter = IntentFilter().apply {
            addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
            addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
        }
        ContextCompat.registerReceiver(act, receiver, filter, ContextCompat.RECEIVER_NOT_EXPORTED)
        started = true
        current = this
        refresh(false)
        if (NativeBridge.usbEnabled()) attachActivity(true)
    }

    fun stop() {
        if (!started) return
        started = false
        act.unregisterReceiver(receiver)
        access?.cancel()
        waiting = null
        asking?.dismiss()
        if (current === this) {
            current = null
            attachActivity(false)
        }
        inventory.refresh(emptyList()) { release(it) }
    }

    private fun attachActivity(on: Boolean) {
        try {
            act.packageManager.setComponentEnabledSetting(ComponentName(act, UsbAttachActivity::class.java),
                if (on) PackageManager.COMPONENT_ENABLED_STATE_ENABLED else PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
                PackageManager.DONT_KILL_APP)
        } catch (_: RuntimeException) { /* Список в меню доступен и без системного окна. */ }
    }

    private fun toast(text: String) {
        if (!act.isDestroyed && !act.isFinishing) Toast.makeText(act, text, Toast.LENGTH_LONG).show()
    }

    private fun label(d: UsbDevice, profile: UsbProfile) =
        listOf(d.displayName(), profile.ids, profile.modes).filter { it.isNotBlank() }.joinToString(" · ")

    private fun stale() = toast(T.t("USB device disconnected or changed mode. Select it again.",
        "USB-устройство отключилось или сменило режим. Выберите его заново.",
        "USB-пристрій від’єднано або він змінив режим. Виберіть його повторно."))

    private fun disabled() = toast(T.t("Enable USB in VM settings, then restart the VM.",
        "Включите USB в настройках машины и перезапустите её.",
        "Увімкніть USB у налаштуваннях машини й перезапустіть її."))

    private fun disconnected(p: UsbProfile) {
        if (askingFor === p) asking?.dismiss()
        val pending = waiting === p
        if (pending) {
            access?.cancel()
            waiting = null
        }
        if (release(p) || pending) toast(T.t("USB disconnected", "USB отключено", "USB від’єднано") + " · " + p.ids)
    }

    private fun release(p: UsbProfile): Boolean {
        val (id, connection) = inVm.remove(p.path) ?: return false
        try { NativeBridge.usbDetach(id) } finally { connection.close() }
        return true
    }

    // Не доверяем данным экспортированной UsbAttachActivity. Повторный запуск
    // системного окна сам по себе не передаёт устройство гостю.
    fun rescan() {
        if (started) refresh(true)
    }

    private fun refresh(prompt: Boolean): Map<String, UsbDevice>? {
        if (!started || usb == null || act.isFinishing || act.isDestroyed) return null
        val devices = try {
            usb.deviceList.filterValues { !exclude(it) }
        } catch (_: RuntimeException) {
            toast(T.t("Cannot list USB devices.", "Не удалось получить список USB-устройств.", "Не вдалося отримати список USB-пристроїв."))
            return null
        }
        val added = inventory.refresh(devices.values.map { it.profile() }, ::disconnected)
        if (prompt && added.isNotEmpty() && asking == null && waiting == null && NativeBridge.usbEnabled()) {
            if (added.size == 1) {
                val p = added.first()
                ask(devices.getValue(p.path), p, true)
            } else showDevices()
        }
        return devices
    }

    private fun ask(d: UsbDevice, p: UsbProfile, timed: Boolean) {
        if (!inventory.contains(p)) return stale()
        if (waiting != null) {
            toast(T.t("Waiting for Android USB permission.", "Ожидается разрешение Android на USB.", "Очікування дозволу Android на USB."))
            return
        }
        asking?.dismiss()
        var left = if (timed) Global.usbTimeout(act) else 0
        val description = buildString {
            append(label(d, p)).append('\n').append(p.path)
            for (f in p.functions) append("\n\n").append(f)
            append("\n\n").append(T.t("The VM gets the entire device. Select it again after a mode change or reconnect.",
                "В машину передаётся всё устройство. После смены режима или переподключения выберите его заново.",
                "Машина отримує весь пристрій. Після зміни режиму або повторного підключення виберіть його знову."))
            append('\n').append(T.t("USB 2.0 only. No VR streaming.", "Только USB 2.0. Потоковый режим VR не поддерживается.",
                "Лише USB 2.0. Потоковий режим VR не підтримується."))
            if (p.isochronous) append('\n').append(T.t("Isochronous transfers (ISO) are unsupported.",
                "Изохронная передача (ISO) не поддерживается.", "Ізохронна передача (ISO) не підтримується."))
        }
        fun message() = description + if (left > 0) "\n\n" + T.t("Keeping in Android in $left s",
            "Через $left с останется в Android", "Через $left с залишиться в Android") else ""
        val dialog = MaterialAlertDialogBuilder(act).setTitle(T.t("USB device", "USB-устройство", "USB-пристрій"))
            .setMessage(message())
            .setPositiveButton(T.t("Connect to VM", "Подключить к ВМ", "Під’єднати до ВМ")) { _, _ -> connect(p) }
            .setNegativeButton(T.t("Keep in Android", "Оставить в Android", "Залишити в Android"), null)
            .create()
        asking = dialog
        askingFor = p
        val tick = object : Runnable {
            override fun run() {
                if (!dialog.isShowing) return
                if (--left <= 0) dialog.dismiss()
                else {
                    dialog.setMessage(message())
                    ui.postDelayed(this, 1000)
                }
            }
        }
        dialog.setOnDismissListener {
            ui.removeCallbacks(tick)
            if (asking === dialog) { asking = null; askingFor = null }
        }
        dialog.show()
        if (left > 0) ui.postDelayed(tick, 1000)
    }

    private fun connect(p: UsbProfile) {
        val live = refresh(false) ?: return
        if (!inventory.contains(p)) return stale()
        if (p.path in inVm || waiting != null || access == null) return
        if (!NativeBridge.usbEnabled()) return disabled()
        waiting = p
        access.request(live.getValue(p.path), { device ->
            if (waiting === p) {
                waiting = null
                if (started && !act.isFinishing && !act.isDestroyed && inventory.contains(p) && !exclude(device))
                    attach(device, p)
            }
        }, { reason ->
            if (waiting === p) {
                waiting = null
                toast(reason + " · " + p.ids)
            }
        })
    }

    private fun attach(device: UsbDevice, p: UsbProfile) {
        if (!NativeBridge.usbEnabled()) return disabled()
        val connection = try { usb?.openDevice(device) } catch (_: RuntimeException) { null }
        if (connection == null) {
            toast(T.t("Android could not open USB. Check access and the OTG connection.",
                "Android не открыл устройство. Проверьте доступ и подключение OTG.",
                "Android не відкрив пристрій. Перевірте доступ та підключення OTG.") + " · " + p.ids)
            return
        }
        val name = label(device, p)
        val id = try { NativeBridge.usbAttach(connection.fileDescriptor, name) } catch (_: RuntimeException) { -2 }
        if (id <= 0) {
            connection.close()
            toast(if (id == -2) T.t("The VM could not open the USB device.", "ВМ не удалось открыть USB-устройство.",
                "ВМ не вдалося відкрити USB-пристрій.") + " · " + p.ids
            else T.t("No free USB ports in the VM.", "В машине нет свободных USB-портов.", "У машині немає вільних USB-портів."))
            return
        }
        inVm[p.path] = id to connection
        toast(name + T.t(" → VM", " → ВМ", " → ВМ"))
    }

    fun showDevices() {
        if (usb == null || !act.packageManager.hasSystemFeature(PackageManager.FEATURE_USB_HOST)) {
            toast(T.t("USB host mode is unavailable.", "Режим USB-хоста недоступен.", "Режим USB-хоста недоступний."))
            return
        }
        if (!NativeBridge.usbEnabled()) return disabled()
        val live = refresh(false) ?: return
        val list = live.keys.sorted().mapNotNull { inventory.at(it) }
        if (list.isEmpty()) {
            toast(T.t("No available USB devices. Connect one through OTG.", "Нет доступных USB-устройств. Подключите устройство через OTG.",
                "Немає доступних USB-пристроїв. Підключіть пристрій через OTG."))
            return
        }
        val items = list.map { p ->
            val state = when {
                p.path in inVm -> T.t("VM → return to Android", "ВМ → вернуть в Android", "ВМ → повернути в Android")
                waiting === p -> T.t("Waiting for permission", "Ожидается разрешение", "Очікування дозволу")
                else -> T.t("Android → connect to VM", "Android → подключить к ВМ", "Android → під’єднати до ВМ")
            }
            label(live.getValue(p.path), p) + "\n" + p.path + "\n" + state
        }.toTypedArray()
        MaterialAlertDialogBuilder(act).setTitle(T.t("USB devices", "USB-устройства", "USB-пристрої"))
            .setItems(items) { _, i ->
                val p = list[i]
                val devices = refresh(false) ?: return@setItems
                if (!inventory.contains(p)) return@setItems stale()
                if (release(p)) toast(p.ids + " → Android")
                else ask(devices.getValue(p.path), p, false)
            }
            .setNegativeButton(R.string.cancel, null).show()
    }

    companion object {
        var current: UsbPass? = null
            private set
    }
}
