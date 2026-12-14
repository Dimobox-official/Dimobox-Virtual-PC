package com.dimobox

import android.app.Activity
import android.content.Context
import android.graphics.drawable.GradientDrawable
import android.util.TypedValue
import androidx.core.graphics.ColorUtils

// цвет оформления из текущей темы (R.attr.dbCard, R.attr.dbText…)
fun Context.attrColor(attr: Int): Int {
    val value = TypedValue()
    theme.resolveAttribute(attr, value, true)
    return value.data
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
    val signature = setOf("aurora", "sunset", "mint", "terminal")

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

    // шапка экрана: плавный переход от фона к основному цвету
    fun header(ctx: Context): GradientDrawable {
        val bg = ctx.attrColor(R.attr.dbBg)
        val accent = ctx.attrColor(R.attr.dbAccent)
        return GradientDrawable(GradientDrawable.Orientation.TL_BR,
            intArrayOf(bg, ColorUtils.blendARGB(bg, accent, 0.20f), ColorUtils.blendARGB(bg, second(ctx), 0.42f)))
    }

    private fun second(ctx: Context) = if (isSignature(ctx)) ctx.attrColor(R.attr.dbAccent2) else ctx.attrColor(R.attr.dbAccent)

    // фон главного экрана: едва заметное свечение снизу
    fun screen(ctx: Context): GradientDrawable {
        val bg = ctx.attrColor(R.attr.dbBg)
        return GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM,
            intArrayOf(bg, bg, ColorUtils.blendARGB(bg, second(ctx), 0.13f)))
    }
}
