package com.dimobox

import org.json.JSONArray
import org.json.JSONObject

// Чужие наборы экранных кнопок -> набор Dimobox (тот же JSON, что пишет ControlProfiles.save):
// Winlator (.icp: elements с bindings KEY_* / MOUSE_*, x/y — центр в долях экрана)
// и Input Bridge (.ibp: touchControlElements с кодами клавиш Windows, позиция в точках экрана refResolution).
// Размеры пересчитываются приблизительно — после импорта их можно подправить в редакторе.
object ForeignControls {
    // экран телефона в среднем 20:9: доля длинной стороны -> доля короткой
    private const val ASPECT = 2.2f

    private fun control(type: String, label: String, codes: List<Int>, x: Float, y: Float, size: Float, shape: String,
                        width: Float = 1.6f, color: Int = 0, toggle: Boolean = false) =
        JSONObject().put("type", type).put("label", label).put("codes", JSONArray(codes))
            .put("x", x.coerceIn(0.02f, 0.98f).toDouble()).put("y", y.coerceIn(0.02f, 0.98f).toDouble())
            .put("size", size.coerceIn(0.03f, 0.4f).toDouble()).put("shape", shape).put("width", width.toDouble())
            .put("color", color).put("toggle", toggle)

    // ---- Winlator ----

    private fun winlatorKey(binding: String): Int? = when (binding) {
        "NONE", "" -> null
        "MOUSE_LEFT_BUTTON" -> PcKeys.MOUSE_LEFT
        "MOUSE_RIGHT_BUTTON" -> PcKeys.MOUSE_RIGHT
        "MOUSE_MIDDLE_BUTTON" -> PcKeys.MOUSE_MIDDLE
        "MOUSE_SCROLL_UP" -> PcKeys.WHEEL_UP
        "MOUSE_SCROLL_DOWN" -> PcKeys.WHEEL_DOWN
        else -> {
            val k = binding.removePrefix("KEY_")
            val name = when (k) {
                "SPACE" -> "Space"; "ENTER" -> "Enter"; "ESC" -> "Esc"; "TAB" -> "Tab"; "BKSP", "BACKSPACE" -> "⌫"
                "DEL", "DELETE" -> "Del"; "INSERT", "INS" -> "Ins"; "HOME" -> "Home"; "END" -> "End"
                "PG_UP", "PAGE_UP" -> "PgUp"; "PG_DOWN", "PAGE_DOWN" -> "PgDn"
                "UP" -> "↑"; "DOWN" -> "↓"; "LEFT" -> "←"; "RIGHT" -> "→"
                "SHIFT_L", "SHIFT" -> "Shift"; "SHIFT_R" -> "RShift"; "CTRL_L", "CTRL" -> "Ctrl"; "CTRL_R" -> "RCtrl"
                "ALT_L", "ALT" -> "Alt"; "ALT_R" -> "RAlt"; "CAPS_LOCK" -> "Caps"; "SUPER", "WIN", "META" -> "Win"
                "MINUS" -> "-"; "EQUAL", "EQUALS" -> "="; "BRACKET_LEFT" -> "["; "BRACKET_RIGHT" -> "]"; "BACKSLASH" -> "\\"
                "SEMICOLON" -> ";"; "APOSTROPHE" -> "'"; "GRAVE" -> "`"; "COMMA" -> ","; "PERIOD" -> "."; "SLASH" -> "/"
                "KP_ADD" -> "Num+"; "KP_SUBTRACT" -> "Num-"; "KP_MULTIPLY" -> "Num*"; "KP_DIVIDE" -> "Num/"
                "KP_DEL", "KP_DECIMAL" -> "Num."; "KP_ENTER" -> "NumEnter"; "NUM_LOCK" -> "NumLock"
                "PRTSCN", "PRINT" -> "PrtSc"; "SCROLL_LOCK" -> "ScrLk"
                else -> when {
                    k.startsWith("KP_") -> "Num" + k.removePrefix("KP_")
                    else -> k
                }
            }
            PcKeys.code(name)
        }
    }

