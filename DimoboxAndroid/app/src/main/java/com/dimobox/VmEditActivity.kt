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
            radius = 18 * dp
            cardElevation = 0f
            setCardBackgroundColor(attrColor(R.attr.dbCard))
            strokeColor = attrColor(R.attr.dbCardStroke)
            strokeWidth = (1 * dp).toInt()
            isClickable = true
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
                (if (pickKind == "cd") 0 else Intent.FLAG_GRANT_WRITE_URI_PERMISSION))
        } catch (e: Exception) {
            try { contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION) } catch (_: Exception) {}
        }
        picked[pickKind] = uri.toString() to displayName(uri)
        names[pickKind]?.text = picked[pickKind]?.second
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
            setTitleTextColor(attrColor(R.attr.dbText))
            background = Themes.header(this@VmEditActivity)
            setNavigationIcon(androidx.appcompat.R.drawable.abc_ic_ab_back_material)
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
            cornerRadius = 40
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
        val templateChips = f.chips(OS_TEMPLATES.map { it.id to it.title }, os) {
            // новая машина: шаблон сразу заполняет все поля
            if (v == null && it != os) {
                intent.putExtra("os", it)
                recreate()
            }
            os = it
        }

        // значок системы на каждом шаблоне
        for (i in 0 until templateChips.childCount) {
            val chip = templateChips.getChildAt(i) as? com.google.android.material.chip.Chip ?: continue
            OS_TEMPLATES.getOrNull(i)?.let { t ->
                OsIcons.forTemplate(t.id).icon?.let { icon ->
                    chip.setChipIconResource(icon)
                    chip.isChipIconVisible = true
                    chip.chipIconTint = null
                }
            }
        }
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
        val acpi = f.switch("ACPI + APIC + HPET", flag("acpi", t0.acpi), T.t("Off for DOS and Windows 98", "Выключить для DOS и Windows 98", "Вимкнути для DOS і Windows 98"))
        val pae = f.switch(T.t("Enable PAE/NX", "Включить PAE/NX", "Увімкнути PAE/NX"), flag("pae", true),
            T.t("For 32-bit systems; 64-bit always has it", "Для 32-битных систем; у 64-битного процессора есть всегда", "Для 32-бітних систем"))
        val ioapic = f.switch(T.t("Enable I/O APIC", "Включить I/O APIC", "Увімкнути I/O APIC"), flag("ioapic", true),
            T.t("Off: only the old 8259 interrupt controller", "Выкл.: только старый контроллер прерываний 8259", "Вимк.: лише старий контролер 8259"))
        val caps = listOf(25, 50, 75, 100)
        val cpuCap = f.dropdown(T.t("Execution cap (phone CPU load)", "Предел нагрузки процессора телефона", "Межа навантаження процесора"),
            caps.map { "$it%" }, caps.indexOf(cfg["cpuLimit"]?.toIntOrNull() ?: 100).let { if (it < 0) 3 else it })
        val jit = f.switch(T.t("JIT compiler", "JIT-компилятор", "JIT-компілятор"), flag("jit", true),
            if (hasJit) T.t("Translates 32-bit guest code to native ARM64/x86-64 code: up to 6x faster", "Переводит 32-битный код гостя в машинный код ARM64/x86-64: до 6 раз быстрее",
                "Перекладає 32-бітний код гостя в машинний код ARM64/x86-64: до 6 разів швидше")
            else T.t("On ARM64 the fast interpreter works (ARM64 JIT is the next step)", "На ARM64 работает быстрый интерпретатор (JIT для ARM64 — следующий шаг)",
                "На ARM64 працює швидкий інтерпретатор (JIT для ARM64 — наступний крок)"))
        val turbo = f.switch(T.t("⚡ Extreme speed", "⚡ Экстремальная скорость", "⚡ Екстремальна швидкість"), flag("turbo", false),
            T.t("Fewer device updates, emulation pinned to the fastest CPU cores. Timers stay correct.",
                "Реже опрос устройств, эмуляция на самых быстрых ядрах. Время в гостевой системе идёт правильно.",
                "Рідше опитування пристроїв, емуляція на найшвидших ядрах."))
        summaries["cpu"] = {
            listOfNotNull(if (x64.isChecked) "x86-64" else "x86", if (jit.isChecked) "JIT" else T.t("interpreter", "интерпретатор", "інтерпретатор"),
                if (sse.isChecked) "SSE2" else null, if (acpi.isChecked) "ACPI" else null, if (turbo.isChecked) "⚡" else null).joinToString(" · ")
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
                T.t("VMware SVGA II (Windows 95/98: driver on Guest Additions CD; Linux)", "VMware SVGA II (Windows 95/98: драйвер на диске дополнений; Linux)", "VMware SVGA II (Windows 95/98: драйвер на диску доповнень; Linux)"),
                T.t("VMware SVGA 3D (Windows 7/8/10: DimoboxTools from the Guest Additions CD)", "VMware SVGA 3D (Windows 7/8/10: DimoboxTools с диска гостевых дополнений)", "VMware SVGA 3D (Windows 7/8/10: DimoboxTools з диска гостьових доповнень)")),
            when (cfg["vga"] ?: (if (oldWindows) "cirrus" else "std")) { "cirrus" -> 1; "virtio" -> 2; "vmsvga" -> 3; "vmsvga3d" -> 4; else -> 0 })
        val voodoo = f.switch(T.t("3dfx Voodoo (3D for games)", "3dfx Voodoo (3D для игр)", "3dfx Voodoo (3D для ігор)"), flag("voodoo", false),
            T.t("Windows 95/98: Glide and Direct3D games; needs 3dfx drivers", "Windows 95/98: игры Glide и Direct3D; нужны драйверы 3dfx",
                "Windows 95/98: ігри Glide і Direct3D; потрібні драйвери 3dfx"))
        f.section(T.t("Display", "Экран", "Екран"))
        val vram = f.slider(listOf(4, 8, 16, 32, 64, 128, 256), num("vramMb", 32)) { T.t("Video memory: $it MB", "Видеопамять: $it МБ", "Відеопам'ять: $it МБ") }
        // разрешение оболочки: стандартные, экраны телефонов, «как этот телефон» с масштабом (DPI), своё
        val presets = listOf(640 to 480, 800 to 600, 1024 to 768, 1280 to 720, 1280 to 800, 1280 to 1024, 1366 to 768, 1920 to 1080, 2400 to 1080, 3200 to 1440)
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
            listOfNotNull(when (vga()) { 1 -> "Cirrus GD5446"; 2 -> "virtio-gpu"; 3 -> "VMware SVGA II"; 4 -> "VMware SVGA II + 3D"; else -> "VGA / VESA" }, "${vram()} " + T.t("MB", "МБ", "МБ"), if (voodoo.isChecked) "3dfx Voodoo" else null).joinToString(" · ")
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
            Thread {
                val iso = GuestIso.extract(this)
                runOnUiThread {
                    if (iso != null) {
                        picked["cd"] = android.net.Uri.fromFile(iso).toString() to iso.name
                        names["cd"]?.text = iso.name
                    } else {
                        android.widget.Toast.makeText(this, T.t("Guest Additions CD is not in this build", "В этой сборке нет образа дополнений", "У цій збірці немає образу доповнень"), android.widget.Toast.LENGTH_LONG).show()
                    }
                }
            }.start()
        }
        names["fd"] = f.file(T.t("Floppy A: (.img)", "Дискета A: (.img)", "Дискета A: (.img)"), picked["fd"]?.second, { pickKind = "fd"; picker.launch(arrayOf("*/*")) }) { picked["fd"] = null to null; names["fd"]?.text = T.t("none", "нет", "немає") }
        names["hd"] = f.file(T.t("Existing hard disk image (.img .vhd .ddi .vmdk .vdi .qcow2 .qed .hdd)", "Готовый образ жёсткого диска (.img .vhd .ddi .vmdk .vdi .qcow2 .qed .hdd)", "Готовий образ диска (.img .vhd .vmdk .vdi .qcow2)"), picked["hd"]?.second, { pickKind = "hd"; picker.launch(arrayOf("*/*")) }) { picked["hd"] = null to null; names["hd"]?.text = T.t("none", "нет", "немає") }
        f.section(T.t("Controller and boot", "Контроллер и загрузка", "Контролер і завантаження"))
        val sata = f.dropdown(T.t("Disk controller", "Контроллер дисков", "Контролер дисків"), listOf("IDE (PIIX)", "SATA AHCI (ICH9)"), if (cfg["sataMode"] == "ahci") 1 else 0)
        val orders = listOf("cd,hdd,floppy", "hdd,cd,floppy", "floppy,hdd,cd", "cd,floppy,hdd")
        val order = f.dropdown(T.t("Boot order", "Порядок загрузки", "Порядок завантаження"),
            listOf("CD → HDD → A:", "HDD → CD → A:", "A: → HDD → CD", "CD → A: → HDD"), orders.indexOf(cfg["bootOrder"] ?: "cd,hdd,floppy").coerceAtLeast(0))
        summaries["disks"] = {
            val hd = picked["hd"]?.second ?: v?.hddFile?.takeIf { it.exists() }?.name ?: (diskSize?.invoke()?.takeIf { it > 0 }?.let { T.t("new $it GB", "новый $it ГБ", "новий $it ГБ") })
            listOfNotNull(hd?.let { "HDD $it" } ?: T.t("no hard disk", "без жёсткого диска", "без диска"), picked["cd"]?.second?.let { "CD $it" },
                picked["fd"]?.second?.let { "A: $it" }, if (sata() == 1) "AHCI" else "IDE").joinToString(" · ")
        }

        // ---- звук ----
        page(T.t("Sound", "Звук", "Звук"), R.drawable.ic_m_sound_on) { summaries["sound"]?.invoke() ?: "" }
        f.section(T.t("Sound", "Звук", "Звук"))
        val speaker = f.switch(T.t("PC speaker", "Динамик PC", "Динамік PC"), flag("audio", true))
        val sb16 = f.switch("Sound Blaster 16 + AdLib", flag("sound", true), "DOS, Windows 95/98/XP")
        val hda = f.switch("Intel HD Audio", flag("hda", t0.hda), "Windows Vista/7/8/10/11, Linux")
        summaries["sound"] = {
            listOfNotNull(if (sb16.isChecked) "Sound Blaster 16 + OPL3" else null, if (hda.isChecked) "HD Audio" else null,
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

        // ---- сеть ----
        page(T.t("Network (internet)", "Сеть (интернет)", "Мережа (інтернет)"), R.drawable.ic_m_network) { summaries["net"]?.invoke() ?: "" }
        f.section(T.t("Network", "Сеть", "Мережа"))
        val net = f.switch(T.t("Internet through the phone (NAT)", "Интернет через телефон (NAT)", "Інтернет через телефон (NAT)"), flag("network", true))
        val nics = listOf("e1000", "rtl8139", "ne2000")
        val nic = f.dropdown(T.t("Network adapter", "Сетевая карта", "Мережева карта"),
            listOf("Intel PRO/1000 (Windows 7/8/10/11, Linux)", "Realtek RTL8139 (XP, Vista)", "NE2000 (DOS, Windows 95/98)"),
            nics.indexOf(cfg["nic"] ?: t0.nic).coerceAtLeast(0))
        val nics2 = listOf("", "rtl8139", "e1000")
        val nic2 = f.dropdown(T.t("Second network card", "Вторая сетевая карта", "Друга мережева карта"),
            listOf(T.t("none", "нет", "немає"), "Realtek RTL8139", "Intel PRO/1000"),
            nics2.indexOf(cfg["nic2"] ?: "").coerceAtLeast(0))
        summaries["net"] = { if (net.isChecked) listOf("Intel PRO/1000", "RTL8139", "NE2000")[nic()] + (if (nic2() > 0) " + " + listOf("", "RTL8139", "PRO/1000")[nic2()] else "") + " · NAT" else T.t("off", "выключена", "вимкнено") }

        // ---- прошивка ----
        page(T.t("BIOS and firmware", "BIOS и прошивка", "BIOS і прошивка"), R.drawable.ic_m_tune) { summaries["fw"]?.invoke() ?: "" }
        f.section(T.t("Firmware", "Прошивка", "Прошивка"))
        val fws = listOf("bios", "uefi")
        val fw = f.dropdown(T.t("Firmware", "Прошивка", "Прошивка"), listOf("Dimobox BIOS", "UEFI (OVMF image)"), fws.indexOf(cfg["firmware"] ?: "bios").coerceAtLeast(0))
        val numLock = f.switch("Num Lock", flag("numLock", true))
        val logoFix = f.switch(T.t("Windows 9x logo fix", "Исправление логотипа Windows 9x", "Виправлення логотипа Windows 9x"), flag("win9xLogoFix", true))
        summaries["fw"] = { (if (fw() == 1) "UEFI" else "Dimobox BIOS") + if (numLock.isChecked) " · Num Lock" else "" }
        val offset = f.text(T.t("VM clock offset, hours", "Сдвиг часов ВМ, часы", "Зсув годинника ВМ, години"), ((cfg["timeOffset"]?.toLongOrNull() ?: 0) / 3600).toString(), true)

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
        val profiles = listOf("") + ControlProfiles.names(this)
        val controls = f.dropdown(T.t("On-screen buttons", "Экранные кнопки", "Екранні кнопки"),
            listOf(T.t("None", "Нет", "Немає")) + profiles.drop(1), profiles.indexOf(ui["controls"] ?: ControlProfiles.VECTRAS).coerceAtLeast(0))
        val orients = listOf("landscape", "portrait", "auto")
        val orient = f.dropdown(T.t("Orientation", "Ориентация", "Орієнтація"), listOf(T.t("Landscape", "Альбомная", "Альбомна"), T.t("Portrait", "Портретная", "Портретна"), T.t("Auto", "Авто", "Авто")),
            orients.indexOf(ui["orientation"] ?: "landscape").coerceAtLeast(0))
        val mouseModes = listOf("touchpad", "tap")
        val mouse = f.dropdown(T.t("Touch input", "Касания", "Дотики"), listOf(T.t("Touchpad (relative)", "Тачпад (относительно)", "Тачпад"),
            T.t("Touchpad, tap to click off", "Тачпад без щелчка по тапу", "Тачпад без клацання")), mouseModes.indexOf(ui["mouse"] ?: "touchpad").coerceAtLeast(0))
        val sens = f.slider(listOf(50, 75, 100, 125, 150, 200, 250, 300), ui["sensitivity"]?.toIntOrNull() ?: 100) { T.t("Mouse speed: $it%", "Скорость мыши: $it%", "Швидкість миші: $it%") }
        val keybar = f.switch(T.t("Show key bar at start", "Панель клавиш при запуске", "Панель клавіш під час запуску"), (ui["keybar"] ?: "0") == "1")
        val overlay = f.switch(T.t("Show speed (MIPS) and resolution", "Показывать скорость (MIPS) и разрешение", "Показувати швидкість (MIPS)"), (ui["overlay"] ?: "1") == "1")
        val volume = f.switch(T.t("Volume keys = mouse buttons", "Кнопки громкости = кнопки мыши", "Кнопки гучності = кнопки миші"), (ui["volumeMouse"] ?: "0") == "1")
        summaries["ctl"] = {
            listOf(T.t("Fit", "Вписать", "Вписати"), T.t("Stretch", "Растянуть", "Розтягнути"), T.t("Fill", "Заполнить", "Заповнити"), T.t("Integer", "Целый масштаб", "Цілий"))[scale()] +
                " · " + (if (controls() == 0) T.t("no buttons", "без кнопок", "без кнопок") else profiles[controls()])
        }
        val pad = f.switch(T.t("Gamepad = arrows, Enter, Esc, Space", "Геймпад = стрелки, Enter, Esc, пробел", "Геймпад = стрілки, Enter, Esc"), (ui["gamepad"] ?: "1") == "1")

        for (c in categories) menu.addView(menuRow(c))
        showMenu()

        save.setOnClickListener {
            val target = vm ?: Vm(VmStore.newFolder(this, name.text.toString()))
            val t = template(os)
            target.name = name.text.toString().ifBlank { t.title }
            target.os = os
            target.ramMb = ram()
            target.setFlag("x64", x64.isChecked)
            target.setFlag("sse2", sse.isChecked)
            target.setFlag("acpi", acpi.isChecked)
            target.setFlag("pae", pae.isChecked)
            target.setFlag("ioapic", ioapic.isChecked)
            target.cfg["cpuLimit"] = caps[cpuCap()].toString()
            target.setFlag("jit", jit.isChecked)
            target.setFlag("turbo", turbo.isChecked)
            target.cfg["vramMb"] = vram().toString()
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
                h = h.coerceIn(400, 2160)
                val standard = (w == 640 && h == 480) || (w == 800 && h == 600) || (w == 1024 && h == 768) || (w == 1366 && h == 768) || (w == 1920 && h == 1080)
                target.cfg["guiWidth"] = w.toString()
                target.cfg["guiHeight"] = if (standard) "0" else h.toString()
                target.android["dpi"] = dpi().toString()
                // видеопамяти должно хватить на кадр 32 бита
                val need = (w.toLong() * h * 4 / (1024 * 1024) + 2).toInt()
                if ((target.cfg["vramMb"]?.toIntOrNull() ?: 16) < need) target.cfg["vramMb"] = listOf(8, 16, 32, 64, 128, 256).first { it >= need }.toString()
            }
            target.cfg["textMode"] = textModes[text()]
            target.setFlag("showLogo", logo.isChecked)
            target.cfg["logoMs"] = logoMs().toString()
            target.cfg["sataMode"] = if (sata() == 1) "ahci" else "ide"
            target.cfg["vga"] = when (vga()) { 1 -> "cirrus"; 2 -> "virtio"; 3 -> "vmsvga"; 4 -> "vmsvga3d"; else -> "std" }
            target.setFlag("voodoo", voodoo.isChecked)
            target.cfg["bootOrder"] = orders[order()]
            target.setFlag("audio", speaker.isChecked)
            target.setFlag("sound", sb16.isChecked)
            target.setFlag("hda", hda.isChecked)
            target.setFlag("network", net.isChecked)
            target.cfg["nic"] = nics[nic()]
            target.cfg["nic2"] = nics2[nic2()]
            target.cfg["firmware"] = fws[fw()]
            target.cfg["shared"] = sharedPath
            target.setFlag("numLock", numLock.isChecked)
            target.setFlag("win9xLogoFix", logoFix.isChecked)
            target.cfg["timeOffset"] = ((offset.text.toString().toLongOrNull() ?: 0) * 3600).toString()
            for (k in listOf("cd", "fd", "hd")) target.setUri(k, picked[k]?.first, picked[k]?.second)
            target.android["scale"] = scales[scale()]
            target.android["render"] = renders[render()]
            target.android["filter"] = filters[filter()]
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
