package com.dimobox

import android.util.Log
import java.util.Locale

// Исходная причина остаётся в журнале; сообщения ядра переводятся в одном месте.
object ErrorText {
    private data class Text(val en: String, val ru: String, val uk: String, val key: String = en) {
        fun translated() = T.t(en, ru, uk)
    }

    private val exact = listOf(
        Text("The machine bus or SCSI controller was changed after the snapshot.", "Шина или контроллер SCSI изменены после снимка. Выполните холодную загрузку.", "Шину або контролер SCSI змінено після знімка. Виконайте холодне завантаження."),
        Text("The SCSI devices were changed after the snapshot.", "Устройства SCSI изменены после снимка. Выполните холодную загрузку.", "Пристрої SCSI змінено після знімка. Виконайте холодне завантаження."),
        Text("A cold boot is required after changing the machine bus or SCSI controller.", "После смены шины или контроллера SCSI нужна холодная загрузка.", "Після зміни шини або контролера SCSI потрібне холодне завантаження."),
        Text("no machine", "Виртуальная машина не запущена.", "Віртуальну машину не запущено."),
        Text("timeout", "Операция заняла слишком много времени. Дождитесь окончания сохранения, прежде чем закрывать приложение.", "Операція триває надто довго. Дочекайтеся завершення збереження, перш ніж закривати застосунок."),
        Text("vm.cfg", "Не удалось прочитать настройки виртуальной машины.", "Не вдалося прочитати налаштування віртуальної машини."),
        Text("A snapshot can be taken while the guest operating system runs (not in BIOS screens or Dimobox Core).", "Снимок можно создать, когда запущена гостевая ОС. В BIOS и Dimobox Core снимки пока недоступны.", "Знімок можна створити, коли працює гостьова ОС. У BIOS і Dimobox Core знімки поки недоступні."),
        Text("Choose a separate folder for the snapshot.", "Выберите отдельную папку для снимка.", "Виберіть окрему папку для знімка."),
        Text("The destination is neither empty nor an existing snapshot.", "Выберите пустую папку или папку существующего снимка.", "Виберіть порожню папку або папку наявного знімка."),
        Text("The snapshot folder contains files that Dimobox cannot replace safely.", "В папке снимка есть посторонние файлы. Они не будут перезаписаны.", "У папці знімка є сторонні файли. Їх не буде перезаписано."),
        Text("The snapshot path is not a directory.", "Для снимка нужна папка, а по этому пути находится файл.", "Для знімка потрібна папка, а за цим шляхом розташований файл."),
        Text("Cannot write state.bin in the snapshot folder.", "Не удалось записать состояние ВМ. Проверьте свободное место и доступ к папке снимка.", "Не вдалося записати стан ВМ. Перевірте вільне місце й доступ до папки знімка."),
        Text("Cannot reopen the hard disk image after saving the snapshot.", "Не удалось снова открыть образ диска после сохранения снимка.", "Не вдалося знову відкрити образ диска після збереження знімка."),
        Text("The snapshot has no state.bin.", "Файл состояния снимка отсутствует или недоступен.", "Файл стану знімка відсутній або недоступний."),
        Text("The snapshot was made by another version of Dimobox.", "Снимок несовместим с текущей версией Dimobox.", "Знімок несумісний із поточною версією Dimobox."),
        Text("The number of processors of the machine was changed after the snapshot.", "После снимка изменилось число процессоров ВМ. Верните прежнее значение.", "Після знімка змінилася кількість процесорів ВМ. Поверніть попереднє значення."),
        Text("The memory size of the machine was changed after the snapshot (RAM or video memory).", "После снимка изменился объём ОЗУ или видеопамяти ВМ. Верните прежние значения.", "Після знімка змінився обсяг ОЗП або відеопам’яті ВМ. Поверніть попередні значення."),
        Text("Cannot restore the hard disk image: it is read-only.", "Нельзя восстановить диск: образ открыт только для чтения. Разрешите запись или импортируйте образ в Dimobox.", "Не можна відновити диск: образ відкрито лише для читання. Дозвольте запис або імпортуйте образ у Dimobox."),
        Text("Cannot open the hard disk image from the snapshot.", "Не удалось открыть копию диска из снимка.", "Не вдалося відкрити копію диска зі знімка."),
        Text("Cannot reopen the restored hard disk image.", "Не удалось открыть восстановленный образ диска.", "Не вдалося відкрити відновлений образ диска."),
        Text("The snapshot file is damaged; the machine will be reset.", "Снимок повреждён. Виртуальная машина будет перезапущена.", "Знімок пошкоджено. Віртуальну машину буде перезапущено."),
        Text("Android downloader is unavailable", "Служба загрузки Android недоступна.", "Служба завантаження Android недоступна."),
        Text("Android download failed", "Не удалось скачать файл через Android. Проверьте подключение к интернету.", "Не вдалося завантажити файл через Android. Перевірте з’єднання з інтернетом."),
        Text("Empty download result", "Сервер не вернул результат загрузки.", "Сервер не повернув результат завантаження."),
        Text("Download failed", "Не удалось скачать файл. Проверьте подключение и ссылку.", "Не вдалося завантажити файл. Перевірте з’єднання та посилання."),
        Text("An HTTPS link is required.", "Требуется ссылка HTTPS.", "Потрібне посилання HTTPS.", "Требуется HTTPS"),
        Text("The server returned an empty redirect.", "Сервер вернул пустое перенаправление.", "Сервер повернув порожнє перенаправлення.", "Пустое перенаправление"),
        Text("Too many redirects. Check the download link.", "Слишком много перенаправлений. Проверьте ссылку.", "Забагато перенаправлень. Перевірте посилання.", "Слишком много перенаправлений"),
        Text("The catalog is too large.", "Каталог слишком большой.", "Каталог надто великий.", "Каталог слишком большой"),
        Text("Not enough free space.", "Недостаточно свободного места.", "Недостатньо вільного місця.", "Недостаточно свободного места"),
        Text("Download cancelled.", "Загрузка отменена.", "Завантаження скасовано.", "Загрузка отменена"),
        Text("The downloaded file exceeds its expected size.", "Размер файла превышает заявленный. Загрузка остановлена.", "Розмір файлу перевищує заявлений. Завантаження зупинено.", "Превышен размер файла"),
        Text("The file size or SHA-256 checksum does not match. Download it again.", "Размер или контрольная сумма SHA-256 не совпадают. Скачайте файл заново.", "Розмір або контрольна сума SHA-256 не збігаються. Завантажте файл знову.", "Размер или SHA-256 не совпадает"),
        Text("Could not replace the file. Check storage access.", "Не удалось заменить файл. Проверьте доступ к хранилищу.", "Не вдалося замінити файл. Перевірте доступ до сховища.", "Не удалось заменить файл"),
        Text("Could not save the file. Check free space and storage access.", "Не удалось сохранить файл. Проверьте свободное место и доступ к хранилищу.", "Не вдалося зберегти файл. Перевірте вільне місце й доступ до сховища.", "Не удалось сохранить файл")
    ).associateBy { it.key }

