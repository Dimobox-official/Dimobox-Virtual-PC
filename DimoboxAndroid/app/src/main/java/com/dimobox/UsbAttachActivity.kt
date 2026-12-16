package com.dimobox

import android.app.Activity
import android.hardware.usb.UsbManager
import android.os.Bundle

// Пустое окно для USB_DEVICE_ATTACHED. Android запускает его, когда пользователь в системном окне согласился
// «открыть Dimobox» (или раньше поставил галочку «всегда») — при этом приложение сразу получает доступ к устройству.
// Включено только пока работает машина (UsbPass.start/stop), иначе Android предлагал бы Dimobox для любой флешки.
class UsbAttachActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (intent?.action == UsbManager.ACTION_USB_DEVICE_ATTACHED) UsbPass.current?.rescan()
        finish()
        @Suppress("DEPRECATION")
        overridePendingTransition(0, 0)
    }
}
