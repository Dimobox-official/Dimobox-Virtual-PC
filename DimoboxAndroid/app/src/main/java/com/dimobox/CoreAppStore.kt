package com.dimobox

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.json.JSONObject
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest
import java.util.concurrent.atomic.AtomicBoolean

// Загрузка приложений доступна из менеджера, без запуска внутренней ОС.
object CoreAppStore {
    private const val REPO = "https://github.com/Dimobox-official/Dimobox-Core-App-Store"
    private const val CATALOG = "https://raw.githubusercontent.com/Dimobox-official/Dimobox-Core-App-Store/main/catalog.json"
    private fun open(url: String): HttpURLConnection {
        var target = URL(url)
        repeat(7) {
            require(target.protocol == "https") { "Требуется HTTPS" }
            val conn = target.openConnection() as HttpURLConnection
            conn.connectTimeout = 15000
            conn.readTimeout = 15000
            conn.instanceFollowRedirects = false
            conn.setRequestProperty("User-Agent", "DimoboxAppStore/1.0")
            val status = conn.responseCode
            if (status in 300..399) {
                val location = conn.getHeaderField("Location")
                conn.disconnect()
                require(location != null) { "Пустое перенаправление" }
                target = URL(target, location)
            } else {
                if (status != 200) { conn.disconnect(); error("HTTP $status") }
                return conn
            }
        }
        error("Слишком много перенаправлений")
    }
    private fun safe(path: String): Boolean = path.length in 1..200 &&
        path.split('/').all { it.isNotEmpty() && it != "." && it != ".." &&
            !it.endsWith('.') && !it.endsWith(' ') && it.all { c -> c in 'a'..'z' || c in 'A'..'Z' || c in '0'..'9' || c in "._- " } }

