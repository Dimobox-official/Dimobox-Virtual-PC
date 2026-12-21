package com.dimobox

import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.provider.OpenableColumns
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.appbar.MaterialToolbar
import com.google.android.material.button.MaterialButton
import java.io.File
import java.text.NumberFormat

// Настройки виртуальной машины: всё, что понимает vm.cfg (общий с Windows), плюс управление на телефоне (android.cfg)
class VmEditActivity : AppCompatActivity() {
    private var vm: Vm? = null
    private var os = "core"
    private val picked = HashMap<String, Pair<String?, String?>>()
    private val names = HashMap<String, TextView>()
    private var pickKind = "cd"

    // свой значок машины: выбранная картинка (сохраняется в папку ВМ как icon.png) или «убрать»
    private var pendingIcon: android.graphics.Bitmap? = null
    private var iconRemoved = false
    private var iconPreview: android.widget.ImageView? = null

    private val iconPicker = registerForActivityResult(ActivityResultContracts.GetContent()) { uri: Uri? ->
        if (uri == null) return@registerForActivityResult
        try {
            val src = contentResolver.openInputStream(uri)!!.use { android.graphics.BitmapFactory.decodeStream(it) }
            // квадрат по центру, 256x256
            val side = minOf(src.width, src.height)
            val square = android.graphics.Bitmap.createBitmap(src, (src.width - side) / 2, (src.height - side) / 2, side, side)
            pendingIcon = android.graphics.Bitmap.createScaledBitmap(square, 256, 256, true)
            iconRemoved = false
            iconPreview?.setImageBitmap(pendingIcon)
        } catch (e: Exception) {
            Toast.makeText(this, T.t("Not a picture", "Это не картинка", "Це не зображення"), Toast.LENGTH_SHORT).show()
        }
    }

    // разделы настроек (как в Vectras): список -> отдельная страница
    private class Category(val title: String, val icon: Int, val page: LinearLayout, val summary: () -> String) {
        var subtitle: TextView? = null
    }
    private val categories = ArrayList<Category>()
    private var menuView: LinearLayout? = null
    private var openPage: Category? = null
    private var toolbarView: MaterialToolbar? = null
    private var vmTitle = ""
    private var scrollView: ScrollView? = null

    private fun showMenu() {
        openPage = null
        for (c in categories) {
            c.page.visibility = android.view.View.GONE
            c.subtitle?.text = c.summary()
        }
        menuView?.visibility = android.view.View.VISIBLE
        toolbarView?.title = vmTitle
        scrollView?.scrollTo(0, 0)
    }

    private fun showPage(c: Category) {
        openPage = c
        menuView?.visibility = android.view.View.GONE
        for (o in categories) o.page.visibility = if (o === c) android.view.View.VISIBLE else android.view.View.GONE
        toolbarView?.title = c.title
        scrollView?.scrollTo(0, 0)
    }

