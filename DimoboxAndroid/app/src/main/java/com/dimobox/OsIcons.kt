package com.dimobox

import android.graphics.BitmapFactory
import android.graphics.drawable.GradientDrawable
import android.view.View
import android.widget.ImageView
import android.widget.TextView
import java.io.File

// Значок системы: рисунок и цвет плитки. Определяется по словам в имени машины и в именах её образов;
// иначе — по выбранному шаблону. Свой значок машины (icon.png в её папке) важнее всего
data class OsLook(val id: String, val title: String, val badge: String, val icon: Int?, val color: Int)

object OsIcons {
    private fun c(argb: Long) = argb.toInt()

    private val looks = listOf(
        OsLook("macos", "macOS", "Mac", R.drawable.ic_os_apple, c(0xFF5F6368)),
        OsLook("win11", "Windows 11", "11", R.drawable.ic_os_win11, c(0xFFEAF2FB)),
        OsLook("win10", "Windows 10", "10", R.drawable.ic_os_win10, c(0xFFE3EEFA)),
        OsLook("win8", "Windows 8", "8", R.drawable.ic_os_win10, c(0xFFE6F0FB)),
        OsLook("win7", "Windows 7", "7", R.drawable.ic_os_winwave, c(0xFFE4ECF6)),
        OsLook("vista", "Windows Vista", "V", R.drawable.ic_os_winwave, c(0xFFE8EAF0)),
        OsLook("xp", "Windows XP", "XP", R.drawable.ic_os_winwave, c(0xFFE6F0E2)),
        OsLook("win2000", "Windows 2000", "2K", R.drawable.ic_os_win9x, c(0xFFECEBE6)),
        OsLook("winme", "Windows ME", "ME", R.drawable.ic_os_win9x, c(0xFFE3EEF0)),
        OsLook("win98", "Windows 98", "98", R.drawable.ic_os_win9x, c(0xFFE0F0F0)),
        OsLook("win95", "Windows 95", "95", R.drawable.ic_os_win9x, c(0xFFE0F0F0)),
        OsLook("windows", "Windows", "Win", R.drawable.ic_os_win10, c(0xFFE3EEFA)),
        OsLook("arch", "Arch Linux", "Arch", R.drawable.ic_os_arch, c(0xFF1793D1)),
        OsLook("ubuntu", "Ubuntu", "Ub", R.drawable.ic_os_ubuntu, c(0xFFE95420)),
        OsLook("debian", "Debian", "Deb", R.drawable.ic_os_debian, c(0xFFA80030)),
        OsLook("fedora", "Fedora", "Fed", R.drawable.ic_os_fedora, c(0xFF294172)),
        OsLook("mint", "Linux Mint", "Mint", R.drawable.ic_os_mint, c(0xFF69B53F)),
        OsLook("manjaro", "Manjaro", "Mj", R.drawable.ic_os_manjaro, c(0xFF35BF5C)),
        OsLook("android", "Android-x86", "And", R.drawable.ic_os_android, c(0xFF3DDC84)),
        OsLook("linux", "Linux", "Lx", R.drawable.ic_os_linux, c(0xFFF5C542)),
        OsLook("dos", "MS-DOS", "DOS", R.drawable.ic_os_dos, c(0xFF111111)),
        OsLook("core", "Dimobox Core", "DC", null, 0),
    )

    private fun look(id: String) = looks.first { it.id == id }

