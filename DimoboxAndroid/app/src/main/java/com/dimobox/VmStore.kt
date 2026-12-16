package com.dimobox

import android.content.Context
import android.os.Build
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
    OsTemplate("ubuntu", "Ubuntu 24.04 LTS", "Ub", 4096, 32, true, true, true, true, "e1000"),
    OsTemplate("mint", "Linux Mint Cinnamon", "Mint", 4096, 32, true, true, true, true, "e1000"),
    OsTemplate("mint-xfce", "Linux Mint Xfce", "Mint", 2048, 32, true, true, true, true, "e1000"),
    OsTemplate("debian", "Debian", "Deb", 2048, 32, true, true, true, true, "e1000"),
    OsTemplate("fedora", "Fedora Workstation", "Fed", 4096, 64, true, true, true, true, "e1000"),
    OsTemplate("arch", "Arch Linux", "Arch", 2048, 32, true, true, true, true, "e1000"),
    OsTemplate("manjaro", "Manjaro", "Mj", 4096, 32, true, true, true, true, "e1000"),
    OsTemplate("opensuse", "openSUSE", "SUSE", 4096, 64, true, true, true, true, "e1000"),
    OsTemplate("alpine", "Alpine Linux", "Alp", 512, 8, true, true, true, true, "e1000"),
    OsTemplate("lubuntu", "Lubuntu 24.04 LTS", "LxQt", 2048, 32, true, true, true, true, "e1000"),
    OsTemplate("xubuntu", "Xubuntu 24.04 LTS", "Xfce", 2048, 32, true, true, true, true, "e1000"),
    OsTemplate("zorin", "Zorin OS", "Z", 4096, 64, true, true, true, true, "e1000"),
    OsTemplate("puppy", "Puppy Linux (x86-64)", "Pup", 1024, 8, true, true, true, true, "e1000"),
    OsTemplate("android32", "Android-x86 (32-bit)", "And", 2048, 16, false, true, true, true, "e1000"),
    OsTemplate("android", "Android-x86 (64-bit)", "And", 2048, 32, true, true, true, true, "e1000"),
    OsTemplate("bliss", "Bliss OS (x86-64, экспериментально)", "And", 4096, 64, true, true, true, true, "e1000"),
    OsTemplate("freebsd", "FreeBSD (x86-64, экспериментально)", "BSD", 2048, 32, true, true, true, true, "e1000"),
)

fun template(id: String) = OS_TEMPLATES.firstOrNull { it.id == id } ?: OS_TEMPLATES[0]

// USB-контроллер EHCI по умолчанию включён; у DOS и Windows 95/98/ME нет его драйвера (только окно «новое устройство»)
fun usbByDefault(os: String) = os !in setOf("dos", "win95", "win98", "winme")

// На ARM для нового шаблона Windows 10/11 избегаем накладных расходов SMP.
// Старые машины без строки cpus сохраняют прежнее правило, явный выбор не меняется.
fun defaultCpus(os: String, newMachine: Boolean = true, arch: String = System.getProperty("os.arch").orEmpty(),
                processors: Int = Runtime.getRuntime().availableProcessors()): Int {
    val arm = arch.startsWith("arm", true) || arch.startsWith("aarch", true)
    if (newMachine && os == "win10" && arm) return 1
    return if (processors >= 6 && os in setOf("win7", "win8", "win10", "linux", "ubuntu", "mint", "mint-xfce", "debian",
            "fedora", "arch", "manjaro", "opensuse", "alpine", "lubuntu", "xubuntu", "zorin", "puppy", "android32",
            "android", "bliss", "freebsd")) 2 else 1
}

// Виртуальная машина: папка с vm.cfg (общий формат с Windows-версией) и android.cfg (ссылки на файлы Android)
class Vm(val dir: File) {
    val cfg = LinkedHashMap<String, String>()
    val android = LinkedHashMap<String, String>()

    init {
        read(File(dir, "vm.cfg"), cfg)
        read(File(dir, "android.cfg"), android)
        // старые машины Win7/8/10/Linux без строки cpus — сразу 2 ядра гостя (раньше молча было 1)
        if (!cfg.containsKey("cpus") && cfg.isNotEmpty()) cfg["cpus"] = defaultCpus(os, newMachine = false).toString()
        // 2.9.2: USB включён по умолчанию — и у старых машин (раньше было выключено), один раз
        if (cfg.isNotEmpty() && android["usbDefault"] == null) {
            cfg["usb"] = if (usbByDefault(os)) "1" else "0"
            android["usbDefault"] = "1"
            try { save() } catch (_: Exception) {}
        }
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

    val networkEnabled: Boolean get() = flag("network", true) && cfg["networkMode"] != "none"

    // Быстрая настройка выключенной ВМ. Смена оборудования сделала бы
    // сохранённую память несовместимой с конфигурацией.
    fun saveNetwork(enabled: Boolean): Boolean {
        val state = File(dir, "snapshots/suspend")
        if (File(state, "state.bin").isFile &&
            (File(state, "print.txt").exists() || File(state, "resuming").exists())) return false
        val config = File(dir, "vm.cfg")
        val next = LinkedHashMap<String, String>()
        read(config, next)
        if (next.isEmpty()) throw java.io.IOException("Missing vm.cfg")
        next["network"] = if (enabled) "1" else "0"
        next["networkMode"] = if (enabled) "user" else "none"
        val tmp = File.createTempFile("vm-network-", ".tmp", dir)
        try {
            write(tmp, next)
            replaceAtomic(tmp, config)
        } finally {
            tmp.delete()
        }
        cfg.clear()
        cfg.putAll(next)
        return true
    }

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

// В Android 5–7 доступен POSIX rename. На настольной JVM (SDK_INT=0)
// renameTo не везде умеет заменять существующий файл.
@android.annotation.SuppressLint("NewApi")
internal fun replaceAtomic(tmp: File, target: File) {
    if (Build.VERSION.SDK_INT in 1..25) {
        if (!tmp.renameTo(target)) throw java.io.IOException("Cannot update ${target.name}")
    } else {
        java.nio.file.Files.move(tmp.toPath(), target.toPath(),
            java.nio.file.StandardCopyOption.ATOMIC_MOVE, java.nio.file.StandardCopyOption.REPLACE_EXISTING)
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
