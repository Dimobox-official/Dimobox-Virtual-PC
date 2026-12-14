Dimobox Virtual PC Guest Additions
==================================

DimoboxTools.exe supports Windows 95, 98, ME, 2000, XP, Vista, 7, 8, 10, and 11. It detects the guest operating system and installs the matching driver.

Features

- Clock synchronization: with quick start enabled, Windows corrects its clock within 1–2 seconds of restoring a snapshot.
- Dynamic resolution: resize or maximize the emulator window and Windows adjusts its resolution. On phones it follows the screen size. If the driver only supports a list of modes, it uses the largest mode that fits.
- Video driver, with VMware SVGA 3D selected in the VM settings:
  - Windows Vista and 7: Direct3D 9 and OpenGL 3D acceleration for games such as Half-Life 2.
  - Windows 8, 10, and 11: display driver and flexible resolutions. Direct3D uses software rendering through WARP.
  - Windows XP and 2000: 2D driver and flexible resolutions.
  - Windows 95, 98, and ME: install the driver from the WIN9X folder manually.
- Optional Windows optimization is available during setup or through DimoboxTools.exe /optimize. It can disable animations, indexing, Superfetch, telemetry, scheduled tasks, automatic updates, and Defender where the guest OS allows this. The changes apply inside the guest VM.

Installation

1. Insert Dimobox-GuestAdditions.iso into the virtual machine.
2. Open drive D: and run DimoboxTools.exe. Use administrator rights on Windows XP, 7, 10, and 11.
3. Restart the guest if prompted.

TEST3D.exe draws a multicolored triangle and shows the graphics adapter name. To uninstall, run DimoboxTools.exe /uninstall from Start > Run.

The WIN9X folder contains the Windows 95/98/ME video driver for 32-bit color and flexible resolutions. See WIN9X\README_RU.txt and specify D:\WIN9X when installing the driver.
