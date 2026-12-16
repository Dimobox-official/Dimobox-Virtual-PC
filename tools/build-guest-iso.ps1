# Rebuild the guest disc using the user's existing additions, local display
# packages and the seven pinned Microsoft Update Catalog packages. Nothing
# in the staging tree is executed. No drivers or certificates are installed.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BaseIso,
    [Parameter(Mandatory)][string]$Core,
    [Parameter(Mandatory)][string]$ToolsDir,
    [Parameter(Mandatory)][string]$DisplayDir,
    [Parameter(Mandatory)][string]$Out,
    [string]$CabDir,
    [string]$SevenZip = 'C:\Program Files\7-Zip\7z.exe'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$assets = Join-Path $root 'guest\additions'
$job = Join-Path $env:TEMP ('DimoboxGA-' + [guid]::NewGuid().ToString('N'))
$stage = Join-Path $job 'stage'
if (Test-Path -LiteralPath $Out) { throw "Choose a new ISO path: $Out" }
if (!$CabDir) { $CabDir = "$job\cab" }
New-Item -ItemType Directory -Force $stage,$CabDir | Out-Null
Write-Output "Guest additions staging in $job"
function Expand-GuestFile([string]$Archive, [string]$Directory) {
    & $SevenZip x -y "-o$Directory" $Archive | Out-Null
    if ($LASTEXITCODE) { throw "7-Zip failed on $Archive" }
}
Expand-GuestFile $BaseIso "$job\base"
New-Item -ItemType Directory "$stage\DRIVERS" | Out-Null
foreach ($dir in 'WIN9X','D3D9','DRIVERS\XDDM32','DRIVERS\VM3D32','DRIVERS\VM3D64') {
    Copy-Item -LiteralPath "$job\base\$dir" -Destination "$stage\$dir" -Recurse
}
foreach ($dir in 'DIMOBOX','DIMOBOXW','DIMOW32') {
    if ($dir -eq 'DIMOW32' -and !(Test-Path "$DisplayDir\$dir\dimoboxw.inf")) { continue }
    Copy-Item -LiteralPath "$DisplayDir\$dir" -Destination "$stage\DRIVERS\$dir" -Recurse
}
foreach ($exe in 'Drivers.exe','DimoboxTools.exe') {
    Copy-Item -LiteralPath "$ToolsDir\$exe" -Destination $stage
}
foreach ($file in 'LEGACY','PACKAGES.CSV','START.HTM','MODEM.TXT','README_RU.txt') {
    Copy-Item -LiteralPath "$assets\$file" -Destination $stage -Recurse
}
[IO.File]::WriteAllText("$stage\autorun.inf", "[autorun]" + [char]13 + [char]10 + "open=Drivers.exe" + [char]13 + [char]10 + "label=Dimobox Guest Additions" + [char]13 + [char]10, [Text.Encoding]::ASCII)
foreach ($p in Import-Csv "$assets\PACKAGES.CSV") {
    if ($p.Directory -notmatch '^[A-Z0-9]{1,8}$' -or
        $p.URL -notmatch '^https://catalog\.s\.download\.windowsupdate\.com/[^?]+\.cab$') { throw 'Unexpected catalog record' }
    $cab = Join-Path $CabDir ($p.Directory + '.cab')
    if (!(Test-Path -LiteralPath $cab)) { Invoke-WebRequest -Uri $p.URL -OutFile $cab -TimeoutSec 60 }
    if ((Get-FileHash -LiteralPath $cab).Hash -ne $p.Sha256) { throw "SHA-256 mismatch: $cab" }
    $dir = "$stage\DRIVERS\$($p.Directory)"
    Expand-GuestFile $cab $dir
    $sig = Get-AuthenticodeSignature -LiteralPath "$dir\$($p.Catalog)"
    if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch 'Microsoft Windows Hardware Compatibility Publisher') {
        throw "Unexpected publisher or signature: $cab"
    }
    if (!(Select-String -LiteralPath "$dir\$($p.Inf)" -SimpleMatch $p.Device -Quiet)) { throw "Missing hardware ID: $cab" }
    Write-Output "$($p.Directory)  $($p.Device)  $($sig.Status)"
}
$files = Get-ChildItem -LiteralPath $stage -File -Recurse
if ($files | Where-Object { $_.Extension -in '.pfx','.pvk','.key','.jks','.obj','.pdb','.ddi' }) { throw 'Unexpected file in stage' }
& $Core --make-iso $stage $Out
if ($LASTEXITCODE -or !(Test-Path -LiteralPath $Out)) { throw 'ISO creation failed' }
Expand-GuestFile $Out "$job\readback"
foreach ($file in $files) {
    $relative = $file.FullName.Substring($stage.Length+1)
    $readback = Join-Path "$job\readback" $relative
    if (!(Test-Path -LiteralPath $readback) -or
        (Get-FileHash -LiteralPath $file.FullName).Hash -ne (Get-FileHash -LiteralPath $readback).Hash) {
        throw "Read-back failed for $relative"
    }
}
Write-Output "Verified $($files.Count) files by SHA-256 after extraction"
Get-FileHash -LiteralPath $Out

