package com.dimobox

import android.content.Context
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.dialog.MaterialAlertDialogBuilder

// USB-флешка телефона как жёсткий диск машины (установка Windows прямо с флешки через OTG, без root):
// найти флешку (интерфейс класса 08h, протокол Bulk-Only 50h), получить доступ Android, открыть и отдать дескриптор
// ядру — дальше свой драйвер USB Mass Storage (PcUsbDisk.cpp) читает сектора, и BIOS машины грузится с флешки.
class UsbDisk(private val act: AppCompatActivity) {
    private val usb = act.getSystemService(Context.USB_SERVICE) as? UsbManager
    private val access = usb?.let { UsbPermission(act, it) }
    private var connection: UsbDeviceConnection? = null
    private var request = 0L
    val ticket: Long get() = if (connection != null) request else 0L

    // имя устройства Android занятой флешки (UsbPass не предлагает её для проброса)
    var deviceName: String? = null
        private set

    // done(успех, сообщение) — в потоке интерфейса; машину можно запускать и при неуспехе (без флешки)
    fun open(vmDir: String, writable: Boolean, bootFirst: Boolean, done: (Boolean, String) -> Unit) {
        val drives = try {
            usb?.deviceList?.values.orEmpty().filter { device -> device.profile().functions.any { it.flashDrive } }
                .sortedBy { it.deviceName }
        } catch (_: RuntimeException) { emptyList() }
        if (drives.isEmpty() || access == null) {
            done(false, T.t("USB flash drive not found: connect it through an OTG adapter. The VM starts without it.",
                "USB-флешка не найдена: подключите её через OTG-переходник. Машина запущена без неё.",
                "USB-флешку не знайдено: підключіть її через OTG-перехідник. Машину запущено без неї."))
            return
        }
        fun select(d: UsbDevice) {
            access.request(d, { live ->
                if (!act.isDestroyed && !act.isFinishing) attach(vmDir, live, writable, bootFirst, done)
            }, { reason -> done(false, reason) })
        }
        if (!writable && drives.size == 1) return select(drives.single())
        // Не выбираем первый из нескольких дисков и не отдаём новый диск на запись молча.
        fun skip() {
            done(false, T.t("Starting without USB storage.", "Запуск без USB-накопителя.", "Запуск без USB-накопичувача."))
        }
        val items = drives.map { d -> d.displayName() + " · " + d.profile().ids + "\n" + d.deviceName }.toTypedArray()
        val title = if (writable) T.t("Choose a USB drive for writing. The VM can erase its data.",
            "Выберите USB-диск для записи. ВМ сможет стереть данные.", "Виберіть USB-диск для запису. ВМ зможе стерти дані.")
        else T.t("Choose a read-only USB drive", "Выберите USB-диск для чтения", "Виберіть USB-диск для читання")
        MaterialAlertDialogBuilder(act).setTitle(title)
            .setItems(items) { _, i -> select(drives[i]) }
            .setNegativeButton(R.string.cancel) { _, _ -> skip() }
            .setOnCancelListener { skip() }.show()
    }

    private fun attach(vmDir: String, d: UsbDevice, writable: Boolean, bootFirst: Boolean, done: (Boolean, String) -> Unit) {
        val c = try { usb?.openDevice(d) } catch (_: RuntimeException) { null }
        if (c == null) {
            done(false, T.t("Cannot open the USB flash drive ", "Не удалось открыть USB-флешку ", "Не вдалося відкрити USB-флешку ") + d.displayName())
            return
        }
        // INQUIRY и ожидание готовности флешки — до ~10 с: не в потоке интерфейса
        val key = NativeBridge.usbDiskBegin(vmDir)
        request = key
        Thread {
            val r = NativeBridge.usbDiskPrepare(key, c.fileDescriptor, writable, bootFirst)
            val present = try { usb?.deviceList?.get(d.deviceName)?.profile() == d.profile() }
                catch (_: RuntimeException) { false }
            act.runOnUiThread {
                if (request != key || act.isFinishing || act.isDestroyed) {
                    NativeBridge.usbDiskCancel(key)
                    c.close()
                } else if (present && r.startsWith("+")) {
                    connection = c
                    deviceName = d.deviceName
                    done(true, T.t("USB flash drive in the VM: ", "USB-флешка в машине: ", "USB-флешка в машині: ") + r.substring(1) +
                        if (writable) "" else T.t(" (read-only)", " (только чтение)", " (тільки читання)"))
                } else {
                    NativeBridge.usbDiskCancel(key)
                    request = 0
                    try { c.close() } catch (_: Exception) {}
                    done(false, if (present) T.t("USB flash drive: ", "USB-флешка: ", "USB-флешка: ") + r.removePrefix("-")
                        else T.t("USB drive disconnected.", "USB-диск отключён.", "USB-диск від’єднано."))
                }
            }
        }.start()
    }

    // после остановки машины (ядро уже отпустило свою копию дескриптора)
    fun close() {
        access?.cancel()
        if (request != 0L) NativeBridge.usbDiskCancel(request)
        request = 0L
        try { connection?.close() } catch (_: Exception) {}
        connection = null
        deviceName = null
    }
}
