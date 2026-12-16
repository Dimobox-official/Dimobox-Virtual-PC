package com.dimobox

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Typeface
import android.text.Layout
import android.text.StaticLayout
import android.text.TextPaint
import kotlin.math.ceil

// Системные шрифты Android: сглаживание, подбор отсутствующих символов и формирование строк разных письменностей.
object GuiFonts {
    @JvmStatic fun raster(text: String, style: Int, family: Int): IntArray? = try {
        if (text.length > 8192) null else {
            val paint = TextPaint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG).apply {
                color = Color.WHITE
                textSize = if (style == 3) 15f else if (style == 2) 14f else 13f
                val face = if (style == 2 || family == 2) "monospace" else if (family == 1) "serif" else "sans-serif"
                typeface = Typeface.create(face, if (style == 1 || style == 3) Typeface.BOLD else Typeface.NORMAL)
            }
            val advance = ceil(Layout.getDesiredWidth(text, paint).toDouble()).toInt().coerceIn(0, 32768)
            val lineWidth = (advance + 1).coerceIn(1, 4088)
            @Suppress("DEPRECATION")
            val layout = StaticLayout(text, paint, lineWidth, Layout.Alignment.ALIGN_NORMAL, 1f, 0f, false)
            val width = (lineWidth + 8).coerceAtMost(4096)
            val height = (layout.height + 4).coerceIn(1, 96)
            val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
            val canvas = Canvas(bitmap)
            canvas.translate(4f, 0f)
            layout.draw(canvas)
            val result = IntArray(3 + width * height)
            result[0] = width; result[1] = height; result[2] = advance
            bitmap.getPixels(result, 3, width, 0, 0, width, height)
            bitmap.recycle()
            result
        }
    } catch (_: Exception) { null }
}
