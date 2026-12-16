package com.dimobox

// Ручная поправка для прошивок, которые неверно поворачивают оси внешней мыши.
internal object MouseTransform {
    // У некоторых прошивок физическая мышь всегда привязана к естественной ориентации
    // дисплея или уже повёрнута Android. Ручные настройки 0–3 остаются неизменными.
    fun turns(mode: Int, displayRotation: Int): Int = when (mode) {
        4 -> displayRotation and 3
        5 -> -displayRotation and 3
        else -> mode and 3
    }

    fun rotate(dx: Float, dy: Float, quarterTurns: Int): Pair<Float, Float> = when (quarterTurns and 3) {
        1 -> -dy to dx
        2 -> -dx to -dy
        3 -> dy to -dx
        else -> dx to dy
    }
}
