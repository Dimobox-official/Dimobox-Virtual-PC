package com.dimobox

import android.hardware.usb.UsbDevice
import java.util.Locale

internal data class UsbPipe(val address: Int, val type: Int, val packet: Int) {
    val input get() = address and 0x80 != 0
    override fun toString(): String {
        val kind = when (type) { 0 -> "CTRL"; 1 -> "ISO"; 2 -> "BULK"; 3 -> "INT"; else -> "?" }
        return "%02X %s %s".format(Locale.ROOT, address, kind, if (input) "IN" else "OUT")
    }
}

internal data class UsbFunction(
    val number: Int, val alt: Int, val cls: Int, val sub: Int, val protocol: Int, val pipes: List<UsbPipe>
) {
    private val bidirectionalBulk get() = pipes.any { it.type == 2 && it.input } && pipes.any { it.type == 2 && !it.input }
    val flashDrive get() = cls == 8 && protocol == 0x50 && bidirectionalBulk
    val mode: String? get() = when {
        cls == 0xff && sub == 0x42 && protocol == 3 && bidirectionalBulk -> "Fastboot"
        cls == 0xff && sub == 0x42 && protocol == 1 && bidirectionalBulk -> "ADB"
        cls == 6 && sub == 1 && protocol == 1 -> "PTP/MTP"
        cls == 8 -> "Mass Storage"
        cls == 3 -> "HID"
        cls == 1 -> "Audio"
        cls == 14 -> "Video"
        cls == 2 || cls == 10 -> "CDC"
        cls == 9 -> "Hub"
        else -> null
    }

    override fun toString(): String = "#%d.%d  %02X/%02X/%02X".format(Locale.ROOT, number, alt, cls, sub, protocol) +
        (mode?.let { "  $it" } ?: "") + if (pipes.isEmpty()) "" else "\n" + pipes.joinToString(" · ")
}

// Идентифицируем конкретное подключение по пути и дескрипторам. Одинаковые
// VID/PID бывают у разных устройств и у одного устройства в разных режимах.
internal data class UsbProfile(
    val path: String, val vendor: Int, val product: Int, val cls: Int, val sub: Int,
    val protocol: Int, val functions: List<UsbFunction>
) {
    val modes get() = functions.mapNotNull { it.mode }.distinct().joinToString(" + ")
    val ids get() = "%04X:%04X".format(Locale.ROOT, vendor, product)
    val isochronous get() = functions.any { f -> f.pipes.any { it.type == 1 } }
}

internal fun UsbDevice.profile() = UsbProfile(deviceName, vendorId, productId, deviceClass, deviceSubclass,
    deviceProtocol, List(interfaceCount) { index ->
        val f = getInterface(index)
        UsbFunction(f.id, f.alternateSetting, f.interfaceClass, f.interfaceSubclass, f.interfaceProtocol,
            List(f.endpointCount) { n -> f.getEndpoint(n).let { UsbPipe(it.address, it.type, it.maxPacketSize) } })
    })

internal fun UsbDevice.displayName(): String {
    val title = productName?.trim().takeUnless { it.isNullOrEmpty() }
        ?: manufacturerName?.trim().takeUnless { it.isNullOrEmpty() } ?: "USB"
    return title.replace(Regex("[\\p{Cntrl}\\p{Cf}]"), " ").take(80)
}

internal class UsbInventory {
    private val connected = mutableMapOf<String, UsbProfile>()

    // Наблюдаемые подключения имеют разные экземпляры даже при точном
    // повторении пути и дескрипторов после физического отключения.
    fun contains(selection: UsbProfile) = connected[selection.path] === selection
    fun at(path: String) = connected[path]

    fun remove(device: UsbProfile): UsbProfile? {
        if (connected[device.path] != device) return null
        return connected.remove(device.path)
    }

    fun refresh(devices: List<UsbProfile>, onDisconnect: (UsbProfile) -> Unit): List<UsbProfile> {
        val live = devices.associateBy { it.path }
        for (old in connected.values.toList()) {
            if (live[old.path] != old) {
                connected.remove(old.path)
                onDisconnect(old)
            }
        }
        return devices.filter { it.path !in connected }.onEach { connected[it.path] = it }
    }
}
