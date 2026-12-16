package com.dimobox

import android.app.Activity
import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.content.res.ColorStateList
import android.graphics.drawable.GradientDrawable
import android.net.Uri
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.CheckBox
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import com.google.android.material.button.MaterialButton
import com.google.android.material.chip.Chip
import com.google.android.material.chip.ChipGroup
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.io.File

internal fun Context.onTelevision(): Boolean {
    val type = resources.configuration.uiMode and android.content.res.Configuration.UI_MODE_TYPE_MASK
    return type == android.content.res.Configuration.UI_MODE_TYPE_TELEVISION
}

// Общие настройки для всех машин (боковое меню → «Общие настройки»)
object Global {
    // папка машины, которая сейчас запущена (её настройки менять нельзя, кроме дискет и CD в окне машины)
    @Volatile var runningVmDir: String? = null
    private fun prefs(ctx: Context) = ctx.getSharedPreferences("global", Context.MODE_PRIVATE)

    // папка, где лежат машины и их жёсткие диски
    fun mouseRotation(ctx: Context) = prefs(ctx).getInt("mouseRotation", 0)
    fun captureMouse(ctx: Context) = prefs(ctx).getBoolean("captureMouse", true)
    fun keyboardLanguage(ctx: Context) = prefs(ctx).getString("keyboardLanguage", "").orEmpty()
    fun vmRoot(ctx: Context): String? = prefs(ctx).getString("vmRoot", null)
    fun builtinKeyboard(ctx: Context) = prefs(ctx).getBoolean("builtinKeyboard", true)
    fun defaultControls(ctx: Context) = ControlProfiles.fixName(prefs(ctx).getString("controls", ControlProfiles.VECTRAS) ?: ControlProfiles.VECTRAS)
    fun haptics(ctx: Context) = prefs(ctx).getBoolean("haptics", true)
    // свёрнутая машина: true — сохранить состояние и ждать (горячий старт, бережёт заряд), false — работать в фоне
    fun pauseInBackground(ctx: Context) = prefs(ctx).getBoolean("pauseInBackground", true)
    // новое USB-устройство: куда без ответа (true — в машину) и сколько секунд ждать (0 — ждать ответа без таймера)
    fun usbTimeout(ctx: Context) = prefs(ctx).getInt("usbTimeout", 10)
    // оформление: тема dark / light / black и основной цвет (Themes.accents)
    fun themeMode(ctx: Context) = prefs(ctx).getString("theme", "aurora") ?: "aurora"
    fun accent(ctx: Context) = prefs(ctx).getString("accent", "blue") ?: "blue"
    // экран приветствия показывается один раз
    fun welcomeShown(ctx: Context) = prefs(ctx).getBoolean("welcomeShown", false)
    fun setWelcomeShown(ctx: Context) = prefs(ctx).edit().putBoolean("welcomeShown", true).apply()

    private const val TELEGRAM = "https://t.me/dimobox_official"
    private const val YOUTUBE = "https://youtube.com/@dimabox_tests?si=reKeA8yHuscPpduN"
    // финансовая поддержка автора
    private const val BOOSTY = "https://boosty.to/dimobox"

