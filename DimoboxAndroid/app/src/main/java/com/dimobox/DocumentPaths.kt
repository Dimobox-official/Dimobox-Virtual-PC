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

    // A folder may contain disk images much larger than the Java heap.
    // Stream each file, refuse linked paths and never replace an existing VM.
    fun copyTree(source: File, parent: File, allowed: (File) -> Boolean): File {
        if (isRoot(source) || inside(source, parent) || !allowed(source))
            throw FileNotFoundException("Invalid copy or active VM")
        val made = ArrayList<File>()
        fun copy(src: File, dest: File, depth: Int): File {
            if (depth > 128 || !allowed(src) || !allowed(dest))
                throw FileNotFoundException("Folder too deep or in use")
            if (!src.isDirectory) return copyFile(src, dest).also { made.add(it) }
            val folder = destination(dest, src.name, directory = true, unique = depth == 0)
            if (!folder.mkdir()) throw FileNotFoundException("Cannot create folder")
            made.add(folder)
            for (child in src.listFiles() ?: throw FileNotFoundException("Cannot list folder")) {
                copy(checked(src, child), folder, depth + 1)
            }
            return folder
        }
        try {
            return copy(source, parent, 0)
        } catch (e: Exception) {
            // Only undo this operation's creations. Never recurse into an
            // unrelated file that appeared during the copy.
            for (item in made.asReversed()) runCatching {
                if (item.absoluteFile == item.canonicalFile) item.delete()
            }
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
