package com.dimobox

import android.view.Surface

// Мост к ядру эмулятора (libdimobox.so, AndroidMain.cpp)
object NativeBridge {
    init {
        System.loadLibrary("dimobox")
    }

    @JvmStatic external fun init(dataDir: String, langId: Int, dns: String)

    // null — запущено, иначе текст ошибки
    @JvmStatic external fun start(vmDir: String, cd: String?, floppy: String?, hdd: String?): String?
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
    @JvmStatic external fun status(): String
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
}