    fun show(activity: Activity) {
        val wait = MaterialAlertDialogBuilder(activity).setTitle("Приложения Dimobox Core")
            .setMessage("Загрузка каталога...").show()
        Thread {
            val result = runCatching {
                val conn = open(CATALOG)
                val bytes = try { conn.inputStream.use { it.readNBytesCompat(1024 * 1024 + 1) } } finally { conn.disconnect() }
                require(bytes.size <= 1024 * 1024) { "Каталог слишком большой" }
                val root = JSONObject(String(bytes, Charsets.UTF_8))
                require(root.getInt("schema") == 1)
                val array = root.getJSONArray("items")
                require(array.length() <= 256)
                (0 until array.length()).map { array.getJSONObject(it) }
            }
            activity.runOnUiThread {
                if (!wait.isShowing || activity.isFinishing) return@runOnUiThread
                wait.dismiss()
                result.onSuccess { items ->
                    MaterialAlertDialogBuilder(activity).setTitle("Приложения Dimobox Core")
                        .setItems(items.map { it.getString("title") + " · " + it.getString("version") }.toTypedArray()) { _, index ->
                            val item = items[index]
                            MaterialAlertDialogBuilder(activity).setTitle(item.getString("title"))
                                .setMessage(item.optString("description_ru") + "\n\nФайлы сохранятся на телефоне. ISO можно подключить к CD-приводу ВМ, приложения — перенести на её FAT-диск.")
                                .setPositiveButton("Скачать") { _, _ -> download(activity, item) }
                                .setNegativeButton(android.R.string.cancel, null).show()
                        }
                        .setNeutralButton("Опубликовать приложение") { _, _ -> browse(activity, "$REPO/issues/new/choose") }
                        .setPositiveButton("Сайт магазина") { _, _ -> browse(activity, "$REPO/releases") }
                        .setNegativeButton(android.R.string.cancel, null).show()
                }.onFailure { error ->
                    MaterialAlertDialogBuilder(activity).setTitle("Магазин приложений").setMessage(ErrorText.message(error.message))
                        .setPositiveButton("Открыть сайт") { _, _ -> browse(activity, "$REPO/releases") }
                        .setNegativeButton(android.R.string.cancel, null).show()
                }
            }
        }.start()
    }
    private fun browse(activity: Activity, url: String) {
        runCatching { activity.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(url))) }
    }
    private fun java.io.InputStream.readNBytesCompat(limit: Int): ByteArray {
        val result = java.io.ByteArrayOutputStream()
        val buffer = ByteArray(65536)
        while (result.size() < limit) {
            val n = read(buffer, 0, minOf(buffer.size, limit - result.size()))
            if (n < 0) break
            result.write(buffer, 0, n)
        }
        return result.toByteArray()
    }
    private fun download(activity: Activity, app: JSONObject) {
        val cancel = AtomicBoolean(false)
        val status = TextView(activity).apply { text = "Подключение..." }
        val bar = ProgressBar(activity, null, android.R.attr.progressBarStyleHorizontal).apply { max = 1000 }
        val pad = (20 * activity.resources.displayMetrics.density).toInt()
        val box = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL; setPadding(pad, pad, pad, pad)
            addView(status); addView(bar)
        }
        val dialog = MaterialAlertDialogBuilder(activity).setTitle(app.optString("title")).setView(box).setCancelable(false)
            .setNegativeButton(android.R.string.cancel) { _, _ -> cancel.set(true) }.show()
        Thread {
            val result = runCatching {
                val id = app.getString("id"); val version = app.getString("version")
                require(id.matches(Regex("[a-z0-9-]{3,40}")) && version.matches(Regex("[a-zA-Z0-9._-]{1,32}")))
                val root = File(activity.getExternalFilesDir(null), "CoreApps/$id-$version").apply { mkdirs() }
                val files = app.getJSONArray("files")
                require(files.length() in 1..64)
                val names = HashSet<String>()
                var size = 0L
                for (i in 0 until files.length()) {
                    val file = files.getJSONObject(i)
                    require(safe(file.getString("name")) && names.add(file.getString("name").lowercase(java.util.Locale.ROOT)))
                    val n = file.getLong("size")
                    require(n in 1..(512L shl 20))
                    size += n
                }
                require(size <= (512L shl 20))
                require(root.usableSpace >= size + (8L shl 20)) { "Недостаточно свободного места" }
                var base = 0L
                for (i in 0 until files.length()) {
                    check(!cancel.get()) { "Загрузка отменена" }
                    val file = files.getJSONObject(i)
                    val expected = file.getLong("size")
                    val sha = file.getString("sha256")
                    require(sha.matches(Regex("[a-f0-9]{64}")))
                    val target = File(root, file.getString("name"))
                    require(target.canonicalPath.startsWith(root.canonicalPath + File.separator))
                    target.parentFile!!.mkdirs()
                    val temp = File(root, "$i.part")
                    try {
                        val digest = MessageDigest.getInstance("SHA-256")
                        val conn = open(file.getString("url"))
                        var done = 0L
                        try {
                            conn.inputStream.use { input -> temp.outputStream().use { output ->
                                val buffer = ByteArray(65536)
                                while (true) {
                                    check(!cancel.get()) { "Загрузка отменена" }
                                    val n = input.read(buffer)
                                    if (n < 0) break
                                    require(n <= expected - done) { "Превышен размер файла" }
                                    output.write(buffer, 0, n); digest.update(buffer, 0, n); done += n
                                    val progress = base + done
                                    activity.runOnUiThread { status.text = "${VmStore.sizeText(progress)} / ${VmStore.sizeText(size)}"; bar.progress = (progress * 1000 / size).toInt() }
                                }
                            } }
                        } finally { conn.disconnect() }
                        require(done == expected && digest.digest().joinToString("") { "%02x".format(it.toInt() and 255) } == sha) { "Размер или SHA-256 не совпадает" }
                        if (target.exists()) { require(target.delete()) { "Не удалось заменить файл" } }
                        require(temp.renameTo(target)) { "Не удалось сохранить файл" }
                        base += done
                    } finally { temp.delete() }
                }
                root.absolutePath
            }
            activity.runOnUiThread {
                dialog.dismiss()
                if (!activity.isFinishing && !cancel.get()) {
                    val message = MaterialAlertDialogBuilder(activity).setTitle("Магазин приложений")
                        .setMessage(result.fold({ "Скачано в:\n$it" }, { ErrorText.message(it.message) }))
                        .setPositiveButton(android.R.string.ok, null)
                    val folder = result.getOrNull()
                    val entry = app.optString("entry")
                    if (folder != null && app.optString("type") == "iso" && safe(entry) && entry.endsWith(".iso")) {
                        val iso = File(folder, entry)
                        message.setNeutralButton("Подключить к ВМ") { _, _ -> connect(activity, iso) }
                    }
                    message.show()
                }
            }
        }.start()
    }

    private fun connect(activity: Activity, iso: File) {
        val machines = VmStore.list(activity).filter { it.os == "core" }
        if (machines.isEmpty()) {
            MaterialAlertDialogBuilder(activity).setTitle("Подключить ISO")
                .setMessage("Сначала создайте виртуальную машину Dimobox Core.")
                .setPositiveButton(android.R.string.ok, null).show()
            return
        }
        MaterialAlertDialogBuilder(activity).setTitle("Выберите Core ВМ для ISO")
            .setItems(machines.map { it.name }.toTypedArray()) { _, index ->
                val vm = machines[index]
                MaterialAlertDialogBuilder(activity).setTitle(vm.name)
                    .setMessage("Подключить ${iso.name} вместо текущего CD? Изменение применится при следующем запуске ВМ.")
                    .setPositiveButton("Подключить") { _, _ ->
                        runCatching { vm.setUri("cd", Uri.fromFile(iso).toString(), iso.name); vm.save() }
                            .onSuccess { android.widget.Toast.makeText(activity, "ISO подключён к ${vm.name}", android.widget.Toast.LENGTH_LONG).show() }
                            .onFailure { android.widget.Toast.makeText(activity, ErrorText.message(it.message), android.widget.Toast.LENGTH_LONG).show() }
                    }.setNegativeButton(android.R.string.cancel, null).show()
            }.setNegativeButton(android.R.string.cancel, null).show()
    }
}
