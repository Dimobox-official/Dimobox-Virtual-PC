package com.dimobox

import android.database.Cursor
import android.database.MatrixCursor
import android.os.CancellationSignal
import android.os.Handler
import android.os.Looper
import android.os.ParcelFileDescriptor
import android.provider.DocumentsContract
import android.provider.DocumentsContract.Document
import android.provider.DocumentsContract.Root
import android.provider.DocumentsProvider
import android.webkit.MimeTypeMap
import java.io.File
import java.io.FileNotFoundException
import java.io.IOException

// Доступ через системный выбор файлов. shared_prefs, базы и кэш не публикуются.
class DimoboxDocumentsProvider : DocumentsProvider() {
    private val app get() = requireNotNull(context)
    private fun roots(): LinkedHashMap<String, File> = linkedMapOf("files" to app.filesDir).apply {
        app.getExternalFilesDirs(null).forEachIndexed { index, file ->
            if (file != null && file.isDirectory) put("external$index", file)
        }
        put("vms", VmStore.root(app))
    }
    private fun paths() = DocumentPaths(roots())
    private fun file(id: String): File = paths().resolve(id).also {
        if (!it.exists()) throw FileNotFoundException("Document unavailable")
    }
    private fun isRoot(id: String) = id.indexOf(':') == id.lastIndex
    private fun writable(f: File): Boolean {
        val running = Global.runningVmDir?.let { File(it).canonicalFile }
        return f.canWrite() && (running == null ||
            (!DocumentPaths.inside(running, f.canonicalFile) && !DocumentPaths.inside(f.canonicalFile, running)))
    }
    private fun writable(id: String, allowRoot: Boolean = false): File = file(id).also {
        if ((!allowRoot && paths().isRoot(it)) || !writable(it))
            throw FileNotFoundException("Stop the virtual machine before changing its files")
    }
    private fun type(f: File) = if (f.isDirectory) Document.MIME_TYPE_DIR else
        MimeTypeMap.getSingleton().getMimeTypeFromExtension(f.extension.lowercase(java.util.Locale.ROOT))
            ?: "application/octet-stream"
    private fun document(cursor: MatrixCursor, id: String, f: File, paths: DocumentPaths) {
        var flags = 0
        if (writable(f)) {
            flags = if (f.isDirectory) Document.FLAG_DIR_SUPPORTS_CREATE else Document.FLAG_SUPPORTS_WRITE
            // Например, external0:VMs может обозначать тот же каталог, что и vms:.
            if (!paths.isRoot(f)) {
                flags = flags or Document.FLAG_SUPPORTS_DELETE or Document.FLAG_SUPPORTS_RENAME
                if (android.os.Build.VERSION.SDK_INT >= 24) {
                    flags = flags or Document.FLAG_SUPPORTS_MOVE
                    if (f.isFile) flags = flags or Document.FLAG_SUPPORTS_COPY
                }
            }
        }
        cursor.newRow().apply {
            add(Document.COLUMN_DOCUMENT_ID, id)
            add(Document.COLUMN_DISPLAY_NAME, if (isRoot(id)) "Dimobox — ${id.substringBefore(':')}" else f.name)
            add(Document.COLUMN_MIME_TYPE, type(f))
            add(Document.COLUMN_FLAGS, flags)
            add(Document.COLUMN_SIZE, if (f.isFile) f.length() else null)
            add(Document.COLUMN_LAST_MODIFIED, f.lastModified())
        }
    }
    private fun changed(id: String) {
        val uri = DocumentsContract.buildDocumentUri("${app.packageName}.documents", id)
        app.contentResolver.notifyChange(uri, null)
        val parent = id.substringBeforeLast('/', id.substringBefore(':') + ":")
        app.contentResolver.notifyChange(DocumentsContract.buildChildDocumentsUri("${app.packageName}.documents", parent), null)
    }

    override fun onCreate() = true

    override fun queryRoots(projection: Array<out String>?): Cursor = MatrixCursor(projection ?: ROOT_COLUMNS).apply {
        for ((key, dir) in roots()) newRow().apply {
            add(Root.COLUMN_ROOT_ID, key)
            add(Root.COLUMN_DOCUMENT_ID, "$key:")
            add(Root.COLUMN_TITLE, "Dimobox — $key")
            add(Root.COLUMN_SUMMARY, if (key == "vms") "VMs" else dir.name)
            add(Root.COLUMN_ICON, R.mipmap.ic_launcher)
            add(Root.COLUMN_FLAGS, Root.FLAG_LOCAL_ONLY or Root.FLAG_SUPPORTS_IS_CHILD or
                (if (writable(dir)) Root.FLAG_SUPPORTS_CREATE else 0))
            add(Root.COLUMN_MIME_TYPES, "*/*")
            add(Root.COLUMN_AVAILABLE_BYTES, dir.usableSpace)
        }
    }

