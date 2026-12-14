package com.dimobox

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Rect
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.ViewConfiguration
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.LinearLayout
import kotlin.math.abs

// Панель, которую можно спрятать: удержание 2 с на самой панели (не на кнопке) или свайп к краю экрана.
// Спрятанная — остаётся «палочка»: потянуть её от края (или нажать) — панель снова видна.
@SuppressLint("ViewConstructor")
class SlidePanel(ctx: Context, private val content: View, private val bottom: Boolean, private val onChange: (Boolean) -> Unit) : LinearLayout(ctx) {
    private val dp = ctx.resources.displayMetrics.density
    private val slop = ViewConfiguration.get(ctx).scaledTouchSlop
    private val handle = FrameLayout(ctx)
    private var downX = 0f
    private var downY = 0f
    private var onHandle = false
    private var swiped = false
    private val holdRunnable = Runnable { collapsed = true; performHapticFeedback(android.view.HapticFeedbackConstants.LONG_PRESS) }

    var collapsed = false
        set(v) {
            if (field == v) return
            field = v
            content.visibility = if (v) View.GONE else View.VISIBLE
            onChange(v)
        }

    init {
        orientation = VERTICAL
        gravity = if (bottom) Gravity.CENTER_HORIZONTAL else Gravity.END
        val pill = View(ctx).apply {
            background = GradientDrawable().apply { cornerRadius = 3 * dp; setColor(0xCCB8C6E0.toInt()) }
        }
        handle.addView(pill, FrameLayout.LayoutParams((44 * dp).toInt(), (5 * dp).toInt(), Gravity.CENTER))
        val handleParams = LayoutParams((90 * dp).toInt(), (18 * dp).toInt()).apply { gravity = if (bottom) Gravity.CENTER_HORIZONTAL else Gravity.CENTER_HORIZONTAL }
        (content.parent as? ViewGroup)?.removeView(content)
        if (bottom) {
            addView(handle, handleParams)
            addView(content, LayoutParams(content.layoutParams?.width ?: ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        } else {
            addView(content, LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT))
            addView(handle, handleParams.apply { gravity = Gravity.CENTER_HORIZONTAL })
        }
    }

    private fun inside(v: View, x: Float, y: Float): Boolean {
        val r = Rect()
        if (!v.isShown || !v.getGlobalVisibleRect(r)) return false
        val me = IntArray(2)
        getLocationOnScreen(me)
        return r.contains((x + me[0]).toInt(), (y + me[1]).toInt())
    }

    // точка над кнопкой — тогда удержание принадлежит кнопке
    private fun overButton(v: View, x: Float, y: Float): Boolean {
        if (v !== content && v.isClickable && inside(v, x, y)) return true
        if (v is ViewGroup) for (i in 0 until v.childCount) if (overButton(v.getChildAt(i), x, y)) return true
        return false
    }

    override fun onInterceptTouchEvent(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                downX = e.x; downY = e.y; swiped = false
                onHandle = inside(handle, e.x, e.y)
                if (!collapsed && !onHandle && !overButton(content, e.x, e.y)) postDelayed(holdRunnable, 2000)
                if (onHandle) return true
            }
            MotionEvent.ACTION_MOVE -> {
                val dx = e.x - downX
                val dy = e.y - downY
                if (abs(dx) > slop || abs(dy) > slop) removeCallbacks(holdRunnable)
                // свайп к краю экрана — спрятать
                if (!collapsed && abs(dy) > 36 * dp && abs(dy) > abs(dx) * 1.5f && (if (bottom) dy > 0 else dy < 0)) {
                    collapsed = true
                    swiped = true
                    return true
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> removeCallbacks(holdRunnable)
        }
        return false
    }

    @SuppressLint("ClickableViewAccessibility")
    override fun onTouchEvent(e: MotionEvent): Boolean {
        when (e.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                downX = e.x; downY = e.y; swiped = false
                onHandle = inside(handle, e.x, e.y)
                if (!onHandle && collapsed) return false        // мимо палочки — тачпад
                if (!onHandle) postDelayed(holdRunnable, 2000)
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                val dy = e.y - downY
                if (abs(e.x - downX) > slop || abs(dy) > slop) removeCallbacks(holdRunnable)
                if (swiped) return true
                // палочку тянут от края — открыть; к краю — спрятать
                if (collapsed && abs(dy) > 20 * dp && (if (bottom) dy < 0 else dy > 0)) { collapsed = false; swiped = true }
                else if (!collapsed && abs(dy) > 36 * dp && (if (bottom) dy > 0 else dy < 0)) { collapsed = true; swiped = true }
            }
            MotionEvent.ACTION_UP -> {
                removeCallbacks(holdRunnable)
                // нажатие на палочку — переключить
                if (onHandle && !swiped && abs(e.y - downY) < slop && abs(e.x - downX) < slop) collapsed = !collapsed
            }
            MotionEvent.ACTION_CANCEL -> removeCallbacks(holdRunnable)
        }
        return true
    }
}
