# Dimobox Virtual PC

Эмулятор ПК x86 / x86-64 для Windows и Android: запускает DOS, Windows 95–11, Linux.
PC emulator (x86 / x86-64) for Windows and Android: runs DOS, Windows 95–11 and Linux.

**14 декабря 2026 года** исходный код Dimobox Virtual PC для Windows и Android опубликован под [лицензией MIT](LICENSE). Готовые сборки доступны во вкладке **Releases**.
The Dimobox Virtual PC source code for Windows and Android was published on **December 14, 2026** under the [MIT license](LICENSE). Prebuilt versions are available under **Releases**.

## Скачать / Download
- Windows 10/11 x64: `Dimobox-Virtual-PC-<версия>-x64.msi` (установщик) или `...-portable-x64.zip` (без установки)
- Android (ARM64): `Dimobox-Virtual-PC-<версия>-android.apk`

## Проверка и безопасность / Verification and security

- [Сборки из публичных исходников и их проверка / Verify a build](VERIFY.md)
- [Разрешения и сетевой доступ / Permissions and networking](PRIVACY.md)
- [Приватные сообщения об уязвимостях / Report a vulnerability](SECURITY.md)

## Сборка из исходников

Для Windows установите SDL2, например через vcpkg командой vcpkg install sdl2:x64-windows. Откройте DimoboxCore.slnx в Visual Studio 2026 с компонентами C++ для настольных приложений и соберите конфигурацию Release | x64. Для проверки запустите собранный DimoboxCore.exe с аргументом --test-pc. Поддержка VirGL в Windows включается, когда в third_party/lib/win64 есть обе статические библиотеки virgl.lib и epoxy.lib. Исходники этих зависимостей лежат в third_party/src.

Для Android см. [инструкцию сборки](DimoboxAndroid/README.md).

В этом дереве опубликован снимок исходников. Соответствие конкретному архиву из Releases нужно проверять отдельно.

## Возможности
- JIT-ускорение на ARM64 (телефоны) и аппаратная виртуализация VT-x на ПК
- Многоядерность (SMP), сеть с NAT, звук (Sound Blaster 16, AC'97, Intel HD Audio)
- Своя 3D-видеокарта Dimobox GPU (Direct3D 9 в Windows 7)
- Быстрый старт со снимка, общие папки, гостевые дополнения

## Правила для форков / Fork attribution

Если публикуете изменённую версию, укажите в README и описании выпуска, что это **модифицированный форк Dimobox Virtual PC**. Назовите автора оригинального проекта — **Dimobox** — и дайте ссылку на [оригинальный репозиторий](https://github.com/Dimobox-official/Dimobox-Virtual-PC). [Правила и пример подписи для форков](CONTRIBUTING.md).

Label modified releases as a **modified fork of Dimobox Virtual PC**, credit **Dimobox** as the original developer, and link to the [upstream repository](https://github.com/Dimobox-official/Dimobox-Virtual-PC). See [fork attribution guidelines](CONTRIBUTING.md).

## Автор
- Telegram: https://t.me/dimobox_official
- YouTube: https://youtube.com/@dimabox_tests
- Поддержать автора / Support: https://boosty.to/dimobox
