# WDDM x64 for Windows 8 and later. SDK and WDK roots contain Include and Lib.
# LLVM 18 (clang-cl + lld-link or ld.lld), WDK 10, Windows SDK 10.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$LlvmBin,
    [Parameter(Mandatory)][string]$Sdk,
    [Parameter(Mandatory)][string]$Wdk,
    [string]$Version = '10.0.28000.0',
    [string]$Out = (Join-Path $PSScriptRoot 'out')
)
$ErrorActionPreference = 'Stop'
$include = Join-Path $Sdk "Include\$Version"
$kernel = Join-Path $Wdk "Include\$Version"
New-Item -ItemType Directory -Force -Path $Out | Out-Null
& "$LlvmBin\clang-cl.exe" --target=x86_64-pc-windows-msvc /nologo /c /GS- /Gy /O2 /W3 /Zl `
    /D_AMD64_ /DAMD64 /DNTDDI_VERSION=0x06020000 /D_WIN32_WINNT=0x0602 `
    /I "$kernel\km" /I "$kernel\shared" /I "$include\shared" /I "$kernel\km\crt" `
    /imsvc "$include\ucrt" /I "$include\um" /clang:-ffreestanding /clang:-mno-red-zone /clang:-fno-builtin `
    "/Fo$Out\dimoboxw.obj" "$PSScriptRoot\dimoboxw.c"
if ($LASTEXITCODE) { throw 'WDDM compilation failed' }
& "$Sdk\bin\$Version\x64\rc.exe" /nologo /i "$kernel\shared" /i "$include\shared" /i "$include\um" `
    /i "$include\ucrt" "/fo$Out\dimoboxw.res" "$PSScriptRoot\dimoboxw.rc"
if ($LASTEXITCODE) { throw 'WDDM resources failed' }
$linker = "$LlvmBin\lld-link.exe"
$flavor = @()
if (!(Test-Path -LiteralPath $linker)) {
    $linker = "$LlvmBin\ld.lld.exe"
    $flavor = @('-flavor', 'link')
}
& $linker @flavor /nologo /driver '/subsystem:native,6.02' /entry:DriverEntry /nodefaultlib /release `
    /opt:ref /opt:icf /incremental:no /machine:x64 "/libpath:$Wdk\Lib\$Version\km\x64" `
    ntoskrnl.lib hal.lib displib.lib BufferOverflowFastFailK.lib `
    "/out:$Out\dimoboxw.sys" "$Out\dimoboxw.obj" "$Out\dimoboxw.res"
if ($LASTEXITCODE) { throw 'WDDM link failed' }
