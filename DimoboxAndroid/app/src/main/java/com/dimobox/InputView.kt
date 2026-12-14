package com.dimobox

import android.content.Context
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.VibrationEffect
import android.os.Vibrator
import android.text.InputType
import android.util.AttributeSet
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import kotlin.math.abs
import kotlin.math.hypot

// Поверх экрана ВМ: тачпад (относительная мышь), физическая мышь (с захватом), экранная клавиатура
class InputView @JvmOverloads constructor(ctx: Context, attrs: AttributeSet? = null) : View(ctx, attrs) {

    // множитель скорости: точки гостя на точку экрана
    var scale = 1f

    // настройки управления: скорость мыши, щелчок тапом, кнопки громкости как кнопки мыши, геймпад как клавиши
    var speed = 1f
    var tapClick = true
    var volumeMouse = false
    var gamepad = true

    // модификаторы, зажатые на панели клавиш (отпускаются после следующей клавиши)
    var stickyRelease: (() -> Unit)? = null

    private val handler = Handler(Looper.getMainLooper())
    private var lastX = 0f
    private var lastY = 0f
    private var downX = 0f
    private var downY = 0f
    private var downTime = 0L
    private var moved = false
    private var multi = false
    private var dragging = false
    private var restX = 0f
    private var restY = 0f
    private var wheelRest = 0f
    private var buttons = 0
    private var lastHoverX = Float.NaN
    private var lastHoverY = Float.NaN

    private val longPress = Runnable {
        if (!moved && !multi) {
            dragging = true
            buttons = 1
            NativeBridge.mouse(0, 0, 0, buttons)
            vibrate()
        }
    }

    init {
        isFocusable = true
        isFocusableInTouchMode = true
    }

    private fun vibrate() {
        val v = context.getSystemService(Vibrator::class.java) ?: return
        if (Build.VERSION.SDK_INT >= 26) v.vibrate(VibrationEffect.createOneShot(18, 120))
    }

    private fun move(dxPx: Float, dyPx: Float) {
        // ускорение: быстрые движения пальцем — дальше
        val fingerSpeed = hypot(dxPx, dyPx)
        val accel = 1f + (fingerSpeed / 40f).coerceAtMost(1.5f)
        restX += dxPx * scale * this.speed * accel
        restY += dyPx * scale * this.speed * accel
        val ix = restX.toInt()
        val iy = restY.toInt()
        if (ix != 0 || iy != 0) {
            restX -= ix
            restY -= iy
            NativeBridge.mouse(ix, iy, 0, buttons)
        }
    }

    private fun click(b: Int) {
        NativeBridge.mouse(0, 0, 0, b)
        NativeBridge.mouse(0, 0, 0, 0)
    }

