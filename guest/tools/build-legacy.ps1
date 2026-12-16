# Windows Driver Kit 7.1 command-line tools. No guest code runs on the host.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Ddk, [Parameter(Mandatory)][string]$Out)
$ErrorActionPreference = 'Stop'
$Out = (New-Item -ItemType Directory -Force $Out).FullName
$cc = "$Ddk\bin\x86\x86"
$old = $env:INCLUDE, $env:LIB, $env:PATH
try {
    $env:INCLUDE = "$Ddk\inc\api;$Ddk\inc\crt;$Ddk\inc\ddk"
    $env:LIB = "$Ddk\lib\wxp\i386"
    $env:PATH = "$cc;$Ddk\bin\x86;$env:PATH"
    foreach ($name in @("DimoboxTools", "Drivers")) {
        # The old compiler recognises UTF-8 only with a BOM.
        $src = [IO.File]::ReadAllText("$PSScriptRoot\$name.c")
        [IO.File]::WriteAllText("$Out\$name.c",$src,[Text.UTF8Encoding]::new($true))
        & "$cc\cl.exe" /nologo /O1 /GS- /W3 /wd4996 /wd4733 /D_WIN32_WINNT=0x0501 /c "$Out\$name.c" "/Fo$Out\$name.obj"
        if ($LASTEXITCODE) { throw "Compilation failed for $name" }
        & "$cc\link.exe" /nologo /NODEFAULTLIB /ENTRY:Start /SUBSYSTEM:WINDOWS /SAFESEH:NO /FIXED "/OUT:$Out\$name.exe" "$Out\$name.obj" kernel32.lib user32.lib advapi32.lib shell32.lib gdi32.lib "$Ddk\lib\win7\i386\libcntpr.lib"
        if ($LASTEXITCODE) { throw "Link failed for $name" }
        $bytes = [IO.File]::ReadAllBytes("$Out\$name.exe")
        $pe = [BitConverter]::ToInt32($bytes,60)
        if ([BitConverter]::ToInt16($bytes,$pe+4) -ne 0x14c) { throw "Expected x86" }
        foreach ($offset in 64,72) { [BitConverter]::GetBytes([int]4).CopyTo($bytes,$pe+$offset) }
        [IO.File]::WriteAllBytes("$Out\$name.exe",$bytes)
    }
} finally { $env:INCLUDE,$env:LIB,$env:PATH=$old }

