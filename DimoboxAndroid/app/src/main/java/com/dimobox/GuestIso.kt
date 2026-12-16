package com.dimobox

import android.content.Context
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.security.DigestInputStream
import java.security.MessageDigest

object GuestIso {
    // У ранее подключённых машин остаётся прежний URI. Не распаковываем диск
    // при запуске приложения, если пользователь ещё ни разу его не подключал.
    fun updateCached(ctx: Context) {
        Thread({ prepare(ctx.applicationContext, true) }, "GuestAdditions").start()
    }

    fun extract(ctx: Context): File? = prepare(ctx.applicationContext, false)

    fun errorMessage() = T.t("Cannot extract Guest Additions. Check free space and the APK contents.",
        "Не удалось извлечь образ дополнений. Проверьте свободное место и наличие образа в APK.",
        "Не вдалося видобути образ доповнень. Перевірте вільне місце й наявність образу в APK.")

    @Synchronized private fun prepare(ctx: Context, automatic: Boolean): File? = try {
        val base = (ctx.getExternalFilesDir(null) ?: ctx.filesDir).canonicalFile
        val dir = File(base, "GuestAdditions")
        val version = ctx.packageManager.getPackageInfo(ctx.packageName, 0).lastUpdateTime
        // Отпечаток хранится отдельно от доступных пользователю файлов.
        val prefs = ctx.getSharedPreferences("guest-iso", Context.MODE_PRIVATE)
        val old = prefs.getString("sha256", null)?.takeIf { prefs.getString("dir", null) == dir.path }?.let {
            GuestIsoCache.Record(prefs.getString("file", null) ?: GuestIsoCache.NAME, it, prefs.getLong("version", 0))
        }
        val cached = GuestIsoCache.refresh(dir, version, old, automatic) { ctx.assets.open(GuestIsoCache.NAME) }
        if (cached != null && cached != old) {
            prefs.edit().putString("dir", dir.path).putString("file", cached.name)
                .putString("sha256", cached.hash).putLong("version", cached.version).commit()
        }
        cached?.let { File(dir, it.name) }
    } catch (_: IOException) {
        null
    } catch (_: SecurityException) {
        null
    }
}

internal object GuestIsoCache {
    const val NAME = "Dimobox-GuestAdditions.iso"
    private const val LEGACY_HASH = "7fe58a1f1b52744b24f6f2494160bc957e4d0318d907958c5b222aef8bbd2268"
    data class Record(val name: String, val hash: String, val version: Long)

    private fun digest(input: InputStream, output: OutputStream? = null): String {
        val sha = MessageDigest.getInstance("SHA-256")
        DigestInputStream(input, sha).use { stream ->
            val buffer = ByteArray(256 * 1024)
            while (true) {
                val count = stream.read(buffer)
                if (count < 0) break
                output?.write(buffer, 0, count)
            }
        }
        return sha.digest().joinToString("") { "%02x".format(it) }
    }

    fun refresh(dir: File, version: Long, old: Record?, automatic: Boolean, asset: () -> InputStream): Record? {
        if (automatic && (old?.version == version || !dir.isDirectory)) return null
        if (dir.canonicalFile != dir.absoluteFile) return null
        val file = File(dir, old?.name ?: NAME)
        if (file.parentFile != dir || file.canonicalFile != file.absoluteFile) return null
        // У старой сборки был только version.txt. Один размер или имя не
        // доказывают, что это наш диск, поэтому проверяем и содержимое.
        val mark = File(dir, "version.txt")
        val expected = old?.hash ?: LEGACY_HASH.takeIf {
            file.length() == 108982272L && mark.isFile && mark.length() in 1L..20L &&
                mark.canonicalFile == mark.absoluteFile && mark.readText().trim().toLongOrNull() != null
        }
        if (automatic && (expected == null || !file.isFile)) return null
        val managed = expected != null && file.isFile && digest(file.inputStream()) == expected
        if (automatic && !managed) return null
        if (managed && old?.version == version) return old

        dir.mkdirs()
        val temp = File.createTempFile("ga-", ".part", dir)
        try {
            val hash = temp.outputStream().use { output ->
                val result = digest(asset(), output)
                if (temp.length() == 0L) throw IOException("Empty Guest Additions ISO")
                output.fd.sync()
                result
            }
            if (managed && hash == expected) return Record(file.name, hash, version)
            // Повторно проверяем оригинал после длительного копирования.
            // rename сохраняет уже открытые в ВМ дескрипторы прежнего диска.
            val target = when {
                managed && file.isFile && digest(file.inputStream()) == expected -> file
                automatic -> return null
                file.createNewFile() -> file
                else -> File.createTempFile("Dimobox-GuestAdditions-", ".iso", dir)
            }
            try {
                replaceAtomic(temp, target)
            } catch (e: IOException) {
                if ((!managed || target != file) && target.length() == 0L) target.delete()
                throw e
            }
            return Record(target.name, hash, version)
        } finally {
            temp.delete()
        }
    }
}