    private fun label(codes: List<Int>): String = codes.joinToString("+") { code ->
        when (code) {
            PcKeys.MOUSE_LEFT -> T.t("LMB", "ЛКМ", "ЛКМ"); PcKeys.MOUSE_RIGHT -> T.t("RMB", "ПКМ", "ПКМ"); PcKeys.MOUSE_MIDDLE -> T.t("MMB", "СКМ", "СКМ")
            PcKeys.WHEEL_UP -> "▲"; PcKeys.WHEEL_DOWN -> "▼"
            else -> PcKeys.all.firstOrNull { it.second == code }?.first ?: "?"
        }
    }

    fun fromWinlator(src: JSONObject): JSONObject {
        val out = JSONArray()
        val elements = src.getJSONArray("elements")
        for (i in 0 until elements.length()) {
            val e = elements.getJSONObject(i)
            val b = e.optJSONArray("bindings") ?: JSONArray()
            val keys = List(b.length()) { winlatorKey(b.optString(it)) }
            val scale = e.optDouble("scale", 1.0).toFloat()
            val x = e.optDouble("x", 0.5).toFloat()
            val y = e.optDouble("y", 0.5).toFloat()
            val text = e.optString("text", "")
            val shape = when (e.optString("shape")) { "CIRCLE" -> "circle"; "RECT", "SQUARE" -> "rect"; else -> "rounded" }
            when (e.optString("type")) {
                "STICK", "D_PAD" -> {
                    // Winlator: вверх, вправо, вниз, влево -> Dimobox: вверх, вниз, влево, вправо
                    val up = keys.getOrNull(0); val right = keys.getOrNull(1); val down = keys.getOrNull(2); val left = keys.getOrNull(3)
                    if (up != null && down != null && left != null && right != null) {
                        out.put(control("stick", text.ifEmpty { label(listOf(up, left, down, right)).replace("+", "") }, listOf(up, down, left, right),
                            x, y, 0.11f * scale * ASPECT / 1.6f, "circle"))
                    }
                }
                "BUTTON" -> {
                    val codes = keys.filterNotNull()
                    if (codes.isEmpty()) continue
                    val square = shape == "rect" && e.optString("shape") == "SQUARE"
                    // Winlator: сторона кнопки ~5 % длинной стороны экрана на единицу масштаба (соседние кнопки
                    // в профилях стоят вплотную через 0,05 ширины); круг — диаметр, прямоугольник — высота
                    val side = 0.05f * scale * ASPECT
                    out.put(control("key", text.ifEmpty { label(codes) }, codes, x, y, if (shape == "circle") side / 1.6f else side / 1.2f, shape,
                        width = if (shape == "circle" || square) 1.2f else 1.9f, toggle = e.optBoolean("toggleSwitch", false)))
                }
                // RANGE_BUTTON, TRACKPAD — у Dimobox тачпад под кнопками и так работает
            }
        }
        return JSONObject().put("name", src.optString("name", "Winlator")).put("controls", out)
    }

    // ---- Input Bridge ----

    // виртуальные коды клавиш Windows (и свои 75xx у Input Bridge) -> имена клавиш Dimobox
    private fun vkName(vk: Int): String? = when (vk) {
        in 65..90 -> vk.toChar().toString()
        in 48..57 -> vk.toChar().toString()
        in 96..105 -> "Num${vk - 96}"
        in 112..123 -> "F${vk - 111}"
        8 -> "⌫"; 9 -> "Tab"; 13 -> "Enter"; 27 -> "Esc"; 32 -> "Space"; 20 -> "Caps"
        16, 160, 7502 -> "Shift"; 161, 7503 -> "RShift"; 17, 162, 7500 -> "Ctrl"; 163, 7501 -> "RCtrl"
        18, 164, 7506 -> "Alt"; 165, 7507 -> "RAlt"; 91, 7504 -> "Win"; 93 -> "Menu"
        33 -> "PgUp"; 34 -> "PgDn"; 35 -> "End"; 36 -> "Home"; 45 -> "Ins"; 46 -> "Del"
        37, 7510 -> "←"; 38, 7508 -> "↑"; 39, 7511 -> "→"; 40, 7509 -> "↓"
        44 -> "PrtSc"; 144 -> "NumLock"; 145 -> "ScrLk"
        106 -> "Num*"; 107 -> "Num+"; 109 -> "Num-"; 110 -> "Num."; 111 -> "Num/"
        186 -> ";"; 187 -> "="; 188 -> ","; 189 -> "-"; 190 -> "."; 191 -> "/"; 192 -> "`"
        219 -> "["; 220 -> "\\"; 221 -> "]"; 222 -> "'"
        else -> null
    }

