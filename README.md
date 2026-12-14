# Dimobox Virtual PC

An x86/x86-64 PC emulator for Windows and Android that runs DOS, Windows 95–11, and Linux.

The source code was published on **December 14, 2026** under the [MIT license](LICENSE). Prebuilt packages are available from [Releases](../../releases).

## Downloads

- Windows 10/11 x64: the `Dimobox-Virtual-PC-<version>-x64.msi` installer or the `...-portable-x64.zip` portable package.
- Android ARM64: `Dimobox-Virtual-PC-<version>-android.apk`.

## Verification and security

- [Verify a build](VERIFY.md)
- [Permissions, networking, and data](PRIVACY.md)
- [Report a vulnerability privately](SECURITY.md)

## Build from source

On Windows, install SDL2, for example with `vcpkg install sdl2:x64-windows`. Open `DimoboxCore.slnx` in Visual Studio 2026 with the Desktop Development with C++ workload and build **Release | x64**. Run `DimoboxCore.exe --test-pc` to test the emulator.

Windows VirGL support is enabled when both `virgl.lib` and `epoxy.lib` are available in `third_party/lib/win64`. Their source is in `third_party/src`.

For Android, see the [build instructions](DimoboxAndroid/README.md).

This repository contains a source snapshot. See the [verification guide](VERIFY.md) to check which commit produced a specific verification build.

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
