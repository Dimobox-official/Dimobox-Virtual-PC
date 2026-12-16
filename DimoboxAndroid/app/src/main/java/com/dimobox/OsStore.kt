package com.dimobox

import android.app.Activity
import android.content.Context
import android.view.WindowManager
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.security.MessageDigest
import java.util.concurrent.atomic.AtomicBoolean

// Магазин ОС: каталог готовых машин (формат общий с Windows-версией, docs/store/README_RU.md).
// Машина — zip с папкой ВМ; большие архивы режутся на куски (лимит GitHub — 2 ГБ на файл), куски качаются подряд.
object OsStore {
    // основной каталог; другой можно задать в настройках приложения (ключ storeUrl в настройках global)
    const val DEFAULT_URL = "https://raw.githubusercontent.com/Dimobox-official/Dimobox-VM-Store/main/catalog.json"

    // форма заявки на свою ВМ (только свободные ОС), проверка и публикация — GitHub Actions в том же репозитории
    const val SUBMIT_URL = "https://github.com/Dimobox-official/Dimobox-VM-Store/issues/new?template=submit-vm.yml"

    class Item(
        val id: String, val title: String, val os: String, val author: String, val description: String,
        val size: Long, val unpacked: Long, val sha256: String, val parts: List<String>, val source: String
    )

    fun url(ctx: Context): String =
        ctx.getSharedPreferences("global", Context.MODE_PRIVATE).getString("storeUrl", null)?.takeIf { it.isNotBlank() } ?: DEFAULT_URL

    private fun resolve(base: String, url: String): String =
        if (url.contains("://")) url else base.substringBeforeLast('/') + "/" + url

    private fun open(url: String): java.net.HttpURLConnection {
        var target = java.net.URL(url)
        var hops = 0
        while (true) {
            val conn = target.openConnection() as java.net.HttpURLConnection
            conn.connectTimeout = 15000
            conn.readTimeout = 60000
            conn.instanceFollowRedirects = true
            conn.setRequestProperty("User-Agent", "Dimobox")
            val status = conn.responseCode
            // GitHub перенаправляет на свой CDN; http <-> https Java сама не проходит
            val loc = conn.getHeaderField("Location")
            if (status in 300..399 && loc != null && hops++ < 8) {
                target = java.net.URL(target, loc)
                conn.disconnect()
                continue
            }
            if (status != 200) {
                conn.disconnect()
                throw IOException(T.t("Server answered ", "Сервер ответил ", "Сервер відповів ") + status)
            }
            return conn
        }
    }

    // основной каталог и каталоги сообщества из "sources"
    fun load(ctx: Context): Pair<List<Item>, String?> {
        val items = ArrayList<Item>()
        val queue = ArrayDeque(listOf(url(ctx)))
        val seen = HashSet<String>()
        var error: String? = null
        val ru = java.util.Locale.getDefault().language in setOf("ru", "uk")
        while (queue.isNotEmpty() && seen.size < 16) {
            val url = queue.removeFirst()
            if (!seen.add(url)) continue
            try {
                val text = open(url).let { c -> c.inputStream.use { String(it.readBytes(), Charsets.UTF_8) }.also { c.disconnect() } }
                val root = JSONObject(text.removePrefix("﻿"))
                val source = root.optString("name")
                val list = root.optJSONArray("items")
                for (i in 0 until (list?.length() ?: 0)) {
                    val v = list!!.getJSONObject(i)
                    val parts = ArrayList<String>()
                    v.optJSONArray("parts")?.let { a -> for (k in 0 until a.length()) parts.add(resolve(url, a.getString(k))) }
                    if (parts.isEmpty() && v.optString("url").isNotEmpty()) parts.add(resolve(url, v.optString("url")))
                    val title = v.optString("title")
                    if (title.isEmpty() || parts.isEmpty()) continue
                    val desc = if (ru && v.optString("description_ru").isNotEmpty()) v.optString("description_ru") else v.optString("description")
                    items.add(Item(v.optString("id"), title, v.optString("os"), v.optString("author"), desc,
                        v.optLong("size"), v.optLong("unpacked"), v.optString("sha256").lowercase(), parts, source))
                }
                root.optJSONArray("sources")?.let { a -> for (k in 0 until a.length()) queue.addLast(resolve(url, a.getString(k))) }
            } catch (e: Exception) {
                if (error == null) error = (e.message ?: e.javaClass.simpleName) + "\n" + url
            }
        }
        return items to (if (items.isEmpty()) error ?: T.t("The catalog is empty.", "Каталог пуст.", "Каталог порожній.") else null)
    }

