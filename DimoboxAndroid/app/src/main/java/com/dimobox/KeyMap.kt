package com.dimobox

import android.view.KeyEvent

// Клавиши Android -> скан-коды набора 1 (PC/AT). Значение: код | 0x100 — нужен префикс E0
object KeyMap {
    const val EXT = 0x100

    const val LSHIFT = 0x2A
    const val LCTRL = 0x1D
    const val LALT = 0x38
    const val LWIN = 0x5B or EXT

    private val keys = HashMap<Int, Int>().apply {
        val letters = intArrayOf(0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
            0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C)
        for (i in 0 until 26) put(KeyEvent.KEYCODE_A + i, letters[i])
        put(KeyEvent.KEYCODE_0, 0x0B)
        for (i in 1..9) put(KeyEvent.KEYCODE_0 + i, 0x01 + i)
        for (i in 0 until 10) put(KeyEvent.KEYCODE_F1 + i, 0x3B + i)
        put(KeyEvent.KEYCODE_F11, 0x57); put(KeyEvent.KEYCODE_F12, 0x58)
        put(KeyEvent.KEYCODE_ENTER, 0x1C); put(KeyEvent.KEYCODE_ESCAPE, 0x01)
        put(KeyEvent.KEYCODE_DPAD_CENTER, 0x1C)
        put(KeyEvent.KEYCODE_DEL, 0x0E); put(KeyEvent.KEYCODE_TAB, 0x0F); put(KeyEvent.KEYCODE_SPACE, 0x39)
        put(KeyEvent.KEYCODE_MINUS, 0x0C); put(KeyEvent.KEYCODE_EQUALS, 0x0D)
        put(KeyEvent.KEYCODE_LEFT_BRACKET, 0x1A); put(KeyEvent.KEYCODE_RIGHT_BRACKET, 0x1B)
        put(KeyEvent.KEYCODE_BACKSLASH, 0x2B); put(KeyEvent.KEYCODE_SEMICOLON, 0x27)
        put(KeyEvent.KEYCODE_APOSTROPHE, 0x28); put(KeyEvent.KEYCODE_GRAVE, 0x29)
        put(KeyEvent.KEYCODE_COMMA, 0x33); put(KeyEvent.KEYCODE_PERIOD, 0x34); put(KeyEvent.KEYCODE_SLASH, 0x35)
        put(KeyEvent.KEYCODE_CAPS_LOCK, 0x3A); put(KeyEvent.KEYCODE_SCROLL_LOCK, 0x46); put(KeyEvent.KEYCODE_NUM_LOCK, 0x45)
        put(KeyEvent.KEYCODE_SHIFT_LEFT, 0x2A); put(KeyEvent.KEYCODE_SHIFT_RIGHT, 0x36)
        put(KeyEvent.KEYCODE_CTRL_LEFT, 0x1D); put(KeyEvent.KEYCODE_CTRL_RIGHT, 0x1D or EXT)
        put(KeyEvent.KEYCODE_ALT_LEFT, 0x38); put(KeyEvent.KEYCODE_ALT_RIGHT, 0x38 or EXT)
        put(KeyEvent.KEYCODE_META_LEFT, 0x5B or EXT); put(KeyEvent.KEYCODE_META_RIGHT, 0x5C or EXT)
        put(KeyEvent.KEYCODE_MENU, 0x5D or EXT)
        // клавиша Win на части клавиатур приходит как «Поиск» или «Все приложения»
        put(KeyEvent.KEYCODE_SEARCH, 0x5B or EXT); put(284 /* KEYCODE_ALL_APPS */, 0x5B or EXT)
        put(KeyEvent.KEYCODE_BREAK, 0x46 or EXT)    // Ctrl+Break
        put(KeyEvent.KEYCODE_NUMPAD_EQUALS, 0x0D); put(KeyEvent.KEYCODE_NUMPAD_COMMA, 0x53)
        put(KeyEvent.KEYCODE_ZENKAKU_HANKAKU, 0x29)
        put(KeyEvent.KEYCODE_INSERT, 0x52 or EXT); put(KeyEvent.KEYCODE_FORWARD_DEL, 0x53 or EXT)
        put(KeyEvent.KEYCODE_MOVE_HOME, 0x47 or EXT); put(KeyEvent.KEYCODE_MOVE_END, 0x4F or EXT)
        put(KeyEvent.KEYCODE_PAGE_UP, 0x49 or EXT); put(KeyEvent.KEYCODE_PAGE_DOWN, 0x51 or EXT)
        put(KeyEvent.KEYCODE_DPAD_UP, 0x48 or EXT); put(KeyEvent.KEYCODE_DPAD_DOWN, 0x50 or EXT)
        put(KeyEvent.KEYCODE_DPAD_LEFT, 0x4B or EXT); put(KeyEvent.KEYCODE_DPAD_RIGHT, 0x4D or EXT)
        put(KeyEvent.KEYCODE_SYSRQ, 0x37 or EXT)
        put(KeyEvent.KEYCODE_NUMPAD_ENTER, 0x1C or EXT); put(KeyEvent.KEYCODE_NUMPAD_DIVIDE, 0x35 or EXT)
        put(KeyEvent.KEYCODE_NUMPAD_MULTIPLY, 0x37); put(KeyEvent.KEYCODE_NUMPAD_SUBTRACT, 0x4A)
        put(KeyEvent.KEYCODE_NUMPAD_ADD, 0x4E); put(KeyEvent.KEYCODE_NUMPAD_DOT, 0x53)
        val pad = intArrayOf(0x52, 0x4F, 0x50, 0x51, 0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49)
        for (i in 0 until 10) put(KeyEvent.KEYCODE_NUMPAD_0 + i, pad[i])
    }

