package com.dimobox

import android.content.Context
import android.content.res.ColorStateList
import android.text.InputType
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.ArrayAdapter
import android.widget.LinearLayout
import android.widget.TextView
import com.google.android.material.button.MaterialButton
import com.google.android.material.card.MaterialCardView
import com.google.android.material.chip.Chip
import com.google.android.material.chip.ChipGroup
import com.google.android.material.materialswitch.MaterialSwitch
import com.google.android.material.slider.Slider
import com.google.android.material.textfield.MaterialAutoCompleteTextView
import com.google.android.material.textfield.TextInputEditText
import com.google.android.material.textfield.TextInputLayout
import java.util.Locale

// Перевод строк интерфейса без ресурсов: русский и украинский — в коде,
// остальные языки — словари assets/lang/<язык>.tsv (английский ключ -> перевод)
object T {
    private val lang = Locale.getDefault().language
    private var table: Map<String, String> = emptyMap()
    private var patterns: List<Pair<Regex, String>> = emptyList()
    private val cache = HashMap<String, String>()

    fun init(ctx: Context) {
        if (lang == "ru" || lang == "uk" || lang == "en") return
        val map = HashMap<String, String>()
        val list = ArrayList<Pair<Regex, String>>()
        try {
            ctx.assets.open("lang/$lang.tsv").bufferedReader().useLines { lines ->
                for (line in lines) {
                    val tab = line.indexOf('\t')
                    if (tab <= 0) continue
                    val key = line.substring(0, tab).replace("\\n", "\n")
                    val value = line.substring(tab + 1).replace("\\n", "\n")
                    if (key.contains("{0}")) {
                        // строка с числом: «Video memory: {0} MB» -> шаблон поиска
                        val re = key.split("{0}").joinToString("(.*?)") { Regex.escape(it) }
                        list.add(Regex(re, RegexOption.DOT_MATCHES_ALL) to value)
                    } else {
                        map[key] = value
                    }
                }
            }
        } catch (e: Exception) {
            // нет словаря для этого языка — остаётся английский
        }
        table = map
        patterns = list
    }

    fun t(en: String, ru: String, uk: String = ru): String = when (lang) {
        "ru" -> ru
        "uk" -> uk
        "en" -> en
        else -> other(en)
    }

    private fun other(en: String): String {
        table[en]?.let { return it }
        if (patterns.isEmpty()) return en
        synchronized(cache) { cache[en]?.let { return it } }
        var result = en
        for ((re, value) in patterns) {
            val m = re.matchEntire(en) ?: continue
            result = value.replace("{0}", m.groupValues[1])
            break
        }
        synchronized(cache) { if (cache.size < 500) cache[en] = result }
        return result
    }
}

// Конструктор формы настроек: секции-карточки, переключатели, ползунки, списки, выбор файлов
class Form(private val ctx: Context, private var root: LinearLayout) {
    private val dp = ctx.resources.displayMetrics.density
    private var body: LinearLayout = root

    private fun px(v: Int) = (v * dp).toInt()

    // дальше секции добавляются в другой контейнер (страница раздела)
    fun into(container: LinearLayout) {
        root = container
        body = container
    }