    // скачать куски в один файл, проверить SHA-256, распаковать в папку машин
    fun install(ctx: Context, item: Item, cancel: AtomicBoolean, progress: (String, Long, Long) -> Unit): Vm {
        val root = VmStore.root(ctx)
        val need = item.size + (if (item.unpacked > 0) item.unpacked else item.size * 2) + (64L shl 20)
        if (item.size > 0 && root.usableSpace in 1 until need) {
            throw IOException(T.t("Not enough free space: need ", "Мало места: нужно ", "Мало місця: потрібно ") + VmStore.sizeText(need) +
                T.t(", free ", ", свободно ", ", вільно ") + VmStore.sizeText(root.usableSpace))
        }
        val archive = File(root, ".store-${System.currentTimeMillis()}.zip")
        try {
            val digest = MessageDigest.getInstance("SHA-256")
            var done = 0L
            var last = 0L
            archive.outputStream().buffered(1 shl 16).use { out ->
                for ((i, part) in item.parts.withIndex()) {
                    val conn = open(part)
                    val before = done
                    val length = conn.contentLength.toLong()
                    val label = T.t("Downloading", "Скачивание", "Завантаження") + if (item.parts.size > 1) " (${i + 1}/${item.parts.size})" else ""
                    conn.inputStream.use { input ->
                        val buf = ByteArray(1 shl 16)
                        while (true) {
                            if (cancel.get()) throw IOException(T.t("Cancelled", "Отменено", "Скасовано"))
                            val n = input.read(buf)
                            if (n < 0) break
                            out.write(buf, 0, n)
                            digest.update(buf, 0, n)
                            done += n
                            val now = System.currentTimeMillis()
                            if (now - last > 200) {
                                last = now
                                progress(label, done, if (item.size > 0) item.size else before + length)
                            }
                        }
                    }
                    conn.disconnect()
                }
            }
            val hex = digest.digest().joinToString("") { "%02x".format(it) }
            if (item.sha256.isNotEmpty() && hex != item.sha256) {
                throw IOException(T.t("The download is damaged (SHA-256 does not match). Try again.",
                    "Файл скачался с ошибкой (SHA-256 не совпадает). Попробуйте ещё раз.", "Файл завантажився з помилкою (SHA-256 не збігається). Спробуйте ще раз."))
            }
            progress(T.t("Unpacking (this can take a few minutes)", "Распаковка (может занять несколько минут)", "Розпакування (може тривати кілька хвилин)"), 0, 0)
            val vm = archive.inputStream().use { VmImport.unpack(ctx, it, item.title) { cancel.get() } }
            // значок и шаблон системы: из каталога, если в архиве нет android.cfg
            if (vm.android["os"].isNullOrEmpty() && item.os.isNotEmpty() && OS_TEMPLATES.any { it.id == item.os }) {
                vm.os = item.os
                vm.save()
            }
            return vm
        } finally {
            archive.delete()
        }
    }

    // экран магазина: список систем -> подтверждение -> скачивание с полосой
    fun show(activity: Activity, onCreated: () -> Unit) {
        val wait = MaterialAlertDialogBuilder(activity).setTitle(T.t("OS store", "Магазин ОС", "Магазин ОС"))
            .setMessage(T.t("Loading the catalog...", "Загрузка каталога...", "Завантаження каталогу...")).setCancelable(true).show()
        Thread {
            val (items, error) = load(activity)
            activity.runOnUiThread {
                if (!wait.isShowing || activity.isFinishing) return@runOnUiThread
                wait.dismiss()
                val address = T.t("Catalog address…", "Адрес каталога…", "Адреса каталогу…")
                if (items.isEmpty()) {
                    MaterialAlertDialogBuilder(activity).setTitle(T.t("OS store", "Магазин ОС", "Магазин ОС")).setMessage(ErrorText.message(error))
                        .setPositiveButton(android.R.string.ok, null)
                        .setNeutralButton(address) { _, _ -> askUrl(activity, onCreated) }.show()
                    return@runOnUiThread
                }
                val names = items.map { "${it.title}  ·  ${if (it.size > 0) VmStore.sizeText(it.size) else "?"}" + (if (it.author.isNotEmpty()) "\n${it.author}" else "") }.toTypedArray()
                MaterialAlertDialogBuilder(activity).setTitle(T.t("OS store: ready machines", "Магазин ОС: готовые машины", "Магазин ОС: готові машини"))
                    .setItems(names) { _, which -> confirm(activity, items[which], onCreated) }
                    .setNegativeButton(android.R.string.cancel, null)
                    .setPositiveButton(T.t("Upload your VM", "Загрузить свою ВМ", "Завантажити свою ВМ")) { _, _ ->
                        try { activity.startActivity(android.content.Intent(android.content.Intent.ACTION_VIEW, android.net.Uri.parse(SUBMIT_URL))) } catch (_: Exception) {}
                    }
                    .setNeutralButton(address) { _, _ -> askUrl(activity, onCreated) }.show()
            }
        }.start()
    }

