# Dimobox Virtual PC

Эмулятор ПК x86 / x86-64 для Windows и Android: запускает DOS, Windows 95–11, Linux.
PC emulator (x86 / x86-64) for Windows and Android: runs DOS, Windows 95–11 and Linux.

Здесь доступны исходники Dimobox Virtual PC для Windows и Android. Готовые сборки находятся во вкладке **Releases**.
This repository contains the Windows and Android source code. Download prebuilt versions from **Releases**.

## Скачать / Download
- Windows 10/11 x64: `Dimobox-Virtual-PC-<версия>-x64.msi` (установщик) или `...-portable-x64.zip` (без установки)
- Android (ARM64): `Dimobox-Virtual-PC-<версия>-android.apk`

## Сборка из исходников

Для Windows откройте DimoboxCore.slnx в Visual Studio 2026 с компонентами C++ для настольных приложений и соберите конфигурацию Release | x64. Для проверки запустите собранный DimoboxCore.exe с аргументом --test-pc. Поддержка VirGL в Windows включается, когда в third_party/lib/win64 есть обе статические библиотеки virgl.lib и epoxy.lib. Исходники этих зависимостей лежат в third_party/src.

Для Android см. [инструкцию сборки](DimoboxAndroid/README.md).

В этом дереве опубликован снимок исходников. Соответствие конкретному архиву из Releases нужно проверять отдельно.

## Возможности
- JIT-ускорение на ARM64 (телефоны) и аппаратная виртуализация VT-x на ПК
- Многоядерность (SMP), сеть с NAT, звук (Sound Blaster 16, AC'97, Intel HD Audio)
- Своя 3D-видеокарта Dimobox GPU (Direct3D 9 в Windows 7)
- Быстрый старт со снимка, общие папки, гостевые дополнения

## Автор
- Telegram: https://t.me/dimobox_official
- YouTube: https://youtube.com/@dimabox_tests
- Поддержать автора / Support: https://boosty.to/dimobox
