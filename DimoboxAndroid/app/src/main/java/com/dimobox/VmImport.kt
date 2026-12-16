package com.dimobox

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.provider.OpenableColumns
import java.io.File
import java.io.IOException
import java.util.zip.ZipInputStream

// Импорт ВМ: архив .zip с папкой машины (vm.cfg внутри, формат общий с Windows-версией) или готовый образ диска
object VmImport {
    fun displayName(ctx: Context, uri: Uri): String {
        ctx.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use {
            if (it.moveToFirst()) it.getString(0)?.let { name -> return name }
        }
        return uri.lastPathSegment ?: "VM"
    }

    fun isZip(ctx: Context, uri: Uri): Boolean = ctx.contentResolver.openInputStream(uri)?.use {
        it.read() == 'P'.code && it.read() == 'K'.code
    } ?: false

    // образ диска: доступ к файлу навсегда и экран новой ВМ с этим диском (пользователь выберет систему)
    fun diskIntent(ctx: Context, uri: Uri): Intent {
        try {
            ctx.contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION)
        } catch (e: Exception) {
            try { ctx.contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION) } catch (_: Exception) {}
        }
        val file = displayName(ctx, uri)
        return Intent(ctx, VmEditActivity::class.java)
            .putExtra("hdUri", uri.toString())
            .putExtra("hdName", file)
            .putExtra("name", file.substringBeforeLast('.'))
    }

    // распаковать архив в папку машин; долгая работа — вызывать не из главного потока
    fun unpack(ctx: Context, uri: Uri): Vm =
        unpack(ctx, ctx.contentResolver.openInputStream(uri) ?: throw IOException("?"), displayName(ctx, uri).substringBeforeLast('.'))

    // общий путь импорта и магазина ОС; cancel — прервать (проверяется между кусками)
    fun unpack(ctx: Context, input: java.io.InputStream, fallbackName: String, cancel: () -> Boolean = { false }): Vm {
        val temp = File(VmStore.root(ctx), ".import-${System.currentTimeMillis()}")
        try {
            val base = temp.canonicalPath + File.separator
            ZipInputStream(input.buffered(1 shl 16)).use { zip ->
                while (true) {
                    val entry = zip.nextEntry ?: break
                    val out = File(temp, entry.name)
                    // защита: имя в архиве не должно выводить за пределы папки
                    if (!out.canonicalPath.startsWith(base)) throw IOException(entry.name)
                    if (entry.isDirectory) out.mkdirs()
                    else {
                        out.parentFile?.mkdirs()
                        out.outputStream().use { o ->
                            val buf = ByteArray(1 shl 16)
                            while (true) {
                                if (cancel()) throw IOException(T.t("Cancelled", "Отменено", "Скасовано"))
                                val n = zip.read(buf)
                                if (n < 0) break
                                o.write(buf, 0, n)
                            }
                        }
                    }
                }
            }
            val folder = temp.walkTopDown().maxDepth(3).firstOrNull { it.name == "vm.cfg" }?.parentFile
                ?: throw IOException(ctx.getString(R.string.import_no_vm))
            val name = Vm(folder).cfg["name"] ?: fallbackName
            val target = VmStore.newFolder(ctx, name)
            if (!folder.renameTo(target)) throw IOException(target.absolutePath)
            return Vm(target)
        } finally {
            temp.deleteRecursively()
        }
    }
}
