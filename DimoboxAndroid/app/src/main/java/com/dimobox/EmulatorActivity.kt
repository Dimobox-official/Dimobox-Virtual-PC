package com.dimobox

import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.ParcelFileDescriptor
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.button.MaterialButton
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.io.File

class EmulatorActivity : AppCompatActivity(), SurfaceHolder.Callback {
    private lateinit var screen: SurfaceView
    private lateinit var input: InputView
    private lateinit var status: TextView
    private lateinit var keyBar: View
    private lateinit var vm: Vm
    private val fds = mutableListOf<ParcelFileDescriptor>()
    private val ui = Handler(Looper.getMainLooper())
    // проброс USB-устройств телефона в машину
    private val usbPass by lazy { UsbPass(this).also { p -> p.exclude = { it.deviceName == usbDisk.deviceName } } }
    private val usbDisk by lazy { UsbDisk(this) }
    private var frameW = 0
    private var powerPressed = 0L
    private var frameH = 0
    private var frameMaxW = 0
    private var frameMaxH = 0
    private var floppyPath: String? = null
    private var cdPath: String? = null
    private var floppyName: String? = null
    private var cdName: String? = null
    private var muted = false

    // зажатые модификаторы панели: скан-код -> кнопка
    private val sticky = LinkedHashMap<Int, MaterialButton>()

