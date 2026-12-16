package com.dimobox

import android.app.Activity
import android.app.Dialog
import android.content.res.ColorStateList
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.util.TypedValue
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.ImageButton
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import androidx.core.graphics.ColorUtils
import com.google.android.material.materialswitch.MaterialSwitch

// Меню поверх экрана машины: карточка со скруглёнными углами, разделы с заголовками, строки со значками.
// Окно не отбирает полноэкранный режим у машины и прокручивается, если не помещается
class MenuCard(private val activity: Activity) {
    private val dp = activity.resources.displayMetrics.density
    private val dialog = Dialog(activity, R.style.VmMenuDialog)
    private val box = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(0, px(8), 0, px(12))
    }
    private val textColor = activity.attrColor(R.attr.dbText)
    private val dimColor = activity.attrColor(R.attr.dbTextDim)

    private fun px(v: Int) = (v * dp).toInt()

    // заголовок раздела; side — подпись справа (имя машины)
    fun section(title: String, side: String? = null) {
        val head = LinearLayout(activity).apply {
            gravity = Gravity.CENTER_VERTICAL
            setPadding(px(24), px(if (box.childCount == 0) 10 else 20), px(24), px(6))
        }
        head.addView(TextView(activity).apply {
            text = title
            textSize = 22f
            setTextColor(textColor)
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        if (side != null) head.addView(TextView(activity).apply {
            text = side
            textSize = 13f
            maxLines = 1
            maxWidth = px(180)
            ellipsize = android.text.TextUtils.TruncateAt.END
            setTextColor(dimColor)
        })
        box.addView(head)
    }

    private fun row(icon: Int, title: String, subtitle: String? = null): LinearLayout {
        val row = LinearLayout(activity).apply {
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = px(56)
            setPadding(px(24), px(4), px(16), px(4))
            val ripple = TypedValue()
            activity.theme.resolveAttribute(android.R.attr.selectableItemBackground, ripple, true)
            setBackgroundResource(ripple.resourceId)
            isClickable = true
            isFocusable = true
        }
        row.addView(ImageView(activity).apply {
            setImageResource(icon)
            imageTintList = ColorStateList.valueOf(textColor)
            contentDescription = null
        }, LinearLayout.LayoutParams(px(26), px(26)))
        val texts = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        texts.addView(TextView(activity).apply {
            text = title
            textSize = 16f
            setTextColor(textColor)
        })
        if (subtitle != null) texts.addView(TextView(activity).apply {
            text = subtitle
            textSize = 12f
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.MIDDLE
            setTextColor(dimColor)
        })
        row.addView(texts, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { marginStart = px(18) })
        box.addView(row, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        return row
    }

    // обычный пункт: нажатие закрывает меню и выполняет действие
    fun item(icon: Int, title: String, subtitle: String? = null, action: () -> Unit) {
        row(icon, title, subtitle).setOnClickListener { dialog.dismiss(); action() }
    }

    // переключатель: меню остаётся открытым
    fun toggle(icon: Int, title: String, checked: Boolean, onChange: (Boolean) -> Unit) {
        val row = row(icon, title)
        val switch = MaterialSwitch(activity).apply {
            isChecked = checked
            isClickable = false
            isFocusable = false
        }
        row.addView(switch)
        row.setOnClickListener {
            switch.isChecked = !switch.isChecked
            onChange(switch.isChecked)
        }
    }

    // сменное устройство: строка — выбрать образ, круглая кнопка справа — извлечь
    fun media(icon: Int, title: String, current: String?, emptyText: String, ejectText: String, onPick: () -> Unit, onEject: () -> Unit) {
        val row = row(icon, title, current ?: emptyText)
        row.setOnClickListener { dialog.dismiss(); onPick() }
        val container = activity.attrColor(com.google.android.material.R.attr.colorSecondaryContainer)
        val eject = ImageButton(activity).apply {
            setImageResource(R.drawable.ic_m_eject)
            imageTintList = ColorStateList.valueOf(activity.attrColor(com.google.android.material.R.attr.colorOnSecondaryContainer))
            contentDescription = ejectText
            val circle = GradientDrawable().apply { shape = GradientDrawable.OVAL; setColor(container) }
            background = RippleDrawable(ColorStateList.valueOf(ColorUtils.setAlphaComponent(textColor, 0x40)), circle, null)
            isEnabled = current != null
            alpha = if (current != null) 1f else 0.4f
            setOnClickListener { dialog.dismiss(); onEject() }
        }
        row.addView(eject, LinearLayout.LayoutParams(px(46), px(46)).apply { marginStart = px(8) })
    }

    fun show() {
        val metrics = activity.resources.displayMetrics
        val width = minOf(px(480), metrics.widthPixels - px(32))
        val scroll = ScrollView(activity).apply {
            addView(box)
            background = GradientDrawable().apply { cornerRadius = activity.attrDim(R.attr.dbRadius) * 1.4f; setColor(activity.attrColor(R.attr.dbCard)) }
            clipToOutline = true
            isVerticalFadingEdgeEnabled = true
            setFadingEdgeLength(px(28))
            overScrollMode = View.OVER_SCROLL_NEVER
            isScrollbarFadingEnabled = true
        }
        dialog.setContentView(scroll)
        scroll.measure(View.MeasureSpec.makeMeasureSpec(width, View.MeasureSpec.EXACTLY), View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED))
        val height = minOf(scroll.measuredHeight, metrics.heightPixels - px(32))

        val window = dialog.window ?: return
        // размытие экрана машины за меню, где система его поддерживает
        if (android.os.Build.VERSION.SDK_INT >= 31 && activity.windowManager.isCrossWindowBlurEnabled) {
            window.addFlags(WindowManager.LayoutParams.FLAG_BLUR_BEHIND)
            window.attributes = window.attributes.apply { blurBehindRadius = px(24) }
        }
        // окно без фокуса на время показа: иначе система покажет панели и выйдет из полноэкранного режима
        window.setFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE, WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE)
        dialog.show()
        window.setLayout(width, height)
        @Suppress("DEPRECATION")
        window.decorView.systemUiVisibility = activity.window.decorView.systemUiVisibility
        if (android.os.Build.VERSION.SDK_INT >= 30) window.insetsController?.let {
            it.hide(android.view.WindowInsets.Type.systemBars())
            it.systemBarsBehavior = android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        }
        window.clearFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE)
    }
}
