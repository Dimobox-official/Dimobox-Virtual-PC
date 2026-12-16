# Run tools/build-windows.ps1 once first. Reuse its objects, replacing only the entry point.
param(
    [string]$Work = (Join-Path $env:TEMP 'Dimobox-WinBuild'),
    [string]$Toolchain = (Join-Path $Work 'w64devkit')
)
$ErrorActionPreference = 'Stop'
$build = Join-Path $Work 'build'
$root = (Get-Item "$PSScriptRoot\..\..").FullName
$compiler = (Get-Item "$Toolchain\bin\g++.exe").FullName
Push-Location -LiteralPath $build
try {
    $target = Select-String -Path build.ninja -Pattern '^build DimoboxCore.exe:' -Context 0,4
    if (!$target) { throw 'Build the Windows target with Ninja first.' }
    $inputs = (($target.Line -split ' ',4)[3] -split ' \| ')[0]
    $libs = ($target.Context.PostContext | Where-Object { $_ -match '^  LINK_LIBRARIES = ' }) -replace '^  LINK_LIBRARIES = ', ''
    $sdl = ((Select-String -Path CMakeCache.txt -Pattern '^SDL2_ROOT:PATH=').Line -split '=',2)[1]
    $bench = $inputs -replace '\S+/DimoboxCore\.cpp\.obj', 'restore-bench.obj'
    if ($bench -eq $inputs -or !$libs) { throw 'Unexpected Ninja target layout.' }
    [IO.File]::WriteAllText("$build\restore-bench.rsp", "$bench $libs")
    & $compiler '-std=gnu++20' -O2 -DNDEBUG -DWIN32_LEAN_AND_MEAN -include "$root\tools\mingw\compat.h" "-I$sdl/include" "-I$root/DimoboxCore" -c "$PSScriptRoot\restore-bench.cpp" -o restore-bench.obj
    if ($LASTEXITCODE) {throw 'Compilation failed.'}
    & $compiler -static -s '-Wl,--stack,16777216' '@restore-bench.rsp' -o RestoreBench.exe
    if ($LASTEXITCODE) {throw 'Link failed.'}
    Write-Output "$build\RestoreBench.exe"
} finally {
    Pop-Location
}