    private fun openLink(ctx: Context, url: String) {
        try {
            ctx.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(url)))
        } catch (e: ActivityNotFoundException) {
            Toast.makeText(ctx, url, Toast.LENGTH_LONG).show()
        }
    }

    // места для машин: память телефона, SD-карта (если есть), скрытая память приложения
    fun storageOptions(ctx: Context): List<Pair<String, File>> {
        val list = mutableListOf<Pair<String, File>>()
        ctx.getExternalFilesDirs(null).filterNotNull().forEachIndexed { i, dir ->
            list += (if (i == 0) T.t("Phone storage", "Память телефона", "Пам'ять телефона") else T.t("SD card", "SD-карта", "SD-карта") + " $i") to File(dir, "VMs")
        }
        list += T.t("Private app storage", "Скрытая память приложения", "Прихована пам'ять застосунку") to File(ctx.filesDir, "VMs")
        if (AndroidAccess.publicStorage(ctx)) list += T.t("Survives uninstall: Dimobox/VMs", "Сохраняется после удаления: Dimobox/VMs", "Зберігається після видалення: Dimobox/VMs") to AndroidAccess.durableRoot()
        return list
    }

    fun showSettings(ctx: Context, changed: () -> Unit) {
        val dp = ctx.resources.displayMetrics.density
        val box = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL; setPadding((22 * dp).toInt(), (8 * dp).toInt(), (22 * dp).toInt(), 0) }
        fun caption(s: String) = box.addView(TextView(ctx).apply { text = s; textSize = 15f; setPadding(0, (14 * dp).toInt(), 0, (4 * dp).toInt()) })

        // оформление: тема и основной цвет (применяются по OK, сразу на всех экранах)
        caption(ctx.getString(R.string.appearance))
        val themeIds = listOf("aurora", "sunset", "mint", "terminal", "aero", "xp", "win95", "dark", "light", "black")
        val themeNames = listOf(T.t("Aurora", "Аврора", "Аврора"), T.t("Sunset", "Закат", "Захід"),
            T.t("Mint paper", "Мятная бумага", "М'ятний папір"), T.t("Terminal", "Терминал", "Термінал"),
            "Aero", "Windows XP", "Windows 95",
            ctx.getString(R.string.theme_dark), ctx.getString(R.string.theme_light), ctx.getString(R.string.theme_black))
        val swatches = LinearLayout(ctx)
        var pickedTheme = themeMode(ctx)
        var pickedAccent = accent(ctx)
        val themeChips = ChipGroup(ctx).apply { isSingleSelection = true; isSelectionRequired = true; chipSpacingVertical = 0 }
        themeIds.forEachIndexed { i, id ->
            themeChips.addView(Chip(ctx).apply {
                text = themeNames[i]
                isCheckable = true
                this.id = View.generateViewId()
                isChecked = id == pickedTheme
                setOnCheckedChangeListener { _, on ->
                    if (on) {
                        pickedTheme = id
                        swatches.animate().alpha(if (id in Themes.signature) 0.3f else 1f).setDuration(160).start()
                    }
                }
            })
        }
        box.addView(themeChips)
        box.addView(TextView(ctx).apply {
            text = ctx.getString(R.string.accent_title)
            textSize = 13f
            alpha = 0.7f
            setPadding(0, (8 * dp).toInt(), 0, (6 * dp).toInt())
        })
        val onAccent = ctx.attrColor(R.attr.dbOnAccent)
        swatches.alpha = if (pickedTheme in Themes.signature) 0.3f else 1f
        val checks = mutableListOf<ImageView>()
        Themes.accents.forEach { a ->
            val mark = ImageView(ctx).apply {
                setImageResource(R.drawable.ic_m_check)
                imageTintList = ColorStateList.valueOf(onAccent)
                visibility = if (a.id == pickedAccent) View.VISIBLE else View.INVISIBLE
            }
            checks += mark
            val circle = FrameLayout(ctx).apply {
                background = GradientDrawable().apply { shape = GradientDrawable.OVAL; setColor(Themes.preview(ctx, a)) }
                contentDescription = ctx.getString(a.title)
                addView(mark, FrameLayout.LayoutParams((20 * dp).toInt(), (20 * dp).toInt(), Gravity.CENTER))
                setOnClickListener {
                    pickedAccent = a.id
                    checks.forEachIndexed { i, c -> c.visibility = if (Themes.accents[i].id == a.id) View.VISIBLE else View.INVISIBLE }
                }
            }
            swatches.addView(circle, LinearLayout.LayoutParams((36 * dp).toInt(), (36 * dp).toInt()).apply { marginEnd = (8 * dp).toInt() })
        }
        box.addView(swatches)

        caption(T.t("Folder for virtual machines and hard disks", "Папка для виртуальных машин и жёстких дисков", "Тека для віртуальних машин і дисків"))
        val options = storageOptions(ctx)
        val current = VmStore.root(ctx).absolutePath
        val group = RadioGroup(ctx)
        options.forEachIndexed { i, (label, dir) ->
            val free = (dir.parentFile ?: dir).let { it.mkdirs(); it.usableSpace / (1024L * 1024 * 1024) }
            group.addView(RadioButton(ctx).apply { id = 300 + i; text = "$label — $free ${T.t("GB", "ГБ", "ГБ")}\n${dir.absolutePath}"; textSize = 13f; isChecked = dir.absolutePath == current })
        }
        box.addView(group)
        box.addView(TextView(ctx).apply {
            text = T.t("Machines already created stay in the old folder.", "Уже созданные машины остаются в старой папке.", "Вже створені машини лишаються у старій теці.")
            textSize = 12f; alpha = 0.7f
        })

        caption(T.t("Controls", "Управление", "Керування"))
        val rotation = android.widget.Spinner(ctx).apply {
            val labels = arrayOf("0°", "90°", "180°", "270°",
                T.t("Follow display rotation", "По повороту экрана", "За поворотом екрана"),
                T.t("Reverse display rotation", "Против поворота экрана", "Проти повороту екрана"))
            adapter = android.widget.ArrayAdapter(ctx, android.R.layout.simple_spinner_dropdown_item, labels)
            setSelection(mouseRotation(ctx).coerceIn(labels.indices))
        }
        caption(T.t("External mouse axis correction", "Поправка осей внешней мыши", "Поправка осей зовнішньої миші"))
        box.addView(rotation)
        val capture = CheckBox(ctx).apply {
            text = T.t("Capture external mouse (Android 8+)", "Захватывать внешнюю мышь (Android 8+)", "Захоплювати зовнішню мишу (Android 8+)")
            isChecked = captureMouse(ctx)
        }
        box.addView(capture)
        val access = MaterialButton(ctx).apply {
            text = T.t("Android access and data retention", "Доступ Android и сохранение данных", "Доступ Android і збереження даних")
            setOnClickListener { AndroidAccess.show(ctx) }
        }
        box.addView(access)
        val builtin = CheckBox(ctx).apply {
            text = T.t("Built-in PC keyboard by default", "Встроенная клавиатура ПК по умолчанию", "Вбудована клавіатура ПК за замовчуванням")
            isChecked = builtinKeyboard(ctx)
        }
        box.addView(builtin)
        caption(T.t("Second PC keyboard layout", "Вторая раскладка клавиатуры ПК", "Друга розкладка клавіатури ПК"))
        val layouts = SecondLayout.languages
        val language = android.widget.Spinner(ctx).apply {
            val auto = T.t("Android language, otherwise Russian", "Язык Android, иначе русский", "Мова Android, інакше російська")
            val names = layouts.map { if (it.isEmpty()) auto else java.util.Locale(it).getDisplayLanguage(java.util.Locale(it)) }
            adapter = android.widget.ArrayAdapter(ctx, android.R.layout.simple_spinner_dropdown_item, names)
            setSelection(layouts.indexOf(keyboardLanguage(ctx)).coerceAtLeast(0))
        }
        box.addView(language)
        box.addView(TextView(ctx).apply {
            text = T.t("Enable this layout in the guest OS. The language key sends Alt+Shift.",
                "Добавьте эту раскладку в гостевой ОС. Клавиша языка посылает Alt+Shift.",
                "Додайте цю розкладку в гостьовій ОС. Клавіша мови надсилає Alt+Shift.")
            textSize = 12f; alpha = 0.7f
        })
        val haptic = CheckBox(ctx).apply { text = T.t("Vibrate on button press", "Вибрация при нажатии кнопок", "Вібрація при натисканні"); isChecked = haptics(ctx) }
        box.addView(haptic)
        caption(T.t("When the app is minimized", "Когда приложение свёрнуто", "Коли застосунок згорнуто"))
        val pauseBg = CheckBox(ctx).apply {
            text = T.t("Pause the machine and save its state (fast start even if Android closes the app)",
                "Ставить машину на паузу и сохранять состояние (быстрый старт, даже если Android закроет приложение)",
                "Ставити машину на паузу і зберігати стан (швидкий старт, навіть якщо Android закриє застосунок)")
            isChecked = pauseInBackground(ctx)
        }
        box.addView(pauseBg)
        box.addView(TextView(ctx).apply {
            text = T.t("Off: the machine keeps working in the background (downloads, installation), but uses battery.",
                "Выключено: машина продолжает работать в фоне (загрузки, установка), но тратит заряд.",
                "Вимкнено: машина працює у фоні (завантаження, встановлення), але витрачає заряд.")
            textSize = 12f; alpha = 0.7f
        })
        caption(T.t("USB device connected while a VM runs", "USB-устройство подключили во время работы машины", "USB-пристрій підключили під час роботи машини"))
        box.addView(TextView(ctx).apply {
            text = T.t("USB devices stay in Android until you explicitly connect them to the VM. Close the prompt after",
                "Без вашего подтверждения устройство останется в Android. Время показа запроса",
                "Без вашого підтвердження пристрій залишиться в Android. Час показу запиту")
            textSize = 12f; alpha = 0.7f
        })
        val timeouts = listOf(5, 10, 20, 30, 0)
        val usbWait = RadioGroup(ctx).apply { orientation = RadioGroup.HORIZONTAL }
        timeouts.forEachIndexed { i, s ->
            usbWait.addView(RadioButton(ctx).apply {
                id = 710 + i
                text = if (s == 0) T.t("no timer", "без таймера", "без таймера") else T.t("$s s", "$s с", "$s с")
                isChecked = s == usbTimeout(ctx)
            })
        }
        box.addView(HorizontalScrollView(ctx).apply { addView(usbWait) })
        caption(T.t("On-screen buttons for new machines", "Экранные кнопки для машин", "Екранні кнопки для машин"))
        val names = listOf("") + ControlProfiles.names(ctx)
        val sets = RadioGroup(ctx)
        names.forEachIndexed { i, n ->
            sets.addView(RadioButton(ctx).apply { id = 500 + i; text = if (n.isEmpty()) T.t("None", "Нет", "Немає") else n; isChecked = n == defaultControls(ctx) })
        }
        box.addView(sets)

        // официальные каналы разработчика
        box.addView(View(ctx).apply { setBackgroundColor(ctx.attrColor(R.attr.dbCardStroke)) },
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, (1 * dp).toInt()).apply { topMargin = (16 * dp).toInt() })
        box.addView(TextView(ctx).apply {
            text = ctx.getString(R.string.channels_text)
            textSize = 14f
            setTextColor(ctx.attrColor(R.attr.dbText))
            setPadding(0, (12 * dp).toInt(), 0, (6 * dp).toInt())
        })
        val channels = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL; setPadding(0, 0, 0, (10 * dp).toInt()) }
        fun channel(title: Int, icon: Int, color: Int, url: String) = channels.addView(MaterialButton(ctx, null, com.google.android.material.R.attr.materialButtonOutlinedStyle).apply {
            text = ctx.getString(title)
            isAllCaps = false
            setIconResource(icon)
            iconTint = ColorStateList.valueOf(color)
            setTextColor(ctx.attrColor(R.attr.dbText))
            setOnClickListener { openLink(ctx, url) }
        }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        channel(R.string.channel_telegram, R.drawable.ic_m_telegram, 0xFF29A9EB.toInt(), TELEGRAM)
        channel(R.string.channel_youtube, R.drawable.ic_m_youtube, 0xFFFF3B30.toInt(), YOUTUBE)
        channel(R.string.channel_boosty, R.drawable.ic_m_heart, 0xFFF15F2C.toInt(), BOOSTY)
        box.addView(channels)

        MaterialAlertDialogBuilder(ctx).setTitle(T.t("General settings", "Общие настройки", "Загальні налаштування"))
            .setView(ScrollView(ctx).apply { addView(box) })
            .setPositiveButton("OK") { _, _ ->
                val e = prefs(ctx).edit()
                options.getOrNull(group.checkedRadioButtonId - 300)?.let { e.putString("vmRoot", it.second.absolutePath) }
                e.putInt("mouseRotation", rotation.selectedItemPosition)
                e.putBoolean("captureMouse", capture.isChecked)
                e.putBoolean("builtinKeyboard", builtin.isChecked)
                e.putString("keyboardLanguage", layouts[language.selectedItemPosition])
                e.putBoolean("haptics", haptic.isChecked)
                e.putBoolean("pauseInBackground", pauseBg.isChecked)
                timeouts.getOrNull(usbWait.checkedRadioButtonId - 710)?.let { e.putInt("usbTimeout", it) }
                names.getOrNull(sets.checkedRadioButtonId - 500)?.let { e.putString("controls", it) }
                val restyle = pickedTheme != themeMode(ctx) || pickedAccent != accent(ctx)
                e.putString("theme", pickedTheme)
                e.putString("accent", pickedAccent)
                e.apply()
                changed()
                if (restyle) (ctx as? Activity)?.recreate()
            }
            .setNegativeButton(R.string.cancel, null).show()
    }

    fun showAbout(ctx: Context) {
        val version = try { ctx.packageManager.getPackageInfo(ctx.packageName, 0).versionName } catch (e: Exception) { "?" }
        MaterialAlertDialogBuilder(ctx).setTitle("Dimobox Virtual PC $version")
            .setMessage(T.t(
                "PC emulator: x86 / x86-64 processor, BIOS, VGA/VESA, IDE/AHCI, Sound Blaster 16, AC'97, Intel HD Audio, network with NAT.\n\nRuns DOS, Windows 95-11, Linux and its own Dimobox Core shell.\n\nEngine: ${if (NativeBridge.hasJit()) "JIT" else "interpreter"}",
                "Эмулятор ПК: процессор x86 / x86-64, BIOS, VGA/VESA, IDE/AHCI, Sound Blaster 16, AC'97, Intel HD Audio, сеть с NAT.\n\nЗапускает DOS, Windows 95–11, Linux и свою оболочку Dimobox Core.\n\nДвижок: ${if (NativeBridge.hasJit()) "JIT" else "интерпретатор"}",
                "Емулятор ПК: процесор x86 / x86-64, BIOS, VGA/VESA, IDE/AHCI, Sound Blaster 16, AC'97, Intel HD Audio, мережа з NAT.\n\nЗапускає DOS, Windows 95–11, Linux і власну оболонку Dimobox Core.\n\nРушій: ${if (NativeBridge.hasJit()) "JIT" else "інтерпретатор"}"))
            .setPositiveButton("OK", null).show()
    }
}
