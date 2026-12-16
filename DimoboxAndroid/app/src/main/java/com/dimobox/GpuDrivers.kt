package com.dimobox

import android.app.Activity
import android.content.Context
import android.net.Uri
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.util.zip.ZipInputStream

// Vulkan-библиотека с Turnip и проверкой (libdimoboxvk.so, TurnipProbe.cpp)
object NativeVk {
    private val loaded: Boolean by lazy {
        try { System.loadLibrary("dimoboxvk"); true } catch (e: Throwable) { false }
    }

    @JvmStatic private external fun probe(nativeDir: String, driverDir: String, driverLib: String, tmpDir: String): String

    @JvmStatic private external fun zink(nativeDir: String, driverDir: String, driverLib: String, tmpDir: String, egl: String, gles: String): String

    @JvmStatic private external fun zinkProbe(egl: String): String

    private var zinkResult: String? = null     // null — ещё не включали; "" — Zink включён; иначе причина
    private var zinkDriver = ""

    // 3D через Zink (OpenGL поверх Turnip): только если выбран свой драйвер и в APK есть Mesa (arm64).
    // Один раз на процесс — смена драйвера действует после перезапуска приложения. null — Zink не включён.
    fun prepareZink(ctx: Context): String? {
        zinkResult?.let { return it }
        // Mesa собрана с обычным TLS (ELF TLS) — он есть только с Android 10
        if (android.os.Build.VERSION.SDK_INT < 29) return null
        val d = GpuDrivers.selected(ctx) ?: return null
        val lib = ctx.applicationInfo.nativeLibraryDir
        val egl = File(lib, "libEGL_dimobox.so")
        val gles = File(lib, "libGLESv2_dimobox.so")
        if (!loaded || !egl.exists() || !gles.exists()) return null
        val tmp = File(ctx.cacheDir, "vk").apply { mkdirs() }
        val r = try {
            zink(lib, d.dir.absolutePath, d.library, tmp.absolutePath, egl.absolutePath, gles.absolutePath)
        } catch (e: Throwable) {
            e.toString()
        }
        zinkResult = r
        zinkDriver = d.dir.absolutePath
        return r
    }

    fun check(ctx: Context, driver: GpuDrivers.Driver?): String {
        if (!loaded) return "libdimoboxvk.so not loaded"
        val tmp = File(ctx.cacheDir, "vk").apply { mkdirs() }
        var text = probe(ctx.applicationInfo.nativeLibraryDir, driver?.dir?.absolutePath ?: "", driver?.library ?: "", tmp.absolutePath)
        if (driver == null) return text
        // Zink поверх этого драйвера: какой OpenGL получит 3D гостя
        val z = prepareZink(ctx)
        text += "\nZink (OpenGL → Vulkan):\n"
        text += when {
            z == null -> T.t("not available (Android 10+ ARM64 needed)", "недоступен (нужен Android 10+ ARM64)", "недоступний (потрібен Android 10+ ARM64)") + "\n"
            z.isNotEmpty() -> z + "\n"
            zinkDriver != driver.dir.absolutePath -> T.t("another driver is active until the app restarts", "до перезапуска приложения работает другой драйвер", "до перезапуску застосунку працює інший драйвер") + "\n"
            else -> zinkProbe(File(ctx.applicationInfo.nativeLibraryDir, "libEGL_dimobox.so").absolutePath)
        }
        return text
    }
}

// Драйверы GPU (Turnip и др.) в формате AdrenoTools: zip с meta.json ("name", "libraryName", ...) и .so.
// Хранятся во внутренней памяти приложения (files/gpu_drivers/<папка>): dlopen с карты памяти Android запрещает.
object GpuDrivers {
    class Driver(val dir: File, val name: String, val version: String, val description: String, val library: String)

    private fun root(ctx: Context) = File(ctx.filesDir, "gpu_drivers").apply { mkdirs() }

    private fun prefs(ctx: Context) = ctx.getSharedPreferences("global", Context.MODE_PRIVATE)

    fun list(ctx: Context): List<Driver> = root(ctx).listFiles()?.mapNotNull { read(it) }?.sortedBy { it.name } ?: emptyList()

    private fun read(dir: File): Driver? = try {
        val meta = JSONObject(File(dir, "meta.json").readText())
        val lib = meta.optString("libraryName")
        if (lib.isEmpty() || !File(dir, lib).exists()) null
        else Driver(dir, meta.optString("name", dir.name), meta.optString("driverVersion"), meta.optString("description"), lib)
    } catch (e: Exception) {
        null
    }