    // порядок важен: сначала точные названия, затем общие
    private val rules = listOf(
        "macos" to "mac ?os|os ?x\\b|osx|hackintosh|sonoma|sequoia|ventura|monterey|big ?sur|catalina|mojave|high ?sierra|мак ?ос|макос",
        "win11" to "win(dows)?[ _-]*11|\\bw11\\b|винд\\w*[ _-]*11",
        "win10" to "win(dows)?[ _-]*10|\\bw10\\w*|винд\\w*[ _-]*10|десятк",
        "win8" to "win(dows)?[ _-]*8|\\bw8\\b|винд\\w*[ _-]*8",
        "win7" to "win(dows)?[ _-]*7|\\bw7\\w*|винд\\w*[ _-]*7|семёрк|семерк",
        "vista" to "\\bvista\\b|виста",
        "xp" to "win(dows)?[ _-]*xp|\\bxp\\b|винд\\w*[ _-]*xp|\\bхр\\b",
        "win2000" to "win(dows)?[ _-]*(2000|2k)|\\bw2k\\b",
        "winme" to "win(dows)?[ _-]*(me|millennium)\\b",
        "win98" to "win(dows)?[ _-]*98|\\bw98\\w*|винд\\w*[ _-]*98",
        "win95" to "win(dows)?[ _-]*95|\\bw95\\b|винд\\w*[ _-]*95",
        "windows" to "windows|\\bwin\\b|винд",
        "arch" to "arch ?linux|\\barch\\b|\\bарч\\b",
        "manjaro" to "manjaro|манджаро",
        "ubuntu" to "ubuntu|убунту",
        "mint" to "\\bmint\\b|минт",
        "debian" to "debian|дебиан",
        "fedora" to "fedora|федора",
        "android" to "android|андроид",
        "linux" to "linux|линукс|\\bgnu\\b|opensuse|\\bsuse\\b|\\bkali\\b|centos|rocky|alpine|puppy|gentoo|\\bzorin\\b|\\bpop!?_?os\\b",
        "dos" to "ms-?dos|free-?dos|\\bdos\\b",
    ).map { it.first to Regex(it.second, RegexOption.IGNORE_CASE) }

    fun detect(text: String): OsLook? {
        if (text.isBlank()) return null
        return rules.firstOrNull { it.second.containsMatchIn(text) }?.let { look(it.first) }
    }

    fun forTemplate(id: String): OsLook = looks.firstOrNull { it.id == id } ?: when (id) {
        "win8" -> look("win8")
        "mint-xfce" -> look("mint")
        "android32", "bliss" -> look("android")
        "opensuse", "alpine", "lubuntu", "xubuntu", "zorin", "puppy" -> look("linux")
        "freebsd" -> OsLook("freebsd", "FreeBSD", "BSD", null, c(0xFFAB2B28))
        else -> look("core")
    }

    fun of(vm: Vm): OsLook {
        detect(vm.name)?.let { return it }

        // выбранный шаблон важнее имён файлов; «Dimobox Core» — значит, шаблон не выбирали
        if (vm.os != "core") return forTemplate(vm.os)

        for (name in listOf(vm.uriName("cd"), vm.uriName("hd"), vm.cfg["cdrom"]?.substringAfterLast('/'), vm.cfg["hdd"]?.substringAfterLast('/'))) {
            if (name != null) detect(name)?.let { return it }
        }

        return look("core")
    }

    // плитка: свой значок машины, рисунок системы или буквы
    fun bind(vm: Vm, look: OsLook, frame: View, icon: ImageView, badge: TextView) {
        val density = frame.resources.displayMetrics.density
        val iconFile = File(vm.dir, "icon.png")
        val bitmap = if (iconFile.exists()) BitmapFactory.decodeFile(iconFile.absolutePath) else null

        frame.clipToOutline = true

        if (bitmap != null) {
            frame.setBackgroundResource(R.drawable.bg_card_icon)
            icon.setPadding(0, 0, 0, 0)
            icon.scaleType = ImageView.ScaleType.CENTER_CROP
            icon.setImageBitmap(bitmap)
            icon.visibility = View.VISIBLE
            badge.visibility = View.GONE
            return
        }

        if (look.icon != null) {
            frame.background = GradientDrawable().apply {
                cornerRadius = frame.context.attrDim(R.attr.dbRadiusSmall)
                setColor(look.color)
            }
            icon.setPadding(0, 0, 0, 0)
            icon.scaleType = ImageView.ScaleType.FIT_CENTER
            icon.setImageResource(look.icon)
            icon.visibility = View.VISIBLE
            badge.visibility = View.GONE
            return
        }

        // Dimobox Core и прочее: значок приложения
        frame.setBackgroundResource(R.drawable.bg_card_icon)
        icon.setImageResource(R.mipmap.ic_launcher_fg)
        icon.scaleType = ImageView.ScaleType.CENTER_CROP
        icon.visibility = View.VISIBLE
        badge.visibility = View.GONE
    }
}
