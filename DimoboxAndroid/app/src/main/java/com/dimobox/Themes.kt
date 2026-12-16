package com.dimobox

import android.app.Activity
import android.content.Context
import android.graphics.Canvas
import android.graphics.ColorFilter
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.PixelFormat
import android.graphics.RadialGradient
import android.graphics.Shader
import android.graphics.drawable.Drawable
import android.graphics.drawable.GradientDrawable
import android.util.TypedValue
import androidx.core.graphics.ColorUtils

// цвет оформления из текущей темы (R.attr.dbCard, R.attr.dbText…)
fun Context.attrColor(attr: Int): Int {
    val value = TypedValue()
    theme.resolveAttribute(attr, value, true)
    return value.data
}

// размер из текущей темы (R.attr.dbRadius…), в пикселях
fun Context.attrDim(attr: Int): Float {
    val value = TypedValue()
    if (!theme.resolveAttribute(attr, value, true)) return 0f
    return value.getDimension(resources.displayMetrics)
}

// Оформление приложения: тема (тёмная, светлая, чёрная OLED) и основной цвет. Выбирается в общих настройках
object Themes {
    class Accent(val id: String, val title: Int, val dark: Int, val light: Int)

    val accents = listOf(
        Accent("blue", R.string.accent_blue, R.style.Accent_Blue_Dark, R.style.Accent_Blue_Light),
        Accent("violet", R.string.accent_violet, R.style.Accent_Violet_Dark, R.style.Accent_Violet_Light),
        Accent("teal", R.string.accent_teal, R.style.Accent_Teal_Dark, R.style.Accent_Teal_Light),
        Accent("green", R.string.accent_green, R.style.Accent_Green_Dark, R.style.Accent_Green_Light),
        Accent("orange", R.string.accent_orange, R.style.Accent_Orange_Dark, R.style.Accent_Orange_Light),
        Accent("pink", R.string.accent_pink, R.style.Accent_Pink_Dark, R.style.Accent_Pink_Light),
    )

    // фирменные темы со своей парой цветов: акцент поверх них не накладывается
    val signature = setOf("aurora", "sunset", "mint", "terminal", "win95", "xp", "aero")

    fun isSignature(ctx: Context) = Global.themeMode(ctx) in signature

    private fun accentStyle(accent: Accent, mode: String) = if (mode == "light") accent.light else accent.dark

    // вызывать в onCreate активности до super.onCreate
    fun apply(activity: Activity, fullscreen: Boolean = false) {
        val mode = Global.themeMode(activity)
        activity.setTheme(when (mode) {
            "light" -> R.style.Theme_Dimobox_Light
            "black" -> R.style.Theme_Dimobox_Black
            "aurora" -> R.style.Theme_Dimobox_Aurora
            "sunset" -> R.style.Theme_Dimobox_Sunset
            "mint" -> R.style.Theme_Dimobox_Mint
            "terminal" -> R.style.Theme_Dimobox_Terminal
            "win95" -> R.style.Theme_Dimobox_Win95
            "xp" -> R.style.Theme_Dimobox_Xp
            "aero" -> R.style.Theme_Dimobox_Aero
            else -> R.style.Theme_Dimobox
        })
        if (mode !in signature) {
            val accent = accents.firstOrNull { it.id == Global.accent(activity) } ?: accents[0]
            activity.theme.applyStyle(accentStyle(accent, mode), true)
        }
        if (fullscreen) activity.theme.applyStyle(R.style.FullscreenOverlay, true)
    }

    // цвет кружка в настройках: как акцент будет выглядеть в текущей теме
    fun preview(ctx: Context, accent: Accent): Int {
        val theme = ctx.resources.newTheme()
        theme.applyStyle(accentStyle(accent, Global.themeMode(ctx)), true)
        val value = TypedValue()
        theme.resolveAttribute(R.attr.dbAccent, value, true)
        return value.data
    }

