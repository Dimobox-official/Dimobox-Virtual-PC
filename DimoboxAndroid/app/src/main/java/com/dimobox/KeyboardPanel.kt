package com.dimobox

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import java.util.Locale

// Имена клавиш ПК -> скан-коды набора 1 (| KeyMap.EXT — с префиксом E0). Общие для клавиатуры и своих кнопок.
object PcKeys {
    private const val E = KeyMap.EXT

    val all: List<Pair<String, Int>> = listOf(
        "Esc" to 0x01, "1" to 0x02, "2" to 0x03, "3" to 0x04, "4" to 0x05, "5" to 0x06, "6" to 0x07, "7" to 0x08, "8" to 0x09,
        "9" to 0x0A, "0" to 0x0B, "-" to 0x0C, "=" to 0x0D, "⌫" to 0x0E, "Tab" to 0x0F,
        "Q" to 0x10, "W" to 0x11, "E" to 0x12, "R" to 0x13, "T" to 0x14, "Y" to 0x15, "U" to 0x16, "I" to 0x17, "O" to 0x18, "P" to 0x19,
        "[" to 0x1A, "]" to 0x1B, "Enter" to 0x1C, "Ctrl" to 0x1D,
        "A" to 0x1E, "S" to 0x1F, "D" to 0x20, "F" to 0x21, "G" to 0x22, "H" to 0x23, "J" to 0x24, "K" to 0x25, "L" to 0x26,
        ";" to 0x27, "'" to 0x28, "`" to 0x29, "Shift" to 0x2A, "\\" to 0x2B,
        "Z" to 0x2C, "X" to 0x2D, "C" to 0x2E, "V" to 0x2F, "B" to 0x30, "N" to 0x31, "M" to 0x32, "," to 0x33, "." to 0x34, "/" to 0x35,
        "RShift" to 0x36, "Alt" to 0x38, "Space" to 0x39, "Caps" to 0x3A,
        "F1" to 0x3B, "F2" to 0x3C, "F3" to 0x3D, "F4" to 0x3E, "F5" to 0x3F, "F6" to 0x40, "F7" to 0x41, "F8" to 0x42, "F9" to 0x43,
        "F10" to 0x44, "F11" to 0x57, "F12" to 0x58,
        "Num7" to 0x47, "Num8" to 0x48, "Num9" to 0x49, "Num-" to 0x4A, "Num4" to 0x4B, "Num5" to 0x4C, "Num6" to 0x4D, "Num+" to 0x4E,
        "Num1" to 0x4F, "Num2" to 0x50, "Num3" to 0x51, "Num0" to 0x52, "Num." to 0x53, "Num*" to 0x37, "Num/" to (0x35 or E),
        "NumEnter" to (0x1C or E), "NumLock" to 0x45,
        "RCtrl" to (0x1D or E), "RAlt" to (0x38 or E), "Win" to (0x5B or E), "Menu" to (0x5D or E),
        "Ins" to (0x52 or E), "Del" to (0x53 or E), "Home" to (0x47 or E), "End" to (0x4F or E), "PgUp" to (0x49 or E), "PgDn" to (0x51 or E),
        "↑" to (0x48 or E), "↓" to (0x50 or E), "←" to (0x4B or E), "→" to (0x4D or E), "PrtSc" to (0x37 or E), "ScrLk" to 0x46,
    )

    private val byName = all.toMap()

    fun code(name: String): Int? = byName[name]

    // кнопки мыши в своих наборах
    const val MOUSE_LEFT = -1
    const val MOUSE_RIGHT = -2
    const val MOUSE_MIDDLE = -3

    // кнопка «☰» в своих наборах: спрятать / показать остальные кнопки
    const val TOGGLE = -10

    // колесо мыши (наборы Winlator)
    const val WHEEL_UP = -4
    const val WHEEL_DOWN = -5
}

// Полная клавиатура ПК поверх экрана (как у Vectras): страницы «ABC», «Fn/Nav», «Num»; Shift, Ctrl, Alt, Win — залипающие
@SuppressLint("ViewConstructor")
class KeyboardPanel(ctx: Context, private val input: InputView) : LinearLayout(ctx) {
    private val dp = ctx.resources.displayMetrics.density
    private var page = 0
    private val sticky = HashMap<Int, TextView>()

    // Язык выбирается независимо от Android; раскладку по скан-кодам применяет сама гостевая ОС.
    private val second = SecondLayout.selected(Global.keyboardLanguage(ctx), Locale.getDefault().language)
    private var secondOn = false

    // размер и режим (как у Gboard): масштаб клавиш, плавающая — ширина в долях экрана и место; сохраняется
    private val prefs = ctx.getSharedPreferences("keyboard", Context.MODE_PRIVATE)
    private var scale = prefs.getFloat("scale", 1f)
    private var floating = prefs.getBoolean("floating", false)
    private var widthFrac = prefs.getFloat("width", 0.62f)
    private var alphaLevel = prefs.getFloat("alpha", 1f)

