# Dimobox for Android

The Android and Windows builds share the C++ emulator core. The Android app uses Kotlin and exchanges video, audio, and input with the emulator over JNI.

## Build

Install JDK 17, Android SDK 34, NDK 26.1.10909125, and CMake 3.22.1. Set the SDK location in Android Studio or through the ANDROID_HOME environment variable.

The build uses built-in bitmap fonts by default. To use locally generated font masks, run the Windows build from the repository root:

    DimoboxCore.exe --bake-fonts DimoboxAndroid/app/src/main/cpp/BakedFonts.h

From the DimoboxAndroid directory, run:

    .\gradlew.bat assembleDebug
    .\gradlew.bat assembleRelease

You can find the APKs in app/build/outputs/apk/. This source tree uses debug signing. If build/bin/Dimobox-GuestAdditions.iso is available at the repository root, the APK also includes the guest additions ISO.
