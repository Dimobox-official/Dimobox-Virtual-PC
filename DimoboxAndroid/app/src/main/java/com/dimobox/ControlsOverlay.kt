package com.dimobox

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.graphics.RectF
import android.media.AudioAttributes
import android.media.SoundPool
import android.util.Base64
import android.view.MotionEvent
import android.view.View
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.InputStream
import java.io.OutputStream
import kotlin.math.hypot

// Свои экранные кнопки (как .icp в Winlator): наборы-профили в files/controls/<имя>.json, картинки и звуки — в <имя>.files/.
// Элемент: клавиша (или сочетание), кнопка мыши, крестовина (4 клавиши). Положение и размер — в долях экрана.
// Внешний вид: форма (скруглённая, круг, прямоугольник), цвет, иконка, невидимость; звук нажатия — свой файл.
data class Control(
    var type: String,               // "key", "stick"
    var label: String,
    var codes: MutableList<Int>,    // key: скан-коды (нажимаются вместе) или PcKeys.MOUSE_* / TOGGLE; stick: вверх, вниз, влево, вправо
    var x: Float, var y: Float, var size: Float,
    var shape: String = "rounded",  // rounded, circle, rect
    var color: Int = 0,             // 0 — цвет по умолчанию
    var hidden: Boolean = false,    // невидимая (работает, видна только в редакторе)
    var icon: String = "",          // файл в <набор>.files
    var sound: String = "",
    var width: Float = 1.6f,        // ширина / высота для клавиш
    var toggle: Boolean = false,    // залипающая: первое нажатие — зажать, второе — отпустить
)

object ControlProfiles {
    const val EXT = "dbctl"

    fun dir(ctx: Context) = File(ctx.filesDir, "controls").apply { mkdirs() }

    fun assets(ctx: Context, name: String) = File(dir(ctx), "$name.files")

    fun names(ctx: Context): List<String> {
        ensureDefaults(ctx)
        return dir(ctx).listFiles()?.filter { it.extension == "json" }?.map { it.nameWithoutExtension }?.sorted() ?: emptyList()
    }

    private fun fromJson(o: JSONObject): Control {
        val c = o.getJSONArray("codes")
        return Control(o.getString("type"), o.getString("label"), MutableList(c.length()) { c.getInt(it) },
            o.getDouble("x").toFloat(), o.getDouble("y").toFloat(), o.getDouble("size").toFloat(),
            o.optString("shape", "rounded"), o.optInt("color", 0), o.optBoolean("hidden", false),
            o.optString("icon", ""), o.optString("sound", ""), o.optDouble("width", 1.6).toFloat(), o.optBoolean("toggle", false))
    }

    private fun toJson(c: Control) = JSONObject().put("type", c.type).put("label", c.label).put("codes", JSONArray(c.codes))
        .put("x", c.x.toDouble()).put("y", c.y.toDouble()).put("size", c.size.toDouble()).put("shape", c.shape)
        .put("color", c.color).put("hidden", c.hidden).put("icon", c.icon).put("sound", c.sound).put("width", c.width.toDouble()).put("toggle", c.toggle)

    private fun parse(text: String): MutableList<Control> {
        val t = text.trim()
        val arr = if (t.startsWith("{")) JSONObject(t).getJSONArray("controls") else JSONArray(t)
        return MutableList(arr.length()) { fromJson(arr.getJSONObject(it)) }
    }

    fun load(ctx: Context, name: String): MutableList<Control> {
        val f = File(dir(ctx), "$name.json")
        if (!f.exists()) return mutableListOf()
        return try { parse(f.readText()) } catch (e: Exception) { mutableListOf() }
    }

    fun save(ctx: Context, name: String, list: List<Control>) {
        val arr = JSONArray()
        for (c in list) arr.put(toJson(c))
        File(dir(ctx), "$name.json").writeText(arr.toString())
    }

    fun delete(ctx: Context, name: String) {
        File(dir(ctx), "$name.json").delete()
        assets(ctx, name).deleteRecursively()
    }

