# Без установки APK. Нужны NDK, adb и две библиотеки arm64-v8a с экспортируемым PcState::Memory.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Serial,
    [Parameter(Mandatory)][string]$OldLibrary,
    [Parameter(Mandatory)][string]$NewLibrary,
    [string]$Sdk = $env:ANDROID_HOME,
    [string]$NdkVersion = '27.2.12479018',
    [string]$Report = (Join-Path $PSScriptRoot '..\..\build\verification\android-arm64-snapshot.txt')
)
$ErrorActionPreference = 'Stop'
$adb = Join-Path $Sdk 'platform-tools\adb.exe'
$bin = Join-Path $Sdk "ndk\$NdkVersion\toolchains\llvm\prebuilt\windows-x86_64\bin"
$remote = '/data/local/tmp/dimo-snapshot-bench16'
$core = Join-Path $PSScriptRoot '..\..\DimoboxCore'
$exe = Join-Path $env:TEMP ("dimobox-snapshot-" + [guid]::NewGuid().ToString('N'))

function Invoke-DimoAdb {
    & $adb -s $Serial @args
    if ($LASTEXITCODE) { throw "adb failed: $args" }
}

function Get-DimoMedian([double[]]$Values) {
    $sorted = @($Values | Sort-Object)
    if ($sorted.Count -ne 8) { throw 'Expected 8 samples' }
    return ($sorted[3] + $sorted[4]) / 2
}

$created = $false
try {
    & "$bin\clang++.exe" --target=aarch64-linux-android24 -std=c++20 -O3 -s -static-libstdc++ -Wall -Wextra `
        "-I$core" "$PSScriptRoot\snapshot_arm64.cpp" $NewLibrary -o $exe
    if ($LASTEXITCODE) { throw 'Snapshot test compilation failed' }

    $model = Invoke-DimoAdb shell getprop ro.product.model
    $api = Invoke-DimoAdb shell getprop ro.build.version.sdk
    $abi = Invoke-DimoAdb shell getprop ro.product.cpu.abi
    if ($abi -ne 'arm64-v8a' -or [int]$api -lt 24) { throw 'Requires ARM64 API 24+' }
    $lines = @("Device $model ($abi API $api), NDK $NdkVersion",
        "Old libdimobox.so SHA256 $((Get-FileHash -LiteralPath $OldLibrary).Hash)",
        "New libdimobox.so SHA256 $((Get-FileHash -LiteralPath $NewLibrary).Hash)",
        'PcState::Memory only. 2 GiB sparse RAM, 128 MiB nonzero (each 16th 4 KiB page).',
        'fmemopen, no disk or OS boot. Timed save includes fflush. Warmup once per process.',
        'Check all saved pages, format, stale bytes and complete restored RAM after every pass.')
    Invoke-DimoAdb shell mkdir $remote
    $created = $true
    Invoke-DimoAdb shell mkdir "$remote/old" "$remote/new"
    Invoke-DimoAdb push $exe "$remote/run" | Out-Null
    Invoke-DimoAdb push $OldLibrary "$remote/old/libdimobox.so" | Out-Null
    Invoke-DimoAdb push $NewLibrary "$remote/new/libdimobox.so" | Out-Null
    Invoke-DimoAdb shell chmod 700 "$remote/run"
    $culture = [Globalization.CultureInfo]::InvariantCulture
    $times = @{ old = @{save=@();load=@()}; new = @{save=@();load=@()} }
    foreach ($label in 'old','new','new','old','old','new','new','old') {
        $results = Invoke-DimoAdb shell "LD_LIBRARY_PATH=$remote/$label $remote/run"
        foreach ($row in $results) {
            if ($row -notmatch '^save_ms=([0-9.]+) load_ms=([0-9.]+) bytes=[0-9]+ PASS$') { throw $row }
            $times[$label].save += [double]::Parse($Matches[1], $culture)
            $times[$label].load += [double]::Parse($Matches[2], $culture)
            $lines += "$label $row"
            Write-Output $lines[-1]
        }
    }
    foreach ($metric in 'save','load') {
        $a = Get-DimoMedian $times.old[$metric]
        $b = Get-DimoMedian $times.new[$metric]
        $lines += [string]::Format($culture, '{0} median old {1:F3} ms, new {2:F3} ms, time change {3:F1}%', $metric, $a, $b, (100 * ($b / $a - 1)))
        Write-Output $lines[-1]
    }
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Report) | Out-Null
    Set-Content -LiteralPath $Report -Value $lines -Encoding ascii
}
finally {
    if (Test-Path -LiteralPath $exe) { Remove-Item -LiteralPath $exe }
    if ($created) {
        Invoke-DimoAdb shell rm -f "$remote/old/libdimobox.so" "$remote/new/libdimobox.so" "$remote/run"
        Invoke-DimoAdb shell rmdir "$remote/old" "$remote/new" $remote
    }
}
