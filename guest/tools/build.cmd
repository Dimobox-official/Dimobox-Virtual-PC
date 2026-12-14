@echo off
rem Build DimoboxTools.exe (x86, no CRT, runs on Windows 95 ... 11)
setlocal
set VS=C:\Program Files\Microsoft Visual Studio\18\Insiders
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x86 >nul || exit /b 1
cd /d "%~dp0"
cl /nologo /O1 /GS- /utf-8 /W3 /wd4996 /wd4733 /c DimoboxTools.c || exit /b 1
link /nologo /NODEFAULTLIB /ENTRY:Start /SUBSYSTEM:WINDOWS /SAFESEH:NO /FIXED /MERGE:.rdata=.text /OUT:DimoboxTools.exe DimoboxTools.obj kernel32.lib user32.lib advapi32.lib shell32.lib || exit /b 1
python "%~dp0pe40.py" DimoboxTools.exe || exit /b 1
del DimoboxTools.obj