    private val pages = listOf(
        listOf(
            listOf("Esc", "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12", "Del"),
            listOf("`", "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "=", "⌫"),
            listOf("Tab", "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "[", "]", "\\"),
            listOf("Caps", "A", "S", "D", "F", "G", "H", "J", "K", "L", ";", "'", "Enter"),
            listOf("Shift", "Z", "X", "C", "V", "B", "N", "M", ",", ".", "/", "↑", "RShift"),
            listOf("Ctrl", "Win", "Alt", "Lang", "Fn", "Space", "RAlt", "←", "↓", "→", "Hide"),
        ),
        listOf(
            listOf("Esc", "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12"),
            listOf("Ins", "Home", "PgUp", "PrtSc", "ScrLk", "Menu", "Num7", "Num8", "Num9", "Num-"),
            listOf("Del", "End", "PgDn", "CAD", "NumLock", "Num/", "Num4", "Num5", "Num6", "Num+"),
            listOf("Shift", "Tab", "↑", "Enter", "Num*", "Num1", "Num2", "Num3", "NumEnter"),
            listOf("Ctrl", "Win", "Alt", "ABC", "←", "↓", "→", "Num0", "Num.", "Hide"),
            listOf("Ins", "ScrLk", "PrtSc", "Menu", "Caps", "Space", "Esc", "Hide"),
        ),
    )

    init {
        orientation = VERTICAL
        setBackgroundColor(0xE60A0F1C.toInt())
        setPadding((4 * dp).toInt(), (2 * dp).toInt(), (4 * dp).toInt(), (6 * dp).toInt())
        alpha = alphaLevel
        build()
    }

    private fun save() {
        prefs.edit().putFloat("scale", scale).putBoolean("floating", floating).putFloat("width", widthFrac)
            .putFloat("alpha", alphaLevel).putFloat("x", translationX).putFloat("y", translationY).apply()
    }

    // плавающая — по ширине widthFrac и на сохранённом месте; закреплённая — во всю ширину внизу
    fun applyMode() {
        val lp = (layoutParams as? FrameLayout.LayoutParams) ?: return
        val parentW = (parent as? View)?.width ?: resources.displayMetrics.widthPixels
        if (floating) {
            lp.width = (parentW * widthFrac).toInt()
            lp.gravity = Gravity.TOP or Gravity.START
            translationX = prefs.getFloat("x", parentW * (1 - widthFrac) / 2)
            translationY = prefs.getFloat("y", resources.displayMetrics.heightPixels * 0.35f)
            background = GradientDrawable().apply { cornerRadius = 14 * dp; setColor(0xE60A0F1C.toInt()); setStroke((1 * dp).toInt(), 0x663D6FE0) }
        } else {
            lp.width = FrameLayout.LayoutParams.MATCH_PARENT
            lp.gravity = Gravity.BOTTOM
            translationX = 0f
            translationY = 0f
            setBackgroundColor(0xE60A0F1C.toInt())
        }
        layoutParams = lp
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        post { applyMode() }
    }

    // верхняя полоса: перетащить (плавающая), меньше, больше, прозрачность, плавающая/закреплённая, уже/шире
    @SuppressLint("ClickableViewAccessibility")
    private fun toolbar(): LinearLayout {
        val bar = LinearLayout(context).apply { orientation = HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
        fun tool(text: String, weight: Float = 1f, action: () -> Unit): TextView {
            val v = TextView(context).apply {
                this.text = text
                gravity = Gravity.CENTER
                setTextColor(0xFFB8C7E6.toInt())
                textSize = 13f
                background = background(false, true)
                setOnClickListener { action() }
            }
            bar.addView(v, LayoutParams(0, (26 * dp).toInt(), weight).apply { setMargins((2 * dp).toInt(), (1 * dp).toInt(), (2 * dp).toInt(), (2 * dp).toInt()) })
            return v
        }

        // ручка: тянуть плавающую клавиатуру
        val handle = tool("⠿", 2.5f) {}
        var downX = 0f; var downY = 0f; var startX = 0f; var startY = 0f
        handle.setOnTouchListener { _, e ->
            when (e.actionMasked) {
                MotionEvent.ACTION_DOWN -> { downX = e.rawX; downY = e.rawY; startX = translationX; startY = translationY }
                MotionEvent.ACTION_MOVE -> if (floating) {
                    val p = parent as? View
                    val maxX = ((p?.width ?: 0) - width).toFloat().coerceAtLeast(0f)
                    val maxY = ((p?.height ?: 0) - height).toFloat().coerceAtLeast(0f)
                    translationX = (startX + e.rawX - downX).coerceIn(0f, maxX)
                    translationY = (startY + e.rawY - downY).coerceIn(0f, maxY)
                }
                MotionEvent.ACTION_UP -> save()
            }
            true
        }
        tool("A−") { scale = (scale - 0.1f).coerceAtLeast(0.5f); save(); post { build() } }
        tool("A+") { scale = (scale + 0.1f).coerceAtMost(1.6f); save(); post { build() } }
        tool("◐") { alphaLevel = if (alphaLevel > 0.9f) 0.75f else if (alphaLevel > 0.6f) 0.5f else 1f; alpha = alphaLevel; save() }
        tool(if (floating) "▭" else "⧉") { floating = !floating; save(); applyMode(); post { build() } }
        if (floating) {
            tool("↔−") { widthFrac = (widthFrac - 0.08f).coerceAtLeast(0.35f); save(); applyMode() }
            tool("↔+") { widthFrac = (widthFrac + 0.08f).coerceAtMost(1f); save(); applyMode() }
        }
        return bar
    }

    private fun label(name: String) = when (name) {
        "Lang" -> if (secondOn) "EN" else (second["#"] ?: "2")
        "RShift" -> "Shift"
        "RAlt" -> "Alt"
        "CAD" -> "Ctrl+Alt+Del"
        "Hide" -> "▼"
        "Fn" -> "Fn"
        "ABC" -> "ABC"
        else -> if (secondOn && second.containsKey(name)) second[name]!! else name.removePrefix("Num").ifEmpty { name }.let { if (name.startsWith("Num") && name.length > 3) "⌗$it" else it }
    }

    private fun weight(name: String) = when (name) {
        "Space" -> 4.5f
        "Enter", "Shift", "RShift", "Caps", "Tab", "⌫", "CAD", "NumEnter" -> 1.6f
        "Ctrl", "Win", "Alt", "RAlt", "Fn", "ABC", "Hide", "Lang" -> 1.25f
        else -> 1f
    }

    private fun build() {
        val focusKey = findFocus()?.tag
        releaseSticky()
        removeAllViews()
        addView(toolbar())
        val gap = (2 * dp * scale.coerceAtMost(1f)).toInt().coerceAtLeast(1)
        for (row in pages[page]) {
            val line = LinearLayout(context).apply { orientation = HORIZONTAL }
            for (name in row) line.addView(key(name), LayoutParams(0, (40 * dp * scale).toInt(), weight(name)).apply {
                setMargins(gap, gap, gap, gap)
            })
            addView(line)
        }
        if (focusKey != null) {
            val name = if (focusKey == "Fn") "ABC" else if (focusKey == "ABC") "Fn" else focusKey
            findViewWithTag<View>(name)?.requestFocus()
        }
    }

    fun open() {
        visibility = View.VISIBLE
        bringToFront()
        if (context.onTelevision()) findViewWithTag<View>("Enter")?.requestFocus()
    }

    fun close() {
        releaseSticky()
        visibility = View.GONE
        input.requestFocus()
    }

    override fun onWindowFocusChanged(hasWindowFocus: Boolean) {
        super.onWindowFocusChanged(hasWindowFocus)
        if (!hasWindowFocus) releaseSticky()
    }

    private fun background(pressed: Boolean, modifier: Boolean) = GradientDrawable().apply {
        cornerRadius = 8 * dp
        setColor(if (pressed) context.attrColor(R.attr.dbAccent) else if (modifier) 0xFF243453.toInt() else 0xFF1B2538.toInt())
        setStroke((1 * dp).toInt(), 0x553A4D70)
    }

    @SuppressLint("ClickableViewAccessibility")
    private fun key(name: String): TextView {
        val modifierCodes = mapOf("Shift" to KeyMap.LSHIFT, "RShift" to 0x36, "Ctrl" to KeyMap.LCTRL, "Alt" to KeyMap.LALT, "Win" to KeyMap.LWIN)
        val isModifier = name in modifierCodes
        val view = TextView(context).apply {
            tag = name
            isFocusable = context.onTelevision()
            text = label(name)
            gravity = Gravity.CENTER
            setTextColor(Color.WHITE)
            textSize = (if (label(name).length > 4) 10f else 14f) * scale.coerceIn(0.7f, 1.3f)
            background = background(false, isModifier)
        }
        val modifierCode = modifierCodes[name]
        val regularCode = if (isModifier) null else PcKeys.code(name)
        fun press() {
            view.background = background(true, isModifier)
            when {
                name == "Fn" || name == "ABC" -> { page = 1 - page; post { build() } }
                name == "Hide" -> close()
                name == "Lang" -> {
                    releaseSticky()
                    secondOn = !secondOn
                    input.russianLayout = secondOn && second["#"] == "RU"
                    input.sendKey(KeyMap.LALT, true); input.sendKey(KeyMap.LSHIFT, true)
                    input.sendKey(KeyMap.LSHIFT, false); input.sendKey(KeyMap.LALT, false)
                    post { build() }
                }
                name == "CAD" -> {
                    releaseSticky()
                    val del = PcKeys.code("Del")!!
                    input.sendKey(KeyMap.LCTRL, true); input.sendKey(KeyMap.LALT, true)
                    input.sendKey(del, true); input.sendKey(del, false)
                    input.sendKey(KeyMap.LALT, false); input.sendKey(KeyMap.LCTRL, false)
                }
                modifierCode != null -> {
                    if (sticky.remove(modifierCode) != null) input.sendKey(modifierCode, false)
                    else { input.sendKey(modifierCode, true); sticky[modifierCode] = view }
                }
                regularCode != null -> input.sendKey(regularCode, true)
            }
        }
        fun release() {
            view.background = background(view.isFocused || modifierCode != null && sticky.containsKey(modifierCode), isModifier)
            if (regularCode != null) {
                input.sendKey(regularCode, false)
                releaseSticky()
            }
        }
        view.setOnFocusChangeListener { v, focused ->
            v.background = background(focused || modifierCode != null && sticky.containsKey(modifierCode), isModifier)
        }
        // Пульт ТВ и службы доступности вызывают click, касание сохраняет длительность нажатия.
        view.setOnClickListener { press(); release() }
        view.setOnTouchListener { v, e ->
            when (e.actionMasked) {
                MotionEvent.ACTION_DOWN -> { v.performHapticFeedback(android.view.HapticFeedbackConstants.KEYBOARD_TAP); press() }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> release()
            }
            true
        }
        return view
    }

    // залипшие модификаторы отпускаются после обычной клавиши
    private fun releaseSticky() {
        for ((code, v) in sticky) {
            input.sendKey(code, false)
            v.background = background(v.isFocused, true)
        }
        sticky.clear()
    }
}

// подписи второго языка на клавишах ПК (раскладки Windows); "#" — название на кнопке переключения
object SecondLayout {
    val languages = listOf("", "ru", "uk", "de", "fr", "es", "pt", "tr", "pl")
    fun selected(language: String, host: String) = forLanguage(language.ifEmpty { host }).ifEmpty { ru }

    private val ru = mapOf("#" to "RU", "`" to "Ё", "Q" to "Й", "W" to "Ц", "E" to "У", "R" to "К", "T" to "Е", "Y" to "Н", "U" to "Г",
        "I" to "Ш", "O" to "Щ", "P" to "З", "[" to "Х", "]" to "Ъ", "A" to "Ф", "S" to "Ы", "D" to "В", "F" to "А", "G" to "П",
        "H" to "Р", "J" to "О", "K" to "Л", "L" to "Д", ";" to "Ж", "'" to "Э", "Z" to "Я", "X" to "Ч", "C" to "С", "V" to "М",
        "B" to "И", "N" to "Т", "M" to "Ь", "," to "Б", "." to "Ю", "/" to ".")

    fun forLanguage(lang: String): Map<String, String> = when (lang) {
        "ru", "be", "kk" -> ru
        "uk" -> ru + mapOf("#" to "UA", "S" to "І", "]" to "Ї", "'" to "Є", "`" to "'")
        "de" -> mapOf("#" to "DE", "Y" to "Z", "Z" to "Y", "[" to "Ü", ";" to "Ö", "'" to "Ä", "-" to "ß", "]" to "+", "/" to "-")
        "fr" -> mapOf("#" to "FR", "Q" to "A", "A" to "Q", "W" to "Z", "Z" to "W", ";" to "M", "M" to ",", "," to ";", "." to ":",
            "/" to "!", "1" to "&", "2" to "é", "3" to "\"", "4" to "'", "5" to "(", "6" to "-", "7" to "è", "8" to "_", "9" to "ç", "0" to "à")
        "es" -> mapOf("#" to "ES", ";" to "Ñ", "'" to "´", "[" to "`", "]" to "+", "/" to "-")
        "pt" -> mapOf("#" to "PT", ";" to "Ç", "'" to "º", "[" to "+", "]" to "´", "/" to "-")
        "tr" -> mapOf("#" to "TR", "I" to "ı", ";" to "Ş", "'" to "İ", "[" to "Ğ", "]" to "Ü", "," to "Ö", "." to "Ç", "/" to ".")
        "pl" -> mapOf("#" to "PL", "[" to "ż", "]" to "ś", ";" to "ł", "'" to "ą", "\\" to "ó", "`" to "˛")
        else -> emptyMap()
    }
}