    // свой каталог (сообщество, своя сборка); пустая строка — основной каталог Dimobox
    private fun askUrl(activity: Activity, onCreated: () -> Unit) {
        val prefs = activity.getSharedPreferences("global", Context.MODE_PRIVATE)
        val pad = (20 * activity.resources.displayMetrics.density).toInt()
        val edit = android.widget.EditText(activity).apply {
            setText(prefs.getString("storeUrl", "") ?: "")
            hint = DEFAULT_URL
            inputType = android.text.InputType.TYPE_TEXT_VARIATION_URI
            isSingleLine = true
        }
        val box = android.widget.FrameLayout(activity).apply { setPadding(pad, pad / 2, pad, 0); addView(edit) }
        MaterialAlertDialogBuilder(activity).setTitle(T.t("Catalog address", "Адрес каталога", "Адреса каталогу"))
            .setMessage(T.t("Link to catalog.json. Empty — the main Dimobox catalog.", "Ссылка на catalog.json. Пусто — основной каталог Dimobox.", "Посилання на catalog.json. Порожньо — основний каталог Dimobox."))
            .setView(box)
            .setPositiveButton(android.R.string.ok) { _, _ ->
                prefs.edit().putString("storeUrl", edit.text.toString().trim()).apply()
                show(activity, onCreated)
            }
            .setNegativeButton(android.R.string.cancel, null).show()
    }

    private fun confirm(activity: Activity, item: Item, onCreated: () -> Unit) {
        val text = StringBuilder()
        if (item.description.isNotEmpty()) text.append(item.description).append("\n\n")
        if (item.size > 0) text.append(T.t("Download: ", "Скачать: ", "Завантажити: ")).append(VmStore.sizeText(item.size)).append('\n')
        if (item.unpacked > 0) text.append(T.t("Needs on the phone: ", "Займёт на телефоне: ", "Займе на телефоні: ")).append(VmStore.sizeText(item.unpacked)).append('\n')
        if (item.author.isNotEmpty()) text.append(T.t("Author: ", "Автор: ", "Автор: ")).append(item.author)
        MaterialAlertDialogBuilder(activity).setTitle(item.title).setMessage(text.toString().trim())
            .setPositiveButton(T.t("Download and create", "Скачать и создать", "Завантажити й створити")) { _, _ -> download(activity, item, onCreated) }
            .setNegativeButton(android.R.string.cancel, null).show()
    }

    private fun download(activity: Activity, item: Item, onCreated: () -> Unit) {
        val pad = (20 * activity.resources.displayMetrics.density).toInt()
        val status = TextView(activity).apply { text = T.t("Connecting...", "Подключение...", "Підключення...") }
        val bar = ProgressBar(activity, null, android.R.attr.progressBarStyleHorizontal).apply { max = 1000 }
        val box = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad / 2, pad, 0)
            addView(status)
            addView(bar)
        }
        val cancel = AtomicBoolean(false)
        val dialog = MaterialAlertDialogBuilder(activity).setTitle(item.title).setView(box).setCancelable(false)
            .setNegativeButton(android.R.string.cancel) { _, _ -> cancel.set(true) }.show()
        // экран не гаснет, пока идёт скачивание (с выключенным экраном Android может остановить сеть)
        activity.window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        Thread {
            val result = try {
                Result.success(install(activity, item, cancel) { label, done, total ->
                    activity.runOnUiThread {
                        status.text = if (total > 0) "$label: ${VmStore.sizeText(done)} / ${VmStore.sizeText(total)}" else label
                        bar.isIndeterminate = total <= 0
                        if (total > 0) bar.progress = (done.coerceAtMost(total) * 1000 / total).toInt()
                    }
                })
            } catch (e: Throwable) {
                Result.failure(e)
            }
            activity.runOnUiThread {
                activity.window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                if (dialog.isShowing) dialog.dismiss()
                if (activity.isFinishing) return@runOnUiThread
                result.onSuccess {
                    android.widget.Toast.makeText(activity, T.t("The machine is ready: ", "Машина готова: ", "Машина готова: ") + it.name, android.widget.Toast.LENGTH_LONG).show()
                    onCreated()
                }.onFailure {
                    if (!cancel.get()) {
                        MaterialAlertDialogBuilder(activity).setTitle(item.title).setMessage(ErrorText.message(it.message ?: it.javaClass.simpleName))
                            .setPositiveButton(android.R.string.ok, null).show()
                    }
                }
            }
        }.start()
    }
}
