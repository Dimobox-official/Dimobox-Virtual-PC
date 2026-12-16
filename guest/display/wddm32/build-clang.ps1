# Unsigned Dimobox GPU display-only driver for 32-bit Windows 8 / 8.1 / 10.
# Use matching SDK and WDK header versions. For Km32 use WDK 10.0.19041
# Lib\win8\km\x86 from the Windows 8 WDK Headers and Libs component.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$LlvmBin,
    [Parameter(Mandatory)][string]$Sdk,
    [Parameter(Mandatory)][string]$Wdk,
    [Parameter(Mandatory)][string]$Km32,
    [string]$Version = '10.0.28000.0',
    [string]$Out = (Join-Path $PSScriptRoot 'out')
)
$ErrorActionPreference = 'Stop'
$include = Join-Path $Sdk "Include\$Version"
$kernel = Join-Path $Wdk "Include\$Version"
$shared = Join-Path $PSScriptRoot '..\wddm'
$obj = Join-Path $Out 'obj'
$package = Join-Path $Out 'DIMOW32'
if (Test-Path -LiteralPath "$package\dimoboxw.cat") {
    throw 'Signed package present. Specify a separate output directory.'
}
foreach ($lib in 'ntoskrnl.lib','hal.lib','displib.lib','BufferOverflowFastFailK.lib') {
    if (!(Test-Path -LiteralPath "$Km32\$lib")) { throw "Missing Win8 x86 library $lib" }
}
New-Item -ItemType Directory -Force -Path $obj, $package | Out-Null

# The 32-bit DDI callbacks use stdcall. Keep SSE/MMX registers untouched in kernel mode.
& "$LlvmBin\clang-cl.exe" --target=i686-pc-windows-msvc /nologo /c /GS- /Gy /O2 /W3 /Zl /Gz `
    /D_X86_ /Di386 /DNTDDI_VERSION=0x06020000 /D_WIN32_WINNT=0x0602 `
    /imsvc "$kernel\km" /imsvc "$kernel\shared" /imsvc "$include\shared" /imsvc "$kernel\km\crt" `
    /imsvc "$include\ucrt" /imsvc "$include\um" /clang:-ffreestanding /clang:-fno-builtin `
    /clang:-mno-sse /clang:-mno-sse2 /clang:-mno-mmx "/Fo$obj\dimoboxw.obj" "$PSScriptRoot\dimoboxw32.c"
if ($LASTEXITCODE) { throw 'WDDM x86 compilation failed' }

& "$Sdk\bin\$Version\x64\rc.exe" /nologo /i "$kernel\shared" /i "$include\shared" /i "$include\um" `
    /i "$include\ucrt" "/fo$obj\dimoboxw.res" "$shared\dimoboxw.rc"
if ($LASTEXITCODE) { throw 'WDDM x86 resource compilation failed' }

$linker = Join-Path $LlvmBin 'lld-link.exe'
$flavor = @()
if (!(Test-Path -LiteralPath $linker)) {
    $linker = Join-Path $LlvmBin 'ld.lld.exe'
    $flavor = @('-flavor', 'link')
}
& $linker @flavor /nologo /driver '/subsystem:native,6.02' '/entry:DriverEntry@8' /nodefaultlib /release `
    /opt:ref /opt:icf /incremental:no /machine:x86 "/libpath:$Km32" `
    ntoskrnl.lib hal.lib displib.lib BufferOverflowFastFailK.lib `
    "/out:$package\dimoboxw.sys" "$obj\dimoboxw.obj" "$obj\dimoboxw.res"
if ($LASTEXITCODE) { throw 'WDDM x86 link failed' }
Copy-Item -LiteralPath "$PSScriptRoot\dimoboxw.inf" -Destination $package

$pe = [IO.File]::ReadAllBytes("$package\dimoboxw.sys")
$nt = [BitConverter]::ToInt32($pe, 0x3c)
if ([BitConverter]::ToUInt16($pe, $nt + 4) -ne 0x14c -or
    [BitConverter]::ToUInt16($pe, $nt + 24) -ne 0x10b -or
    [BitConverter]::ToUInt16($pe, $nt + 92) -ne 1) {
    throw 'Expected an i386 PE32 native driver'
}
Write-Output "Unsigned x86 package ready in $package"
