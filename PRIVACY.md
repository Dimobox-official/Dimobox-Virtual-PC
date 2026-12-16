# Permissions, networking, and data

This document describes the 2.9.3 GPU test build.

## Android

| Permission or setting | Use |
| --- | --- |
| Internet and network state | Guest networking, downloads, and the built-in browser. |
| File access | VM disk images and shared folders. The Android file picker grants access to the selected URI. For shared folders outside the app directory, Android may ask for All files access. Older Android versions use the standard storage permission. |
| Foreground service and notifications | Keeps the VM running in the background and shows its notification. |
| USB host | Android prompts for access to a connected device before passthrough. |
| Overlay and battery optimization settings | The manifest declares these special permissions. Android controls access. |
| Vibration | Haptic feedback from on-screen controls. |
| Android backup | The manifest permits system backups. Backup behavior depends on the device settings and Android version. |

See the [Android manifest](DimoboxAndroid/app/src/main/AndroidManifest.xml), [shared folder settings](DimoboxAndroid/app/src/main/java/com/dimobox/VmEditActivity.kt), and [download code](DimoboxAndroid/app/src/main/java/com/dimobox/MediaHelper.kt).

## Windows and Android

- VM configuration, disks, and snapshots are files on the device. A shared folder exposes the selected folder to the guest.
- When guest networking is enabled, traffic passes through the emulator to addresses requested by the guest OS. The destinations depend on software running inside the VM.
- The built-in browser supports HTTP. Its FrogFind search and reading features can send a query or a page URL over HTTP. Avoid entering passwords or personal information when using this mode.
- The Android dependencies listed in this repository include no advertising or analytics SDK.

See the [guest networking code](DimoboxCore/PcNet.cpp), [built-in browser](DimoboxCore/PcGuiApps2.cpp), [HTTP client](DimoboxCore/PcHttp.cpp), and [Android dependencies](DimoboxAndroid/app/build.gradle).
