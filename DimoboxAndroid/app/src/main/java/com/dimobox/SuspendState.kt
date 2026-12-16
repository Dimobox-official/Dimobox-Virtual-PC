package com.dimobox

import java.io.File
import java.io.IOException

// Состояние приостановки одноразовое. Дисков в нём нет, поэтому после
// первой записи гостя восстанавливать прежнюю память больше нельзя.
internal object SuspendState {
    private fun config(vm: Vm): String = File(vm.dir, "vm.cfg").readText() +
        "|hd=" + (vm.uri("hd") ?: "") + "|cd=" + (vm.uri("cd") ?: "") +
        (0..6).joinToString("") { "|scsi$it=" + (vm.uri("scsi$it") ?: "") }

    private fun fingerprint(vm: Vm, cfg: String): String = buildString {
        append(cfg)
        append("|fd=").append(vm.uri("fd").orEmpty())
        // Метаданные локальных дисков читаем после FlushDisks. Для SAF
        // провайдер может не публиковать размер или время изменения.
        for (key in listOf("hdd") + (0..6).map { "scsi$it" }) {
            if (vm.uri(if (key == "hdd") "hd" else key) != null) continue
            val name = vm.cfg[key]?.takeIf { it.isNotBlank() } ?: continue
            val disk = File(name).let { if (it.isAbsolute) it else File(vm.dir, name) }
            if (!disk.isFile) throw IOException("Missing disk: $name")
            append('|').append(key).append('=').append(disk.length()).append('@').append(disk.lastModified())
        }
    }

    fun commit(vm: Vm, dir: File) {
        val temp = File(dir, "print.tmp")
        temp.writeText(fingerprint(vm, config(vm)))
        if (!temp.renameTo(File(dir, "print.txt"))) throw IOException("Cannot finish saved state")
    }

    fun claim(vm: Vm, dir: File): File? {
        val stamp = File(dir, "print.txt")
        if (!stamp.isFile || !File(dir, "state.bin").isFile) return null
        // Полный снимок с копиями дисков восстанавливают только вручную.
        if (dir.list()?.any { it != "print.txt" && it != "state.bin" } != false) return null
        return try {
            val cfg = config(vm)
            val saved = stamp.readText()
            // Старый формат 2.9.2 сохранял только конфигурацию и URI.
            if (saved != cfg && saved != fingerprint(vm, cfg)) {
                stamp.delete()
                null
            } else if (stamp.renameTo(File(dir, "resuming"))) dir else null
        } catch (_: IOException) {
            null
        }
    }

    fun cancelClaim(dir: File) = File(dir, "resuming").renameTo(File(dir, "print.txt"))
}
