# Correlate dimocli samples with a measure-dgpu.ps1 window. For the Win7
# x64 test, CS=0033 is user-mode x64 and the game is a 32-bit process.
# A repeated CS:EIP sample is a clue, not a process identification.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Log,
    [Parameter(Mandatory)][string]$Csv,
    [ValidateRange(0,2147483647)][int]$BaselineStart = 110,
    [ValidateRange(0,2147483647)][int]$BaselineEnd = 135
)
$ErrorActionPreference = 'Stop'
$range = @(Import-Csv -LiteralPath $Csv)
if ($range.Count -lt 2 -or $BaselineEnd -lt $BaselineStart) { throw 'Invalid sample range.' }
$first = [int]$range[0].second + 1
$last = [int]$range[-1].second
if ($last -lt $first -or $BaselineEnd -ge $first) {
    throw 'Select a baseline ending before the first measured interval.'
}
$previous = -1
$samples = foreach ($line in Get-Content -LiteralPath $Log) {
    if ($line -match '^cpu\s+(\d+)%\s+(\d+) s\s+(\d+\.\d+) MIPS\s+cs:eip ([0-9A-F]{4}):([0-9A-F]+)') {
        $sec = [int]$Matches[2]
        if ($sec -le $previous) { throw 'Expected a continuous log from one VM run.' }
        $previous = $sec
        [pscustomobject]@{
            sec = $sec
            busy = [int]$Matches[1]
            mips = [double]$Matches[3]
            cs = $Matches[4]
            ip = $Matches[5]
        }
    }
}
foreach ($phase in 'pre-game','benchmark') {
    $start, $end = if ($phase -eq 'pre-game') { $BaselineStart, $BaselineEnd } else { $first, $last }
    $group = @($samples | Where-Object { $_.sec -ge $start -and $_.sec -le $end })
    if ($group.Count -ne ($end - $start + 1)) { throw "Incomplete samples in $phase." }
    $wide = @($group | Where-Object cs -eq '0033')
    $frequent = $wide | Group-Object ip | Sort-Object Count -Descending | Select-Object -First 1
    [pscustomobject]@{
        phase = $phase
        start_sec = $start
        end_sec = $end
        samples = $group.Count
        mean_mips = [math]::Round(($group | Measure-Object -Property mips -Average).Average, 1)
        mean_cpu_pct = [math]::Round(($group | Measure-Object -Property busy -Average).Average, 1)
        cs0033 = $wide.Count
        max_same_ip_cs0033 = [int]$frequent.Count
    }
}
