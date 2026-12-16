# Проверки контроллеров AHA-1542 и PCI без запуска ОС. Нужен w64devkit с поддержкой -m32.
[CmdletBinding()]
param(
    [string]$Toolchain = (Join-Path $env:TEMP 'Dimobox-WinBuild\w64devkit'),
    [string]$Output = (Join-Path $PSScriptRoot '..\..\build\legacy')
)
$ErrorActionPreference = 'Stop'
$oldPath = $env:PATH
try {
    $env:PATH = "$Toolchain\bin;$oldPath"
    $core = Join-Path $PSScriptRoot '..\..\DimoboxCore'
    New-Item -ItemType Directory -Force -Path $Output | Out-Null
    foreach ($bits in 64, 32) {
        $obj = Join-Path $Output "env$bits.o"
        $exe = Join-Path $Output "LegacyDevices$bits.exe"
        # У MinGW x86 префикс импортов отличается от x64.
        $flags = @("-m$bits", '-O2')
        if ($bits -eq 32) { $flags += '-D__imp__dupenv_s=_imp___dupenv_s' }
        gcc.exe @flags -c "$PSScriptRoot\..\mingw\env.c" -o $obj
        if ($LASTEXITCODE) { throw "env.c ($bits) failed" }
        g++.exe "-m$bits" -std=c++20 -O2 -Wall -Wextra "-I$core" "$PSScriptRoot\legacy_devices.cpp" `
            "$core\PcPci.cpp" "$core\PcScsi.cpp" $obj -static -s -o $exe
        if ($LASTEXITCODE) { throw "Build ($bits) failed" }
        & $exe | Tee-Object -FilePath (Join-Path $Output "tests$bits.log")
        if ($LASTEXITCODE) { throw "Tests ($bits) failed" }
    }
}
finally {
    $env:PATH = $oldPath
}
