# Read the counters of a running dimocli test over ADB. This script never
# starts a VM or sends keystrokes to it. Redirect the CLI's output to Log.
[CmdletBinding()]
param(
    [string]$Adb = 'adb',
    [string]$Serial,
    [string]$Log,
    [ValidateRange(3,3600)][int]$Samples = 93,
    [Parameter(Mandatory)][string]$Csv,
    [switch]$AnalyzeOnly
)
$ErrorActionPreference = 'Stop'
if (!$AnalyzeOnly) {
    if (!$Serial -or $Log -notmatch '^/data/local/tmp/[a-zA-Z0-9._/-]+$' -or
        $Log -match '(^|/)\.\.(/|$)') { throw 'Specify Serial and the dimocli log in /data/local/tmp.' }
    if (Test-Path -LiteralPath $Csv) { throw 'Use a new CSV path.' }
    $script = 'for i in $(seq 1 ' + $Samples + '); do head -n 1 /proc/uptime; ' +
      'tail -n 55 ' + $Log + ' | grep -E "^cpu [ 0-9]+%|^ +dgpu 3d draws [0-9]+ presents" | tail -n 2; ' +
      'head -n 1 /proc/uptime; sleep 1; done'
    $lines = & $Adb -s $Serial shell $script
    if ($LASTEXITCODE) { throw 'ADB read failed' }
    $records = @()
    $before = $null
    foreach ($line in $lines) {
        if ($line -match '^(\d+\.\d+)\s+\d+\.\d+\s*$') {
            if ($null -eq $before) {
                $before = $Matches[1]
                $draws = $presents = $tick = $null
            } else {
                if ($null -ne $presents -and $null -ne $tick) {
                    $records += "$before,$tick,$draws,$presents,$($Matches[1])"
                }
                $before = $null
            }
        } elseif ($line -match '^cpu\s+\d+%\s+(\d+) s') {
            $tick = $Matches[1]
            $draws = $presents = $null
        } elseif ($line -match 'total (\d+)/(\d+)') {
            $draws = $Matches[1]
            $presents = $Matches[2]
        }
    }
    if ($records.Count -lt 2) { throw 'No continuous 3D output. Check the log and active video adapter.' }
    @('uptime_before,second,draws,presents,uptime_after') + $records | Set-Content -LiteralPath $Csv -Encoding ascii
}
$rows = @(Import-Csv -LiteralPath $Csv)
if ($rows.Count -lt 2) { throw 'Need at least two samples.' }
$elapsed = [double]$rows[-1].uptime_after - [double]$rows[0].uptime_before
if ($elapsed -le 0) { throw 'Invalid uptime range.' }
for ($i=1; $i -lt $rows.Count; $i++) {
    if ([long]$rows[$i].presents -lt [long]$rows[$i-1].presents -or
        [long]$rows[$i].second -lt [long]$rows[$i-1].second -or
        [double]$rows[$i].uptime_before -lt [double]$rows[$i-1].uptime_before) {
        throw 'Counters reset during the run. Take one uninterrupted sample.'
    }
}
$frames = [long]$rows[-1].presents - [long]$rows[0].presents
[pscustomobject]@{
    Samples = $rows.Count
    Seconds = [math]::Round($elapsed, 3)
    Presents = $frames
    PresentsPerSecond = [math]::Round($frames / $elapsed, 2)
    Draws = [long]$rows[-1].draws - [long]$rows[0].draws
}
