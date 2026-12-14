# Dimobox для Android

Ядро C++ используется также в версии для Windows. Android-приложение на Kotlin передаёт изображение, звук и ввод между эмулятором и системой через JNI.

## Сборка

Требуются JDK 17, Android SDK 34, NDK 26.1.10909125 и CMake 3.22.1. Настройте Android SDK в Android Studio или через переменную среды ANDROID_HOME.

По умолчанию используются встроенные растровые шрифты. Для локальной сборки с масками системных шрифтов сгенерируйте заголовок отдельно. Из корня репозитория запустите собранный для Windows эмулятор с аргументом:

    DimoboxCore.exe --bake-fonts DimoboxAndroid/app/src/main/cpp/BakedFonts.h

Затем выполните из папки DimoboxAndroid:

    .\gradlew.bat assembleDebug
    .\gradlew.bat assembleRelease

APK появятся в app/build/outputs/apk/. Сборка из этого дерева использует отладочную подпись. Гостевой ISO с дополнениями используется при наличии файла build/bin/Dimobox-GuestAdditions.iso в корне репозитория.