    fun fromKeyCode(code: Int): Int? = keys[code]

    // символ экранной клавиатуры -> (скан-код, нужен Shift); кириллица — по раскладке ЙЦУКЕН на тех же клавишах
    private const val US = "`1234567890-=qwertyuiop[]\\asdfghjkl;'zxcvbnm,./"
    private const val US_SHIFT = "~!@#\$%^&*()_+QWERTYUIOP{}|ASDFGHJKL:\"ZXCVBNM<>?"
    private const val RU = "ё1234567890-=йцукенгшщзхъ\\фывапролджэячсмитьбю."
    private const val RU_SHIFT = "Ё!\"№;%:?*()_+ЙЦУКЕНГШЩЗХЪ/ФЫВАПРОЛДЖЭЯЧСМИТЬБЮ,"
    private val usCodes = intArrayOf(0x29, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x2B,
        0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
        0x2C, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35)

    fun fromChar(c: Char, russianLayout: Boolean = false): Pair<Int, Boolean>? {
        when (c) {
            ' ' -> return 0x39 to false
            '\n' -> return 0x1C to false
            '\t' -> return 0x0F to false
        }
        // Точка и запятая в ЙЦУКЕН находятся на «/». Та же проблема у многих символов Shift.
        fun lookup(table: String, shift: Boolean): Pair<Int, Boolean>? =
            usCodes.getOrNull(table.indexOf(c))?.let { it to shift }
        return if (russianLayout) lookup(RU, false) ?: lookup(RU_SHIFT, true) ?: lookup(US, false) ?: lookup(US_SHIFT, true)
        else lookup(US, false) ?: lookup(US_SHIFT, true) ?: lookup(RU, false) ?: lookup(RU_SHIFT, true)
    }

    fun bytes(code: Int, down: Boolean): ByteArray {
        val c = (code and 0xFF) or (if (down) 0 else 0x80)
        return if (code and EXT != 0) byteArrayOf(0xE0.toByte(), c.toByte()) else byteArrayOf(c.toByte())
    }
}
