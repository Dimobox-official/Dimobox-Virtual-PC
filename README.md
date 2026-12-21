# Dimobox Virtual PC

An x86/x86-64 PC emulator for Windows and Android that runs DOS, Windows 95–11, and Linux.

The source code was published on **December 14, 2026** under the [MIT license](LICENSE). Prebuilt packages are available from [Releases](../../releases).

## Dimobox 2.9.7 Speed Test

[Release notes and downloads](RELEASE-NOTES.md) · [Speed tests and limitations](SPEED-TEST.md) · [Checksums](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.7-speed-test/SHA256SUMS.txt)

This tag contains the sources for the Speed Test builds. Both the Windows x64 ZIP and the universal Android APK include the guest additions disc. The Android package uses a debug signing certificate. Shut the guest down and back up your VMs before testing.

## Verification and security

- [Verify a build](VERIFY.md)
- [Permissions, networking, and data](PRIVACY.md)
- [Report a vulnerability privately](SECURITY.md)

## Build from source

For the Windows x64 test build, follow the [MinGW and SDL2 instructions](tools/mingw/README.md). Run `DimoboxCore.exe --test-pc` to test the emulator.

For the universal Android build, see the [Gradle instructions](DimoboxAndroid/README.md). To include the exact guest additions disc, extract `Dimobox-GuestAdditions.iso` from the Windows ZIP into `build/bin/` before invoking Gradle. [Driver packages](guest/additions/PACKAGES.CSV) include their source URLs and SHA-256 digests.

The public CI verification guide describes earlier builds. The locally built 2.9.3 packages have [their own verification results](verification/gpu/).

## Features

- ARM64 JIT acceleration and VT-x hardware virtualization on supported PCs
- Multiprocessor guests (SMP), NAT networking, Sound Blaster 16, AC'97, and Intel HD Audio
- Dimobox GPU with Direct3D 9 support in Windows 7
- Quick start from a saved state, shared folders, and guest additions

## Fork attribution

Label modified releases as a **modified fork of Dimobox Virtual PC**. Credit **Dimobox** as the original developer and link to the [upstream repository](https://github.com/Dimobox-official/Dimobox-Virtual-PC). See the [fork attribution guidelines](CONTRIBUTING.md).

## Author

- [Telegram](https://t.me/dimobox_official)
- [YouTube](https://youtube.com/@dimabox_tests)
- [Support the author](https://boosty.to/dimobox)