    // шапка экрана: у тем «как Windows» — заголовок окна, у остальных — переход от фона к основному цвету
    fun header(ctx: Context): Drawable {
        val dp = ctx.resources.displayMetrics.density
        return when (Global.themeMode(ctx)) {
            // Windows 95: тёмно-синий заголовок с переходом вправо
            "win95" -> GradientDrawable(GradientDrawable.Orientation.LEFT_RIGHT, intArrayOf(0xFF000080.toInt(), 0xFF1084D0.toInt()))
            // Windows XP (Luna): синий выпуклый заголовок
            "xp" -> LunaBar(dp)
            // Aero: светлое стекло поверх фона
            "aero" -> GlassBar(dp)
            else -> {
                val bg = ctx.attrColor(R.attr.dbBg)
                val accent = ctx.attrColor(R.attr.dbAccent)
                GradientDrawable(GradientDrawable.Orientation.TL_BR,
                    intArrayOf(bg, ColorUtils.blendARGB(bg, accent, 0.20f), ColorUtils.blendARGB(bg, second(ctx), 0.42f)))
            }
        }
    }

    private fun second(ctx: Context) = if (isSignature(ctx)) ctx.attrColor(R.attr.dbAccent2) else ctx.attrColor(R.attr.dbAccent)

    // фон главного экрана: едва заметное свечение снизу; у XP — небо и холм, у Aero — синий фон с бликами
    fun screen(ctx: Context): Drawable {
        val bg = ctx.attrColor(R.attr.dbBg)
        return when (Global.themeMode(ctx)) {
            "win95" -> GradientDrawable().apply { setColor(bg) }
            "xp" -> XpHill()
            "aero" -> AeroSky()
            else -> GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM,
                intArrayOf(bg, bg, ColorUtils.blendARGB(bg, second(ctx), 0.13f)))
        }
    }

    // Общая часть простых рисунков-фонов
    private abstract class Picture : Drawable() {
        protected val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        override fun setAlpha(alpha: Int) {}
        override fun setColorFilter(colorFilter: ColorFilter?) {}
        @Deprecated("Deprecated in Java")
        override fun getOpacity() = PixelFormat.TRANSLUCENT
    }

    // Заголовок Luna: светлая полоса сверху, насыщенный синий, тёмная кромка снизу
    private class LunaBar(private val dp: Float) : Picture() {
        override fun draw(canvas: Canvas) {
            val b = bounds
            val h = b.height().toFloat()
            paint.shader = LinearGradient(0f, b.top.toFloat(), 0f, b.bottom.toFloat(),
                intArrayOf(0xFF3D95FF.toInt(), 0xFF0A5FEA.toInt(), 0xFF0050DC.toInt(), 0xFF0546C6.toInt()),
                floatArrayOf(0f, 0.12f, 0.75f, 1f), Shader.TileMode.CLAMP)
            canvas.drawRect(b, paint)
            paint.shader = null
            paint.color = 0x553C8CFF
            canvas.drawRect(b.left.toFloat(), b.top + h * 0.02f, b.right.toFloat(), b.top + h * 0.06f, paint)
            paint.color = 0xFF0831A0.toInt()
            canvas.drawRect(b.left.toFloat(), b.bottom - 2 * dp, b.right.toFloat(), b.bottom.toFloat(), paint)
        }
    }

    // Обои XP: небо сверху, зелёный холм снизу; середина светлая, чтобы карточки читались
    private class XpHill : Picture() {
        private val path = Path()
        override fun draw(canvas: Canvas) {
            val b = bounds
            val w = b.width().toFloat()
            val h = b.height().toFloat()
            paint.shader = LinearGradient(0f, b.top.toFloat(), 0f, b.bottom.toFloat(),
                intArrayOf(0xFF3F7FE0.toInt(), 0xFF8DB8F0.toInt(), 0xFFD9E8FA.toInt()), floatArrayOf(0f, 0.45f, 1f), Shader.TileMode.CLAMP)
            canvas.drawRect(b, paint)
            // облако
            paint.shader = RadialGradient(b.left + w * 0.72f, b.top + h * 0.30f, w * 0.45f, 0x66FFFFFF, 0x00FFFFFF, Shader.TileMode.CLAMP)
            canvas.drawRect(b, paint)
            // холм
            path.reset()
            path.moveTo(b.left.toFloat(), b.top + h * 0.80f)
            path.cubicTo(b.left + w * 0.30f, b.top + h * 0.68f, b.left + w * 0.62f, b.top + h * 0.70f, b.right.toFloat(), b.top + h * 0.82f)
            path.lineTo(b.right.toFloat(), b.bottom.toFloat())
            path.lineTo(b.left.toFloat(), b.bottom.toFloat())
            path.close()
            paint.shader = LinearGradient(0f, b.top + h * 0.70f, 0f, b.bottom.toFloat(),
                intArrayOf(0xFF6FBF3A.toInt(), 0xFF3F8F1E.toInt()), null, Shader.TileMode.CLAMP)
            canvas.drawPath(path, paint)
            paint.shader = null
        }
    }

    // Фон Aero: глубокий синий, мягкие пятна света и косые лучи, как обои Windows 7
    private class AeroSky : Picture() {
        private val path = Path()
        override fun draw(canvas: Canvas) {
            val b = bounds
            val w = b.width().toFloat()
            val h = b.height().toFloat()
            paint.shader = LinearGradient(0f, b.top.toFloat(), w * 0.3f, b.bottom.toFloat(),
                intArrayOf(0xFF0B2F63.toInt(), 0xFF1559A8.toInt(), 0xFF2E86D4.toInt()), null, Shader.TileMode.CLAMP)
            canvas.drawRect(b, paint)
            fun glow(x: Float, y: Float, r: Float, color: Int) {
                paint.shader = RadialGradient(b.left + x * w, b.top + y * h, r * w, color, color and 0x00FFFFFF, Shader.TileMode.CLAMP)
                canvas.drawRect(b, paint)
            }
            glow(0.82f, 0.18f, 0.75f, 0x5582D8FF)
            glow(0.15f, 0.85f, 0.65f, 0x4459C2FF)
            glow(0.55f, 0.55f, 0.40f, 0x22FFFFFF)
            // косые светлые полосы
            paint.shader = null
            for ((x, width, alpha) in listOf(Triple(0.10f, 0.10f, 0x18), Triple(0.32f, 0.05f, 0x22), Triple(0.58f, 0.14f, 0x14), Triple(0.80f, 0.04f, 0x20))) {
                paint.color = (alpha shl 24) or 0xFFFFFF
                path.reset()
                path.moveTo(b.left + w * x, b.top.toFloat())
                path.lineTo(b.left + w * (x + width), b.top.toFloat())
                path.lineTo(b.left + w * (x + width - 0.45f), b.bottom.toFloat())
                path.lineTo(b.left + w * (x - 0.45f), b.bottom.toFloat())
                path.close()
                canvas.drawPath(path, paint)
            }
        }
    }

    // Стеклянная шапка Aero: полупрозрачная, с бликом в верхней половине и светлой кромкой
    private class GlassBar(private val dp: Float) : Picture() {
        override fun draw(canvas: Canvas) {
            val b = bounds
            val h = b.height().toFloat()
            paint.shader = LinearGradient(0f, b.top.toFloat(), 0f, b.bottom.toFloat(),
                intArrayOf(0x66FFFFFF, 0x30FFFFFF, 0x14FFFFFF, 0x26FFFFFF), floatArrayOf(0f, 0.48f, 0.5f, 1f), Shader.TileMode.CLAMP)
            canvas.drawRect(b, paint)
            paint.shader = null
            paint.color = 0x99FFFFFF.toInt()
            canvas.drawRect(b.left.toFloat(), b.bottom - 1 * dp, b.right.toFloat(), b.bottom.toFloat(), paint)
            paint.color = 0x33000000
            canvas.drawRect(b.left.toFloat(), b.bottom.toFloat() - 0.01f * h, b.right.toFloat(), b.bottom.toFloat(), paint)
        }
    }
}
