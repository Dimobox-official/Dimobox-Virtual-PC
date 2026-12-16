package com.dimobox

// Системный выбор WAD/PAK не требует доступа к Android/data.
object CoreFilePicker {
    var choose: (() -> Unit)? = null
    @JvmStatic fun request() {
        val action = choose
        if (action == null) NativeBridge.coreFilePicked("", "", "Окно машины закрыто")
        else action()
    }
}