    private fun menuRow(c: Category): android.view.View {
        val dp = resources.displayMetrics.density
        val card = com.google.android.material.card.MaterialCardView(this).apply {
            radius = attrDim(R.attr.dbRadius) * 0.9f
            cardElevation = 0f
            setCardBackgroundColor(attrColor(R.attr.dbCard))
            strokeColor = attrColor(R.attr.dbCardStroke)
            strokeWidth = (1 * dp).toInt()
            isClickable = true
            isFocusable = true
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { topMargin = (10 * dp).toInt() }
            setOnClickListener { showPage(c) }
        }
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = android.view.Gravity.CENTER_VERTICAL
            setPadding((16 * dp).toInt(), (14 * dp).toInt(), (16 * dp).toInt(), (14 * dp).toInt())
        }
        row.addView(android.widget.ImageView(this).apply {
            setImageResource(c.icon)
            imageTintList = android.content.res.ColorStateList.valueOf(attrColor(R.attr.dbOnAccent))
            scaleType = android.widget.ImageView.ScaleType.CENTER_INSIDE
            setPadding((11 * dp).toInt(), (11 * dp).toInt(), (11 * dp).toInt(), (11 * dp).toInt())
            setBackgroundResource(R.drawable.bg_card_icon)
            layoutParams = LinearLayout.LayoutParams((48 * dp).toInt(), (48 * dp).toInt())
        })
        val texts = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { marginStart = (14 * dp).toInt() }
        }
        texts.addView(TextView(this).apply {
            text = c.title
            textSize = 16f
            setTextColor(attrColor(R.attr.dbText))
            paint.isFakeBoldText = true
        })
        val sub = TextView(this).apply {
            textSize = 12f
            setTextColor(attrColor(R.attr.dbTextDim))
            maxLines = 2
            ellipsize = android.text.TextUtils.TruncateAt.END
        }
        texts.addView(sub)
        c.subtitle = sub
        row.addView(texts)
        row.addView(TextView(this).apply {
            text = "›"
            textSize = 26f
            setTextColor(attrColor(R.attr.dbAccent))
        })
        card.addView(row)
        return card
    }

    // общая папка: путь в памяти телефона (ядро открывает её обычными файлами)
    private var sharedPath = ""
    private var sharedLabel: TextView? = null

    private val folderPicker = registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri: Uri? ->
        if (uri == null) return@registerForActivityResult
        // content://…/tree/primary:Download/Games -> /storage/emulated/0/Download/Games; SD-карта: XXXX-XXXX:путь -> /storage/XXXX-XXXX/путь
        val doc = android.provider.DocumentsContract.getTreeDocumentId(uri)
        val volume = doc.substringBefore(':')
        val rel = doc.substringAfter(':', "")
        val base = if (volume == "primary") android.os.Environment.getExternalStorageDirectory().absolutePath else "/storage/$volume"
        setShared(if (rel.isEmpty()) base else "$base/$rel")
    }

    private fun setShared(path: String) {
        sharedPath = path
        sharedLabel?.text = path.ifEmpty { T.t("none", "нет", "немає") }
        if (path.isNotEmpty()) {
            java.io.File(path).mkdirs()
            askAllFiles()
        }
    }

    // Android 11+: без «Доступа ко всем файлам» ядро не увидит файлы общей папки
    private fun askAllFiles() {
        val appDir = getExternalFilesDir(null)?.absolutePath ?: ""
        if (sharedPath.startsWith(appDir) || android.os.Build.VERSION.SDK_INT < 30 || android.os.Environment.isExternalStorageManager()) {
            if (android.os.Build.VERSION.SDK_INT < 30 && checkSelfPermission(android.Manifest.permission.WRITE_EXTERNAL_STORAGE) != android.content.pm.PackageManager.PERMISSION_GRANTED)
                requestPermissions(arrayOf(android.Manifest.permission.READ_EXTERNAL_STORAGE, android.Manifest.permission.WRITE_EXTERNAL_STORAGE), 7)
            return
        }
        com.google.android.material.dialog.MaterialAlertDialogBuilder(this)
            .setMessage(T.t("To use a shared folder in phone storage, allow Dimobox «Access to all files».",
                "Чтобы машина видела общую папку в памяти телефона, разрешите Dimobox «Доступ ко всем файлам».",
                "Щоб машина бачила спільну теку, дозвольте Dimobox «Доступ до всіх файлів»."))
            .setPositiveButton(T.t("Allow", "Разрешить", "Дозволити")) { _, _ ->
                try {
                    startActivity(android.content.Intent(android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:$packageName")))
                } catch (e: Exception) {
                    startActivity(android.content.Intent(android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION))
                }
            }
            .setNegativeButton(R.string.cancel, null).show()
    }

    private fun chooseShared() {
        val dimobox = java.io.File(android.os.Environment.getExternalStorageDirectory(), "Dimobox/Shared").absolutePath
        val hidden = java.io.File(getExternalFilesDir(null) ?: filesDir, "Shared").absolutePath
        val items = arrayOf(T.t("Phone storage: ", "Память телефона: ", "Пам'ять телефона: ") + "Dimobox/Shared",
            T.t("Choose another folder…", "Выбрать другую папку…", "Вибрати іншу теку…"),
            T.t("App folder (no permission needed)", "Папка приложения (без разрешений)", "Тека застосунку (без дозволів)") + "\n" + hidden)
        com.google.android.material.dialog.MaterialAlertDialogBuilder(this).setTitle(T.t("Shared folder", "Общая папка", "Спільна тека"))
            .setItems(items) { _, w ->
                when (w) {
                    0 -> setShared(dimobox)
                    1 -> folderPicker.launch(null)
                    else -> setShared(hidden)
                }
            }.show()
    }

    private val picker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? ->
        if (uri == null) return@registerForActivityResult
        try {
            contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION or
                (if (pickKind in setOf("cd", "biosRom", "uefiImage")) 0 else Intent.FLAG_GRANT_WRITE_URI_PERMISSION))
        } catch (e: Exception) {
            try { contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION) } catch (_: Exception) {}
        }
        picked[pickKind] = uri.toString() to displayName(uri)
        names[pickKind]?.text = picked[pickKind]?.second
    }

    private fun importFirmware(folder: File, key: String, uri: Uri): String {
        val isBios = key == "biosRom"
        val limit = if (isBios) 512 * 1024 else 16 * 1024 * 1024
        val file = File.createTempFile(if (isBios) "bios-" else "uefi-", ".bin", folder)
        try {
            val input = contentResolver.openInputStream(uri) ?: error("Firmware file is unavailable")
            var size = 0
            input.use { source ->
                file.outputStream().use { destination ->
                    val buffer = ByteArray(64 * 1024)
                    while (true) {
                        val count = source.read(buffer)
                        if (count < 0) break
                        require(count <= limit - size)
                        destination.write(buffer, 0, count)
                        size += count
                    }
                }
            }
            require(if (isBios) size in listOf(65536, 131072, 262144, 524288)
                else size >= 131072 && size % 4096 == 0)
            return file.name
        } catch (e: Exception) {
            file.delete()
            throw e
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        Themes.apply(this)
        super.onCreate(savedInstanceState)

        vm = intent.getStringExtra("vm")?.let { Vm(File(it)) }
        val v = vm
        os = v?.os ?: intent.getStringExtra("os") ?: "core"
        val t0 = template(os)

        val outer = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setBackgroundColor(attrColor(R.attr.dbBg)) }
        val toolbar = MaterialToolbar(this).apply {
            title = v?.name ?: T.t("New VM", "Новая ВМ", "Нова ВМ")
            setTitleTextColor(attrColor(R.attr.dbOnHeader))
            background = Themes.header(this@VmEditActivity)
            setNavigationIcon(androidx.appcompat.R.drawable.abc_ic_ab_back_material)
            navigationIcon?.mutate()?.setTint(attrColor(R.attr.dbOnHeader))
            setNavigationOnClickListener { finish() }
        }
        outer.addView(toolbar)
        toolbarView = toolbar
        vmTitle = v?.name ?: T.t("New VM", "Новая ВМ", "Нова ВМ")
        toolbar.setNavigationOnClickListener { if (openPage != null) showMenu() else finish() }
        onBackPressedDispatcher.addCallback(this, object : androidx.activity.OnBackPressedCallback(true) {
            override fun handleOnBackPressed() { if (openPage != null) showMenu() else finish() }
        })
        val scroll = ScrollView(this)
        scrollView = scroll
        val content = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setPadding(36, 8, 36, 40) }
        val menu = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        content.addView(menu)
        menuView = menu
        scroll.addView(content)
        outer.addView(scroll, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f))
        val save = MaterialButton(this).apply {
            text = if (v == null) T.t("Create", "Создать", "Створити") else T.t("Save", "Сохранить", "Зберегти")
            cornerRadius = if (Themes.isSignature(this@VmEditActivity) && Global.themeMode(this@VmEditActivity) in setOf("win95", "xp")) attrDim(R.attr.dbBtnRadius).toInt() else 40
            setTextColor(attrColor(R.attr.dbOnAccent))
            backgroundTintList = android.content.res.ColorStateList.valueOf(attrColor(R.attr.dbAccent))
        }
        outer.addView(save, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, (60 * resources.displayMetrics.density).toInt()).apply {
            setMargins(36, 16, 36, 28)
        })
        setContentView(outer)

        val f = Form(this, content)
        // новая страница раздела: дальше форма пишет в неё
        fun page(title: String, icon: Int, summary: () -> String) {
            val p = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; visibility = android.view.View.GONE }
            content.addView(p)
            categories += Category(title, icon, p, summary)
            f.into(p)
        }
        val summaries = HashMap<String, () -> String>()
        val cfg = v?.cfg ?: LinkedHashMap()
        fun flag(k: String, d: Boolean) = cfg[k]?.let { it == "1" } ?: d
        fun num(k: String, d: Int) = cfg[k]?.toIntOrNull() ?: d
        val ui = v?.android ?: LinkedHashMap()

        // ---- основное ----
        page(T.t("General", "Основное", "Основне"), R.drawable.ic_m_label) { summaries["general"]?.invoke() ?: "" }
        f.section(T.t("General", "Основное", "Основне"))
        val name = f.text(T.t("Name", "Имя", "Ім'я"), v?.name ?: intent.getStringExtra("name") ?: "VM ${VmStore.list(this).size + 1}")
        f.note(T.t("System template (fills memory, disk and devices)", "Шаблон системы (заполняет память, диск и устройства)",
            "Шаблон системи (заповнює пам'ять, диск і пристрої)"))
        // Длинный список шаблонов открывается отдельно, чтобы не растягивать форму.
        val templateButton = com.google.android.material.button.MaterialButton(this).apply {
            text = "Шаблон: ${template(os).title}"
            setOnClickListener {
                com.google.android.material.dialog.MaterialAlertDialogBuilder(this@VmEditActivity)
                    .setTitle("Готовая конфигурация ОС")
                    .setSingleChoiceItems(OS_TEMPLATES.map { it.title }.toTypedArray(), OS_TEMPLATES.indexOfFirst { it.id == os }) { dialog, index ->
                        val selected = OS_TEMPLATES[index].id
                        dialog.dismiss()
                        if (v == null && selected != os) {
                            intent.putExtra("os", selected)
                            recreate()
                        }
                        os = selected
                        text = "Шаблон: ${template(os).title}"
                    }
                    .setNegativeButton(android.R.string.cancel, null).show()
            }
        }
        f.custom(templateButton)
        f.note("Профиль задаёт начальные параметры оборудования. ISO выбирается отдельно. Запуск всех версий ОС не проверен. Для Android нужен образ x86/x86-64, не прошивка телефона.")
        summaries["general"] = { template(os).title }

        // свой значок машины
        f.section(T.t("VM icon", "Значок машины", "Значок машини"),
            T.t("Any picture from the phone: shown on the VM card", "Любая картинка с телефона — будет на карточке машины", "Будь-яке зображення з телефона"))
        run {
            val dp = resources.displayMetrics.density
            val row = LinearLayout(this).apply { gravity = android.view.Gravity.CENTER_VERTICAL; setPadding(0, (8 * dp).toInt(), 0, 0) }
            val preview = android.widget.ImageView(this).apply {
                layoutParams = LinearLayout.LayoutParams((72 * dp).toInt(), (72 * dp).toInt())
                scaleType = android.widget.ImageView.ScaleType.CENTER_CROP
                setBackgroundResource(R.drawable.bg_card_icon)
                clipToOutline = true
            }
            val existing = v?.let { File(it.dir, "icon.png") }?.takeIf { it.exists() }
            if (existing != null) preview.setImageBitmap(android.graphics.BitmapFactory.decodeFile(existing.absolutePath))
            iconPreview = preview
            val pick = MaterialButton(this).apply {
                text = T.t("Choose picture…", "Выбрать картинку…", "Вибрати зображення…")
                backgroundTintList = android.content.res.ColorStateList.valueOf(attrColor(R.attr.dbSurface))
                setTextColor(attrColor(R.attr.dbAccent))
                layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { marginStart = (14 * dp).toInt() }
                setOnClickListener { iconPicker.launch("image/*") }
            }
            val clear = MaterialButton(this, null, com.google.android.material.R.attr.borderlessButtonStyle).apply {
                text = T.t("Remove", "Убрать", "Прибрати")
                setOnClickListener { pendingIcon = null; iconRemoved = true; preview.setImageDrawable(null) }
            }
            row.addView(preview)
            row.addView(pick)
            row.addView(clear)
            f.custom(row)
        }

        // ---- процессор и память ----
        val hasJit = NativeBridge.hasJit()
        page(T.t("Memory (RAM)", "Память (ОЗУ)", "Пам'ять (ОЗП)"), R.drawable.ic_m_memory) { summaries["ram"]?.invoke() ?: "" }
        f.section(T.t("Memory (RAM)", "Память (ОЗУ)", "Пам'ять (ОЗП)"))
        val ram = f.slider(listOf(32, 64, 128, 256, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384), v?.ramMb ?: t0.ramMb) {
            T.t("Memory: ", "Память: ", "Пам'ять: ") + if (it >= 1024) "${it / 1024.0} GB".replace(".0 ", " ") else "$it MB"
        }
        summaries["ram"] = { val r = ram(); if (r >= 1024) "${r / 1024.0} GB".replace(".0 ", " ") else "$r MB" }

        page(T.t("Processor", "Процессор", "Процесор"), R.drawable.ic_m_cpu) { summaries["cpu"]?.invoke() ?: "" }
        f.section(T.t("Processor", "Процессор", "Процесор"))
        val x64 = f.switch(T.t("64-bit processor (x86-64)", "64-битный процессор (x86-64)", "64-бітний процесор (x86-64)"), flag("x64", t0.x64))
        val sse = f.switch("SSE / SSE2 / MMX", flag("sse2", t0.sse2), T.t("Needed by Windows 8/10/11", "Нужно для Windows 8/10/11", "Потрібно для Windows 8/10/11"))
        val disableAcpi = f.switch("Отключить ACPI", !flag("acpi", t0.acpi), "Для старых ОС. Без ACPI недоступно стандартное выключение гостя и несколько ядер.")
        val maxCpuKhz = File("/sys/devices/system/cpu/cpufreq").listFiles()
            ?.filter { it.name.startsWith("policy") }
            ?.mapNotNull { policy ->
                runCatching { File(policy, "cpuinfo_max_freq").readText().trim().toLong() }
                    .getOrNull()?.takeIf { it > 0 }
            }
            ?.maxOrNull()
        if (maxCpuKhz != null) {
            val ghz = NumberFormat.getNumberInstance().apply { maximumFractionDigits = 2 }
                .format(maxCpuKhz / 1_000_000.0)
            f.note(T.t("Phone CPU: up to $ghz GHz", "Процессор телефона: до $ghz ГГц",
                "Процесор телефона: до $ghz ГГц"))
        }
        f.note(T.t("The guest clock runs at 1 GHz. Emulation speed depends on the phone and VM settings.",
            "Виртуальный таймер работает на частоте 1 ГГц. Скорость эмуляции зависит от телефона и настроек ВМ.",
            "Віртуальний таймер працює на частоті 1 ГГц. Швидкість емуляції залежить від телефона й налаштувань ВМ."))
        val disableHpet = f.switch("Отключить HPET", !flag("hpet",true), "Отдельно от ACPI: отключить высокоточный таймер для проверки совместимости.")
        val disableTsc = f.switch("Отключить TSC", !flag("tsc",true), "Для Windows 7 и новее оставьте эту галочку выключенной.")
        val multiThread = f.switch("Многопоточная эмуляция", flag("multiThread",true), "Несколько ядер гостя работают в отдельных потоках. Нужны ACPI и APIC; больше ядер увеличивает нагрев и расход батареи.")
        val pae = f.switch(T.t("Enable PAE/NX", "Включить PAE/NX", "Увімкнути PAE/NX"), flag("pae", true),
            T.t("For 32-bit systems; 64-bit always has it", "Для 32-битных систем; у 64-битного процессора есть всегда", "Для 32-бітних систем"))
        val ioapic = f.switch(T.t("Enable I/O APIC", "Включить I/O APIC", "Увімкнути I/O APIC"), flag("ioapic", true),
            T.t("Off: only the old 8259 interrupt controller", "Выкл.: только старый контроллер прерываний 8259", "Вимк.: лише старий контролер 8259"))
        // SMP: каждый процессор гостя — свой поток на своём большом ядре телефона (нужны ACPI + APIC)
        val cpuCount = f.dropdown(T.t("Processors (guest cores)", "Процессоры (ядра гостя)", "Процесори (ядра гостя)"),
            listOf("1", "2", "3", "4"), ((cfg["cpus"]?.toIntOrNull() ?: defaultCpus(os)).coerceIn(1, 4)) - 1)
        val caps = listOf(25, 50, 75, 100)
        val cpuCap = f.dropdown(T.t("Execution cap (phone CPU load)", "Предел нагрузки процессора телефона", "Межа навантаження процесора"),
            caps.map { "$it%" }, caps.indexOf(cfg["cpuLimit"]?.toIntOrNull() ?: 100).let { if (it < 0) 3 else it })
        val jit = f.switch(T.t("JIT compiler", "JIT-компилятор", "JIT-компілятор"), flag("jit", true),
            if (hasJit) T.t("Translates guest instructions into native code. Speed depends on the guest OS and CPU.",
                "Переводит команды гостевой ОС в машинный код устройства. Скорость зависит от ОС и процессора.",
                "Перекладає команди гостьової ОС у машинний код пристрою. Швидкість залежить від ОС і процесора.")
            else T.t("This build uses the interpreter on this device.",
                "На этом устройстве сборка использует интерпретатор.",
                "На цьому пристрої збірка використовує інтерпретатор."))
        val fastMode = f.switch(T.t("Fast mode", "Быстрый режим", "Швидкий режим"), flag("fastMode", v == null && os == "win10"),
            T.t("Enables JIT when available and keeps memory and desktop optimizations on after boot. Disable to enter BIOS Setup.",
                "Включает JIT при поддержке и сохраняет ускорение памяти и рабочего стола после загрузки. Для входа в BIOS отключите этот режим.",
                "Вмикає JIT за наявності підтримки та зберігає прискорення пам’яті й робочого столу після завантаження. Для входу в BIOS вимкніть цей режим."))
        val bootHle = f.switch(T.t("Boot acceleration (HLE)", "Ускорение загрузки (HLE)", "Прискорення завантаження (HLE)"), flag("bootHle", false),
            T.t("Experimental. For cold boots with one CPU. Enable JIT to defer compilation of rarely used code.",
                "Экспериментальный режим для холодного запуска с одним ядром. Включите JIT, чтобы отложить компиляцию редко используемого кода.",
                "Експериментальний режим для холодного запуску з одним ядром. Увімкніть JIT, щоб відкласти компіляцію рідко використовуваного коду."))
        val turbo = f.switch(T.t("⚡ Extreme speed", "⚡ Экстремальная скорость", "⚡ Екстремальна швидкість"), flag("turbo", false),
            T.t("Fewer device updates, emulation pinned to the fastest CPU cores. Timers stay correct.",
                "Реже опрос устройств, эмуляция на самых быстрых ядрах. Время в гостевой системе идёт правильно.",
                "Рідше опитування пристроїв, емуляція на найшвидших ядрах."))
        f.action(T.t("Apply cold boot profile", "Профиль быстрого старта с нуля", "Профіль швидкого запуску з нуля")) {
            cpuCount.select(0)
            cpuCap.select(caps.indexOf(100))
            jit.isChecked = hasJit
            fastMode.isChecked = true
            bootHle.isChecked = true
            android.widget.Toast.makeText(this, T.t("1 CPU, 100%, Fast mode and HLE. Save to apply.",
                "1 ядро, 100%, быстрый режим и HLE. Сохраните изменения.",
                "1 ядро, 100%, швидкий режим і HLE. Збережіть зміни."), android.widget.Toast.LENGTH_LONG).show()
        }
        fun multipleCpus() = multiThread.isChecked && !disableAcpi.isChecked && ioapic.isChecked && cpuCount() > 0
        summaries["cpu"] = {
            listOfNotNull(if (x64.isChecked) "x86-64" else "x86", if (multipleCpus()) T.t("${cpuCount() + 1} CPUs", "${cpuCount() + 1} ЦП", "${cpuCount() + 1} ЦП") else null,
                if (hasJit && (jit.isChecked || fastMode.isChecked || turbo.isChecked)) "JIT" else T.t("interpreter", "интерпретатор", "інтерпретатор"),
                if (!bootHle.isChecked) null else if (multipleCpus())
                    T.t("HLE needs 1 CPU", "Для HLE нужно 1 ядро", "Для HLE потрібне 1 ядро") else "HLE",
                if (sse.isChecked) "SSE2" else null, if (!disableAcpi.isChecked) "ACPI" else null, if (turbo.isChecked) "⚡" else null).joinToString(" · ")
        }

        // ---- видео ----
        page(T.t("Video", "Видео", "Відео"), R.drawable.ic_m_vm) { summaries["video"]?.invoke() ?: "" }
        f.section(T.t("Video card", "Видеокарта", "Відеокарта"))
        // видеокарта: Cirrus — у Windows 95/98/ME/2000/XP есть встроенный драйвер (разрешения выше 640x480)
        val oldWindows = os in listOf("win95", "win98", "winme", "win2000", "xp")
        val vga = f.dropdown(T.t("Video card", "Видеокарта", "Відеокарта"),
            listOf(T.t("Standard VGA / VESA (Windows 7+, Linux, DOS)", "Стандартная VGA / VESA (Windows 7+, Linux, DOS)", "Стандартна VGA / VESA (Windows 7+, Linux, DOS)"),
                T.t("Cirrus Logic GD5446 (Windows 95/98/ME/2000/XP)", "Cirrus Logic GD5446 (Windows 95/98/ME/2000/XP)", "Cirrus Logic GD5446 (Windows 95/98/ME/2000/XP)"),
                T.t("virtio-gpu (Linux: any resolution; 3D later)", "virtio-gpu (Linux: любое разрешение; 3D — позже)", "virtio-gpu (Linux: будь-яка роздільна здатність)"),
                "VMware SVGA II (Windows 9x, 2000/XP x86, Linux)",
                "VMware SVGA 3D (Windows 7/8/10/11, Drivers.exe)",
                "Dimobox GPU (Windows 9x, 2000/XP/Vista/7/8/8.1/10, 11 x64)"),
            when (cfg["vga"] ?: (if (oldWindows) "cirrus" else "std")) { "cirrus" -> 1; "virtio" -> 2; "vmsvga" -> 3; "vmsvga3d" -> 4; "dimobox" -> 5; else -> 0 })
        val voodoo = f.switch(T.t("3dfx Voodoo (3D for games)", "3dfx Voodoo (3D для игр)", "3dfx Voodoo (3D для ігор)"), flag("voodoo", false),
            T.t("Windows 95/98: Glide and Direct3D games; needs 3dfx drivers", "Windows 95/98: игры Glide и Direct3D; нужны драйверы 3dfx",
                "Windows 95/98: ігри Glide і Direct3D; потрібні драйвери 3dfx"))
        f.section(T.t("Display", "Экран", "Екран"))
        val fullScreenSize = f.switch(T.t("Match guest resolution to screen", "Разрешение гостя по экрану", "Роздільна здатність гостя за екраном"),
            ui["fullScreenSize"] == "1", T.t(
                "Requests the screen size instead of 720p. Requires Guest Additions and a matching display mode. Higher resolutions use more resources.",
                "Запрашивает размер экрана без лимита 720p. Нужны гостевые дополнения и поддерживаемый видеорежим. Нагрузка может вырасти.",
                "Запитує розмір екрана без обмеження 720p. Потрібні гостьові доповнення та відповідний відеорежим. Навантаження може зрости."))
        val highRefresh = f.switch(T.t("Up to 120 Hz", "До 120 Гц", "До 120 Гц"), ui["highRefresh"] == "1",
            T.t("Requests a faster display mode on supported screens. FPS depends on the guest and device.",
                "Запрашивает повышенную частоту на совместимом экране. Частота кадров зависит от гостевой ОС и устройства.",
                "Запитує підвищену частоту на сумісному екрані. Частота кадрів залежить від гостьової ОС і пристрою."))
        val host64 = if (android.os.Build.VERSION.SDK_INT >= 23) android.os.Process.is64Bit() else hasJit
        val savedVram = num("vramMb", 32)
        val vramOptions = DisplayTarget.videoMemory(savedVram, host64)
        val vram = f.slider(vramOptions, savedVram) { T.t("Video memory: $it MB", "Видеопамять: $it МБ", "Відеопам'ять: $it МБ") }
        f.note(T.t("Cirrus GD5446 exposes only 4 MB to the guest. The selected size is retained for other adapters.",
            "В режиме Cirrus GD5446 гостю доступны только 4 МБ. Выбранный объём сохраняется для других видеокарт.",
            "У режимі Cirrus GD5446 гостю доступно лише 4 МБ. Вибраний обсяг зберігається для інших відеокарт."))
        val retainVram = if (!host64 && savedVram in 129..512) f.switch(T.t(
            "Keep $savedVram MB in the configuration when set to the 32-bit limit of 128 MB",
            "Сохранить $savedVram МБ в конфигурации при выборе предела 32-битной версии (128 МБ)",
            "Зберегти $savedVram МБ у конфігурації при виборі межі 32-бітної версії (128 МБ)"), true) else null
        // разрешение оболочки: стандартные, экраны телефонов, «как этот телефон» с масштабом (DPI), своё
        val presets = listOf(640 to 480, 800 to 600, 1024 to 768, 1280 to 720, 1280 to 800, 1280 to 1024, 1366 to 768, 1920 to 1080, 2400 to 1080, 3200 to 1440, 3392 to 2400)
        val curW = num("guiWidth", 1024)
        val curH = num("guiHeight", 0)
        val presetIndex = presets.indexOfFirst { it.first == curW && (curH == 0 || it.second == curH) }
        val gui = f.dropdown(T.t("Dimobox Core desktop resolution", "Разрешение оболочки Dimobox Core", "Роздільна здатність оболонки"),
            presets.map { "${it.first} x ${it.second}" } + listOf(T.t("Like this phone (with DPI scale)", "Как экран этого телефона (с масштабом DPI)", "Як екран цього телефона (з масштабом DPI)"),
                T.t("Custom", "Своё", "Своє")),
            when { (ui["guiMode"] ?: "") == "phone" -> presets.size; presetIndex >= 0 -> presetIndex; else -> presets.size + 1 })
        val dpi = f.slider(listOf(100, 125, 150, 175, 200, 250, 300, 400), ui["dpi"]?.toIntOrNull() ?: 200) {
            T.t("Scale (DPI) for «like this phone»: $it%", "Масштаб (DPI) для «как экран телефона»: $it%", "Масштаб (DPI): $it%")
        }
        val customW = f.text(T.t("Custom width", "Своя ширина", "Своя ширина"), if (presetIndex < 0 && curW > 0) curW.toString() else "1600", true)
        val customH = f.text(T.t("Custom height", "Своя высота", "Своя висота"), if (presetIndex < 0 && curH > 0) curH.toString() else "720", true)
        val textModes = listOf("80x25", "80x50", "132x60")
        val text = f.dropdown(T.t("Text mode", "Текстовый режим", "Текстовий режим"), textModes, textModes.indexOf(cfg["textMode"] ?: "80x25").coerceAtLeast(0))
        val logo = f.switch(T.t("Boot logo", "Логотип при загрузке", "Логотип під час завантаження"), flag("showLogo", true))
        summaries["video"] = {
            listOfNotNull(when (vga()) { 1 -> "Cirrus GD5446"; 2 -> "virtio-gpu"; 3 -> "VMware SVGA II"; 4 -> "VMware SVGA II + 3D"; 5 -> "Dimobox GPU"; else -> "VGA / VESA" }, "${if (vga() == 1) 4 else vram()} " + T.t("MB", "МБ", "МБ"), if (voodoo.isChecked) "3dfx Voodoo" else null).joinToString(" · ")
        }
        val logoMs = f.slider(listOf(0, 500, 1000, 2000, 3000, 5000, 7000, 10000), num("logoMs", 2000)) { T.t("Logo pause: ${it / 1000} s", "Пауза логотипа: ${it / 1000} с", "Пауза логотипа: ${it / 1000} с") }

        // ---- диски ----
        page(T.t("Disks and media", "Диски и носители", "Диски і носії"), R.drawable.ic_m_disk) { summaries["disks"]?.invoke() ?: "" }
        f.section(T.t("Disks", "Диски", "Диски"), T.t("Images are read from phone storage directly", "Образы читаются прямо из памяти телефона", "Образи читаються прямо з пам'яті телефона"))
        var diskSize: (() -> Int)? = null
        var diskFormat: (() -> Int)? = null
        // жёсткий диск создаётся прямо в папке машины (у готовой машины — по желанию, взамен текущего)
        val hasDisk = v?.hddFile?.exists() == true
        if (v != null) {
            f.note(T.t("Hard disk in the VM folder: ", "Жёсткий диск в папке машины: ", "Жорсткий диск у папці машини: ") +
                (if (hasDisk) "${v.hddFile!!.name} (${v.hddFile!!.length() / (1024 * 1024)} MB)" else T.t("none", "нет", "немає")))
        }
        diskSize = f.slider(listOf(0, 1, 2, 4, 8, 16, 32, 64, 128, 256, 512), if (intent.hasExtra("hdUri")) 0 else if (v == null || !hasDisk) (if (v == null) t0.diskGb else maxOf(t0.diskGb, 16)) else 0) {
            if (it == 0) (if (hasDisk) T.t("New hard disk: keep current", "Новый жёсткий диск: оставить текущий", "Новий жорсткий диск: залишити поточний")
                else T.t("New hard disk: none", "Новый жёсткий диск: нет", "Новий жорсткий диск: немає"))
            else T.t("Create hard disk: $it GB", "Создать жёсткий диск: $it ГБ", "Створити жорсткий диск: $it ГБ")
        }
        diskFormat = f.dropdown(T.t("Disk image format", "Формат образа диска", "Формат образу диска"),
            listOf(T.t("DDI (fast, grows as needed)", "DDI (быстрый, растёт по мере записи)", "DDI (швидкий)"), "VHD (VirtualBox / Hyper-V)", "IMG (raw)", "VDI (VirtualBox)", "VMDK (VMware)", "QCOW2 (QEMU)"), 0)
        f.note(T.t("The disk takes space only as data is written (DDI, VHD).", "Диск занимает место только по мере записи (DDI, VHD).",
            "Диск займає місце лише в міру запису (DDI, VHD)."))
        for (k in listOf("cd", "fd", "hd")) picked[k] = (v?.uri(k)) to (v?.uriName(k))
        intent.getStringExtra("hdUri")?.let { picked["hd"] = it to intent.getStringExtra("hdName") }
        names["cd"] = f.file("CD/DVD (.iso)", picked["cd"]?.second, { pickKind = "cd"; picker.launch(arrayOf("*/*")) }) { picked["cd"] = null to null; names["cd"]?.text = T.t("none", "нет", "немає") }
        f.action(T.t("Attach Guest Additions CD", "Подключить образ дополнений", "Підключити образ доповнень")) {
            // распаковка из APK занимает пару секунд
            val previousCd = picked["cd"]
            Thread {
                val iso = GuestIso.extract(this)
                runOnUiThread {
                    if (isFinishing || isDestroyed || picked["cd"] != previousCd) return@runOnUiThread
                    if (iso != null) {
                        picked["cd"] = android.net.Uri.fromFile(iso).toString() to iso.name
                        names["cd"]?.text = iso.name
                    } else {
                        android.widget.Toast.makeText(this, GuestIso.errorMessage(), android.widget.Toast.LENGTH_LONG).show()
                    }
                }
            }.start()
        }
        names["fd"] = f.file(T.t("Floppy A: (.img)", "Дискета A: (.img)", "Дискета A: (.img)"), picked["fd"]?.second, { pickKind = "fd"; picker.launch(arrayOf("*/*")) }) { picked["fd"] = null to null; names["fd"]?.text = T.t("none", "нет", "немає") }
        names["hd"] = f.file(T.t("Existing hard disk image (.img .vhd .ddi .vmdk .vdi .qcow2 .qed .hdd)", "Готовый образ жёсткого диска (.img .vhd .ddi .vmdk .vdi .qcow2 .qed .hdd)", "Готовий образ диска (.img .vhd .vmdk .vdi .qcow2)"), picked["hd"]?.second, { pickKind = "hd"; picker.launch(arrayOf("*/*")) }) { picked["hd"] = null to null; names["hd"]?.text = T.t("none", "нет", "немає") }
        f.section(T.t("Controller and boot", "Контроллер и загрузка", "Контролер і завантаження"))
        lateinit var legacyProfile: (Boolean) -> Unit
        f.action(T.t("Set up a legacy PC", "Настроить старый ПК", "Налаштувати старий ПК")) {
            com.google.android.material.dialog.MaterialAlertDialogBuilder(this)
                .setTitle("DOS / Windows 95 / 98")
                .setMessage(T.t(
                    "BIOS, 1 x86 CPU, 128 MB, ISA, IDE, VGA, SB16 and NE2000. USB and PCI will be disabled. Images stay attached. SCSI needs a driver. Review before saving. Changing hardware may prevent an installed OS from booting.",
                    "BIOS, 1 ядро x86, 128 МБ, ISA, IDE, VGA, SB16 и NE2000. USB и PCI отключатся. Пути к образам сохранятся. Для SCSI нужен драйвер. Проверьте настройки перед сохранением. После смены оборудования установленная ОС может не загрузиться.",
                    "BIOS, 1 ядро x86, 128 МБ, ISA, IDE, VGA, SB16 і NE2000. USB і PCI вимкнуться. Шляхи до образів збережуться. Для SCSI потрібен драйвер. Перевірте налаштування перед збереженням. Після зміни обладнання ОС може не завантажитися."))
                .setPositiveButton("ISA + IDE") { _, _ -> legacyProfile(false) }
                .setNeutralButton("ISA + IDE + SCSI") { _, _ -> legacyProfile(true) }
                .setNegativeButton(android.R.string.cancel, null).show()
        }
        val isaOnly = f.switch(T.t("ISA machine (no PCI)", "Машина ISA (без PCI)", "Машина ISA (без PCI)"), flag("isaOnly", false),
            T.t("Legacy IDE, VGA, SB16 and NE2000; ACPI, USB and PCI cards are disabled. Change hardware only with a cold boot.",
                "IDE, VGA, SB16 и NE2000; ACPI, USB и PCI-карты отключаются. После смены оборудования нужна холодная загрузка.",
                "IDE, VGA, SB16 і NE2000; ACPI, USB та PCI-карти вимикаються. Після зміни обладнання потрібне холодне завантаження."))
        val sata = f.dropdown(T.t("Disk controller", "Контроллер дисков", "Контролер дисків"), listOf("IDE (PIIX)", "SATA AHCI (ICH9)"), if (cfg["sataMode"] == "ahci") 1 else 0)
        val scsiEnabled = f.switch("SCSI AHA-1542A (ISA, 330h, IRQ 11, DMA 6)", flag("scsi", false))
        f.note(T.t("Experimental: seven targets, ID 7 reserved for the adapter. SCSI drivers are required; option ROM is not supplied.",
            "Экспериментально: семь устройств, ID 7 занят адаптером. Нужен SCSI-драйвер; option ROM не поставляется.",
            "Експериментально: сім пристроїв, ID 7 зайнятий адаптером. Потрібен SCSI-драйвер; option ROM не постачається."))
        val scsiKinds = (0..6).map { i ->
            val k = "scsi$i"
            picked[k] = v?.uri(k) to v?.uriName(k)
            names[k] = f.file("SCSI ID $i", picked[k]?.second,
                { pickKind = k; picker.launch(arrayOf("*/*")) }) { picked[k] = null to null; names[k]?.text = T.t("none", "нет", "немає") }
            f.dropdown("SCSI ID $i: " + T.t("device type", "тип устройства", "тип пристрою"), listOf("HDD (512)", "CD-ROM (2048)"), if (flag("scsiCd$i", false)) 1 else 0)
        }
        val orders = listOf("cd,hdd,floppy", "hdd,cd,floppy", "floppy,hdd,cd", "cd,floppy,hdd")
        val order = f.dropdown(T.t("Boot order", "Порядок загрузки", "Порядок завантаження"),
            listOf("CD → HDD → A:", "HDD → CD → A:", "A: → HDD → CD", "CD → A: → HDD"), orders.indexOf(cfg["bootOrder"] ?: "cd,hdd,floppy").coerceAtLeast(0))
        summaries["disks"] = {
            val hd = picked["hd"]?.second ?: v?.hddFile?.takeIf { it.exists() }?.name ?: (diskSize?.invoke()?.takeIf { it > 0 }?.let { T.t("new $it GB", "новый $it ГБ", "новий $it ГБ") })
            listOfNotNull(hd?.let { "HDD $it" } ?: T.t("no hard disk", "без жёсткого диска", "без диска"), picked["cd"]?.second?.let { "CD $it" },
                picked["fd"]?.second?.let { "A: $it" }, if (isaOnly.isChecked) "ISA / IDE" else if (sata() == 1) "AHCI" else "IDE",
                if (scsiEnabled.isChecked) "AHA-1542A" else null).joinToString(" · ")
        }

        // ---- звук ----
        page(T.t("Sound", "Звук", "Звук"), R.drawable.ic_m_sound_on) { summaries["sound"]?.invoke() ?: "" }
        f.section(T.t("Sound", "Звук", "Звук"))
        val speaker = f.switch(T.t("PC speaker", "Динамик PC", "Динамік PC"), flag("audio", true))
        val sb16 = f.switch("Sound Blaster 16 + AdLib", flag("sound", true), "DOS, Windows 95/98/XP")
        f.note("SB16: I/O 220h, IRQ 5, DMA 1/5; AdLib/OPL3: 388h")
        val ac97 = f.switch("AC'97", flag("ac97", os in listOf("win2000", "xp")), "Windows 2000/XP, Linux")
        val hda = f.switch("Intel HD Audio", flag("hda", t0.hda), "Windows Vista/7/8/10/11, Linux")
        summaries["sound"] = {
            listOfNotNull(if (sb16.isChecked) "Sound Blaster 16 + OPL3" else null, if (ac97.isChecked) "AC'97" else null, if (hda.isChecked) "HD Audio" else null,
                if (speaker.isChecked) T.t("PC speaker", "динамик", "динамік") else null).joinToString(" · ").ifEmpty { T.t("off", "выключен", "вимкнено") }
        }

        // ---- общая папка ----
        page(T.t("Shared folder", "Общая папка", "Спільна тека"), R.drawable.ic_m_folder) { sharedPath.ifEmpty { T.t("none", "нет", "немає") } }
        f.section(T.t("Shared folder", "Общая папка", "Спільна тека"),
            T.t("A folder of the phone appears in the VM as disk D:; changes are copied back while it runs",
                "Папка телефона видна в машине как диск D:; изменения из машины копируются обратно, пока она работает",
                "Тека телефона видна в машині як диск D:; зміни копіюються назад"))
        sharedPath = cfg["shared"] ?: ""
        sharedLabel = f.file(T.t("Folder (disk D:)", "Папка (диск D:)", "Тека (диск D:)"), sharedPath.ifEmpty { null }, { chooseShared() }) { setShared("") }

        // ---- USB ----
        page("USB", R.drawable.ic_m_usb) { summaries["usb"]?.invoke() ?: "" }
        f.section("USB", T.t("Select an OTG device under USB devices in the VM menu. After switching to Fastboot, select it again. The guest needs its own driver. USB 2.0 without VR streaming or isochronous transfers.",
            "Выберите устройство OTG в меню ВМ → USB-устройства. После перехода в Fastboot выберите его заново. Гостю нужен свой драйвер. USB 2.0 без потокового VR и изохронной передачи.",
            "Виберіть пристрій OTG у меню ВМ → USB-пристрої. Після переходу у Fastboot виберіть його повторно. Гостю потрібен свій драйвер. USB 2.0 без потокового VR та ізохронної передачі."))
        val usb = f.switch(T.t("USB 2.0 controller (EHCI)", "Контроллер USB 2.0 (EHCI)", "Контролер USB 2.0 (EHCI)"), flag("usb", usbByDefault(os)),
            "Windows XP/Vista/7/8/10/11, Linux")
        val touch = f.switch(T.t("Touch screen and tilt sensor", "Сенсорный экран и датчик наклона", "Сенсорний екран і датчик нахилу"), flag("touch", false),
            T.t("Like a tablet: multitouch in Windows 7+ and Linux, tilt sensor in Windows 8+ and Linux; also in the VM menu while it runs",
                "Как у планшета: мультитач в Windows 7+ и Linux, датчик наклона в Windows 8+ и Linux; включается и в меню работающей машины",
                "Як у планшета: мультитач у Windows 7+ і Linux, датчик нахилу у Windows 8+ і Linux; вмикається і в меню машини"))
        f.section(T.t("USB flash drive as a disk", "USB-флешка как диск", "USB-флешка як диск"),
            T.t("Install Windows straight from a flash drive connected to the phone (OTG): the VM sees it as a hard disk and boots from it after the empty hard disk. The flash drive must be made for BIOS (MBR), e.g. Rufus with «MBR / BIOS».",
                "Установка Windows прямо с флешки, подключённой к телефону (OTG): машина видит её как жёсткий диск и грузится с неё после пустого жёсткого диска. Флешка должна быть записана для BIOS (MBR), например Rufus со схемой «MBR / BIOS».",
                "Встановлення Windows прямо з флешки, підключеної до телефона (OTG): машина бачить її як жорсткий диск і завантажується з неї після порожнього диска. Флешка має бути записана для BIOS (MBR)."))
        val usbDisk = f.switch(T.t("Connect the phone's USB flash drive", "Подключать USB-флешку телефона", "Підключати USB-флешку телефона"), (ui["usbDisk"] ?: "0") == "1",
            T.t("At VM start; Android asks for access", "При запуске машины; Android спросит разрешение", "Під час запуску машини; Android спитає дозвіл"))
        val usbDiskWrite = f.switch(T.t("Allow writing to the flash drive", "Разрешить запись на флешку", "Дозволити запис на флешку"), (ui["usbDiskWrite"] ?: "0") == "1",
            T.t("Off: the VM's writes stay in memory, the flash drive is not changed", "Выключено: запись машины остаётся в памяти, флешка не меняется",
                "Вимкнено: запис машини лишається в пам'яті, флешка не змінюється"))
        val usbBootFirst = f.switch(T.t("Boot from the flash drive first", "Загружаться с флешки первой", "Завантажуватися з флешки першою"), (ui["usbBootFirst"] ?: "0") == "1",
            T.t("Off: first the hard disk, then the flash drive — after Windows Setup reboots, the installed system starts",
                "Выключено: сначала жёсткий диск, потом флешка — после перезагрузки установщика стартует уже установленная система",
                "Вимкнено: спочатку жорсткий диск, потім флешка"))
        summaries["usb"] = { listOfNotNull(if (usb.isChecked) "USB 2.0" else T.t("off", "выключен", "вимкнено"),
            if (touch.isChecked) T.t("touch", "сенсор", "сенсор") else null,
            if (usbDisk.isChecked) T.t("flash drive", "флешка", "флешка") else null).joinToString(" · ") }

        // ---- сеть ----
        page(T.t("Network (internet)", "Сеть (интернет)", "Мережа (інтернет)"), R.drawable.ic_m_network) { summaries["net"]?.invoke() ?: "" }
        f.section(T.t("Network", "Сеть", "Мережа"))
        val net = f.dropdown(T.t("Network mode", "Режим сети", "Режим мережі"),listOf("None — отключено", "User — встроенный роутер (NAT)"),if(flag("network",true) && cfg["networkMode"]!="none")1 else 0)
        val modem = f.switch(T.t("COM2 modem (PPP)", "Модем COM2 (PPP)", "Модем COM2 (PPP)"), flag("modem", false),
            T.t("Standard 33600 modem on COM2. Dial 555 with any test username and password. Requires NAT and Dial-Up Networking. Replaces Ethernet. TAP and port forwarding are unavailable.",
                "Стандартный модем 33600 на COM2, номер 555, имя и пароль любые тестовые. Требуется NAT и установленный «Удалённый доступ к сети». Заменяет Ethernet. TAP и проброс портов недоступны.",
                "Стандартний модем 33600 на COM2, номер 555, будь-які тестові ім’я та пароль. Потрібні NAT і встановлений «Віддалений доступ до мережі». Замінює Ethernet. TAP і перенаправлення портів недоступні."))
        f.section("DNS и перенаправление портов", "Настройки ниже действуют в User. TAP требует адаптера Windows и в Android недоступен.")
        val dnsServer = f.text("DNS IPv4 (пусто — автоматически)",cfg["dnsServer"] ?: "")
        val hostForward = f.text("Порты: tcp:8080:80;udp:5353:53",cfg["hostForward"] ?: "")
        val forwardBind = f.text("Слушать на адресе (127.0.0.1 — только телефон)",cfg["forwardBind"] ?: "127.0.0.1")
        val nics = listOf("e1000", "rtl8139", "ne2000")
        val nic = f.dropdown(T.t("Network adapter", "Сетевая карта", "Мережева карта"),
            listOf("Intel PRO/1000 (Windows 7/8/10/11, Linux)", "Realtek RTL8139 (XP, Vista)", "NE2000 (DOS, Windows 95/98)"),
            nics.indexOf(cfg["nic"] ?: t0.nic).coerceAtLeast(0))
        val nics2 = listOf("", "rtl8139", "e1000")
        val nic2 = f.dropdown(T.t("Second network card", "Вторая сетевая карта", "Друга мережева карта"),
            listOf(T.t("none", "нет", "немає"), "Realtek RTL8139", "Intel PRO/1000"),
            nics2.indexOf(cfg["nic2"] ?: "").coerceAtLeast(0))
        summaries["net"] = {
            when {
                modem.isChecked -> if (net() == 1) "COM2 PPP · NAT" else "COM2 · NO CARRIER"
                net() == 1 -> listOf("Intel PRO/1000", "RTL8139", "NE2000")[nic()] +
                    (if (nic2() > 0) " + " + listOf("", "RTL8139", "PRO/1000")[nic2()] else "") + " · NAT"
                else -> T.t("off", "выключена", "вимкнено")
            }
        }

        // ---- прошивка ----
        page(T.t("BIOS and firmware", "BIOS и прошивка", "BIOS і прошивка"), R.drawable.ic_m_tune) { summaries["fw"]?.invoke() ?: "" }
        f.section(T.t("Firmware", "Прошивка", "Прошивка"))
        val fws = listOf("bios", "uefi", "rom")
        val firmwareLabels = listOf("Dimobox BIOS", "UEFI (OVMF)", T.t("External BIOS", "Сторонний BIOS", "Сторонній BIOS"))
        val fw = f.dropdown(T.t("Firmware", "Прошивка", "Прошивка"), firmwareLabels,
            fws.indexOf(cfg["firmware"] ?: "bios").coerceAtLeast(0))
        val removedFirmware = mutableSetOf<String>()
        fun firmwareFile(key: String, title: String) {
            names[key] = f.file(title, cfg[key]?.takeIf { it.isNotBlank() }?.let { File(it).name },
                {
                    pickKind = key
                    picker.launch(arrayOf("*/*"))
                },
                {
                    picked.remove(key)
                    removedFirmware.add(key)
                    names[key]?.text = T.t("none", "нет", "немає")
                })
        }
        firmwareFile("biosRom", T.t("BIOS ROM (64–512 KiB)", "Образ BIOS (64–512 КиБ)", "Образ BIOS (64–512 КіБ)"))
        firmwareFile("uefiImage", T.t("Combined UEFI image (.fd)", "Объединённый образ UEFI (.fd)", "Об’єднаний образ UEFI (.fd)"))
        f.note(T.t("Use firmware built for the virtual machine hardware.", "Используйте прошивку, совместимую с виртуальным оборудованием.",
            "Використовуйте прошивку, сумісну з віртуальним обладнанням."))
        val numLock = f.switch("Num Lock", flag("numLock", true))
        val logoFix = f.switch(T.t("Windows 9x logo fix", "Исправление логотипа Windows 9x", "Виправлення логотипа Windows 9x"), flag("win9xLogoFix", true))
        summaries["fw"] = { firmwareLabels[fw()] + if (numLock.isChecked) " · Num Lock" else "" }
        val offset = f.text(T.t("VM clock offset, hours", "Сдвиг часов ВМ, часы", "Зсув годинника ВМ, години"), ((cfg["timeOffset"]?.toLongOrNull() ?: 0) / 3600).toString(), true)

        // Change only the editor controls. The normal save path still checks
        // suspended machines, disk paths and the rest of the configuration.
        legacyProfile = { withScsi ->
            ram.select(128)
            cpuCount.select(0)
            fw.select(fws.indexOf("bios"))
            sata.select(0)
            vga.select(0)
            nic.select(nics.indexOf("ne2000"))
            nic2.select(nics2.indexOf(""))
            listOf(x64, pae, ioapic, multiThread, usb, touch, usbDisk, usbDiskWrite,
                usbBootFirst, hda, ac97, voodoo).forEach { it.isChecked = false }
            listOf(disableAcpi, disableHpet, isaOnly, sb16, speaker, logoFix).forEach { it.isChecked = true }
            scsiEnabled.isChecked = withScsi
            android.widget.Toast.makeText(this, "SB16 220h · IRQ 5 · DMA 1/5" +
                if (withScsi) "\nAHA-1542A 330h · IRQ 11 · DMA 6" else "", android.widget.Toast.LENGTH_LONG).show()
        }

        // ---- управление ----
        page(T.t("Controls and screen", "Управление и экран", "Керування і екран"), R.drawable.ic_m_gamepad) { summaries["ctl"]?.invoke() ?: "" }
        f.section(T.t("Controls (this phone)", "Управление (на телефоне)", "Керування (на телефоні)"))
        val scales = listOf("fit", "stretch", "fill", "integer")
        val scale = f.dropdown(T.t("Screen scaling", "Масштаб экрана", "Масштаб екрана"),
            listOf(T.t("Fit, keep proportions", "Вписать с пропорциями", "Вписати з пропорціями"), T.t("Stretch to full screen", "Растянуть на весь экран", "Розтягнути"),
                T.t("Fill (crop edges)", "Заполнить (обрезать края)", "Заповнити"), T.t("Integer scale (sharp pixels)", "Целый масштаб (чёткие пиксели)", "Цілий масштаб")),
            scales.indexOf(ui["scale"] ?: "fit").coerceAtLeast(0))
        val renders = listOf("gl", "cpu")
        val render = f.dropdown(T.t("Screen output", "Вывод изображения", "Виведення зображення"),
            listOf(T.t("OpenGL ES (sharp, no flicker)", "OpenGL ES (чётко, без мерцания)", "OpenGL ES (чітко)"), T.t("CPU (compatibility)", "Процессор (совместимость)", "Процесор (сумісність)")),
            renders.indexOf(ui["render"] ?: "gl").coerceAtLeast(0))
        val filters = listOf("sharp", "smooth")
        val filter = f.dropdown(T.t("Scaling filter", "Фильтр масштабирования", "Фільтр масштабування"),
            listOf(T.t("Sharp pixels", "Чёткие пиксели", "Чіткі пікселі"), T.t("Smooth", "Сглаживание", "Згладжування")),
            filters.indexOf(ui["filter"] ?: "sharp").coerceAtLeast(0))
        val crt = f.switch(T.t("CRT scanlines", "Строки CRT", "Рядки CRT"), (ui["crt"] ?: "0") == "1")
        val profiles = listOf("") + ControlProfiles.names(this)
        val controls = f.dropdown(T.t("On-screen buttons", "Экранные кнопки", "Екранні кнопки"),
            listOf(T.t("None", "Нет", "Немає")) + profiles.drop(1), profiles.indexOf(ControlProfiles.fixName(ui["controls"] ?: ControlProfiles.VECTRAS)).coerceAtLeast(0))
        val orients = listOf("landscape", "portrait", "auto")
        val orient = f.dropdown(T.t("Orientation", "Ориентация", "Орієнтація"), listOf(T.t("Landscape", "Альбомная", "Альбомна"), T.t("Portrait", "Портретная", "Портретна"), T.t("Auto", "Авто", "Авто")),
            orients.indexOf(ui["orientation"] ?: "landscape").coerceAtLeast(0))
        val mouseModes = listOf("touchpad", "tap")
        val mouse = f.dropdown(T.t("Touch input", "Касания", "Дотики"), listOf(T.t("Touchpad (relative)", "Тачпад (относительно)", "Тачпад"),
            T.t("Touchpad, tap to click off", "Тачпад без щелчка по тапу", "Тачпад без клацання")), mouseModes.indexOf(ui["mouse"] ?: "touchpad").coerceAtLeast(0))
        val sens = f.slider(listOf(50, 75, 100, 125, 150, 200, 250, 300), ui["sensitivity"]?.toIntOrNull() ?: 100) { T.t("Mouse speed: $it%", "Скорость мыши: $it%", "Швидкість миші: $it%") }
        val keybar = f.switch(T.t("Show key bar at start", "Панель клавиш при запуске", "Панель клавіш під час запуску"), (ui["keybar"] ?: "0") == "1")
        val overlay = f.switch(T.t("Show FPS, 3D presents/s, MIPS and resolution", "Показывать FPS, команды 3D в секунду, MIPS и разрешение", "Показувати FPS, команди 3D за секунду, MIPS і роздільність"), (ui["overlay"] ?: "1") == "1")
        val volume = f.switch(T.t("Volume keys = mouse buttons", "Кнопки громкости = кнопки мыши", "Кнопки гучності = кнопки миші"), (ui["volumeMouse"] ?: "0") == "1")
        summaries["ctl"] = {
            listOf(T.t("Fit", "Вписать", "Вписати"), T.t("Stretch", "Растянуть", "Розтягнути"), T.t("Fill", "Заполнить", "Заповнити"), T.t("Integer", "Целый масштаб", "Цілий"))[scale()] +
                " · " + (if (controls() == 0) T.t("no buttons", "без кнопок", "без кнопок") else profiles[controls()])
        }
        val pad = f.switch(T.t("Gamepad = arrows, Enter, Esc, Space", "Геймпад = стрелки, Enter, Esc, пробел", "Геймпад = стрілки, Enter, Esc"), (ui["gamepad"] ?: "1") == "1")

        for (c in categories) menu.addView(menuRow(c))
        showMenu()

        save.setOnClickListener {
            val ip = { value: String -> value.split('.').let { parts -> parts.size==4 && parts.all { it.isNotEmpty() && it.length<=3 && it.all { c->c in '0'..'9' } && (it.toIntOrNull() ?: -1) in 0..255 } } }
            val dnsValue=dnsServer.text.toString().trim()
            val bindValue=forwardBind.text.toString().trim()
            val rules=hostForward.text.toString().trim().split(';','\n','\r').filter {it.isNotBlank()}
            val seen=HashSet<String>()
            val validRules=hostForward.text.toString().length<=2048 && rules.size<=32 && rules.all { rule ->
                val part=rule.trim().split(':')
                part.size==3 && part[0] in listOf("tcp","udp") && part.drop(1).all {it.isNotEmpty() && it.all {c->c in '0'..'9'} && (it.toIntOrNull() ?: -1) in 1..65535} && seen.add(part[0]+":"+part[1].toInt())
            }
            if ((dnsValue.isNotEmpty() && (!ip(dnsValue) || dnsValue=="0.0.0.0" || (dnsValue.substringBefore('.').toIntOrNull() ?: 255)>=224)) || !ip(bindValue) || (bindValue.substringBefore('.').toIntOrNull() ?: 255)>=224 || !validRules) {
                com.google.android.material.dialog.MaterialAlertDialogBuilder(this).setTitle("Настройки сети").setMessage("Проверьте DNS/адрес IPv4 и правила портов: tcp:8080:80;udp:5353:53")
                    .setPositiveButton(android.R.string.ok,null).show()
                return@setOnClickListener
            }
            val firmwareKeys = listOf("biosRom", "uefiImage")
            val selectedKey = when (fws[fw()]) {
                "rom" -> "biosRom"
                "uefi" -> "uefiImage"
                else -> null
            }
            if (selectedKey != null && picked[selectedKey]?.first == null &&
                (selectedKey in removedFirmware || cfg[selectedKey].isNullOrBlank())) {
                Toast.makeText(this, T.t("Select the firmware file.", "Выберите файл прошивки.",
                    "Виберіть файл прошивки."), Toast.LENGTH_LONG).show()
                return@setOnClickListener
            }
            val target = vm ?: Vm(VmStore.newFolder(this, name.text.toString()))
            val importedFirmware = mutableMapOf<String, String>()
            try {
                for (key in firmwareKeys) {
                    val uri = picked[key]?.first ?: continue
                    importedFirmware[key] = importFirmware(target.dir, key, Uri.parse(uri))
                }
            } catch (e: Exception) {
                importedFirmware.values.forEach { File(target.dir, it).delete() }
                android.util.Log.w("DimoboxError", "Firmware import", e)
                Toast.makeText(this, T.t("Could not import the firmware. Check the file format and size.",
                    "Не удалось импортировать прошивку. Проверьте формат и размер файла.",
                    "Не вдалося імпортувати прошивку. Перевірте формат і розмір файлу."), Toast.LENGTH_LONG).show()
                return@setOnClickListener
            }
            for (key in firmwareKeys) {
                val file = importedFirmware[key]
                if (file != null) target.cfg[key] = file
                else if (key in removedFirmware) target.cfg.remove(key)
            }
            val t = template(os)
            target.name = name.text.toString().ifBlank { t.title }
            target.os = os
            target.ramMb = ram()
            target.setFlag("x64", x64.isChecked)
            target.setFlag("sse2", sse.isChecked)
            target.setFlag("acpi", !disableAcpi.isChecked)
            target.setFlag("hpet", !disableHpet.isChecked)
            target.setFlag("tsc", !disableTsc.isChecked)
            target.setFlag("multiThread", multiThread.isChecked)
            target.setFlag("pae", pae.isChecked)
            target.setFlag("ioapic", ioapic.isChecked)
            target.cfg["cpuLimit"] = caps[cpuCap()].toString()
            target.cfg["cpus"] = (cpuCount() + 1).toString()
            target.setFlag("jit", jit.isChecked)
            target.setFlag("turbo", turbo.isChecked)
            target.setFlag("fastMode", fastMode.isChecked)
            if (vm == null || "bootHle" in target.cfg || bootHle.isChecked) target.setFlag("bootHle", bootHle.isChecked)
            target.cfg["vramMb"] = if (retainVram?.isChecked == true && vram() == 128) savedVram.toString() else vram().toString()
            run {
                val g = gui()
                var w: Int
                var h: Int
                target.android["guiMode"] = ""
                when {
                    g < presets.size -> { w = presets[g].first; h = presets[g].second }
                    g == presets.size -> {
                        // экран телефона в альбомной ориентации, делённый на масштаб
                        val m = android.util.DisplayMetrics()
                        @Suppress("DEPRECATION") windowManager.defaultDisplay.getRealMetrics(m)
                        val scale = dpi() / 100f
                        w = (maxOf(m.widthPixels, m.heightPixels) / scale).toInt()
                        h = (minOf(m.widthPixels, m.heightPixels) / scale).toInt()
                        target.android["guiMode"] = "phone"
                    }
                    else -> { w = customW.text.toString().toIntOrNull() ?: 1600; h = customH.text.toString().toIntOrNull() ?: 720 }
                }
                w = (w.coerceIn(640, 3840) / 8) * 8
                h = h.coerceIn(400, 2400)
                val standard = (w == 640 && h == 480) || (w == 800 && h == 600) || (w == 1024 && h == 768) || (w == 1366 && h == 768) || (w == 1920 && h == 1080)
                target.cfg["guiWidth"] = w.toString()
                target.cfg["guiHeight"] = if (standard) "0" else h.toString()
                target.android["dpi"] = dpi().toString()
                // видеопамяти должно хватить на кадр 32 бита
                val need = (w.toLong() * h * 4 / (1024 * 1024) + 2).toInt()
                if ((target.cfg["vramMb"]?.toIntOrNull() ?: 16) < need) target.cfg["vramMb"] = vramOptions.first { it >= need }.toString()
            }
            target.cfg["textMode"] = textModes[text()]
            target.setFlag("showLogo", logo.isChecked)
            target.cfg["logoMs"] = logoMs().toString()
            target.setFlag("isaOnly", isaOnly.isChecked)
            target.setFlag("scsi", scsiEnabled.isChecked)
            for (i in 0..6) target.setFlag("scsiCd$i", scsiKinds[i]() == 1)
            target.cfg["sataMode"] = if (sata() == 1) "ahci" else "ide"
            target.cfg["vga"] = when (vga()) { 1 -> "cirrus"; 2 -> "virtio"; 3 -> "vmsvga"; 4 -> "vmsvga3d"; 5 -> "dimobox"; else -> "std" }
            target.setFlag("voodoo", voodoo.isChecked)
            target.cfg["bootOrder"] = orders[order()]
            target.setFlag("audio", speaker.isChecked)
            target.setFlag("sound", sb16.isChecked)
            target.setFlag("hda", hda.isChecked)
            target.setFlag("ac97", ac97.isChecked)
            target.setFlag("usb", usb.isChecked)
            target.setFlag("touch", touch.isChecked)
            target.android["usbDisk"] = if (usbDisk.isChecked) "1" else "0"
            target.android["usbDiskWrite"] = if (usbDiskWrite.isChecked) "1" else "0"
            target.android["usbBootFirst"] = if (usbBootFirst.isChecked) "1" else "0"
            target.setFlag("network", net()==1)
            target.cfg["networkMode"] = if(net()==1) "user" else "none"
            // У старых ВМ отсутствие ключа эквивалентно 0. Не меняем отпечаток приостановки.
            if (vm == null || "modem" in target.cfg || modem.isChecked) target.setFlag("modem", modem.isChecked)
            target.cfg["dnsServer"] = dnsServer.text.toString().trim()
            target.cfg["hostForward"] = hostForward.text.toString().trim()
            target.cfg["forwardBind"] = forwardBind.text.toString().trim()
            target.cfg["nic"] = nics[nic()]
            target.cfg["nic2"] = nics2[nic2()]
            target.cfg["firmware"] = fws[fw()]
            target.cfg["shared"] = sharedPath
            target.setFlag("numLock", numLock.isChecked)
            target.setFlag("win9xLogoFix", logoFix.isChecked)
            target.cfg["timeOffset"] = ((offset.text.toString().toLongOrNull() ?: 0) * 3600).toString()
            for (k in listOf("cd", "fd", "hd") + (0..6).map { "scsi$it" }) target.setUri(k, picked[k]?.first, picked[k]?.second)
            target.android["scale"] = scales[scale()]
            target.android["render"] = renders[render()]
            target.android["fullScreenSize"] = if (fullScreenSize.isChecked) "1" else "0"
            target.android["highRefresh"] = if (highRefresh.isChecked) "1" else "0"
            target.android["filter"] = filters[filter()]
            target.android["crt"] = if (crt.isChecked) "1" else "0"
            target.android["controls"] = profiles[controls()]
            target.android["orientation"] = orients[orient()]
            target.android["mouse"] = mouseModes[mouse()]
            target.android["sensitivity"] = sens().toString()
            target.android["keybar"] = if (keybar.isChecked) "1" else "0"
            target.android["overlay"] = if (overlay.isChecked) "1" else "0"
            target.android["volumeMouse"] = if (volume.isChecked) "1" else "0"
            target.android["gamepad"] = if (pad.isChecked) "1" else "0"
            target.save()

            // значок машины
            val iconFile = File(target.dir, "icon.png")
            if (pendingIcon != null) {
                target.dir.mkdirs()
                iconFile.outputStream().use { pendingIcon!!.compress(android.graphics.Bitmap.CompressFormat.PNG, 100, it) }
            } else if (iconRemoved) {
                iconFile.delete()
            }

            val gb = diskSize?.invoke() ?: 0
            if (gb > 0) {
                val fmt = listOf("ddi", "vhd", "img", "vdi", "vmdk", "qcow2")[diskFormat?.invoke() ?: 0]
                target.dir.mkdirs()
                var file = File(target.dir, "disk.$fmt")
                var n = 2
                while (file.exists()) file = File(target.dir, "disk${n++}.$fmt")
                if (NativeBridge.createDisk(file.absolutePath, gb * 1024, fmt)) {
                    target.cfg["hdd"] = file.name
                    target.setUri("hd", null, null)     // свой диск в папке машины вместо выбранного файла
                    target.save()
                    Toast.makeText(this, T.t("Hard disk created: ", "Жёсткий диск создан: ", "Жорсткий диск створено: ") + file.name, Toast.LENGTH_SHORT).show()
                } else {
                    Toast.makeText(this, T.t("Could not create the disk in ", "Не удалось создать диск в ", "Не вдалося створити диск у ") + target.dir.absolutePath, Toast.LENGTH_LONG).show()
                }
            }
            finish()
        }
    }

    private fun displayName(uri: Uri): String {
        contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use {
            if (it.moveToFirst()) return it.getString(0)
        }
        return uri.lastPathSegment ?: uri.toString()
    }
}
