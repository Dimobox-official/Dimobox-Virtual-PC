# Windows x64, CMake 3.18+, Ninja, w64devkit, SDL2-devel (MinGW).
[CmdletBinding()]
param(
    [string]$Work = (Join-Path $env:TEMP 'Dimobox-WinBuild'),
    [string]$Toolchain = (Join-Path $Work 'w64devkit'),
    [string]$SDL2 = (Join-Path $Work 'sdl'),
    [string]$CMakeBin,
    [ValidateRange(1,64)][int]$Jobs = 8,
    [switch]$Test
)

$ErrorActionPreference = 'Stop'
$oldPath = $env:PATH
try {
    if (-not (Test-Path -LiteralPath "$Toolchain\bin\g++.exe")) {
        throw 'Pass -Toolchain <w64devkit directory>.'
    }
    if (-not (Test-Path -LiteralPath "$SDL2\include\SDL2\SDL.h")) {
        throw 'Pass -SDL2 <SDL2-devel x86_64-w64-mingw32 directory>.'
    }
    if (!$CMakeBin -and !(Get-Command cmake.exe -ErrorAction SilentlyContinue) -and $env:ANDROID_HOME) {
        $CMakeBin = "$env:ANDROID_HOME\cmake\3.22.1\bin"
    }
    $env:PATH = "$Toolchain\bin;$oldPath"
    if ($CMakeBin) { $env:PATH = "$CMakeBin;$env:PATH" }
    $build = Join-Path $Work 'build'
    cmake.exe -S "$PSScriptRoot\mingw" -B $build -G Ninja "-DSDL2_ROOT=$SDL2" -DCMAKE_BUILD_TYPE=Release
    if ($LASTEXITCODE) { throw 'CMake configuration failed.' }
    cmake.exe --build $build --parallel $Jobs
    if ($LASTEXITCODE) { throw 'Build failed.' }
    Write-Output "Build ready in $build"
    if ($Test) {
        cmake.exe --build $build --target LegacyDialogTest --parallel $Jobs
        if ($LASTEXITCODE) { throw 'Legacy dialog test build failed.' }
        # PC tests create guest images relative to the working directory.
        $scratch = Join-Path $Work ("tests-" + [guid]::NewGuid().ToString("N"))
        New-Item -ItemType Directory -Path $scratch | Out-Null
        $exe = (Get-Item -LiteralPath "$build\DimoboxCore.exe").FullName
        $dialogTest = (Get-Item -LiteralPath "$build\LegacyDialogTest.exe").FullName
        Write-Output "Test logs in $scratch"
        Push-Location -LiteralPath $scratch
        try {
            & $dialogTest 2>&1 | Tee-Object -FilePath 'manager.log'
            if ($LASTEXITCODE) { throw "Manager dialog tests failed with exit code $LASTEXITCODE" }
            foreach ($suite in 'pc', 'boot-hle', 'write-aliases', 'jit-startup', 'machine-settings', 'network-settings', 'fuzz64', 'jit-random') {
                & $exe "--test-$suite" 2>&1 | Tee-Object -FilePath "$suite.log"
                if ($LASTEXITCODE) { throw "$suite failed with exit code $LASTEXITCODE" }
            }
        } finally {
            Pop-Location
        }
    }
} finally {
    $env:PATH = $oldPath
}