    // файл картинки или звука -> в папку набора; возвращает имя для Control.icon / Control.sound
    fun addAsset(ctx: Context, name: String, input: InputStream, ext: String): String {
        val d = assets(ctx, name).apply { mkdirs() }
        val file = File(d, "a${System.currentTimeMillis()}.$ext")
        file.outputStream().use { input.copyTo(it) }
        return file.name
    }

    // экспорт: один файл .dbctl — JSON с набором и вложенными картинками и звуками (base64)
    fun export(ctx: Context, name: String, out: OutputStream) {
        val list = load(ctx, name)
        val files = JSONObject()
        for (c in list) for (a in listOf(c.icon, c.sound)) {
            val f = File(assets(ctx, name), a)
            if (a.isNotEmpty() && f.exists() && !files.has(a)) files.put(a, Base64.encodeToString(f.readBytes(), Base64.NO_WRAP))
        }
        val arr = JSONArray()
        for (c in list) arr.put(toJson(c))
        val root = JSONObject().put("format", "dimobox-controls").put("version", 1).put("name", name).put("controls", arr).put("files", files)
        out.write(root.toString(1).toByteArray())
    }

    // импорт .dbctl, наборов Winlator (.icp) и Input Bridge (.ibp); имя — из файла, при совпадении добавляется номер
    fun import(ctx: Context, input: InputStream, fallback: String): String {
        val text = input.readBytes().toString(Charsets.UTF_8).trim().removePrefix("\uFEFF")
        val raw = JSONObject(if (text.startsWith("[")) "{\"controls\":$text}" else text)
        val root = when {
            raw.has("touchControlElements") -> ForeignControls.fromInputBridge(raw)
            raw.has("elements") && !raw.has("controls") -> ForeignControls.fromWinlator(raw)
            else -> raw
        }
        var name = root.optString("name", fallback).replace(Regex("[\\\\/:*?\"<>|]"), "_").ifBlank { fallback }
        val base = name
        var n = 2
        while (File(dir(ctx), "$name.json").exists()) name = "$base ${n++}"
        val list = parse(root.toString())
        root.optJSONObject("files")?.let { files ->
            val d = assets(ctx, name).apply { mkdirs() }
            for (key in files.keys()) File(d, File(key).name).writeBytes(Base64.decode(files.getString(key), Base64.DEFAULT))
        }
        save(ctx, name, list)
        return name
    }

    private fun key(label: String, x: Float, y: Float, size: Float = 0.085f, vararg names: String) =
        Control("key", label, names.mapNotNull { PcKeys.code(it) }.toMutableList(), x, y, size)

    private fun stick(label: String, x: Float, y: Float, up: String, down: String, left: String, right: String) =
        Control("stick", label, mutableListOf(PcKeys.code(up)!!, PcKeys.code(down)!!, PcKeys.code(left)!!, PcKeys.code(right)!!), x, y, 0.22f)

    const val VECTRAS = "Vectras VM"
    private const val OLD_VECTRAS = "Vectras"

    // старое имя набора (до 2.9.0) -> новое
    fun fixName(name: String) = if (name == OLD_VECTRAS) VECTRAS else name

