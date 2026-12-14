package com.dimobox

import android.content.Context
import java.io.File

// Образ гостевых дополнений лежит в APK: для подключения он нужен файлом
object GuestIso {
    fun extract(ctx: Context): File? {
        val dir = File(ctx.getExternalFilesDir(null) ?: ctx.filesDir, "GuestAdditions")
        val file = File(dir, "Dimobox-GuestAdditions.iso")
        val mark = File(dir, "version.txt")
        val version = ctx.packageManager.getPackageInfo(ctx.packageName, 0).lastUpdateTime.toString()
        if (file.exists() && mark.exists() && mark.readText() == version) return file
        return try {
            dir.mkdirs()
            ctx.assets.open("Dimobox-GuestAdditions.iso").use { input -> file.outputStream().use { input.copyTo(it) } }
            mark.writeText(version)
            file
        } catch (e: java.io.IOException) {
            null
        }
    }
}