    private fun vk(vk: Int): Int? = vkName(vk)?.let { PcKeys.code(it) }

    fun fromInputBridge(src: JSONObject): JSONObject {
        val out = JSONArray()
        val ref = src.optJSONObject("refResolution")
        val rw = (ref?.optDouble("x", 2400.0) ?: 2400.0).toFloat()
        val rh = (ref?.optDouble("y", 1080.0) ?: 1080.0).toFloat()
        val short = minOf(rw, rh)
        val elements = src.getJSONArray("touchControlElements")
        for (i in 0 until elements.length()) {
            val e = elements.getJSONObject(i)
            val pos = e.optJSONObject("position")
            val px = (pos?.optDouble("x", 0.0) ?: 0.0).toFloat()
            val py = (pos?.optDouble("y", 0.0) ?: 0.0).toFloat()
            // сторона кнопки в точках: 125 при масштабе 100 %
            val side = 125f * e.optDouble("scale", 100.0).toFloat() / 100f
            val cx = (px + side / 2) / rw
            val cy = (py + side / 2) / rh
            val text = if (e.isNull("customText")) "" else e.optString("customText", "")
            val fill = e.optJSONObject("shapeFineTuneData")?.let { if (it.optBoolean("enableFill")) it.optJSONObject("fillColor")?.optInt("color") ?: 0 else 0 } ?: 0
            val shape = when (e.optInt("buttonShape")) { 0 -> "circle"; 1 -> "rect"; else -> "rounded" }
            val width = when (e.optInt("buttonShape")) { 0 -> 1.2f; 2 -> 2.0f; else -> 1.2f }

            when (e.optInt("type")) {
                // крестовина / джойстик: вверх, вниз, влево, вправо
                3 -> {
                    val codes = listOf("codeUp", "codeDown", "codeLeft", "codeRight").map { vk(e.optInt(it)) }
                    if (codes.all { it != null }) {
                        val name = listOf(e.optInt("codeUp"), e.optInt("codeLeft"), e.optInt("codeDown"), e.optInt("codeRight")).joinToString("") { vkName(it) ?: "" }
                        out.put(control("stick", text.ifEmpty { name }, codes.map { it!! }, cx, cy, side / (1.6f * short), "circle"))
                    }
                }
                1 -> {
                    // кнопка мыши (у кнопки нет клавиши); режим «мышь» — область тачпада, у Dimobox он и так есть
                    if (e.optBoolean("useMouseMode")) continue
                    val key = e.optInt("windowsKeyCode", -1)
                    val codes = mutableListOf<Int>()
                    if (key >= 0) vk(key)?.let { codes += it }
                    else codes += when (e.optInt("mouseCode")) { 1 -> PcKeys.MOUSE_RIGHT; 2 -> PcKeys.MOUSE_MIDDLE; else -> PcKeys.MOUSE_LEFT }
                    val combo = e.optJSONArray("combinationCodes")
                    if (combo != null) for (k in 0 until combo.length()) vk(combo.optInt(k))?.let { if (it !in codes) codes += it }
                    if (codes.isEmpty()) continue
                    // высота клавиши = сторона: size = side / (1,2 * короткая сторона); круг: диаметр = сторона
                    val size = if (shape == "circle") side / (1.6f * short) else side / (1.2f * short)
                    out.put(control("key", text.ifEmpty { label(codes) }, codes, cx, cy, size, shape, width = width, color = fill))
                }
                // прочие элементы (панели, текстовые метки) не переносятся
            }
        }
        return JSONObject().put("name", src.optString("name", "Input Bridge")).put("controls", out)
    }
}