    // готовые наборы; «Vectras VM» — раскладка как в Vectras VM (появляется и у тех, у кого наборы уже есть)
    private fun ensureDefaults(ctx: Context) {
        val d = dir(ctx)
        // набор «Vectras» из старых версий переименовываем вместе с его файлами
        val old = File(d, "$OLD_VECTRAS.json")
        if (old.exists() && !File(d, "$VECTRAS.json").exists()) {
            old.renameTo(File(d, "$VECTRAS.json"))
            File(d, "$OLD_VECTRAS.files").takeIf { it.exists() }?.renameTo(File(d, "$VECTRAS.files"))
        }
        if (!File(d, "$VECTRAS.json").exists()) {
            fun k(label: String, x: Float, y: Float, w: Float, vararg names: String) =
                Control("key", label, names.mapNotNull { PcKeys.code(it) }.toMutableList(), x, y, 0.062f, width = w)
            fun m(label: String, code: Int, x: Float, w: Float) = Control("key", label, mutableListOf(code), x, 0.912f, 0.062f, width = w)
            save(ctx, VECTRAS, listOf(
                k("TAB", 0.107f, 0.094f, 2.3f, "Tab"),
                Control("key", "☰", mutableListOf(PcKeys.TOGGLE), 0.958f, 0.094f, 0.062f, width = 1.2f),
                k("↑", 0.085f, 0.674f, 1.2f, "↑"), k("←", 0.085f, 0.789f, 1.2f, "←"),
                k("→", 0.138f, 0.789f, 1.2f, "→"), k("↓", 0.085f, 0.905f, 1.2f, "↓"),
                k("Esc", 0.958f, 0.267f, 1.2f, "Esc"), k("Del", 0.958f, 0.383f, 1.2f, "Del"),
                k("↵", 0.958f, 0.500f, 1.2f, "Enter"), k("Ctrl", 0.958f, 0.616f, 1.2f, "Ctrl"),
                k("Alt", 0.958f, 0.731f, 1.2f, "Alt"), k("⊞", 0.958f, 0.910f, 1.2f, "Win"),
                m("L", PcKeys.MOUSE_LEFT, 0.770f, 1.9f), m("M", PcKeys.MOUSE_MIDDLE, 0.825f, 0.75f),
                m("R", PcKeys.MOUSE_RIGHT, 0.880f, 1.9f),
            ))
        }
        if ((d.listFiles()?.count { it.extension == "json" } ?: 0) > 1) return
        save(ctx, T.t("WASD games", "Игры WASD", "Ігри WASD"), listOf(
            stick("WASD", 0.14f, 0.68f, "W", "S", "A", "D"),
            key("Space", 0.86f, 0.80f, 0.11f, "Space"), key("Shift", 0.74f, 0.86f, 0.085f, "Shift"),
            key("Ctrl", 0.74f, 0.70f, 0.085f, "Ctrl"), key("E", 0.86f, 0.62f, 0.08f, "E"), key("R", 0.95f, 0.62f, 0.07f, "R"),
            key("Esc", 0.05f, 0.12f, 0.07f, "Esc"), key("Tab", 0.14f, 0.12f, 0.07f, "Tab"),
            Control("key", T.t("LMB", "ЛКМ", "ЛКМ"), mutableListOf(PcKeys.MOUSE_LEFT), 0.95f, 0.80f, 0.09f, shape = "circle"),
            Control("key", T.t("RMB", "ПКМ", "ПКМ"), mutableListOf(PcKeys.MOUSE_RIGHT), 0.95f, 0.45f, 0.08f, shape = "circle"),
        ))
        save(ctx, T.t("Arrows", "Стрелки", "Стрілки"), listOf(
            stick("←↑→", 0.14f, 0.68f, "↑", "↓", "←", "→"),
            key("Enter", 0.86f, 0.78f, 0.11f, "Enter"), key("Esc", 0.86f, 0.58f, 0.085f, "Esc"),
            key("Space", 0.74f, 0.85f, 0.085f, "Space"), key("Alt", 0.74f, 0.68f, 0.08f, "Alt"),
        ))
        save(ctx, "Windows", listOf(
            key("Win", 0.05f, 0.88f, 0.08f, "Win"), key("Alt+Tab", 0.15f, 0.88f, 0.08f, "Alt", "Tab"),
            key("Alt+F4", 0.25f, 0.88f, 0.08f, "Alt", "F4"), key("Esc", 0.05f, 0.12f, 0.07f, "Esc"),
            key("Enter", 0.94f, 0.88f, 0.08f, "Enter"), key("Ctrl+C", 0.74f, 0.88f, 0.08f, "Ctrl", "C"),
            key("Ctrl+V", 0.84f, 0.88f, 0.08f, "Ctrl", "V"),
            Control("key", T.t("RMB", "ПКМ", "ПКМ"), mutableListOf(PcKeys.MOUSE_RIGHT), 0.94f, 0.70f, 0.08f),
        ))
    }
}

@SuppressLint("ViewConstructor")
class ControlsOverlay(ctx: Context, private val input: InputView) : View(ctx) {
    var controls: MutableList<Control> = mutableListOf()
        set(v) { field = v; icons.clear(); sounds.clear(); collapsed = false; invalidate() }

    // папка картинок и звуков текущего набора
    var assets: File? = null
        set(v) { field = v; icons.clear(); sounds.clear(); invalidate() }

