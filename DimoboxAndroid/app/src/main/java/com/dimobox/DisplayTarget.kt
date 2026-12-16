package com.dimobox

// Ограничения размеров приходят из ядра. Сначала вписываем весь кадр,
// затем выравниваем ширину и высоту так же, как при передаче через JNI.
internal object DisplayTarget {
    fun videoMemory(saved: Int, host64: Boolean): List<Int> {
        val limit = if (host64) 512 else 128
        // Сохраняем в списке и нестандартный объём из импортированной конфигурации.
        return (listOf(4, 8, 16, 32, 64, 128, 256, 512) + saved).filter { it in 4..limit }.distinct().sorted()
    }

    fun size(width: Int, height: Int, full: Boolean, maxWidth: Int, maxHeight: Int): Pair<Int, Int>? {
        if (width <= 0 || height <= 0 || maxWidth <= 0 || maxHeight <= 0) return null
        if (!full && width <= height) return null
        val heightLimit = if (full) maxHeight else minOf(720, maxHeight)
        val scale = minOf(1.0, maxWidth.toDouble() / width, heightLimit.toDouble() / height)
        val w = (width * scale + 1e-6).toInt() and -8
        val h = (height * scale + 1e-6).toInt() and -2
        return if (w >= 640 && h >= 400) w to h else null
    }

    fun rate(available: List<Float>): Float =
        available.filter { it.isFinite() && it > 0 }.maxOrNull()?.coerceAtMost(120f) ?: 0f
}
