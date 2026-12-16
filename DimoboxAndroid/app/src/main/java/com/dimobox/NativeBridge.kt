package com.dimobox

import android.view.Surface

// Мост к ядру эмулятора (libdimobox.so, AndroidMain.cpp)
object NativeBridge {
    init {
        System.loadLibrary("dimobox")
    }

    @JvmStatic external fun init(dataDir: String, langId: Int, dns: String)

    // null — запущено, иначе текст ошибки
    @JvmStatic external fun start(vmDir: String, cd: String?, floppy: String?, hdd: String?, scsi: Array<String>, restore: String?, usbTicket: Long): String?
    @JvmStatic external fun needsLegacyAudio(): Boolean
    @JvmStatic external fun fillLegacyAudio(pcm: ShortArray): Boolean
    @JvmStatic external fun stop()
    @JvmStatic external fun isRunning(): Boolean
    @JvmStatic external fun setSurface(surface: Surface?)

    // скан-коды набора 1
    @JvmStatic external fun keys(codes: ByteArray)

    // dy > 0 — вниз, wheel > 0 — вверх, buttons: 1 левая, 2 правая, 4 средняя
    @JvmStatic external fun mouse(dx: Int, dy: Int, wheel: Int, buttons: Int)

    // 1 пауза, 2 сброс, 3 кнопка питания ACPI, 4 звук вкл/выкл
    @JvmStatic external fun command(cmd: Int)
    @JvmStatic external fun changeMedia(floppy: String?, cd: String?)
    // проброс USB: fd от UsbManager.openDevice -> номер устройства (>0), -1 нет USB/портов, -2 не открылось
    @JvmStatic external fun usbAttach(fd: Int, name: String): Int
    @JvmStatic external fun usbDetach(id: Int)
    @JvmStatic external fun usbEnabled(): Boolean
    // USB-флешка как диск машины: открыть до start() (не в потоке интерфейса); "+название · МБ" или "-ошибка"
    @JvmStatic external fun usbDiskBegin(vmDir: String): Long
    @JvmStatic external fun usbDiskPrepare(ticket: Long, fd: Int, writable: Boolean, bootFirst: Boolean): String
    @JvmStatic external fun usbDiskCancel(ticket: Long)
    // сенсорный экран и датчик наклона (USB HID): палец id, x/y 0..32767 по кадру гостя; ускорение в g (оси экрана гостя)
    @JvmStatic external fun touch(id: Int, x: Int, y: Int, down: Boolean)
    @JvmStatic external fun accel(x: Float, y: Float, z: Float)
    // 0 — гость не опрашивает экран, 1 — мультитач, 2 — как абсолютная мышь
    @JvmStatic external fun touchState(): Int
    @JvmStatic external fun touchEnabled(): Boolean
    // включить/выключить на ходу: false — нет USB-контроллера или свободного порта
    @JvmStatic external fun setTouch(on: Boolean): Boolean
    @JvmStatic external fun downloadProgress(done: Long, total: Long): Boolean
    @JvmStatic external fun coreFilePicked(path: String, name: String, error: String)
    @JvmStatic external fun status(): String
    // Текущие ширина и высота, затем предельные ширина и высота из PcFrontend.h.
    @JvmStatic external fun frameSize(): IntArray
    @JvmStatic external fun createDisk(path: String, mb: Int, format: String): Boolean
    @JvmStatic external fun hasJit(): Boolean

    // энергосбережение: доля времени работы процессора гостя, 25..100 (100 — без ограничения)
    @JvmStatic external fun setSpeedLimit(percent: Int)
    @JvmStatic external fun setDesiredSize(w: Int, h: Int)
    @JvmStatic external fun attachShared(folder: String): Boolean

    // оболочка Dimobox Core ждёт ввода текста (адрес браузера, поле, Блокнот, Консоль)
    @JvmStatic external fun wantsText(): Boolean

    // снимок состояния: 1 — сохранить, 2 — восстановить; пустая строка — успех
    @JvmStatic external fun snapshot(cmd: Int, dir: String): String
    @JvmStatic external fun screenshot(path: String): Boolean

    // вывод: OpenGL ES (true) или CPU; smooth — сглаживание при масштабе
    @JvmStatic external fun setRender(gl: Boolean, smooth: Boolean)
    @JvmStatic external fun setCrt(enabled: Boolean)
    @JvmStatic external fun serialLog(): String
}