    override fun onTouchEvent(e: MotionEvent): Boolean {
        if (e.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE) return onMouse(e)

        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                lastX = e.x; lastY = e.y; downX = e.x; downY = e.y
                downTime = e.eventTime
                moved = false; multi = false; dragging = false
                handler.postDelayed(longPress, 420)
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                multi = true
                handler.removeCallbacks(longPress)
                lastY = (e.getY(0) + e.getY(1)) / 2
            }
            MotionEvent.ACTION_MOVE -> {
                if (multi && e.pointerCount >= 2) {
                    val y = (e.getY(0) + e.getY(1)) / 2
                    wheelRest += y - lastY
                    lastY = y
                    while (abs(wheelRest) >= 48f) {
                        NativeBridge.mouse(0, 0, if (wheelRest > 0) 1 else -1, buttons)
                        wheelRest -= if (wheelRest > 0) 48f else -48f
                        moved = true
                    }
                } else if (!multi) {
                    if (hypot(e.x - downX, e.y - downY) > 12f) {
                        moved = true
                        handler.removeCallbacks(longPress)
                    }
                    move(e.x - lastX, e.y - lastY)
                    lastX = e.x; lastY = e.y
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                handler.removeCallbacks(longPress)
                val quick = e.eventTime - downTime < 260
                when {
                    dragging -> { buttons = 0; NativeBridge.mouse(0, 0, 0, 0) }
                    multi && !moved -> click(2)
                    !moved && quick && tapClick -> click(1)
                }
                dragging = false
            }
        }
        return true
    }

    private fun mouseButtons(e: MotionEvent): Int {
        val s = e.buttonState
        return (if (s and MotionEvent.BUTTON_PRIMARY != 0) 1 else 0) or
            (if (s and MotionEvent.BUTTON_SECONDARY != 0) 2 else 0) or
            (if (s and MotionEvent.BUTTON_TERTIARY != 0) 4 else 0)
    }

    // физическая мышь без захвата: движение по разнице координат
    private fun onMouse(e: MotionEvent): Boolean {
        if (Build.VERSION.SDK_INT >= 26 && e.actionMasked == MotionEvent.ACTION_DOWN && !hasPointerCapture()) {
            requestPointerCapture()
        }
        val b = mouseButtons(e)
        if (!lastHoverX.isNaN()) {
            val dx = ((e.x - lastHoverX) * scale).toInt()
            val dy = ((e.y - lastHoverY) * scale).toInt()
            NativeBridge.mouse(dx, dy, 0, b)
        } else {
            NativeBridge.mouse(0, 0, 0, b)
        }
        lastHoverX = e.x; lastHoverY = e.y
        return true
    }

    override fun onGenericMotionEvent(e: MotionEvent): Boolean {
        if (e.isFromSource(InputDevice.SOURCE_MOUSE)) {
            when (e.actionMasked) {
                MotionEvent.ACTION_SCROLL -> {
                    NativeBridge.mouse(0, 0, if (e.getAxisValue(MotionEvent.AXIS_VSCROLL) > 0) 1 else -1, mouseButtons(e))
                    return true
                }
                MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.ACTION_BUTTON_RELEASE -> return onMouse(e)
            }
        }
        return super.onGenericMotionEvent(e)
    }

    // захваченная мышь: относительные смещения
    override fun onCapturedPointerEvent(e: MotionEvent): Boolean {
        val b = mouseButtons(e)
        when (e.actionMasked) {
            MotionEvent.ACTION_SCROLL ->
                NativeBridge.mouse(0, 0, if (e.getAxisValue(MotionEvent.AXIS_VSCROLL) > 0) 1 else -1, b)
            else -> {
                var dx = 0f
                var dy = 0f
                for (h in 0 until e.historySize) { dx += e.getHistoricalX(h); dy += e.getHistoricalY(h) }
                dx += e.x; dy += e.y
                NativeBridge.mouse(dx.toInt(), dy.toInt(), 0, b)
            }
        }
        return true
    }

    // ---- клавиатура ----

    fun sendKey(code: Int, down: Boolean) = NativeBridge.keys(KeyMap.bytes(code, down))

    // кнопка мыши со своих экранных кнопок: 1 левая, 2 правая, 4 средняя
    fun mouseButton(bit: Int, down: Boolean) {
        buttons = if (down) buttons or bit else buttons and bit.inv()
        NativeBridge.mouse(0, 0, 0, buttons)
    }

    // колесо мыши со своих кнопок: > 0 — вверх
    fun wheel(steps: Int) = NativeBridge.mouse(0, 0, steps, buttons)

    fun tapKey(code: Int, shift: Boolean = false) {
        if (shift) sendKey(KeyMap.LSHIFT, true)
        sendKey(code, true)
        sendKey(code, false)
        if (shift) sendKey(KeyMap.LSHIFT, false)
        stickyRelease?.invoke()
    }

    fun typeText(text: CharSequence) {
        for (c in text) KeyMap.fromChar(c)?.let { tapKey(it.first, it.second) }
    }

    // геймпад -> клавиши ПК; плечевые кнопки — кнопки мыши
    private fun padKey(keyCode: Int): Int? = if (!gamepad) null else when (keyCode) {
        KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_START -> 0x1C
        KeyEvent.KEYCODE_BUTTON_B, KeyEvent.KEYCODE_BUTTON_SELECT -> 0x01
        KeyEvent.KEYCODE_BUTTON_X -> 0x39
        KeyEvent.KEYCODE_BUTTON_Y -> 0x0F
        else -> null
    }

    private fun mouseButtonKey(keyCode: Int): Int = when {
        volumeMouse && keyCode == KeyEvent.KEYCODE_VOLUME_DOWN -> 1
        volumeMouse && keyCode == KeyEvent.KEYCODE_VOLUME_UP -> 2
        gamepad && keyCode == KeyEvent.KEYCODE_BUTTON_L1 -> 1
        gamepad && keyCode == KeyEvent.KEYCODE_BUTTON_R1 -> 2
        else -> 0
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        mouseButtonKey(keyCode).let { if (it != 0) { if (event.repeatCount == 0) { buttons = buttons or it; NativeBridge.mouse(0, 0, 0, buttons) }; return true } }
        padKey(keyCode)?.let { sendKey(it, true); return true }
        if (keyCode == KeyEvent.KEYCODE_BACK && event.source and InputDevice.SOURCE_MOUSE == InputDevice.SOURCE_MOUSE) {
            NativeBridge.mouse(0, 0, 0, 2); return true
        }
        val code = KeyMap.fromKeyCode(keyCode) ?: return super.onKeyDown(keyCode, event)
        sendKey(code, true)
        return true
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        mouseButtonKey(keyCode).let { if (it != 0) { buttons = buttons and it.inv(); NativeBridge.mouse(0, 0, 0, buttons); return true } }
        padKey(keyCode)?.let { sendKey(it, false); return true }
        if (keyCode == KeyEvent.KEYCODE_BACK && event.source and InputDevice.SOURCE_MOUSE == InputDevice.SOURCE_MOUSE) {
            NativeBridge.mouse(0, 0, 0, 0); return true
        }
        val code = KeyMap.fromKeyCode(keyCode) ?: return super.onKeyUp(keyCode, event)
        sendKey(code, false)
        if (KeyMap.fromKeyCode(keyCode) !in listOf(KeyMap.LSHIFT, KeyMap.LCTRL, KeyMap.LALT)) stickyRelease?.invoke()
        return true
    }

    override fun onCheckIsTextEditor() = true

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD or
            InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_FLAG_NO_FULLSCREEN or EditorInfo.IME_ACTION_NONE
        return object : BaseInputConnection(this, false) {
            override fun commitText(text: CharSequence, newCursorPosition: Int): Boolean {
                typeText(text); return true
            }

            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
                repeat(beforeLength.coerceAtLeast(1)) { tapKey(0x0E) }
                return true
            }

            override fun sendKeyEvent(event: KeyEvent): Boolean {
                val code = KeyMap.fromKeyCode(event.keyCode) ?: return true
                when (event.action) {
                    KeyEvent.ACTION_DOWN -> sendKey(code, true)
                    KeyEvent.ACTION_UP -> { sendKey(code, false); stickyRelease?.invoke() }
                }
                return true
            }
        }
    }
}