    override fun queryDocument(documentId: String, projection: Array<out String>?): Cursor =
        MatrixCursor(projection ?: DOCUMENT_COLUMNS).apply { document(this, documentId, file(documentId), paths()) }

    override fun queryChildDocuments(parentDocumentId: String, projection: Array<out String>?, sortOrder: String?): Cursor {
        val parent = file(parentDocumentId)
        if (!parent.isDirectory) throw FileNotFoundException("Not a folder")
        val result = MatrixCursor(projection ?: DOCUMENT_COLUMNS)
        val paths = paths()
        for (f in parent.listFiles()?.sortedWith(compareBy<File>({ !it.isDirectory }, { it.name })) ?: emptyList()) {
            try { document(result, paths.id(parentDocumentId.substringBefore(':'), f), f, paths) }
            catch (_: FileNotFoundException) { /* Символическая ссылка вне корня. */ }
        }
        result.setNotificationUri(app.contentResolver,
            DocumentsContract.buildChildDocumentsUri("${app.packageName}.documents", parentDocumentId))
        return result
    }

    override fun isChildDocument(parentDocumentId: String, documentId: String): Boolean = try {
        val parent = file(parentDocumentId)
        val child = file(documentId)
        parent != child && DocumentPaths.inside(parent, child)
    } catch (_: IOException) { false }

    override fun getDocumentType(documentId: String) = type(file(documentId))

    override fun openDocument(documentId: String, mode: String, signal: CancellationSignal?): ParcelFileDescriptor {
        signal?.throwIfCanceled()
        val bits = ParcelFileDescriptor.parseMode(mode)
        val writing = bits and ParcelFileDescriptor.MODE_WRITE_ONLY != 0
        val f = if (writing) writable(documentId) else file(documentId)
        if (f.isDirectory) throw FileNotFoundException("Not a file")
        return if (writing) ParcelFileDescriptor.open(f, bits, Handler(Looper.getMainLooper())) { changed(documentId) }
            else ParcelFileDescriptor.open(f, bits)
    }

    @Synchronized override fun createDocument(parentDocumentId: String, mimeType: String, displayName: String): String {
        val parent = writable(parentDocumentId, true)
        val target = paths().destination(parent, displayName, mimeType == Document.MIME_TYPE_DIR, unique = true)
        val made = if (mimeType == Document.MIME_TYPE_DIR) target.mkdir() else target.createNewFile()
        if (!made) throw FileNotFoundException("Cannot create document")
        val id = paths().id(parentDocumentId.substringBefore(':'), target)
        changed(id)
        return id
    }

    override fun copyDocument(sourceDocumentId: String, targetParentDocumentId: String): String {
        val source = file(sourceDocumentId)
        val parent = writable(targetParentDocumentId, true)
        val paths = paths()
        val target = paths.copyFile(source, parent)
        return paths.id(targetParentDocumentId.substringBefore(':'), target).also { changed(it) }
    }

    @Synchronized override fun moveDocument(sourceDocumentId: String, sourceParentDocumentId: String,
                                             targetParentDocumentId: String): String {
        val source = writable(sourceDocumentId)
        val parent = writable(targetParentDocumentId, true)
        val paths = paths()
        val target = paths.move(source, file(sourceParentDocumentId), parent)
        val id = paths.id(targetParentDocumentId.substringBefore(':'), target)
        changed(sourceDocumentId)
        changed(id)
        return id
    }

    @Synchronized override fun renameDocument(documentId: String, displayName: String): String {
        val source = writable(documentId)
        if (source.name == displayName) return documentId
        val dest = paths().destination(requireNotNull(source.parentFile), displayName, source.isDirectory, unique = false)
        if (!source.renameTo(dest)) throw FileNotFoundException("Cannot rename document")
        val id = paths().id(documentId.substringBefore(':'), dest)
        changed(documentId)
        changed(id)
        return id
    }

    @Synchronized override fun deleteDocument(documentId: String) {
        val source = writable(documentId)
        // Без следования по символическим ссылкам при рекурсивном удалении.
        fun remove(f: File) {
            if (f.canonicalFile == f.absoluteFile && f.isDirectory)
                for (child in f.listFiles() ?: throw FileNotFoundException("Cannot read folder")) remove(child)
            if (!f.delete()) throw FileNotFoundException("Cannot delete document")
        }
        remove(source)
        changed(documentId)
    }

    companion object {
        private val ROOT_COLUMNS = arrayOf(Root.COLUMN_ROOT_ID, Root.COLUMN_DOCUMENT_ID, Root.COLUMN_TITLE,
            Root.COLUMN_SUMMARY, Root.COLUMN_FLAGS, Root.COLUMN_ICON, Root.COLUMN_MIME_TYPES, Root.COLUMN_AVAILABLE_BYTES)
        private val DOCUMENT_COLUMNS = arrayOf(Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME,
            Document.COLUMN_MIME_TYPE, Document.COLUMN_FLAGS, Document.COLUMN_SIZE, Document.COLUMN_LAST_MODIFIED)
    }
}
