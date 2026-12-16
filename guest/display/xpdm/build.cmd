@echo off
rem Build Dimobox GPU XPDM driver (Windows 2000/XP/Vista/7) with WDK 7.1 (D:\DimoboxTools\wdk71)
rem out\x86 - XP/2000/Vista/7 x86, out\amd64 - XP x64/2003 x64/Vista/7 x64
setlocal
set DDK=D:\DimoboxTools\wdk71\WinDDK\7600.16385.win7_wdk.100208-1538
set HERE=%~dp0
if not exist "%HERE%out\x86" mkdir "%HERE%out\x86"
if not exist "%HERE%out\amd64" mkdir "%HERE%out\amd64"
call :one x86 WXP i386 x86 || exit /b 1
call :one x64 WNET amd64 amd64 || exit /b 1
exit /b 0

:one
setlocal
call %DDK%\bin\setenv.bat %DDK% fre %1 %2 no_oacr >nul || exit /b 1
cd /d "%HERE%"
build.exe -cwZg || (endlocal & exit /b 1)
copy /y mini\obj%BUILD_ALT_DIR%\%3\dimobox.sys "%HERE%out\%4\" >nul || (endlocal & exit /b 1)
copy /y disp\obj%BUILD_ALT_DIR%\%3\dimoboxd.dll "%HERE%out\%4\" >nul || (endlocal & exit /b 1)
endlocal
exit /b 0