    private val coreDataPicker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri == null) NativeBridge.coreFilePicked("", "", "Выбор отменён")
        else Thread {
            val temp = File(cacheDir, "core-import-${System.nanoTime()}.tmp")
            try {
                val name = VmImport.displayName(this, uri)
                contentResolver.openInputStream(uri)!!.use { input -> temp.outputStream().use { output ->
                    val buffer = ByteArray(65536); var total = 0L
                    while (true) {
                        val n = input.read(buffer); if (n < 0) break
                        total += n; require(total <= (32L shl 20)) { "Файл больше 32 МиБ" }
                        output.write(buffer, 0, n)
                    }
                } }
                NativeBridge.coreFilePicked(temp.absolutePath, name, "")
            } catch (e: Exception) { temp.delete(); NativeBridge.coreFilePicked("", "", e.message ?: "Ошибка чтения") }
        }.start()
    }
    private val cdPicker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? ->
        if (uri != null) {
            try { contentResolver.takePersistableUriPermission(uri, android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION) } catch (_: Exception) {}
            open(uri, "r")?.let {
                cdPath = it
                cdName = VmImport.displayName(this, uri)
                NativeBridge.changeMedia(floppyPath ?: "", it)
            }
        }
    }

    private val floppyPicker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? ->
        if (uri != null) {
            try { contentResolver.takePersistableUriPermission(uri, android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION) } catch (_: Exception) {}
            (open(uri, "rw") ?: open(uri, "r"))?.let {
                floppyPath = it
                floppyName = VmImport.displayName(this, uri)
                NativeBridge.changeMedia(it, cdPath ?: "")
            }
        }
    }

    // свои кнопки: картинка, звук, импорт и экспорт наборов (.dbctl)
    private var assetTarget: ((String) -> Unit)? = null

    private val iconPicker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? -> pickAsset(uri, "png") }
    private val soundPicker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? -> pickAsset(uri, "ogg") }

    private val importPicker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? ->
        if (uri == null) return@registerForActivityResult
        try {
            val name = contentResolver.openInputStream(uri)!!.use { ControlProfiles.import(this, it, T.t("Imported", "Импорт", "Імпорт")) }
            setProfile(name)
            Toast.makeText(this, T.t("Imported: ", "Загружен набор: ", "Завантажено набір: ") + name, Toast.LENGTH_LONG).show()
        } catch (e: Exception) {
            Toast.makeText(this, T.t("Not a controls file: ", "Это не файл управления: ", "Це не файл керування: ") + ErrorText.message(e.message), Toast.LENGTH_LONG).show()
        }
    }

    private val exportPicker = registerForActivityResult(ActivityResultContracts.CreateDocument("application/octet-stream")) { uri: Uri? ->
        if (uri == null || profile.isEmpty()) return@registerForActivityResult
        try {
            contentResolver.openOutputStream(uri)!!.use { ControlProfiles.export(this, profile, it) }
            Toast.makeText(this, T.t("Saved", "Сохранено", "Збережено"), Toast.LENGTH_SHORT).show()
        } catch (e: Exception) {
            Toast.makeText(this, ErrorText.message(e.message), Toast.LENGTH_LONG).show()
        }
    }

    private fun pickAsset(uri: Uri?, defaultExt: String) {
        val target = assetTarget ?: return
        assetTarget = null
        if (uri == null || profile.isEmpty()) return
        val ext = (android.webkit.MimeTypeMap.getSingleton().getExtensionFromMimeType(contentResolver.getType(uri)) ?: defaultExt).lowercase()
        try {
            contentResolver.openInputStream(uri)!!.use { target(ControlProfiles.addAsset(this, profile, it, ext)) }
            overlay.changed()
        } catch (e: Exception) {
            Toast.makeText(this, ErrorText.message(e.message), Toast.LENGTH_LONG).show()
        }
    }

    private fun setProfile(name: String) {
        profile = name
        overlay.controls = if (name.isEmpty()) mutableListOf() else ControlProfiles.load(this, name)
        overlay.assets = if (name.isEmpty()) null else ControlProfiles.assets(this, name)
        saveUi("controls", name)
    }

    private val tick = object : Runnable {
        override fun run() {
            status.text = NativeBridge.status()
            val size = NativeBridge.frameSize()
            if (size[0] != frameW || size[1] != frameH) {
                frameW = size[0]; frameH = size[1]
                frameMaxW = size[2]; frameMaxH = size[3]
                layoutScreen()
            }
            // в оболочке нажали в поле ввода (адрес браузера, Блокнот…) — открыть клавиатуру
            val wants = NativeBridge.wantsText()
            if (wants && !wantedText && !input.hardKeyboard()) {
                if (builtinKeyboard()) keyboard.open()
                else {
                    input.requestFocus()
                    androidx.core.content.ContextCompat.getSystemService(this@EmulatorActivity, InputMethodManager::class.java)!!.showSoftInput(input, InputMethodManager.SHOW_IMPLICIT)
                }
            }
            wantedText = wants
            checkBattery()
            if (!NativeBridge.isRunning()) {
                finish()
                return
            }
            ui.postDelayed(this, 500)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        Themes.apply(this, fullscreen = true)
        super.onCreate(savedInstanceState)
        CoreFilePicker.choose = { runOnUiThread { coreDataPicker.launch(arrayOf("*/*")) } }
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setContentView(R.layout.activity_emulator)
        immersive()

        screen = findViewById(R.id.screen)
        input = findViewById(R.id.touch)
        input.frame = findViewById(R.id.screen)
        status = findViewById(R.id.status)
        keyBar = findViewById(R.id.keyBar)
        screen.holder.addCallback(this)
        input.stickyRelease = { releaseSticky() }

        vm = Vm(File(intent.getStringExtra("vm")!!))
        buildKeys()

        // верхняя и нижняя панели прячутся: удержание 2 с на панели или свайп к краю; «палочка» — вернуть
        val rootView = findViewById<FrameLayout>(R.id.root)
        val top = findViewById<View>(R.id.topBar)
        val topIndex = rootView.indexOfChild(top)
        topPanel = SlidePanel(this, top, false) { hidden -> saveUi("topbar", if (hidden) "0" else "1") }
        rootView.addView(topPanel, topIndex, FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            android.view.Gravity.TOP or android.view.Gravity.END).apply { setMargins(0, (6 * resources.displayMetrics.density).toInt(), (10 * resources.displayMetrics.density).toInt(), 0) })
        val keyIndex = rootView.indexOfChild(keyBar)
        keyPanel = SlidePanel(this, keyBar, true) { hidden -> saveUi("keybar", if (hidden) "0" else "1") }
        rootView.addView(keyPanel, keyIndex, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            android.view.Gravity.BOTTOM))
        applyUiSettings()

        // клавиатура: по умолчанию — встроенная клавиатура ПК (размер и плавающий режим — в её верхней полосе);
        // галочка в меню — клавиатура телефона.
        // Долгое нажатие на кнопку — другая из двух.
        keyboard = KeyboardPanel(this, input).apply { visibility = View.GONE }
        findViewById<FrameLayout>(R.id.root).addView(keyboard, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT, android.view.Gravity.BOTTOM))
        findViewById<View>(R.id.btnKeyboard).setOnClickListener { if (builtinKeyboard()) togglePanel() else toggleKeyboard() }
        findViewById<View>(R.id.btnKeyboard).setOnLongClickListener { if (builtinKeyboard()) toggleKeyboard() else togglePanel(); true }

        // свои экранные кнопки (наборы как в Winlator) — над тачпадом
        overlay = ControlsOverlay(this, input)
        val root = findViewById<FrameLayout>(R.id.root)
        root.addView(overlay, root.indexOfChild(input) + 1, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        // набор кнопок: по умолчанию — как в Vectras VM
        val names = ControlProfiles.names(this)
        val chosen = ControlProfiles.fixName(ui("controls", Global.defaultControls(this)))
        overlay.haptics = Global.haptics(this)
        profile = if (chosen.isEmpty() || chosen in names) chosen else ""
        overlay.controls = if (profile.isEmpty()) mutableListOf() else ControlProfiles.load(this, profile)
        overlay.assets = if (profile.isEmpty()) null else ControlProfiles.assets(this, profile)
        overlay.opacity = (ui("controlsAlpha", "55").toIntOrNull() ?: 55) / 100f
        NativeBridge.setRender(ui("render", "gl") == "gl", ui("filter", "sharp") == "smooth")
        NativeBridge.setCrt(ui("crt", "0") == "1")
        findViewById<View>(R.id.btnKeys).setOnClickListener { keyPanel.collapsed = !keyPanel.collapsed }
        findViewById<View>(R.id.btnMenu).setOnClickListener { showMenu(it) }

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                when {
                    keyboard.visibility == View.VISIBLE -> keyboard.close()
                    onTelevision() -> showMenu(findViewById(R.id.btnMenu))
                    else -> confirmQuit()
                }
            }
        })

        cdPath = vm.uri("cd")?.let { open(Uri.parse(it), "r") }
        cdName = vm.uriName("cd")
        floppyPath = vm.uri("fd")?.let { open(Uri.parse(it), "rw") ?: open(Uri.parse(it), "r") }
        floppyName = vm.uriName("fd")
        val hddUri = vm.uri("hd")
        val hdd = hddUri?.let { open(Uri.parse(it), "rw") }
        if (hddUri != null && hdd == null) {
            Toast.makeText(this, T.t(
                "Cannot open the selected hard disk for writing. Select it again in the VM settings.",
                "Нет доступа на запись к выбранному диску. Выберите его заново в настройках ВМ.",
                "Немає доступу на запис до вибраного диска. Виберіть його знову в налаштуваннях ВМ."
            ), Toast.LENGTH_LONG).show()
            finish()
            return
        }

        // USB-флешка телефона как диск (установка Windows с флешки): сначала доступ Android и открытие, потом запуск
        if (ui("usbDisk", "0") == "1") {
            Toast.makeText(this, T.t("Connecting the USB flash drive…", "Подключение USB-флешки…", "Підключення USB-флешки…"), Toast.LENGTH_SHORT).show()
            usbDisk.open(vm.dir.absolutePath, ui("usbDiskWrite", "0") == "1", ui("usbBootFirst", "0") == "1") { _, text ->
                Toast.makeText(this, text, Toast.LENGTH_LONG).show()
                if (!isFinishing && !isDestroyed) launch(hdd)
            }
        } else {
            launch(hdd)
        }
    }

    // запуск машины (после подключения флешки, если она выбрана)
    private fun launch(hdd: String?) {
        // свой драйвер GPU (Turnip) выбран — 3D гостя через Zink; при ошибке остаётся GLES телефона.
        NativeVk.prepareZink(this)?.takeIf { it.isNotEmpty() }?.let { android.util.Log.w("Dimobox", it) }
        val scsi = Array(7) { "" }
        if (vm.flag("scsi", false)) for (i in 0..6) {
            val uri = vm.uri("scsi$i") ?: continue
            val path = if (vm.flag("scsiCd$i", false)) open(Uri.parse(uri), "r") else open(Uri.parse(uri), "rw")
            if (path == null) {
                Toast.makeText(this, T.t("Cannot open SCSI ID $i. Select its image again.", "Нет доступа к SCSI ID $i. Выберите образ заново.", "Немає доступу до SCSI ID $i. Виберіть образ знову."), Toast.LENGTH_LONG).show()
                finish(); return
            }
            scsi[i] = path
        }
        val suspendDir = File(vm.dir, SUSPEND)
        val restore = SuspendState.claim(vm, suspendDir)
        val error = NativeBridge.start(vm.dir.absolutePath, cdPath, floppyPath, hdd, scsi, restore?.absolutePath, usbDisk.ticket)
        if (error != null && restore != null) SuspendState.cancelClaim(restore)
        Global.runningVmDir = if (error == null) vm.dir.absolutePath else null
        if (error == null) EmulatorService.start(this, vm.dir.absolutePath)
        if (error != null) {
            Toast.makeText(this, getString(R.string.error_start, ErrorText.message(error)), Toast.LENGTH_LONG).show()
            finish()
            return
        }
        if (restore != null) waitForRestore(restore)
        usbPass.start()
        touchChanged()
        Toast.makeText(this, R.string.mouse_help, Toast.LENGTH_LONG).show()
        input.requestFocus()
        ui.postDelayed(tick, 300)
    }

    // файл Android (SAF) -> путь, который откроет fopen в ядре
    private fun open(uri: Uri, mode: String): String? = try {
        contentResolver.openFileDescriptor(uri, mode)?.let { fds += it; "/proc/self/fd/${it.fd}" }
    } catch (e: Exception) {
        null
    }

    private fun immersive() {
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            window.insetsController?.let {
                it.hide(WindowInsets.Type.systemBars())
                it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility = (View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or View.SYSTEM_UI_FLAG_FULLSCREEN or
                View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION)
        }
    }

    override fun onConfigurationChanged(newConfig: android.content.res.Configuration) {
        super.onConfigurationChanged(newConfig)
        input.resetMouse()
        // подключили или отключили физическую клавиатуру: переподключить ввод (без Gboard при физической) и спрятать панели
        val imm = androidx.core.content.ContextCompat.getSystemService(this@EmulatorActivity, InputMethodManager::class.java)!!
        if (input.hardKeyboard()) imm.hideSoftInputFromWindow(input.windowToken, 0)
        imm.restartInput(input)
        immersive()
        findViewById<View>(R.id.root).post { layoutScreen() }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) immersive()
    }

    private fun ui(key: String, def: String) = vm.android[key] ?: def

    // настройки управления из android.cfg (экран настроек ВМ)
    private fun applyUiSettings() {
        requestedOrientation = when (ui("orientation", "landscape")) {
            "portrait" -> android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT
            "auto" -> android.content.pm.ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR
            else -> android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
        }
        keyPanel.collapsed = ui("keybar", "0") != "1"
        topPanel.collapsed = ui("topbar", "1") != "1"
        status.visibility = if (ui("overlay", "1") == "1") View.VISIBLE else View.GONE
        input.speed = (ui("sensitivity", "100").toIntOrNull() ?: 100) / 100f
        input.tapClick = ui("mouse", "touchpad") != "tap"
        input.volumeMouse = ui("volumeMouse", "0") == "1"
        input.gamepad = ui("gamepad", "1") == "1"
    }

    // кадр гостя на экране: вписать, растянуть, заполнить или целый масштаб (текстовые режимы и 640x400 — как 4:3)
    private fun layoutScreen() {
        val root = findViewById<View>(R.id.root)
        val rw = root.width.toFloat()
        val rh = root.height.toFloat()
        if (rw <= 0 || rh <= 0 || frameW <= 0 || frameH <= 0) return
        val full = ui("fullScreenSize", "0") == "1"
        val bounds = if (full && android.os.Build.VERSION.SDK_INT >= 30 && !isInMultiWindowMode)
            windowManager.currentWindowMetrics.bounds else null
        DisplayTarget.size(bounds?.width() ?: root.width, bounds?.height() ?: root.height,
            full, frameMaxW, frameMaxH)?.let { (w, h) ->
            NativeBridge.setDesiredSize(w, h)
        }
        var aspect = frameW.toFloat() / frameH
        if (frameW <= 720 && frameH <= 400) aspect = 4f / 3f
        var w = rw
        var h = w / aspect
        when (ui("scale", "fit")) {
            "stretch" -> { w = rw; h = rh }
            "fill" -> if (h < rh) { h = rh; w = h * aspect }
            "integer" -> {
                val k = kotlin.math.floor(kotlin.math.min(rw / frameW, rh / frameH)).coerceAtLeast(1f)
                w = frameW * k; h = frameH * k
            }
            else -> if (h > rh) { h = rh; w = h * aspect }
        }
        if (screen.layoutParams.width != w.toInt() || screen.layoutParams.height != h.toInt())
            screen.layoutParams = FrameLayout.LayoutParams(w.toInt(), h.toInt(), android.view.Gravity.CENTER)
        input.scale = frameW / w
    }

    private fun requestRefreshRate(holder: SurfaceHolder) {
        if (ui("highRefresh", "0") != "1" || !holder.surface.isValid) return
        val display = screen.display ?: return
        val rates = if (android.os.Build.VERSION.SDK_INT >= 23) {
            val current = display.mode
            display.supportedModes.filter {
                it.physicalWidth == current.physicalWidth && it.physicalHeight == current.physicalHeight
            }.map { it.refreshRate }
        } else {
            @Suppress("DEPRECATION")
            display.supportedRefreshRates.toList()
        }
        val target = DisplayTarget.rate(rates)
        if (target <= 60f) return
        // Это запрос Android, без вмешательства в таймеры и частоту процессора гостя.
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            try {
                holder.surface.setFrameRate(target, android.view.Surface.FRAME_RATE_COMPATIBILITY_DEFAULT)
            } catch (_: IllegalStateException) { /* Surface уже заменена при повороте. */ }
        } else {
            window.attributes = window.attributes.apply { preferredRefreshRate = target }
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        requestRefreshRate(holder)
        NativeBridge.setSurface(holder.surface)
    }
    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) = NativeBridge.setSurface(holder.surface)
    override fun surfaceDestroyed(holder: SurfaceHolder) = NativeBridge.setSurface(null)

    private fun builtinKeyboard() = ui("builtinKeyboard", if (Global.builtinKeyboard(this)) "1" else "0") == "1"

    private fun togglePanel() {
        if (keyboard.visibility == View.VISIBLE) keyboard.close() else keyboard.open()
    }

    private fun toggleKeyboard() {
        val imm = androidx.core.content.ContextCompat.getSystemService(this@EmulatorActivity, InputMethodManager::class.java)!!
        input.requestFocus()
        @Suppress("DEPRECATION")
        imm.toggleSoftInput(InputMethodManager.SHOW_FORCED, 0)
    }

    private fun buildKeys() {
        val row = findViewById<LinearLayout>(R.id.keyRow)
        val E = KeyMap.EXT
        val accentColor = attrColor(R.attr.dbAccent)
        val onAccentColor = attrColor(R.attr.dbOnAccent)

        // три вкладки вместо одного ряда из 30+ клавиш: основные, навигация, F1–F12
        val groups = arrayOf(ArrayList<View>(), ArrayList<View>(), ArrayList<View>())
        var groupNow = 0
        val tabs = ArrayList<MaterialButton>()
        fun showGroup(g: Int) {
            for (i in groups.indices) for (v in groups[i]) v.visibility = if (i == g) View.VISIBLE else View.GONE
            for (i in tabs.indices) {
                tabs[i].backgroundTintList = android.content.res.ColorStateList.valueOf(if (i == g) accentColor else 0xCC0B1220.toInt())
                tabs[i].setTextColor(if (i == g) onAccentColor else 0xFFE4ECFF.toInt())
                tabs[i].iconTint = android.content.res.ColorStateList.valueOf(if (i == g) onAccentColor else 0xFFE4ECFF.toInt())
            }
            (row.parent as? android.widget.HorizontalScrollView)?.scrollTo(0, 0)
        }
        for ((i, label) in listOf("", "↔", "F1–12").withIndex()) {
            val t = MaterialButton(this, null, com.google.android.material.R.attr.materialButtonStyle).apply {
                text = label
                isAllCaps = false
                minWidth = 0; minimumWidth = 0; minHeight = 0; minimumHeight = 0
                setPadding(24, 0, 24, 0)
                textSize = 13f
                cornerRadius = 22
                insetTop = 0; insetBottom = 0
                setTextColor(0xFFE4ECFF.toInt())
                if (label.isEmpty()) { setIconResource(R.drawable.ic_m_keyboard); iconPadding = 0 }
                layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, (40 * resources.displayMetrics.density).toInt()).apply {
                    marginEnd = ((if (i == 2) 12 else 4) * resources.displayMetrics.density).toInt()
                }
                setOnClickListener { showGroup(i) }
            }
            tabs += t
            row.addView(t)
        }

        fun add(label: String, action: (MaterialButton) -> Unit) {
            val b = MaterialButton(this, null, com.google.android.material.R.attr.materialButtonStyle)
            b.text = label
            b.isAllCaps = false
            b.minWidth = 0
            b.minimumWidth = 0
            b.minHeight = 0
            b.minimumHeight = 0
            b.setPadding(28, 0, 28, 0)
            b.textSize = 13f
            b.cornerRadius = 22
            b.insetTop = 0
            b.insetBottom = 0
            b.backgroundTintList = android.content.res.ColorStateList.valueOf(0xCC1E2A40.toInt())
            b.setTextColor(0xFFE4ECFF.toInt())
            val lp = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, (40 * resources.displayMetrics.density).toInt())
            lp.marginEnd = (4 * resources.displayMetrics.density).toInt()
            b.layoutParams = lp
            b.setOnClickListener { action(b) }
            row.addView(b)
            groups[groupNow].add(b)
        }

        fun key(label: String, code: Int) = add(label) { input.tapKey(code) }

        fun modifier(label: String, code: Int) = add(label) { b ->
            if (sticky.containsKey(code)) {
                input.sendKey(code, false)
                sticky.remove(code)
                b.backgroundTintList = android.content.res.ColorStateList.valueOf(0xCC1E2A40.toInt())
            } else {
                input.sendKey(code, true)
                sticky[code] = b
                b.backgroundTintList = android.content.res.ColorStateList.valueOf(accentColor)
            }
        }

        key("Esc", 0x01)
        key("Tab", 0x0F)
        modifier("Ctrl", KeyMap.LCTRL)
        modifier("Alt", KeyMap.LALT)
        modifier("Shift", KeyMap.LSHIFT)
        modifier("Win", KeyMap.LWIN)
        add("Ctrl+Alt+Del") {
            input.sendKey(KeyMap.LCTRL, true); input.sendKey(KeyMap.LALT, true)
            input.sendKey(0x53 or E, true); input.sendKey(0x53 or E, false)
            input.sendKey(KeyMap.LALT, false); input.sendKey(KeyMap.LCTRL, false)
        }
        key("Enter", 0x1C)
        key("⌫", 0x0E)
        key("Del", 0x53 or E)
        key("Space", 0x39)
        groupNow = 1
        key("←", 0x4B or E)
        key("↑", 0x48 or E)
        key("↓", 0x50 or E)
        key("→", 0x4D or E)
        key("Home", 0x47 or E)
        key("End", 0x4F or E)
        key("PgUp", 0x49 or E)
        key("PgDn", 0x51 or E)
        key("Ins", 0x52 or E)
        key("PrtSc", 0x37 or E)
        groupNow = 2
        for (i in 1..10) key("F$i", 0x3A + i)
        key("F11", 0x57)
        key("F12", 0x58)
        showGroup(0)
    }

    private fun releaseSticky() {
        if (sticky.isEmpty()) return
        for ((code, b) in sticky) {
            input.sendKey(code, false)
            b.backgroundTintList = android.content.res.ColorStateList.valueOf(0xCC1E2A40.toInt())
        }
        sticky.clear()
    }

    // меню машины: карточка-список с разделами (MenuCard), все пункты — в одной плавной прокрутке
    private fun showMenu(anchor: View) {
        val menu = MenuCard(this)

        menu.section(getString(R.string.menu_options), vm.name)
        if (onTelevision()) menu.item(R.drawable.ic_m_keyboard, getString(R.string.keyboard)) { togglePanel() }
        menu.item(R.drawable.ic_m_screenshot, getString(R.string.menu_screenshot)) { screenshot() }
        menu.item(R.drawable.ic_m_console, getString(R.string.menu_console)) { showConsole() }
        val paused = NativeBridge.status().contains("||")
        menu.item(if (paused) R.drawable.ic_m_play else R.drawable.ic_m_pause, getString(if (paused) R.string.menu_resume else R.string.pause)) { NativeBridge.command(1) }
        menu.item(if (muted) R.drawable.ic_m_sound_off else R.drawable.ic_m_sound_on, getString(if (muted) R.string.menu_unmute else R.string.menu_mute)) {
            muted = !muted
            NativeBridge.command(4)
        }
        menu.item(R.drawable.ic_m_cd, T.t("Guest Additions + shared folder", "Дополнения и общая папка", "Доповнення і спільна тека")) { connectGuestTools() }
        menu.item(R.drawable.ic_m_folder, getString(R.string.menu_shared)) { showShared() }
        menu.item(R.drawable.ic_m_save, getString(R.string.menu_save_state)) { snapshot(1) }
        menu.item(R.drawable.ic_m_restore, getString(R.string.menu_restore_state)) { snapshot(2) }

        menu.section(getString(R.string.menu_devices))
        menu.media(R.drawable.ic_m_cd, getString(R.string.menu_cd), if (cdPath != null) cdName ?: "" else null, getString(R.string.menu_no_media), getString(R.string.menu_eject),
            { cdPicker.launch(arrayOf("*/*")) }) {
            cdPath = null
            cdName = null
            NativeBridge.changeMedia(floppyPath ?: "", "")
        }
        menu.media(R.drawable.ic_m_floppy, getString(R.string.menu_floppy), if (floppyPath != null) floppyName ?: "" else null, getString(R.string.menu_no_media), getString(R.string.menu_eject),
            { floppyPicker.launch(arrayOf("*/*")) }) {
            floppyPath = null
            floppyName = null
            NativeBridge.changeMedia("", cdPath ?: "")
        }
        menu.item(R.drawable.ic_m_usb, T.t("USB devices", "USB-устройства", "USB-пристрої")) { usbPass.showDevices() }
        menu.toggle(R.drawable.ic_m_usb, T.t("Touch screen and tilt sensor", "Сенсорный экран и датчик наклона", "Сенсорний екран і датчик нахилу"),
            NativeBridge.touchEnabled()) { on -> setTouch(on) }

        menu.section(getString(R.string.menu_tools))
        menu.item(R.drawable.ic_m_gamepad, getString(R.string.menu_buttons)) { chooseProfile() }
        menu.item(R.drawable.ic_m_edit, getString(R.string.menu_edit_buttons)) { editControls() }
        menu.item(R.drawable.ic_m_keyboard, T.t("Type clipboard text", "Ввести текст из буфера", "Ввести текст з буфера")) { pasteClipboard() }
        if (ui("render", "gl") == "gl") {
            menu.toggle(R.drawable.ic_m_stretch, T.t("CRT scanlines", "Строки CRT", "Рядки CRT"), ui("crt", "0") == "1") { on ->
                saveUi("crt", if (on) "1" else "0")
                NativeBridge.setCrt(on)
            }
        }
        menu.toggle(R.drawable.ic_m_keyboard, getString(R.string.menu_pc_keyboard), builtinKeyboard()) { on ->
            saveUi("builtinKeyboard", if (on) "1" else "0")
            if (on) {
                keyboard.open()
                androidx.core.content.ContextCompat.getSystemService(this@EmulatorActivity, InputMethodManager::class.java)!!.hideSoftInputFromWindow(input.windowToken, 0)
            } else keyboard.close()
        }
        menu.toggle(R.drawable.ic_m_keybar, getString(R.string.menu_key_bar), !keyPanel.collapsed) { on -> keyPanel.collapsed = !on }
        menu.toggle(R.drawable.ic_m_stretch, getString(R.string.menu_stretch), ui("scale", "fit") == "stretch") { on ->
            saveUi("scale", if (on) "stretch" else "fit"); layoutScreen()
        }
        menu.toggle(R.drawable.ic_m_battery, getString(R.string.menu_power_save), powerSave) { on -> setPowerSave(on) }

        menu.section(getString(R.string.menu_power))
        menu.item(R.drawable.ic_m_reset, getString(R.string.reset)) { NativeBridge.command(2) }
        // кнопка питания ACPI; если гость не выключился (нет ACPI, завис), повторное нажатие — принудительно
        menu.item(R.drawable.ic_m_power, getString(R.string.power)) {
            val now = System.currentTimeMillis()
            if (now - powerPressed < 15000) {
                File(vm.dir, SUSPEND).deleteRecursively()
                NativeBridge.stop()
                finish()
            } else {
                powerPressed = now
                NativeBridge.command(3)
                Toast.makeText(this, T.t("Power button sent. Press again to force power off",
                    "Кнопка питания нажата. Нажмите ещё раз, чтобы выключить принудительно",
                    "Кнопку живлення натиснуто. Натисніть ще раз, щоб вимкнути примусово"), Toast.LENGTH_LONG).show()
            }
        }
        menu.item(R.drawable.ic_m_quit, getString(R.string.quit)) { confirmQuit() }

        menu.show()
    }

    private var clipboardInput: Runnable? = null

    private fun pasteClipboard() {
        val clipboard = androidx.core.content.ContextCompat.getSystemService(this@EmulatorActivity, android.content.ClipboardManager::class.java)!!
        val clip = clipboard.primaryClip
        val text = if (clip != null && clip.itemCount > 0) clip.getItemAt(0).text?.toString() else null
        val keys = text.orEmpty().take(2048).replace("\r\n", "\n").replace('\r', '\n')
            .mapNotNull { KeyMap.fromChar(it, input.russianLayout) }
        if (keys.isEmpty()) {
            Toast.makeText(this, T.t("No text that can be typed", "Нет текста для ввода", "Немає тексту для введення"), Toast.LENGTH_SHORT).show()
            return
        }
        if (NativeBridge.status().contains("||")) {
            Toast.makeText(this, T.t("Resume the VM before typing", "Сначала продолжите работу ВМ", "Спочатку продовжте роботу ВМ"), Toast.LENGTH_SHORT).show()
            return
        }
        stopClipboardInput()
        var index = 0
        val sender = object : Runnable {
            override fun run() {
                if (clipboardInput !== this || isFinishing || !hasWindowFocus() || Global.runningVmDir == null) {
                    stopClipboardInput()
                    return
                }
                val (key, shift) = keys[index++]
                input.tapKey(key, shift)
                if (index < keys.size) ui.postDelayed(this, 16) else clipboardInput = null
            }
        }
        clipboardInput = sender
        ui.postDelayed(sender, 180)
    }

    private fun stopClipboardInput() {
        clipboardInput?.let { ui.removeCallbacks(it) }
        clipboardInput = null
    }

    // консоль: состояние машины и журнал приложения с ядром (системный журнал этого процесса)
    private fun showConsole() {
        val dp = resources.displayMetrics.density
        val log = TextView(this).apply {
            typeface = android.graphics.Typeface.MONOSPACE
            textSize = 11f
            setTextColor(0xFFD7E3D0.toInt())
            setTextIsSelectable(true)
            setPadding((12 * dp).toInt(), (10 * dp).toInt(), (12 * dp).toInt(), (10 * dp).toInt())
        }
        val scroll = android.widget.ScrollView(this).apply {
            setBackgroundColor(0xFF0B0E0B.toInt())
            addView(log)
        }
        fun refresh() {
            Thread {
                val lines = try {
                    val args = mutableListOf("logcat", "-d", "-t", "400", "-v", "time")
                    if (android.os.Build.VERSION.SDK_INT >= 24) args += "--pid=${android.os.Process.myPid()}"
                    args += "*:I"
                    val process = ProcessBuilder(args).redirectErrorStream(true).start()
                    process.inputStream.bufferedReader().use { it.readText() }.lines()
                        .filter { it.isNotBlank() && !it.startsWith("---") }.joinToString("\n")
                } catch (e: Exception) {
                    e.message ?: ""
                }
                ui.post {
                    val serial = NativeBridge.serialLog()
                    val guest = if (serial.isBlank()) "" else "\n\nCOM1 (ttyS0)\n$serial"
                    log.text = NativeBridge.status() + "\n\n" + lines.ifEmpty { getString(R.string.console_empty) } + guest
                    scroll.post { scroll.fullScroll(View.FOCUS_DOWN) }
                }
            }.start()
        }
        refresh()
        val dialog = MaterialAlertDialogBuilder(this).setTitle(R.string.console_title).setView(scroll)
            .setNegativeButton(R.string.console_close, null)
            .setNeutralButton(R.string.console_copy, null)
            .setPositiveButton(R.string.console_refresh, null)
            .show()
        // кнопки не закрывают окно консоли
        dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE).setOnClickListener { refresh() }
        dialog.getButton(android.content.DialogInterface.BUTTON_NEUTRAL).setOnClickListener { copyText(log.text) }
    }

    private fun copyText(text: CharSequence) {
        androidx.core.content.ContextCompat.getSystemService(this@EmulatorActivity, android.content.ClipboardManager::class.java)!!.setPrimaryClip(android.content.ClipData.newPlainText("Dimobox", text))
        Toast.makeText(this, R.string.copied, Toast.LENGTH_SHORT).show()
    }

    // общая папка (диск D:): выбирается в настройках выключенной машины, здесь — куда она подключена
    private fun showShared() {
        val path = vm.cfg["shared"].orEmpty()
        val dialog = MaterialAlertDialogBuilder(this).setTitle(R.string.menu_shared)
            .setMessage(if (path.isEmpty()) getString(R.string.shared_off) else getString(R.string.shared_on, path))
            .setPositiveButton("OK", null)
        if (path.isNotEmpty()) dialog.setNeutralButton(R.string.console_copy) { _, _ -> copyText(path) }
        dialog.show()
    }

    // одна кнопка на работающей машине: диск гостевых дополнений в привод и общая папка как диск — без перезагрузки
    private fun connectGuestTools() {
        Toast.makeText(this, T.t("Please wait…", "Подождите…", "Зачекайте…"), Toast.LENGTH_SHORT).show()
        val previousCd = cdPath
        Thread {
            val iso = GuestIso.extract(this)
            if (iso == null) {
                ui.post {
                    if (!isFinishing && !isDestroyed) Toast.makeText(this, GuestIso.errorMessage(), Toast.LENGTH_LONG).show()
                }
                return@Thread
            }
            var folder = vm.cfg["shared"].orEmpty()
            if (folder.isEmpty()) {
                // память телефона, если есть доступ ко всем файлам; иначе папка приложения
                val all = android.os.Build.VERSION.SDK_INT < 30 || android.os.Environment.isExternalStorageManager()
                folder = if (all) File(android.os.Environment.getExternalStorageDirectory(), "Dimobox/Shared").absolutePath
                else File(getExternalFilesDir(null) ?: filesDir, "Shared").absolutePath
            }
            File(folder).mkdirs()
            if (isFinishing || isDestroyed) return@Thread
            // Составление списка большой общей папки не должно блокировать UI.
            val attached = NativeBridge.attachShared(folder)
            ui.post {
                if (isFinishing || isDestroyed) return@post
                if (attached) {
                    vm.cfg["shared"] = folder
                    vm.save()
                }
                if (cdPath != previousCd) return@post
                cdPath = iso.absolutePath
                cdName = iso.name
                // Сначала пустой лоток, затем новый диск, чтобы Windows заметила смену.
                NativeBridge.changeMedia(floppyPath ?: "", "")
                ui.postDelayed({
                    if (!isFinishing && !isDestroyed && cdPath == iso.absolutePath)
                        NativeBridge.changeMedia(floppyPath ?: "", iso.absolutePath)
                }, 1200)
                MaterialAlertDialogBuilder(this).setTitle(T.t("Guest Additions", "Гостевые дополнения", "Гостьові доповнення"))
                    .setMessage(T.t("Disc inserted: run DimoboxTools.exe from the CD drive in Windows.\n\nShared folder: ", "Диск вставлен: в Windows запустите DimoboxTools.exe с привода CD.\n\nОбщая папка: ", "Диск вставлено: у Windows запустіть DimoboxTools.exe з приводу CD.\n\nСпільна тека: ") + (if (attached) folder else "?") +
                        T.t("\n\nWith the additions installed it appears as a new disk within seconds, otherwise after a restart of Windows.", "\n\nЕсли дополнения уже установлены, она появится новым диском за несколько секунд, иначе — после перезагрузки Windows.", "\n\nЯкщо доповнення вже встановлено, вона з'явиться новим диском за кілька секунд, інакше — після перезавантаження Windows."))
                    .setPositiveButton("OK", null).show()
            }
        }.start()
    }

    // снимок состояния машины (память, процессор, устройства, диск) в папку ВМ/snapshots/quick
    private fun snapshot(cmd: Int) {
        val dir = File(vm.dir, "snapshots/quick")
        if (cmd == 2 && !File(dir, "state.bin").exists()) {
            Toast.makeText(this, T.t("No saved state yet", "Сохранённого состояния ещё нет", "Збереженого стану ще немає"), Toast.LENGTH_SHORT).show()
            return
        }
        dir.mkdirs()
        Toast.makeText(this, T.t("Please wait…", "Подождите…", "Зачекайте…"), Toast.LENGTH_SHORT).show()
        suspendQueue.execute {
            val error = NativeBridge.snapshot(cmd, dir.absolutePath)
            ui.post {
                Toast.makeText(this, if (error.isEmpty()) T.t("Done", "Готово", "Готово") else ErrorText.message(error), Toast.LENGTH_LONG).show()
            }
        }
    }

    private fun screenshot() {
        val dir = getExternalFilesDir(android.os.Environment.DIRECTORY_PICTURES) ?: vm.dir
        val file = File(dir, "dimobox-${System.currentTimeMillis()}.png")
        val ok = NativeBridge.screenshot(file.absolutePath)
        Toast.makeText(this, if (ok) file.absolutePath else "?", Toast.LENGTH_LONG).show()
    }

    private lateinit var keyboard: KeyboardPanel
    private lateinit var topPanel: SlidePanel
    private lateinit var keyPanel: SlidePanel
    private var wantedText = false
    private lateinit var overlay: ControlsOverlay
    private var profile = ""
    private var editBar: View? = null

    private fun saveUi(key: String, value: String) {
        vm.android[key] = value
        vm.save()
    }

    private fun chooseProfile() {
        val names = ControlProfiles.names(this)
        val extra = listOf(T.t("+ New set", "+ Новый набор", "+ Новий набір"), T.t("Import from file…", "Импорт из файла…", "Імпорт з файлу…")) +
            (if (profile.isEmpty()) emptyList() else listOf(T.t("Export current set…", "Экспорт текущего набора…", "Експорт поточного набору…"),
                T.t("Delete current set", "Удалить текущий набор", "Видалити поточний набір")))
        val items = (listOf(T.t("None", "Нет", "Немає")) + names.map { if (it == profile) "✓ $it" else it } + extra).toTypedArray()
        MaterialAlertDialogBuilder(this).setTitle(T.t("On-screen buttons", "Экранные кнопки", "Екранні кнопки")).setItems(items) { _, which ->
            when (which - names.size - 1) {
                in Int.MIN_VALUE..-1 -> setProfile(if (which == 0) "" else names[which - 1])
                0 -> newProfileName { name -> ControlProfiles.save(this, name, emptyList()); setProfile(name); editControls() }
                1 -> importPicker.launch(arrayOf("*/*"))
                2 -> exportPicker.launch("$profile.${ControlProfiles.EXT}")
                3 -> MaterialAlertDialogBuilder(this).setMessage(T.t("Delete set ", "Удалить набор ", "Видалити набір ") + "«$profile»?")
                    .setNegativeButton(R.string.cancel, null)
                    .setPositiveButton(T.t("Delete", "Удалить", "Видалити")) { _, _ -> ControlProfiles.delete(this, profile); setProfile("") }.show()
            }
        }.show()
    }

    private fun newProfileName(done: (String) -> Unit) {
        val edit = android.widget.EditText(this).apply { setText(T.t("My set", "Мой набор", "Мій набір")) }
        MaterialAlertDialogBuilder(this).setTitle(T.t("Set name", "Имя набора", "Назва набору")).setView(edit)
            .setPositiveButton("OK") { _, _ -> done(edit.text.toString().replace(Regex("[\\\\/:*?\"<>|]"), "_").ifBlank { "Set" }) }
            .setNegativeButton(R.string.cancel, null).show()
    }

    // редактор: перетаскивание, размер, удаление, новые клавиши и джойстики
    private fun editControls() {
        if (profile.isEmpty()) {
            newProfileName { name -> ControlProfiles.save(this, name, overlay.controls); setProfile(name); editControls() }
            return
        }
        overlay.editing = true
        val bar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setBackgroundResource(R.drawable.bg_overlay)
            setPadding(12, 8, 12, 8)
        }
        fun btn(label: String, action: () -> Unit) = bar.addView(MaterialButton(this).apply {
            text = label; isAllCaps = false; textSize = 12f; minWidth = 0; minimumWidth = 0
            setPadding(24, 0, 24, 0); setOnClickListener { action() }
        }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { marginEnd = 8 })
        btn(T.t("+ Key", "+ Клавиша", "+ Клавіша")) { addKey() }
        btn(T.t("+ Stick", "+ Крестовина", "+ Хрестовина")) {
            val kinds = arrayOf("WASD", "↑ ↓ ← →", "Num 8 2 4 6")
            MaterialAlertDialogBuilder(this).setItems(kinds) { _, w ->
                val n = when (w) { 0 -> listOf("W", "S", "A", "D"); 1 -> listOf("↑", "↓", "←", "→"); else -> listOf("Num8", "Num2", "Num4", "Num6") }
                overlay.add(Control("stick", kinds[w].take(5), n.map { PcKeys.code(it)!! }.toMutableList(), 0.5f, 0.5f, 0.2f))
            }.show()
        }
        btn(T.t("Properties…", "Свойства…", "Властивості…")) { properties() }
        btn("−") { overlay.resizeSelected(0.85f) }
        btn("+") { overlay.resizeSelected(1.18f) }
        btn("↔−") { overlay.widenSelected(0.85f) }
        btn("↔+") { overlay.widenSelected(1.18f) }
        btn(T.t("Delete", "Удалить", "Видалити")) { overlay.deleteSelected() }
        btn(T.t("Opacity", "Прозрачность", "Прозорість")) {
            overlay.opacity = if (overlay.opacity > 0.7f) 0.25f else overlay.opacity + 0.15f
            saveUi("controlsAlpha", (overlay.opacity * 100).toInt().toString()); overlay.invalidate()
        }
        btn(T.t("Done", "Готово", "Готово")) {
            ControlProfiles.save(this, profile, overlay.controls)
            overlay.editing = false
            (editBar?.parent as? ViewGroup)?.removeView(editBar)
            editBar = null
        }
        val scroll = android.widget.HorizontalScrollView(this).apply { addView(bar) }
        findViewById<FrameLayout>(R.id.root).addView(scroll, FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
            ViewGroup.LayoutParams.WRAP_CONTENT, android.view.Gravity.TOP or android.view.Gravity.CENTER_HORIZONTAL).apply { topMargin = 24 })
        editBar = scroll
        Toast.makeText(this, T.t("Drag buttons to move them, tap to select", "Перетаскивайте кнопки, нажмите — чтобы выбрать",
            "Перетягуйте кнопки, натисніть — щоб вибрати"), Toast.LENGTH_LONG).show()
    }

    // свойства выбранной кнопки: подпись, форма, цвет, невидимость, иконка, звук, клавиши
    private fun properties() {
        val c = overlay.selectedControl()
        if (c == null) {
            Toast.makeText(this, T.t("Tap a button first", "Сначала нажмите на кнопку", "Спочатку натисніть на кнопку"), Toast.LENGTH_SHORT).show()
            return
        }
        val dp = resources.displayMetrics.density
        val box = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setPadding((20 * dp).toInt(), (8 * dp).toInt(), (20 * dp).toInt(), 0) }
        fun caption(s: String) = box.addView(TextView(this).apply { text = s; setPadding(0, (10 * dp).toInt(), 0, (4 * dp).toInt()) })

        caption(T.t("Label", "Подпись", "Підпис"))
        val label = android.widget.EditText(this).apply { setText(c.label) }
        box.addView(label)

        caption(T.t("Shape", "Форма", "Форма"))
        val shapes = listOf("rounded" to T.t("Rounded", "Скруглённая", "Заокруглена"), "circle" to T.t("Circle", "Круг", "Коло"),
            "rect" to T.t("Rectangle", "Прямоугольник", "Прямокутник"))
        val group = android.widget.RadioGroup(this).apply { orientation = android.widget.RadioGroup.HORIZONTAL }
        for ((i, s) in shapes.withIndex()) group.addView(android.widget.RadioButton(this).apply { id = 100 + i; text = s.second; isChecked = c.shape == s.first })
        box.addView(group)

        caption(T.t("Color", "Цвет", "Колір"))
        var color = c.color
        val palette = intArrayOf(0, 0xFF3D6FE0.toInt(), 0xFFE53935.toInt(), 0xFF43A047.toInt(), 0xFFFB8C00.toInt(), 0xFF8E24AA.toInt(),
            0xFF00ACC1.toInt(), 0xFFFDD835.toInt(), 0xFF757575.toInt(), 0xFF000000.toInt())
        val row = LinearLayout(this)
        val swatches = mutableListOf<View>()
        fun paint() = swatches.forEachIndexed { i, v ->
            v.background = android.graphics.drawable.GradientDrawable().apply {
                shape = android.graphics.drawable.GradientDrawable.OVAL
                setColor(if (palette[i] == 0) 0xFF1B2538.toInt() else palette[i])
                setStroke((if (palette[i] == color) 3 else 1) * dp.toInt(), if (palette[i] == color) 0xFFFFB13B.toInt() else 0x668FB4FF)
            }
        }
        for (p in palette) {
            val v = View(this)
            v.setOnClickListener { color = p; paint() }
            swatches += v
            row.addView(v, LinearLayout.LayoutParams((30 * dp).toInt(), (30 * dp).toInt()).apply { marginEnd = (6 * dp).toInt() })
        }
        paint()
        box.addView(android.widget.HorizontalScrollView(this).apply { addView(row) })

        val hidden = android.widget.CheckBox(this).apply {
            text = T.t("Invisible (works, shown only in the editor)", "Невидимая (работает, видна только в редакторе)", "Невидима (працює, видно лише в редакторі)")
            isChecked = c.hidden
        }
        box.addView(hidden)
        val toggle = android.widget.CheckBox(this).apply {
            text = T.t("Toggle (first press holds, second releases)", "Переключатель (первое нажатие — зажать, второе — отпустить)", "Перемикач (перше натискання — затиснути, друге — відпустити)")
            isChecked = c.toggle
        }
        if (c.type == "key") box.addView(toggle)

        fun action(text: String, run: () -> Unit) = box.addView(MaterialButton(this).apply {
            this.text = text; isAllCaps = false; setOnClickListener { run() }
        })
        action(T.t("Icon (picture)…", "Иконка (картинка)…", "Іконка (картинка)…")) { assetTarget = { c.icon = it }; iconPicker.launch(arrayOf("image/*")) }
        action(T.t("Press sound…", "Звук нажатия…", "Звук натискання…")) { assetTarget = { c.sound = it }; soundPicker.launch(arrayOf("audio/*")) }
        action(T.t("Remove icon and sound", "Убрать иконку и звук", "Прибрати іконку і звук")) { c.icon = ""; c.sound = ""; overlay.changed() }
        if (c.type == "key") action(T.t("Change keys…", "Изменить клавиши…", "Змінити клавіші…")) { pickKeys { codes, _ -> c.codes = codes; overlay.changed() } }

        MaterialAlertDialogBuilder(this).setTitle(T.t("Button", "Кнопка", "Кнопка"))
            .setView(android.widget.ScrollView(this).apply { addView(box) })
            .setPositiveButton("OK") { _, _ ->
                c.label = label.text.toString()
                c.shape = shapes.getOrNull(group.checkedRadioButtonId - 100)?.first ?: c.shape
                c.color = color
                c.hidden = hidden.isChecked
                c.toggle = toggle.isChecked
                overlay.changed()
            }
            .setNegativeButton(R.string.cancel, null).show()
    }

    private fun pickKeys(done: (MutableList<Int>, String) -> Unit) {
        val keys = listOf(T.t("Left mouse", "Левая кнопка мыши", "Ліва кнопка миші") to PcKeys.MOUSE_LEFT,
            T.t("Right mouse", "Правая кнопка мыши", "Права кнопка миші") to PcKeys.MOUSE_RIGHT,
            T.t("Middle mouse", "Средняя кнопка мыши", "Середня кнопка миші") to PcKeys.MOUSE_MIDDLE,
            T.t("Hide / show buttons", "Спрятать / показать кнопки", "Сховати / показати кнопки") to PcKeys.TOGGLE) + PcKeys.all
        val names = keys.map { it.first }.toTypedArray()
        val checked = BooleanArray(names.size)
        MaterialAlertDialogBuilder(this).setTitle(T.t("Keys (several = combination)", "Клавиши (несколько — сочетание)", "Клавіші (кілька — комбінація)"))
            .setMultiChoiceItems(names, checked) { _, i, c -> checked[i] = c }
            .setPositiveButton("OK") { _, _ ->
                val picked = keys.filterIndexed { i, _ -> checked[i] }
                if (picked.isNotEmpty()) {
                    val label = picked.joinToString("+") {
                        when (it.second) { PcKeys.MOUSE_LEFT -> T.t("LMB", "ЛКМ", "ЛКМ"); PcKeys.MOUSE_RIGHT -> T.t("RMB", "ПКМ", "ПКМ"); PcKeys.MOUSE_MIDDLE -> T.t("MMB", "СКМ", "СКМ"); PcKeys.TOGGLE -> "☰"; else -> it.first }
                    }
                    done(picked.map { it.second }.toMutableList(), label)
                }
            }.setNegativeButton(R.string.cancel, null).show()
    }

    private fun addKey() = pickKeys { codes, label -> overlay.add(Control("key", label, codes, 0.5f, 0.5f, 0.085f)) }

    // выход: «Сохранить и выйти» — приостановка (состояние без копий дисков, как спящий режим): следующий запуск
    // продолжит с того же места за секунды; «Выключить» — без сохранения
    private fun confirmQuit() {
        MaterialAlertDialogBuilder(this)
            .setMessage(T.t("Save the machine state for a fast start next time?",
                "Сохранить состояние машины? В следующий раз она продолжит с того же места за секунды (быстрый старт).",
                "Зберегти стан машини? Наступного разу вона продовжить з того ж місця за секунди (швидкий старт)."))
            .setNeutralButton(R.string.cancel, null)
            .setNegativeButton(T.t("Power off", "Выключить", "Вимкнути")) { _, _ -> File(vm.dir, SUSPEND).deleteRecursively(); finish() }
            .setPositiveButton(T.t("Save and exit", "Сохранить и выйти", "Зберегти й вийти")) { _, _ -> suspendAndQuit() }
            .show()
    }

    private val SUSPEND = "snapshots/suspend"

    // все операции со снимками приостановки — по очереди в одном потоке: команды машине не перекрывают друг друга
    // (сворачивание во время восстановления, «Сохранить и выйти» сразу после возврата из фона)
    private val suspendQueue = java.util.concurrent.Executors.newSingleThreadExecutor()
    private var quitting = false
    @Volatile private var backgroundSaved = false
    @Volatile private var backgroundSaving = false

    // Снимок 4 останавливает гостя до подтверждения. При отказе накопителя
    // можно продолжить работу, не теряя запущенные программы.
    private fun saveSuspended(): String {
        val dir = File(vm.dir, SUSPEND)
        if (dir.exists() && !dir.deleteRecursively()) return "Cannot replace saved state"
        val error = NativeBridge.snapshot(4, dir.absolutePath)
        if (error.isNotEmpty()) return error
        return try {
            SuspendState.commit(vm, dir)
            ""
        } catch (e: java.io.IOException) {
            dir.deleteRecursively()
            NativeBridge.command(5)
            e.message ?: "Cannot write saved state"
        }
    }

    private fun suspendAndQuit() {
        if (quitting) return
        quitting = true
        Toast.makeText(this, T.t("Saving…", "Сохранение…", "Збереження…"), Toast.LENGTH_SHORT).show()
        suspendQueue.execute {
            val error = saveSuspended()
            ui.post {
                if (error.isEmpty()) finish()
                else {
                    quitting = false
                    Toast.makeText(this, ErrorText.message(error), Toast.LENGTH_LONG).show()
                }
            }
        }
    }

    override fun onStop() {
        super.onStop()
        if (isFinishing || quitting || !Global.pauseInBackground(this) || !NativeBridge.isRunning()) return
        backgroundSaving = true
        suspendQueue.execute {
            try {
                backgroundSaved = saveSuspended().isEmpty()
            } finally {
                backgroundSaving = false
            }
        }
    }

    override fun onStart() {
        super.onStart()
        // вернулись, пока ещё пишется снимок: машина продолжит, как только он допишется (секунды)
        if (backgroundSaving) Toast.makeText(this, T.t("Finishing saving…", "Дописывается сохранение…", "Дописується збереження…"), Toast.LENGTH_SHORT).show()
        suspendQueue.execute {
            if (backgroundSaved) {
                backgroundSaved = false
                File(vm.dir, SUSPEND).deleteRecursively()       // сначала удалить: после этого гость снова пишет диск
                NativeBridge.command(5)
            }
        }
    }

    // Команда уже поставлена в очередь до первого шага процессора.
    private fun waitForRestore(dir: File) {
        Toast.makeText(this, T.t("Resuming…", "Продолжение с сохранённого места…", "Продовження зі збереженого місця…"), Toast.LENGTH_SHORT).show()
        suspendQueue.execute {
            val error = NativeBridge.snapshot(0, dir.absolutePath)
            dir.deleteRecursively()
            if (error.isNotEmpty()) {
                NativeBridge.command(2)         // не вышло — обычная загрузка с нуля
                ui.post { Toast.makeText(this, ErrorText.message(error), Toast.LENGTH_LONG).show() }
            }
        }
    }

    // физическая клавиатура (USB, Bluetooth): все клавиши — гостю, прежде чем Android их обработает (Win, Alt+Tab,
    // Esc, Ctrl+…); громкость и питание остаются телефону
    private fun physicalKey(e: android.view.KeyEvent): Boolean {
        val dev = e.device ?: return false
        if (onTelevision() && keyboard.hasFocus()) return false
        if (dev.isVirtual || !e.isFromSource(android.view.InputDevice.SOURCE_KEYBOARD)) return false
        if (e.keyCode == android.view.KeyEvent.KEYCODE_VOLUME_UP || e.keyCode == android.view.KeyEvent.KEYCODE_VOLUME_DOWN ||
            e.keyCode == android.view.KeyEvent.KEYCODE_POWER || e.keyCode == android.view.KeyEvent.KEYCODE_BACK) return false
        return KeyMap.fromKeyCode(e.keyCode) != null
    }

    override fun dispatchKeyEvent(e: android.view.KeyEvent): Boolean {
        if (onTelevision() && e.keyCode == android.view.KeyEvent.KEYCODE_MENU) {
            if (e.action == android.view.KeyEvent.ACTION_UP && !e.isCanceled) showMenu(findViewById(R.id.btnMenu))
            return true
        }
        if (physicalKey(e) && (e.action == android.view.KeyEvent.ACTION_DOWN || e.action == android.view.KeyEvent.ACTION_UP)) {
            input.sendKey(KeyMap.fromKeyCode(e.keyCode)!!, e.action == android.view.KeyEvent.ACTION_DOWN)
            return true
        }
        return super.dispatchKeyEvent(e)
    }

    override fun dispatchKeyShortcutEvent(e: android.view.KeyEvent): Boolean = if (physicalKey(e)) true else super.dispatchKeyShortcutEvent(e)

    // энергосбережение: мало заряда (20 % и меньше, не на зарядке) — предложить ограничить скорость (один раз за запуск)
    private var batteryAsked = false
    private var batteryCheckedAt = 0L
    private var powerSave = false

    private fun checkBattery() {
        val now = System.currentTimeMillis()
        if (batteryAsked || now - batteryCheckedAt < 30_000) return
        batteryCheckedAt = now
        val info = registerReceiver(null, android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED)) ?: return
        val level = info.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL, -1)
        val scale = info.getIntExtra(android.os.BatteryManager.EXTRA_SCALE, 100)
        val plugged = info.getIntExtra(android.os.BatteryManager.EXTRA_PLUGGED, 0) != 0
        if (level < 0 || scale <= 0 || plugged) return
        val percent = level * 100 / scale
        if (percent > 20) return
        batteryAsked = true
        MaterialAlertDialogBuilder(this)
            .setTitle(T.t("Low battery", "Мало заряда", "Мало заряду") + " ($percent%)")
            .setMessage(T.t("Limit the emulator speed to save battery? It can be turned off in the menu.",
                "Ограничить скорость эмулятора, чтобы сберечь батарею? Выключить можно в меню.",
                "Обмежити швидкість емулятора, щоб зберегти батарею? Вимкнути можна в меню."))
            .setNegativeButton(T.t("No", "Не надо", "Не треба"), null)
            .setPositiveButton(T.t("Limit (50%)", "Ограничить (50 %)", "Обмежити (50 %)")) { _, _ -> setPowerSave(true) }
            .show()
    }

    private fun setPowerSave(on: Boolean) {
        powerSave = on
        NativeBridge.setSpeedLimit(if (on) 50 else 100)
        Toast.makeText(this, if (on) T.t("Power saving: on", "Энергосбережение включено", "Енергозбереження увімкнено")
            else T.t("Power saving: off", "Энергосбережение выключено", "Енергозбереження вимкнено"), Toast.LENGTH_SHORT).show()
    }

    override fun onPause() {
        super.onPause()
        stopClipboardInput()
        if (android.os.Build.VERSION.SDK_INT >= 26) input.releasePointerCapture()
        tilt(false)
    }

    override fun onResume() {
        super.onResume()
        if (::vm.isInitialized && Global.runningVmDir != null) {
            usbPass.rescan()
            touchChanged()
        }
    }

    // ---- сенсорный экран и датчик наклона (USB HID в госте) ----
    private var tiltOn = false
    private val tiltListener = object : android.hardware.SensorEventListener {
        override fun onSensorChanged(e: android.hardware.SensorEvent) {
            // оси телефона -> оси экрана гостя (как он сейчас повёрнут); у Windows знак обратный: лёжа экраном вверх Z = -1 g
            val ax = e.values[0]; val ay = e.values[1]; val az = e.values[2]
            @Suppress("DEPRECATION")
            val rotation = windowManager.defaultDisplay.rotation
            val (sx, sy) = when (rotation) {
                android.view.Surface.ROTATION_90 -> -ay to ax
                android.view.Surface.ROTATION_180 -> -ax to -ay
                android.view.Surface.ROTATION_270 -> ay to -ax
                else -> ax to ay
            }
            val g = android.hardware.SensorManager.GRAVITY_EARTH
            NativeBridge.accel(-sx / g, -sy / g, -az / g)
        }
        override fun onAccuracyChanged(s: android.hardware.Sensor?, a: Int) {}
    }

    private fun tilt(on: Boolean) {
        if (on == tiltOn) return
        val sm = getSystemService(android.content.Context.SENSOR_SERVICE) as android.hardware.SensorManager
        if (on) {
            val s = sm.getDefaultSensor(android.hardware.Sensor.TYPE_ACCELEROMETER) ?: return
            sm.registerListener(tiltListener, s, android.hardware.SensorManager.SENSOR_DELAY_GAME)
        } else sm.unregisterListener(tiltListener)
        tiltOn = on
    }

    // сенсорный экран включили/выключили (в машине уже переключено): касания и датчик
    private fun touchChanged() {
        val on = NativeBridge.touchEnabled()
        input.direct = on
        tilt(on)
    }

    private fun setTouch(on: Boolean) {
        if (!NativeBridge.setTouch(on)) {
            Toast.makeText(this, T.t("No free USB port in the VM (4 max): return a device to Android",
                "В машине нет свободного USB-порта (их 4): верните какое-нибудь устройство в Android",
                "У машині немає вільного USB-порту (їх 4): поверніть якийсь пристрій в Android"), Toast.LENGTH_LONG).show()
            return
        }
        vm.setFlag("touch", on)
        vm.save()
        touchChanged()
        Toast.makeText(this, if (on) T.t("Touch screen on: touch the VM screen with your fingers (Windows 7+, Linux; XP — as a mouse)",
            "Сенсорный экран включён: касайтесь экрана машины пальцами (Windows 7+, Linux; XP — как мышь)",
            "Сенсорний екран увімкнено: торкайтеся екрана машини пальцями (Windows 7+, Linux; XP — як миша)")
            else T.t("Touch screen off: touchpad again", "Сенсорный экран выключен: снова тачпад", "Сенсорний екран вимкнено: знову тачпад"), Toast.LENGTH_LONG).show()
    }

    override fun onDestroy() {
        CoreFilePicker.choose = null
        ui.removeCallbacks(tick)
        // дождаться начатого снимка (сворачивание и сразу закрытие): иначе машину остановят посреди записи
        suspendQueue.shutdown()
        try { suspendQueue.awaitTermination(30, java.util.concurrent.TimeUnit.SECONDS) } catch (_: InterruptedException) {}
        usbPass.stop()
        NativeBridge.stop()
        usbDisk.close()
        EmulatorService.stop(this)
        Global.runningVmDir = null
        fds.forEach { try { it.close() } catch (_: Exception) {} }
        super.onDestroy()
    }
}