    var editing = false
        set(v) { field = v; selected = -1; invalidate() }

    var selected = -1
        private set

    var onSelect: ((Int) -> Unit)? = null
    var haptics = true
    var opacity = 0.55f

    // кнопка «☰» (PcKeys.TOGGLE) прячет все остальные
    private var collapsed = false

    private val fill = Paint(Paint.ANTI_ALIAS_FLAG)
    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = 3f }
    private val dashed = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = 3f; pathEffect = DashPathEffect(floatArrayOf(12f, 8f), 0f) }
    private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply { textAlign = Paint.Align.CENTER; isFakeBoldText = true }
    private val image = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)

    private val icons = HashMap<String, Bitmap?>()
    private val sounds = HashMap<String, Int>()
    private val pool: SoundPool = SoundPool.Builder().setMaxStreams(4)
        .setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_GAME).build()).build()

    // указатель -> элемент; у джойстика — нажатые направления
    private val owner = HashMap<Int, Int>()
    private val stickState = HashMap<Int, IntArray>()
    private val pressed = HashSet<Int>()
    // пальцы мимо кнопок — тачпад (обзор мышью); их движения пересылаются в InputView, пока другие пальцы держат кнопки
    private val free = ArrayList<Int>()
    private var dragDx = 0f
    private var dragDy = 0f

    private fun radius(c: Control) = c.size * minOf(width, height) / 2f * 1.6f
    private fun cx(c: Control) = c.x * width
    private fun cy(c: Control) = c.y * height

    private fun rect(c: Control): RectF {
        val r = radius(c)
        return when {
            c.type == "stick" || c.shape == "circle" -> RectF(cx(c) - r, cy(c) - r, cx(c) + r, cy(c) + r)
            else -> {
                val hw = r * c.width / 1.6f
                RectF(cx(c) - hw, cy(c) - r * 0.75f, cx(c) + hw, cy(c) + r * 0.75f)
            }
        }
    }

    private fun visible(i: Int) = editing || !collapsed || controls[i].codes.firstOrNull() == PcKeys.TOGGLE

    private fun hit(x: Float, y: Float): Int {
        for (i in controls.indices.reversed()) {
            if (!visible(i)) continue
            val b = rect(controls[i])
            b.inset(-b.width() * 0.08f, -b.height() * 0.08f)
            if (b.contains(x, y)) return i
        }
        return -1
    }

    private fun icon(c: Control): Bitmap? {
        if (c.icon.isEmpty()) return null
        return icons.getOrPut(c.icon) { assets?.let { BitmapFactory.decodeFile(File(it, c.icon).absolutePath) } }
    }

    private fun playSound(c: Control) {
        if (c.sound.isEmpty()) return
        val file = assets?.let { File(it, c.sound) } ?: return
        val id = sounds[c.sound]
        if (id == null) {
            // первый раз: загрузить и сыграть, как только загрузится
            pool.setOnLoadCompleteListener { p, sid, status -> if (status == 0) p.play(sid, 1f, 1f, 1, 0, 1f) }
            if (file.exists()) sounds[c.sound] = pool.load(file.absolutePath, 1)
            return
        }
        pool.play(id, 1f, 1f, 1, 0, 1f)
    }

    override fun onDraw(canvas: Canvas) {
        for ((i, c) in controls.withIndex()) {
            if (!visible(i)) continue
            val b = rect(c)
            val r = radius(c)
            val down = i in pressed

            // невидимая кнопка: в игре не рисуется, в редакторе — пунктир
            if (c.hidden && !editing) continue
            if (c.hidden) {
                dashed.color = if (i == selected) 0xFFFFB13B.toInt() else 0xAA8FB4FF.toInt()
                canvas.drawRoundRect(b, r * 0.3f, r * 0.3f, dashed)
                text.color = 0xAAFFFFFF.toInt()
                text.textSize = (r * 0.45f).coerceIn(16f, 40f)
                canvas.drawText(c.label, b.centerX(), b.centerY() + text.textSize / 3, text)
                continue
            }

            val a = ((if (down) 0.9f else opacity) * 255).toInt()
            val base = if (c.color != 0) c.color and 0xFFFFFF else 0x1B2538
            fill.color = (a shl 24) or (if (down) (if (c.color != 0) lighter(base) else 0x3D6FE0) else base)
            stroke.color = ((a.coerceAtLeast(120)) shl 24) or (if (editing && i == selected) 0xFFB13B else 0x8FB4FF)

            val corner = when (c.shape) { "rect" -> r * 0.08f; "circle" -> b.width() / 2; else -> r * 0.35f }
            canvas.drawRoundRect(b, corner, corner, fill)
            canvas.drawRoundRect(b, corner, corner, stroke)
            if (c.type == "stick") canvas.drawCircle(cx(c), cy(c), r * 0.38f, stroke)

            val bmp = icon(c)
            if (bmp != null) {
                val k = minOf(b.width() * 0.8f / bmp.width, b.height() * 0.8f / bmp.height)
                val w = bmp.width * k
                val h = bmp.height * k
                image.alpha = minOf(255, a + 90)
                canvas.drawBitmap(bmp, null, RectF(b.centerX() - w / 2, b.centerY() - h / 2, b.centerX() + w / 2, b.centerY() + h / 2), image)
            } else {
                text.color = (minOf(255, a + 90) shl 24) or 0xFFFFFF
                text.textSize = (r * 0.55f).coerceIn(18f, 46f) * (if (c.label.length > 4) 0.75f else 1f)
                canvas.drawText(c.label, b.centerX(), b.centerY() + text.textSize / 3, text)
            }
        }
    }

    private fun lighter(rgb: Int): Int {
        val r = minOf(255, ((rgb shr 16) and 255) + 60)
        val g = minOf(255, ((rgb shr 8) and 255) + 60)
        val b = minOf(255, (rgb and 255) + 60)
        return (r shl 16) or (g shl 8) or b
    }

    private fun press(i: Int, down: Boolean) {
        val c = controls[i]
        if (down) playSound(c)
        for (code in if (down) c.codes else c.codes.reversed()) {
            when (code) {
                PcKeys.MOUSE_LEFT -> input.mouseButton(1, down)
                PcKeys.MOUSE_RIGHT -> input.mouseButton(2, down)
                PcKeys.MOUSE_MIDDLE -> input.mouseButton(4, down)
                PcKeys.TOGGLE -> if (down) collapsed = !collapsed
                PcKeys.WHEEL_UP -> if (down) input.wheel(1)
                PcKeys.WHEEL_DOWN -> if (down) input.wheel(-1)
                else -> input.sendKey(code, down)
            }
        }
        if (down) pressed.add(i) else pressed.remove(i)
        invalidate()
    }

    private fun stick(i: Int, x: Float, y: Float) {
        val c = controls[i]
        val r = radius(c)
        val dx = (x - cx(c)) / r
        val dy = (y - cy(c)) / r
        val want = intArrayOf(if (dy < -0.35f) 1 else 0, if (dy > 0.35f) 1 else 0, if (dx < -0.35f) 1 else 0, if (dx > 0.35f) 1 else 0)
        val old = stickState.getOrPut(i) { IntArray(4) }
        for (d in 0 until 4) if (want[d] != old[d]) { input.sendKey(c.codes[d], want[d] == 1); old[d] = want[d] }
        if (want.any { it == 1 }) pressed.add(i) else pressed.remove(i)
        invalidate()
    }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(e: MotionEvent): Boolean {
        val idx = e.actionIndex
        val id = e.getPointerId(idx)
        val x = e.getX(idx)
        val y = e.getY(idx)

        if (editing) {
            when (e.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    selected = hit(x, y)
                    onSelect?.invoke(selected)
                    if (selected >= 0) { dragDx = x - cx(controls[selected]); dragDy = y - cy(controls[selected]) }
                    invalidate()
                }
                MotionEvent.ACTION_MOVE -> if (selected >= 0) {
                    val c = controls[selected]
                    c.x = ((e.x - dragDx) / width).coerceIn(0.02f, 0.98f)
                    c.y = ((e.y - dragDy) / height).coerceIn(0.02f, 0.98f)
                    invalidate()
                }
            }
            return true
        }

        if (e.actionMasked == MotionEvent.ACTION_DOWN) free.clear()

        // физическая мышь или кнопок нет — всё сразу тачпаду под нами
        if (e.actionMasked == MotionEvent.ACTION_DOWN &&
            (e.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE || controls.isEmpty())) { free.clear(); return false }

        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val i = hit(x, y)
                if (i < 0) {
                    // мимо кнопок — палец тачпада
                    free.add(id)
                    forward(e, if (free.size == 1) MotionEvent.ACTION_DOWN else MotionEvent.ACTION_POINTER_DOWN, id)
                    return true
                }
                if (haptics) performHapticFeedback(android.view.HapticFeedbackConstants.VIRTUAL_KEY)
                // переключатель: нажатие меняет состояние, отпускание пальца ничего не делает
                if (controls[i].toggle && controls[i].type != "stick") { press(i, i !in pressed); return true }
                owner[id] = i
                if (controls[i].type == "stick") stick(i, x, y) else press(i, true)
            }
            MotionEvent.ACTION_MOVE -> {
                for (p in 0 until e.pointerCount) {
                    val i = owner[e.getPointerId(p)] ?: continue
                    if (controls[i].type == "stick") stick(i, e.getX(p), e.getY(p))
                }
                if (free.isNotEmpty()) forward(e, MotionEvent.ACTION_MOVE, -1)
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                if (e.actionMasked == MotionEvent.ACTION_CANCEL) {
                    if (free.isNotEmpty()) forward(e, MotionEvent.ACTION_CANCEL, -1)
                    free.clear()
                } else if (id in free) {
                    forward(e, if (free.size == 1) MotionEvent.ACTION_UP else MotionEvent.ACTION_POINTER_UP, id)
                    free.remove(id)
                    return true
                }
                val ids = if (e.actionMasked == MotionEvent.ACTION_CANCEL) owner.keys.toList() else listOf(id)
                for (pid in ids) {
                    val i = owner.remove(pid) ?: continue
                    if (controls[i].type == "stick") {
                        val st = stickState[i] ?: continue
                        for (d in 0 until 4) if (st[d] == 1) { input.sendKey(controls[i].codes[d], false); st[d] = 0 }
                        pressed.remove(i)
                        invalidate()
                    } else press(i, false)
                }
            }
        }
        return true
    }

    // событие только с пальцами тачпада -> InputView (как будто других пальцев нет)
    private fun forward(e: MotionEvent, action: Int, actionId: Int) {
        val ids = free.filter { e.findPointerIndex(it) >= 0 }
        if (ids.isEmpty()) return
        val props = Array(ids.size) { MotionEvent.PointerProperties() }
        val coords = Array(ids.size) { MotionEvent.PointerCoords() }
        for ((k, pid) in ids.withIndex()) {
            val p = e.findPointerIndex(pid)
            e.getPointerProperties(p, props[k])
            e.getPointerCoords(p, coords[k])
        }
        val act = if (action == MotionEvent.ACTION_POINTER_DOWN || action == MotionEvent.ACTION_POINTER_UP)
            action or (ids.indexOf(actionId).coerceAtLeast(0) shl MotionEvent.ACTION_POINTER_INDEX_SHIFT) else action
        val ev = MotionEvent.obtain(e.downTime, e.eventTime, act, ids.size, props, coords, e.metaState, e.buttonState,
            1f, 1f, e.deviceId, 0, e.source, e.flags)
        input.onTouchEvent(ev)
        ev.recycle()
    }

    fun selectedControl(): Control? = controls.getOrNull(selected)

    fun changed() {
        icons.clear()
        invalidate()
    }

    fun resizeSelected(factor: Float) {
        if (selected >= 0) { controls[selected].size = (controls[selected].size * factor).coerceIn(0.03f, 0.4f); invalidate() }
    }

    fun widenSelected(factor: Float) {
        if (selected >= 0) { controls[selected].width = (controls[selected].width * factor).coerceIn(0.5f, 6f); invalidate() }
    }

    fun deleteSelected() {
        if (selected >= 0) { controls.removeAt(selected); selected = -1; invalidate() }
    }

    fun add(c: Control) {
        controls.add(c)
        selected = controls.size - 1
        invalidate()
    }

    override fun onDetachedFromWindow() {
        super.onDetachedFromWindow()
        pool.release()
    }
}