    fun section(title: String, subtitle: String? = null) {
        val card = MaterialCardView(ctx).apply {
            radius = ctx.attrDim(R.attr.dbRadius)
            cardElevation = 0f
            setCardBackgroundColor(ctx.attrColor(R.attr.dbCard))
            strokeColor = ctx.attrColor(R.attr.dbCardStroke)
            strokeWidth = px(1)
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                topMargin = px(14)
            }
        }
        val inner = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(px(18), px(14), px(18), px(14))
        }
        inner.addView(TextView(ctx).apply {
            text = title
            textSize = 16f
            setTextColor(ctx.attrColor(R.attr.dbAccent))
            paint.isFakeBoldText = true
        })
        if (subtitle != null) inner.addView(hint(subtitle))
        card.addView(inner)
        root.addView(card)
        body = inner
    }

    private fun hint(text: String) = TextView(ctx).apply {
        this.text = text
        textSize = 12f
        setTextColor(ctx.attrColor(R.attr.dbTextDim))
        setPadding(0, px(2), 0, px(4))
    }

    fun note(text: String) = body.addView(hint(text))

    // произвольный элемент в текущую секцию
    fun custom(view: View) = body.addView(view)

    fun text(label: String, value: String, numeric: Boolean = false): TextInputEditText {
        val layout = TextInputLayout(ctx, null, com.google.android.material.R.attr.textInputOutlinedStyle).apply {
            this.hint = label
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { topMargin = px(8) }
        }
        val edit = TextInputEditText(layout.context).apply {
            setText(value)
            maxLines = 1
            inputType = if (numeric) InputType.TYPE_CLASS_NUMBER or InputType.TYPE_NUMBER_FLAG_SIGNED else InputType.TYPE_CLASS_TEXT
        }
        layout.addView(edit)
        body.addView(layout)
        return edit
    }

    fun switch(label: String, checked: Boolean, help: String? = null): MaterialSwitch {
        val s = MaterialSwitch(ctx).apply {
            text = label
            isChecked = checked
            setTextColor(ctx.attrColor(R.attr.dbText))
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { topMargin = px(4) }
        }
        body.addView(s)
        if (help != null) body.addView(hint(help))
        return s
    }

    // ползунок по списку значений; label(value) — подпись
    class Choice(private val read: () -> Int, val select: (Int) -> Unit) : () -> Int {
        override fun invoke() = read()
    }

    fun slider(values: List<Int>, current: Int, label: (Int) -> String): Choice {
        val title = TextView(ctx).apply {
            setTextColor(ctx.attrColor(R.attr.dbText))
            setPadding(0, px(10), 0, 0)
        }
        val index = values.indexOfFirst { it >= current }.let { if (it < 0) values.size - 1 else it }
        val slider = Slider(ctx).apply {
            valueFrom = 0f
            valueTo = (values.size - 1).toFloat().coerceAtLeast(1f)
            stepSize = 1f
            value = index.toFloat()
            setLabelFormatter { label(values[it.toInt()]) }
        }
        title.text = label(values[index])
        slider.addOnChangeListener { _, v, _ -> title.text = label(values[v.toInt()]) }
        body.addView(title)
        body.addView(slider)
        return Choice({ values[slider.value.toInt()] }) { value ->
            slider.value = values.indexOf(value).also { require(it >= 0) }.toFloat()
        }
    }

    // выпадающий список: возвращает номер выбранного пункта
    fun dropdown(label: String, items: List<String>, selected: Int): Choice {
        val layout = TextInputLayout(ctx, null, com.google.android.material.R.attr.textInputOutlinedExposedDropdownMenuStyle).apply {
            this.hint = label
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { topMargin = px(10) }
        }
        var chosen = selected.coerceIn(0, items.size - 1)
        val view = MaterialAutoCompleteTextView(layout.context).apply {
            inputType = InputType.TYPE_NULL
            setAdapter(ArrayAdapter(ctx, android.R.layout.simple_list_item_1, items))
            setText(items[chosen], false)
            setOnItemClickListener { _, _, position, _ -> chosen = position }
        }
        layout.addView(view)
        body.addView(layout)
        return Choice({ chosen }) { index ->
            view.setText(items[index], false)
            chosen = index
        }
    }

    fun chips(items: List<Pair<String, String>>, selected: String, onPick: (String) -> Unit): ChipGroup {
        val group = ChipGroup(ctx).apply { isSingleSelection = true; isSelectionRequired = true }
        for ((id, title) in items) {
            val chip = Chip(ctx).apply {
                text = title
                isCheckable = true
                this.id = View.generateViewId()
                tag = id
                isChecked = id == selected
            }
            chip.setOnCheckedChangeListener { _, c -> if (c) onPick(id) }
            group.addView(chip)
        }
        body.addView(group)
        return group
    }

    // строка «имя файла  [Убрать] [Выбрать…]»
    // заметная кнопка действия внутри раздела
    fun action(label: String, onClick: () -> Unit): MaterialButton {
        val button = MaterialButton(ctx, null, com.google.android.material.R.attr.materialButtonOutlinedStyle).apply {
            text = label
            setOnClickListener { onClick() }
        }
        body.addView(button, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { topMargin = px(4) })
        return button
    }

    fun file(label: String, name: String?, onPick: () -> Unit, onClear: () -> Unit): TextView {
        body.addView(TextView(ctx).apply {
            text = label
            setTextColor(ctx.attrColor(R.attr.dbTextDim))
            textSize = 12f
            setPadding(0, px(10), 0, 0)
        })
        val row = LinearLayout(ctx).apply { gravity = Gravity.CENTER_VERTICAL }
        val tv = TextView(ctx).apply {
            text = name ?: T.t("none", "нет", "немає")
            setTextColor(ctx.attrColor(R.attr.dbText))
            maxLines = 2
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        }
        val clear = MaterialButton(ctx, null, com.google.android.material.R.attr.borderlessButtonStyle).apply {
            text = T.t("Remove", "Убрать", "Прибрати")
            setOnClickListener { onClear() }
        }
        val pick = MaterialButton(ctx).apply {
            text = T.t("Choose…", "Выбрать…", "Вибрати…")
            backgroundTintList = ColorStateList.valueOf(ctx.attrColor(R.attr.dbSurface))
            setTextColor(ctx.attrColor(R.attr.dbAccent))
            setOnClickListener { onPick() }
        }
        // имя файла — своей строкой: на узком экране кнопки сжимали его до пары букв
        tv.layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
        body.addView(tv)
        row.gravity = Gravity.END or Gravity.CENTER_VERTICAL
        row.addView(clear)
        row.addView(pick)
        body.addView(row, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        return tv
    }
}