    private val prefixes = listOf(
        Text("Cannot create a temporary snapshot folder: ", "Не удалось создать временную папку снимка: ", "Не вдалося створити тимчасову папку знімка: "),
        Text("Cannot copy the hard disk image into the snapshot: ", "Не удалось скопировать образ диска в снимок: ", "Не вдалося скопіювати образ диска у знімок: "),
        Text("Cannot restore the hard disk image: ", "Не удалось восстановить образ диска: ", "Не вдалося відновити образ диска: "),
        Text("Cannot replace the previous snapshot: ", "Не удалось заменить предыдущий снимок: ", "Не вдалося замінити попередній знімок: "),
        Text("Cannot publish the snapshot: ", "Не удалось завершить сохранение снимка: ", "Не вдалося завершити збереження знімка: ")
    )

    fun message(raw: String?): String {
        val text = raw?.trim().orEmpty()
        Log.w("DimoboxError", text.ifEmpty { "Unspecified error" })
        return translate(text)
    }

    private fun translate(text: String): String {
        exact[text]?.let { return it.translated() }
        exact.values.firstOrNull { text == it.ru || text == it.uk }?.let { return it.translated() }
        // Сообщения из ресурсов и T.t уже могут быть переведены вызывающим кодом.
        if (Locale.getDefault().language in listOf("ru", "uk") && text.firstOrNull()?.let { it in '\u0400'..'\u04FF' } == true) return text
        for (prefix in prefixes) {
            if (text.startsWith(prefix.en)) return prefix.translated() + translate(text.removePrefix(prefix.en))
        }
        val lower = text.lowercase(Locale.ROOT)
        return when {
            lower.contains("unknownhost") || lower.contains("unable to resolve host") || lower.contains("sockettimeoutexception") -> T.t(
                "Could not connect to the server. Check your internet connection and try again.",
                "Не удалось подключиться к серверу. Проверьте интернет и повторите попытку.",
                "Не вдалося підключитися до сервера. Перевірте інтернет і повторіть спробу.")
            Regex("http \\d{3}", RegexOption.IGNORE_CASE).containsMatchIn(text) -> {
                val code = Regex("http (\\d{3})", RegexOption.IGNORE_CASE).find(text)!!.groupValues[1]
                T.t("The server returned error $code. Try again later or check the link.",
                    "Сервер вернул ошибку $code. Повторите позже или проверьте ссылку.",
                    "Сервер повернув помилку $code. Повторіть пізніше або перевірте посилання.")
            }
            lower.contains("illegal seek") || lower.contains("espipe") -> T.t(
                "The selected file does not support random access. Import the disk image into Dimobox and try again.",
                "Выбранный файл не поддерживает доступ к нужному месту. Импортируйте образ диска в Dimobox и повторите попытку.",
                "Вибраний файл не підтримує доступ до потрібного місця. Імпортуйте образ диска в Dimobox і повторіть спробу.")
            lower.contains("no space left") || lower.contains("enospc") || lower.contains("not enough free space") -> T.t(
                "Not enough free space. A snapshot also keeps a copy of the disk image. Free up space and try again.",
                "Недостаточно свободного места. Снимок также хранит копию образа диска. Освободите место и повторите попытку.",
                "Недостатньо вільного місця. Знімок також містить копію образу диска. Звільніть місце й повторіть спробу.")
            lower.contains("permission denied") || lower.contains("eacces") || lower.contains("securityexception") -> T.t(
                "Access to the file was denied. Select it again through Files and allow access.",
                "Нет доступа к файлу. Выберите его заново через «Файлы» и разрешите доступ.",
                "Немає доступу до файлу. Виберіть його знову через «Файли» та дозвольте доступ.")
            lower.contains("read-only file system") || lower.contains("erofs") -> T.t(
                "This storage is read-only. Choose writable storage or import the image into Dimobox.",
                "Это хранилище доступно только для чтения. Выберите другое хранилище или импортируйте образ в Dimobox.",
                "Це сховище доступне лише для читання. Виберіть інше сховище або імпортуйте образ у Dimobox.")
            lower.contains("no such file") || lower.contains("filenotfoundexception") || lower.contains("enoent") -> T.t(
                "The file was not found. It may have been moved or deleted. Select it again.",
                "Файл не найден. Возможно, он перемещён или удалён. Выберите его заново.",
                "Файл не знайдено. Можливо, його переміщено або видалено. Виберіть його знову.")
            lower.contains("out of memory") || lower.contains("bad_alloc") || lower.contains("enomem") -> T.t(
                "Not enough memory. Close other apps or reduce the VM memory size.",
                "Недостаточно оперативной памяти. Закройте другие приложения или уменьшите ОЗУ виртуальной машины.",
                "Недостатньо оперативної пам’яті. Закрийте інші застосунки або зменште ОЗП віртуальної машини.")
            lower.contains("input/output error") -> T.t(
                "Could not read or write the file. Check the storage connection and available space.",
                "Не удалось прочитать или записать файл. Проверьте подключение накопителя и свободное место.",
                "Не вдалося прочитати або записати файл. Перевірте підключення накопичувача й вільне місце.")
            else -> T.t(text.ifEmpty { "The operation failed. Details were saved to the log." },
                "Не удалось выполнить операцию. Подробности записаны в журнал.",
                "Не вдалося виконати операцію. Подробиці записано в журнал.")
        }
    }
}
