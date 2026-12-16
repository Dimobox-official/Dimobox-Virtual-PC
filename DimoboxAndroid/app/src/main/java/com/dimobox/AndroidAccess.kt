package com.dimobox

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.Settings
import android.widget.Toast
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.io.File

internal object AndroidAccess {
    fun publicStorage(ctx: Context): Boolean = if (Build.VERSION.SDK_INT >= 30)
        Environment.isExternalStorageManager() else Build.VERSION.SDK_INT < 23 ||
        ctx.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED

    @Suppress("DEPRECATION")
    fun durableRoot() = File(Environment.getExternalStorageDirectory(), "Dimobox/VMs")

    fun show(ctx: Context) {
        val labels = arrayOf(
            T.t("Keep VMs after uninstall: storage access", "Сохранять ВМ после удаления: доступ к памяти", "Зберігати ВМ після видалення: доступ до пам'яті"),
            T.t("Battery restrictions", "Ограничения энергосбережения", "Обмеження енергозбереження"),
            T.t("Display over other apps", "Поверх других приложений", "Поверх інших застосунків"),
            T.t("App information and permissions", "Сведения о приложении и разрешения", "Відомості про застосунок і дозволи"))
        MaterialAlertDialogBuilder(ctx).setTitle(T.t("Android access", "Доступ в Android", "Доступ в Android"))
            .setItems(labels) { _, choice ->
                try {
                    when (choice) {
                        0 -> {
                            if (publicStorage(ctx)) {
                                Toast.makeText(ctx, T.t("Select Dimobox/VMs in general settings. Existing VMs stay in their old folder.",
                                    "Выберите Dimobox/VMs в общих настройках. Старые ВМ остаются в прежней папке.",
                                    "Виберіть Dimobox/VMs у загальних налаштуваннях. Старі ВМ лишаються у попередній теці."), Toast.LENGTH_LONG).show()
                            } else if (Build.VERSION.SDK_INT >= 30) {
                                ctx.startActivity(Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:${ctx.packageName}")))
                            } else if (Build.VERSION.SDK_INT >= 23 && ctx is Activity) {
                                ctx.requestPermissions(arrayOf(Manifest.permission.READ_EXTERNAL_STORAGE, Manifest.permission.WRITE_EXTERNAL_STORAGE), 803)
                            }
                        }
                        1 -> ctx.startActivity(Intent(if (Build.VERSION.SDK_INT >= 23)
                            Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS else Settings.ACTION_SETTINGS))
                        2 -> ctx.startActivity(if (Build.VERSION.SDK_INT >= 23)
                            Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION, Uri.parse("package:${ctx.packageName}")) else
                            Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.parse("package:${ctx.packageName}")))
                        3 -> ctx.startActivity(Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.parse("package:${ctx.packageName}")))
                    }
                } catch (_: android.content.ActivityNotFoundException) {
                    Toast.makeText(ctx, T.t("This settings screen is unavailable on this device", "Этот экран настроек недоступен на устройстве", "Цей екран налаштувань недоступний на пристрої"), Toast.LENGTH_LONG).show()
                }
            }.setNegativeButton(R.string.cancel, null).show()
    }
}
