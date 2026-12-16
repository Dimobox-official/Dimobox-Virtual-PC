@ECHO OFF
REM Dimobox 95/98/ME. Read-only unless an explicit CD and COPY are given.
VER
IF "%OS%"=="Windows_NT" GOTO NT
IF "%windir%"=="" GOTO SOURCE
ECHO Checking %windir%\SYSTEM
IF EXIST "%windir%\SYSTEM\CSPMAN.DLL" ECHO OK     CSPMAN.DLL  Sound Blaster
IF NOT EXIST "%windir%\SYSTEM\CSPMAN.DLL" ECHO MISS   CSPMAN.DLL  Sound Blaster
IF EXIST "%windir%\SYSTEM\MSNP32.DLL" ECHO OK     MSNP32.DLL  Microsoft Network Client
IF NOT EXIST "%windir%\SYSTEM\MSNP32.DLL" ECHO MISS   MSNP32.DLL  Microsoft Network Client
IF EXIST "%windir%\OPTIONS\CABS\*.CAB" ECHO LOCAL  %windir%\OPTIONS\CABS
IF EXIST "%windir%\OPTIONS\INSTALL\*.CAB" ECHO LOCAL  %windir%\OPTIONS\INSTALL
:SOURCE
IF "%1"=="" GOTO HELP
IF NOT "%4"=="" GOTO HELP
IF "%1"=="D:" GOTO CD
IF "%1"=="E:" GOTO CD
IF "%1"=="F:" GOTO CD
IF "%1"=="G:" GOTO CD
IF "%1"=="H:" GOTO CD
IF "%1"=="I:" GOTO CD
IF "%1"=="J:" GOTO CD
IF "%1"=="K:" GOTO CD
IF "%1"=="L:" GOTO CD
IF "%1"=="M:" GOTO CD
IF "%1"=="N:" GOTO CD
IF "%1"=="O:" GOTO CD
IF "%1"=="P:" GOTO CD
IF "%1"=="Q:" GOTO CD
IF "%1"=="R:" GOTO CD
IF "%1"=="S:" GOTO CD
IF "%1"=="T:" GOTO CD
IF "%1"=="U:" GOTO CD
IF "%1"=="V:" GOTO CD
IF "%1"=="W:" GOTO CD
IF "%1"=="X:" GOTO CD
IF "%1"=="Y:" GOTO CD
IF "%1"=="Z:" GOTO CD
GOTO HELP
:CD
IF "%2"=="" GOTO SCAN
IF NOT "%3"=="COPY" GOTO HELP
IF "%2"=="WIN95" GOTO ARCHIVE
IF "%2"=="WIN98" GOTO ARCHIVE
IF "%2"=="WIN9X" GOTO ARCHIVE
GOTO HELP
:SCAN
ECHO Checking CD %1 for Windows Setup and CAB archives
IF EXIST %1\WIN95\SETUP.EXE IF EXIST %1\WIN95\*.CAB ECHO SOURCE %1\WIN95  Windows 95
IF EXIST %1\WIN98\SETUP.EXE IF EXIST %1\WIN98\*.CAB ECHO SOURCE %1\WIN98  Windows 98 or 98 SE
IF EXIST %1\WIN9X\SETUP.EXE IF EXIST %1\WIN9X\*.CAB ECHO SOURCE %1\WIN9X  Windows ME
ECHO No SOURCE line means no matching folder was found.
GOTO END
:ARCHIVE
IF NOT EXIST %1\%2\SETUP.EXE GOTO NOFILES
IF NOT EXIST %1\%2\*.CAB GOTO NOFILES
IF EXIST C:\DM%2 GOTO EXISTS
IF EXIST C:\DM%2\NUL GOTO EXISTS
IF EXIST C:\DM%2\*.* GOTO EXISTS
ECHO Copying CAB files only from %1\%2 to C:\DM%2
MD C:\DM%2
IF ERRORLEVEL 1 GOTO FAIL
IF NOT EXIST C:\DM%2\NUL IF NOT EXIST C:\DM%2\. GOTO FAIL
COPY /B /V %1\%2\*.CAB C:\DM%2\
IF ERRORLEVEL 1 GOTO FAIL
IF NOT EXIST C:\DM%2\*.CAB GOTO FAIL
ECHO CAB folder ready: C:\DM%2
ECHO Use this path in the Windows driver wizard.
GOTO END
:EXISTS
ECHO STOP   C:\DM%2 already exists. No files replaced.
GOTO END
:NOFILES
ECHO STOP   Windows Setup or CAB files missing in %1\%2.
GOTO END
:FAIL
ECHO ERROR  Check free space and the CD. Copy may be incomplete.
GOTO END
:HELP
ECHO For a Windows CD, run a local copy of CHECK.BAT.
ECHO Check only: CHECK E:
ECHO Copy CAB files: CHECK E: WIN98 COPY
ECHO Replace E: with the CD drive. Use WIN95, WIN98 or WIN9X.
ECHO Use UPPERCASE. See LEGACY\README.TXT.
PAUSE
GOTO END
:NT
ECHO For Windows 95, 98 and ME only. No changes made.
:END
