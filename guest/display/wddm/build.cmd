@echo off
rem Build dimoboxw.sys (WDDM display-only driver, Windows 8/8.1/10/11 x64) with VS 2026 + WDK 10 headers.
setlocal
set WDK=D:\DimoboxTools\wdk10\c
set WDKVER=10.0.28000.0
set SDKINC=C:\Program Files (x86)\Windows Kits\10\Include\%WDKVER%
call "C:\Program Files\Microsoft Visual Studio\18\Insiders\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul || exit /b 1
cd /d "%~dp0"
if not exist out mkdir out
cl /nologo /c /kernel /GS- /Gy /O2 /W3 /Zi /D_AMD64_ /D_WIN64 /DAMD64 /DNTDDI_VERSION=0x06020000 /D_WIN32_WINNT=0x0602 ^
   /I "%WDK%\Include\%WDKVER%\km" /I "%WDK%\Include\%WDKVER%\shared" /I "%SDKINC%\shared" ^
   /Foout\dimoboxw.obj /Fdout\dimoboxw_c.pdb dimoboxw.c || exit /b 1
rc /nologo /i "%WDK%\Include\%WDKVER%\shared" /i "%SDKINC%\shared" /i "%SDKINC%\um" /foout\dimoboxw.res dimoboxw.rc || exit /b 1
link /nologo /DRIVER /SUBSYSTEM:NATIVE,6.02 /ENTRY:DriverEntry /NODEFAULTLIB /RELEASE /DEBUG /PDBALTPATH:%%_PDB%% ^
   /OPT:REF /OPT:ICF /MERGE:_TEXT=.text /INCREMENTAL:NO ^
   /LIBPATH:"%WDK%\Lib\%WDKVER%\km\x64" ntoskrnl.lib hal.lib displib.lib BufferOverflowFastFailK.lib ^
   /OUT:out\dimoboxw.sys /PDB:out\dimoboxw.pdb out\dimoboxw.obj out\dimoboxw.res || exit /b 1
exit /b 0
