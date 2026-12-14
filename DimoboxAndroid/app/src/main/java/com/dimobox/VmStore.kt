package com.dimobox

import android.content.Context
import java.io.File

// Шаблон системы: параметры vm.cfg по умолчанию
data class OsTemplate(
    val id: String, val title: String, val badge: String,
    val ramMb: Int, val diskGb: Int, val x64: Boolean, val acpi: Boolean, val sse2: Boolean,
    val hda: Boolean, val nic: String
)

val OS_TEMPLATES = listOf(
    OsTemplate("core", "Dimobox Core", "DC", 256, 0, true, true, true, true, "rtl8139"),
    OsTemplate("dos", "MS-DOS", "DOS", 32, 1, false, false, false, false, "ne2000"),
    OsTemplate("win95", "Windows 95", "95", 64, 2, false, false, false, false, "ne2000"),
    OsTemplate("win98", "Windows 98", "98", 256, 4, false, false, false, false, "ne2000"),
    OsTemplate("winme", "Windows ME", "ME", 256, 8, false, false, false, false, "ne2000"),
    OsTemplate("win2000", "Windows 2000", "2K", 512, 16, false, false, true, false, "rtl8139"),
    OsTemplate("xp", "Windows XP", "XP", 512, 16, false, true, true, false, "rtl8139"),
    OsTemplate("win7", "Windows 7", "7", 2048, 32, true, true, true, true, "e1000"),
    OsTemplate("win8", "Windows 8/8.1", "8", 4096, 32, true, true, true, true, "e1000"),
    OsTemplate("win10", "Windows 10/11", "10", 4096, 64, true, true, true, true, "e1000"),
    OsTemplate("linux", "Linux", "Lx", 1024, 16, true, true, true, true, "e1000"),
)

fun template(id: String) = OS_TEMPLATES.firstOrNull { it.id == id } ?: OS_TEMPLATES[0]

// Виртуальная машина: папка с vm.cfg (общий формат с Windows-версией) и android.cfg (ссылки на файлы Android)
class Vm(val dir: File) {
    val cfg = LinkedHashMap<String, String>()
    val android = LinkedHashMap<String, String>()

    init {
        read(File(dir, "vm.cfg"), cfg)
        read(File(dir, "android.cfg"), android)
    }

    var name: String
        get() = cfg["name"] ?: dir.name
        set(v) { cfg["name"] = v }

    var os: String
        get() = android["os"] ?: "core"
        set(v) { android["os"] = v }

    var ramMb: Int
        get() = cfg["ramMb"]?.toIntOrNull() ?: 256
        set(v) { cfg["ramMb"] = v.toString() }

    fun flag(key: String, def: Boolean) = cfg[key]?.let { it == "1" } ?: def
    fun setFlag(key: String, v: Boolean) { cfg[key] = if (v) "1" else "0" }

    fun uri(kind: String): String? = android["${kind}Uri"]?.takeIf { it.isNotEmpty() }
    fun uriName(kind: String): String? = android["${kind}Name"]?.takeIf { it.isNotEmpty() }
    fun setUri(kind: String, uri: String?, name: String?) {
        android["${kind}Uri"] = uri ?: ""
        android["${kind}Name"] = name ?: ""
    }

    val hddFile: File? get() = cfg["hdd"]?.takeIf { it.isNotEmpty() }?.let { File(dir, it) }

    fun save() {
        dir.mkdirs()
        cfg["machine"] = "pc"
        write(File(dir, "vm.cfg"), cfg)
        write(File(dir, "android.cfg"), android)
    }

    private fun read(f: File, map: MutableMap<String, String>) {
        if (!f.exists()) return
        f.readLines().forEach { line ->
            val i = line.indexOf('=')
            if (i > 0) map[line.substring(0, i).trim()] = line.substring(i + 1).trim()
        }
    }

    private fun write(f: File, map: Map<String, String>) {
        f.writeText(map.entries.joinToString("\n", postfix = "\n") { "${it.key}=${it.value}" })
    }
}

object VmStore {
    fun root(ctx: Context): File {
        // папка из общих настроек (память телефона, SD-карта или скрытая), иначе — память телефона
        Global.vmRoot(ctx)?.let { path ->
            val dir = File(path)
            if (dir.mkdirs() || dir.isDirectory) return dir
        }
        val base = ctx.getExternalFilesDir(null) ?: ctx.filesDir
        return File(base, "VMs").apply { mkdirs() }
    }

    fun list(ctx: Context): List<Vm> =
        root(ctx).listFiles()?.filter { File(it, "vm.cfg").exists() }?.sortedBy { it.lastModified() }?.map { Vm(it) } ?: emptyList()

    // размер папки машины и дата запуска. Размер считается в фоне (updateSize): пройти большой диск не мгновенно
    private val sizes = java.util.concurrent.ConcurrentHashMap<String, Long>()

    fun size(vm: Vm) = sizes[vm.dir.absolutePath] ?: 0L

    fun updateSize(vm: Vm): Boolean {
        val value = vm.dir.walkTopDown().filter { it.isFile }.sumOf { it.length() }
        return sizes.put(vm.dir.absolutePath, value) != value
    }

    fun lastUsed(vm: Vm): Long = vm.android["lastRun"]?.toLongOrNull() ?: File(vm.dir, "vm.cfg").lastModified()

    fun sizeText(bytes: Long): String = when {
        bytes >= 1L shl 30 -> String.format(java.util.Locale.US, "%.1f GB", bytes / (1L shl 30).toDouble())
        bytes >= 1L shl 20 -> "${bytes shr 20} MB"
        else -> "${bytes shr 10} KB"
    }

    fun newFolder(ctx: Context, name: String): File {
        val clean = name.replace(Regex("[\\\\/:*?\"<>|]"), "_").ifBlank { "VM" }
        var f = File(root(ctx), clean)
        var n = 2
        while (f.exists()) f = File(root(ctx), "$clean $n").also { n++ }
        return f
    }
}
