package com.dimobox

import java.io.File
import java.io.FileNotFoundException

// Идентификаторы SAF относительные: абсолютные пути и выход из корня запрещены.
internal class DocumentPaths(roots: Map<String, File>) {
    private val roots = roots.mapValues { it.value.canonicalFile }
    // Эти библиотеки загружаются в процесс приложения, для их установки есть отдельный импорт.
    private val drivers = this.roots["files"]?.let { File(it, "gpu_drivers") }

    fun isRoot(file: File) = roots.containsValue(file)

    private fun checked(root: File, path: File): File {
        val target = path.canonicalFile
        if (target != path.absoluteFile || !inside(root, target) || (drivers != null && inside(drivers, target)))
            throw FileNotFoundException("Document outside storage")
        return target
    }

    fun resolve(id: String): File {
        val split = id.indexOf(':')
        if (split < 1) throw FileNotFoundException("Invalid document ID")
        val root = roots[id.substring(0, split)]
            ?: throw FileNotFoundException("Storage unavailable")
        val relative = id.substring(split + 1)
        if (relative.startsWith('/') || relative.contains('\\') || relative.contains('\u0000') ||
            (relative.isNotEmpty() && relative.split('/').any { !validName(it) }))
            throw FileNotFoundException("Invalid document path")
        return checked(root, File(root, relative))
    }

    fun id(rootId: String, file: File): String {
        val root = roots[rootId] ?: throw FileNotFoundException("Storage unavailable")
        val target = checked(root, file)
        return "$rootId:" + if (target == root) "" else target.relativeTo(root).invariantSeparatorsPath
    }

    // Суффикс ставим перед расширением: иначе проводник и эмулятор перестанут узнавать .iso, .ddi и т. п.
    fun destination(parent: File, name: String, directory: Boolean, unique: Boolean): File {
        if (!validName(name) || !parent.isDirectory) throw FileNotFoundException("Invalid name or parent")
        val dot = if (directory) -1 else name.lastIndexOf('.')
        val base = if (dot > 0) name.take(dot) else name
        val suffix = name.drop(base.length)
        var target = checked(parent, File(parent, name))
        var n = 2
        while (target.exists()) {
            if (!unique) throw FileNotFoundException("Document already exists")
            target = checked(parent, File(parent, "$base (${n++})$suffix"))
        }
        return target
    }

    fun copyFile(source: File, parent: File): File {
        if (!source.isFile) throw FileNotFoundException("Not a regular file")
        val target = destination(parent, source.name, directory = false, unique = true)
        if (!target.createNewFile()) throw FileNotFoundException("Cannot create document")
        try {
            source.inputStream().use { input ->
                target.outputStream().use { output ->
                    input.copyTo(output, 256 * 1024)
                    output.fd.sync()
                }
            }
            return target
        } catch (e: Exception) {
            target.delete()
            throw e
        }
    }

    fun move(source: File, oldParent: File, parent: File): File {
        if (isRoot(source) || source.parentFile != oldParent || inside(source, parent))
            throw FileNotFoundException("Invalid move")
        if (oldParent == parent) return source
        val target = destination(parent, source.name, source.isDirectory, unique = true)
        // Между томами провайдер не удаляет оригинал, проводник может использовать копирование.
        if (!source.renameTo(target)) throw FileNotFoundException("Cannot move document between storage volumes")
        return target
    }

    companion object {
        fun inside(parent: File, child: File): Boolean =
            child == parent || child.path.startsWith(parent.path + File.separator)

        fun validName(name: String): Boolean = name.isNotBlank() && name != "." && name != ".." &&
            name.none { it == '/' || it == '\\' || it == '\u0000' }
    }
}
