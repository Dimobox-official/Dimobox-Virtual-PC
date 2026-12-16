# Windows x64, w64devkit and Git for Windows. Run from any directory.
# .\tools\test\run-svga3d-bench.ps1 -Toolchain C:\w64devkit
# Only temporary copies are patched. To compare a later revision, pass
# -Baseline <path to earlier PcSvga3dDraw.cpp> instead of using the patch.
[CmdletBinding()]
param(
    [string]$Toolchain = (Join-Path $env:TEMP 'Dimobox-WinBuild\w64devkit'),
    [string]$Baseline,
    [string]$Output = (Join-Path $env:TEMP ('Dimobox-SVGA3D-' + [guid]::NewGuid().ToString('N')))
)
$ErrorActionPreference = 'Stop'
$root = (Get-Item "$PSScriptRoot\..\..").FullName
$core = "$root\DimoboxCore"
$cxx = (Get-Item "$Toolchain\bin\g++.exe").FullName
$cc = (Get-Item "$Toolchain\bin\gcc.exe").FullName
if ($Baseline) { $Baseline = (Get-Item -LiteralPath $Baseline).FullName }
New-Item -ItemType Directory -Force -Path $Output | Out-Null
$out = (Get-Item -LiteralPath $Output).FullName
$temp = Join-Path $out ('obj-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $temp | Out-Null
$oldPath = $env:PATH
Push-Location -LiteralPath $temp
try {
    $env:PATH = "$(Split-Path -Parent $cc);$oldPath"
    # Isolate Draw from the VM, GL driver, display and guest. Expose draw state
    # only in this test build and use the real surface helpers from PcSvga3d.cpp.
    $header = [IO.File]::ReadAllText("$core\PcSvga3d.h")
    [IO.File]::WriteAllText("$temp\PcSvga3d.h", ($header -replace '(?m)^private:', 'public:'))
    Copy-Item -LiteralPath "$core\PcVmsvga.h","$core\PcSvga3dDraw.cpp" -Destination $temp
    Copy-Item -LiteralPath "$temp\PcSvga3dDraw.cpp" -Destination "$temp\after.cpp"
    $source = [IO.File]::ReadAllText("$core\PcSvga3d.cpp")
    $formats = [regex]::Match($source, '(?ms)^namespace\s*\{.*?^}').Value
    $helpers = [regex]::Match($source, '(?ms)^bool PcSvga3d::Compressed\(.*?^PcSvga3d::Mip\* PcSvga3d::Image\(.*?^}').Value
    if (!$helpers -or !$formats) { throw 'Cannot locate the surface helper functions.' }
    [IO.File]::WriteAllLines("$temp\helpers.inc", [string[]]@($formats, $helpers))
    if ($Baseline) {
        Copy-Item -LiteralPath $Baseline -Destination "$temp\before.cpp"
    } else {
        & git.exe -c core.autocrlf=false apply --no-index --ignore-space-change -p1 "$PSScriptRoot\svga3d-before.patch"
        if ($LASTEXITCODE) { throw 'Cannot reconstruct this baseline. Supply an earlier file with -Baseline.' }
        Copy-Item -LiteralPath "$temp\PcSvga3dDraw.cpp" -Destination "$temp\before.cpp"
    }
    $flags = @('-std=c++20', '-O3', '-static', "-I$temp", "-I$core")
    & $cc -O3 -c "$root\tools\mingw\env.c" -o env.o
    if ($LASTEXITCODE) { throw 'Environment shim compilation failed.' }
    & $cxx @flags -c "$core\PcSm3.cpp" -o sm3.o
    if ($LASTEXITCODE) { throw 'SM3 compilation failed.' }
    & $cxx @flags -c "$PSScriptRoot\svga3d-bench.cpp" -o bench.o
    if ($LASTEXITCODE) { throw 'Benchmark compilation failed.' }
    foreach ($name in 'before','after') {
        & $cxx @flags "$name.cpp" bench.o sm3.o env.o -o "$name.exe"
        if ($LASTEXITCODE) { throw "Rasterizer compilation failed for $name." }
        $sceneHashes = & ".\$name.exe" --check
        if ($LASTEXITCODE -or $sceneHashes.Count -ne 2000) { throw "Scene check failed for $name." }
        $sceneHashes | Set-Content -LiteralPath "$out\$name.txt" -Encoding ASCII
    }
    if ((Get-FileHash "$out\before.txt").Hash -ne (Get-FileHash "$out\after.txt").Hash) {
        throw 'One or more scene checksums differ. Inspect before.txt and after.txt.'
    }
    Write-Output 'All 2000 randomly generated scene checksums match.'
    $culture = [Globalization.CultureInfo]::InvariantCulture
    $rows = foreach ($name in 'before','after','after','before','after','before','before','after','after','before') {
        & ".\$name.exe" | ForEach-Object {
            if ($_ -notmatch '^(\d+) (\w+) px=(\d+) ms=([\d.]+)$') { throw "Unexpected measurement $_" }
            [pscustomobject]@{Version=$name;Case=[int]$Matches[1];Hash=$Matches[2];Pixels=[int]$Matches[3];Ms=$Matches[4]}
        }
        if ($LASTEXITCODE) { throw "Timed test failed for $name." }
    }
    $rows | Export-Csv -Encoding ASCII -NoTypeInformation "$out\times.csv"
    foreach ($i in 0..3) {
        $set = $rows | Where-Object Case -EQ $i
        if (($set.Hash | Sort-Object -Unique).Count -ne 1 -or $set.Count -ne 10 -or
            ($set | Where-Object Pixels -NE 230400)) { throw "Timed output differs for case $i." }
        $old = @($set | Where-Object Version -EQ 'before' | Sort-Object { [double]::Parse($_.Ms, $culture) })
        $new = @($set | Where-Object Version -EQ 'after' | Sort-Object { [double]::Parse($_.Ms, $culture) })
        $ratio = [double]::Parse($old[2].Ms, $culture) / [double]::Parse($new[2].Ms, $culture)
        $kind = @('Vertex color', 'Point ARGB8', 'Bilinear ARGB8', 'Bilinear DXT5')[$i]
        Write-Output ('{0}: {1} ms -> {2} ms, {3:F2}x' -f $kind, $old[2].Ms, $new[2].Ms, $ratio)
    }
    Write-Output "Results in $out"
} finally {
    $env:PATH = $oldPath
    Pop-Location
}
