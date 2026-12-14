# Разрешения, сеть и данные / Permissions, networking and data

Описание относится к [публичным исходникам](https://github.com/Dimobox-official/Dimobox-Virtual-PC), из которых собираются проверочные файлы GitHub Actions.

## Android

| Разрешение или настройка | Для чего используется |
| --- | --- |
| Интернет и состояние сети | Сетевой доступ гостевой системы через эмулятор, загрузки и встроенный браузер. |
| Доступ к файлам | Образы дисков и общая папка ВМ. При выборе файла Android выдаёт доступ к выбранному URI. Для общей папки за пределами каталога приложения Android может запросить доступ ко всем файлам. На старых версиях действует обычное разрешение хранилища. |
| Фоновая служба и уведомления | Чтобы Android мог оставить работающую ВМ в фоне и показать уведомление о ней. |
| Вибрация | Тактильный отклик элементов управления. |
| Резервное копирование Android | Манифест разрешает системное резервное копирование. Его поведение зависит от настроек устройства и версии Android. |

Исходники для проверки: [манифест](DimoboxAndroid/app/src/main/AndroidManifest.xml), [настройка общих папок](DimoboxAndroid/app/src/main/java/com/dimobox/VmEditActivity.kt) и [загрузка файлов](DimoboxAndroid/app/src/main/java/com/dimobox/MediaHelper.kt).

## Windows и Android

- Конфигурация, диски и снимки ВМ хранятся в файлах на устройстве. Общая папка даёт гостевой системе доступ к содержимому выбранной папки.
- Если для ВМ включена сеть, её трафик проходит через сетевой код эмулятора к адресам, которые запрашивает гостевая ОС. Куда именно она обращается, зависит от программ внутри ВМ.
- Встроенный браузер может открыть URL по HTTP. В указанном в исходниках режиме поиска или упрощённого чтения запрос или адрес страницы может передаваться сервису FrogFind по HTTP. Для этого режима избегайте ввода паролей и личных данных.
- В опубликованной конфигурации Android-сборки нет SDK аналитики или рекламы. Это утверждение относится к зависимостям Android-приложения, указанным в репозитории.

Исходники для проверки: [эмуляция сети](DimoboxCore/PcNet.cpp), [встроенный браузер](DimoboxCore/PcGuiApps2.cpp), [HTTP-клиент](DimoboxCore/PcHttp.cpp) и [зависимости Android](DimoboxAndroid/app/build.gradle).

## English summary

The Android app declares network access for guest networking, downloads and the built-in browser. VM disks and snapshots are files on the device. Shared host folders expose their contents to the guest. For paths outside the app directory, Android may request All files access. The foreground service and notifications keep the running VM visible. The Android manifest also permits system backup.

Guest traffic destinations depend on software running inside the VM. The built-in browser supports HTTP. Its FrogFind search and reading features can send a query or a page URL over HTTP. The Android build configuration contains no advertising or analytics SDK.