    // выбранный драйвер: имя папки или пусто (системный)
    fun selected(ctx: Context): Driver? = prefs(ctx).getString("gpuDriver", "")?.takeIf { it.isNotEmpty() }?.let { read(File(root(ctx), it)) }

    fun select(ctx: Context, d: Driver?) = prefs(ctx).edit().putString("gpuDriver", d?.dir?.name ?: "").apply()

    // распаковать zip драйвера; только плоские файлы (.so, meta.json), без путей
    fun import(ctx: Context, uri: Uri): Driver {
        val temp = File(root(ctx), ".import-${System.currentTimeMillis()}").apply { mkdirs() }
        try {
            ZipInputStream(ctx.contentResolver.openInputStream(uri) ?: throw IOException("?")).use { zip ->
                while (true) {
                    val e = zip.nextEntry ?: break
                    if (e.isDirectory) continue
                    val name = e.name.substringAfterLast('/')
                    if (name.isEmpty() || name.startsWith(".")) continue
                    File(temp, name).outputStream().use { zip.copyTo(it) }
                }
            }
            val d = read(temp) ?: throw IOException(T.t("Not a GPU driver: meta.json with libraryName is missing",
                "Это не драйвер GPU: нет meta.json с libraryName", "Це не драйвер GPU: немає meta.json з libraryName"))
            val clean = d.name.replace(Regex("[^A-Za-z0-9._-]+"), "_").take(60).ifEmpty { "driver" }
            var target = File(root(ctx), clean)
            var n = 2
            while (target.exists()) target = File(root(ctx), "${clean}_${n++}")
            if (!temp.renameTo(target)) throw IOException(target.absolutePath)
            return read(target)!!
        } finally {
            temp.deleteRecursively()
        }
    }

    // окно «Драйвер GPU»: системный / импортированные, «Проверить», «Импорт», «Удалить»
    fun show(activity: Activity, pickZip: () -> Unit) {
        val drivers = list(activity)
        val current = selected(activity)
        val names = (listOf(T.t("System driver (Adreno / Mali)", "Системный драйвер (Adreno / Mali)", "Системний драйвер (Adreno / Mali)")) +
            drivers.map { it.name + (if (it.version.isNotEmpty()) "  ·  ${it.version}" else "") }).toTypedArray()
        var choice = if (current == null) 0 else drivers.indexOfFirst { it.dir == current.dir } + 1
        MaterialAlertDialogBuilder(activity).setTitle(T.t("GPU driver (Vulkan)", "Драйвер GPU (Vulkan)", "Драйвер GPU (Vulkan)"))
            .setSingleChoiceItems(names, choice) { _, which -> choice = which }
            .setPositiveButton(T.t("Check", "Проверить", "Перевірити")) { _, _ ->
                val d = if (choice <= 0) null else drivers[choice - 1]
                select(activity, d)
                check(activity, d) { show(activity, pickZip) }
            }
            .setNeutralButton(T.t("Import…", "Импорт…", "Імпорт…")) { _, _ -> pickZip() }
            .setNegativeButton(T.t("Delete", "Удалить", "Видалити")) { _, _ ->
                val d = if (choice <= 0) null else drivers[choice - 1]
                if (d != null) {
                    if (current?.dir == d.dir) select(activity, null)
                    d.dir.deleteRecursively()
                }
                show(activity, pickZip)
            }
            .show()
    }

    fun check(activity: Activity, d: Driver?, back: () -> Unit) {
        val wait = MaterialAlertDialogBuilder(activity).setMessage(T.t("Checking Vulkan…", "Проверка Vulkan…", "Перевірка Vulkan…")).setCancelable(false).show()
        Thread {
            val text = try { NativeVk.check(activity, d) } catch (e: Throwable) { e.toString() }
            activity.runOnUiThread {
                wait.dismiss()
                val note = T.t("\nThe driver is remembered. 3D in machines (SVGA3D, virgl) goes through Zink on this driver. After changing the driver, restart the app.",
                    "\nДрайвер запомнен. 3D в машинах (SVGA3D, virgl) идёт через Zink на этом драйвере. После смены драйвера перезапустите приложение.",
                    "\nДрайвер запам'ятовано. 3D у машинах (SVGA3D, virgl) іде через Zink на цьому драйвері. Після зміни драйвера перезапустіть застосунок.")
                MaterialAlertDialogBuilder(activity).setTitle(d?.name ?: T.t("System driver", "Системный драйвер", "Системний драйвер"))
                    .setMessage(text + note).setPositiveButton(android.R.string.ok) { _, _ -> back() }.show()
            }
        }.start()
    }
}
