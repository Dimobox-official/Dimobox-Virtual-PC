package com.dimobox

import android.app.Application
import android.net.ConnectivityManager
import java.net.Inet4Address
import java.util.Locale

class DimoboxApp : Application() {
    override fun onCreate() {
        super.onCreate()
        T.init(this)
        NativeBridge.init(VmStore.root(this).parentFile!!.absolutePath, langId(), hostDns())
        GuestIso.updateCached(this)
    }

    // язык Android -> код языка Windows (Lang.cpp выбирает перевод BIOS и оболочки)
    private fun langId(): Int = when (Locale.getDefault().language) {
        "ru" -> 0x19
        "uk" -> 0x22
        "de" -> 0x07
        "fr" -> 0x0c
        "es" -> 0x0a
        "pt" -> 0x16
        "pl" -> 0x15
        "tr" -> 0x1f
        "zh" -> 0x04
        else -> 0x09
    }

    private fun hostDns(): String = try {
        val cm = getSystemService(android.content.Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        val network = if (android.os.Build.VERSION.SDK_INT >= 23) cm.activeNetwork else
            cm.allNetworks.firstOrNull { cm.getNetworkInfo(it)?.isConnected == true }
        cm.getLinkProperties(network)?.dnsServers?.firstOrNull { it is Inet4Address }?.hostAddress ?: ""
    } catch (e: Exception) {
        ""
    }
}
