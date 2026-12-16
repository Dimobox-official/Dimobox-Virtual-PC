# Пакет драйвера Dimobox GPU для диска гостевых дополнений: guest\display\out\DIMOBOX и DIMOBOXW
#   DIMOBOXW: dimoboxw.inf + dimoboxw.sys (WDDM «только дисплей»: 8/8.1/10/11 x64), dimoboxw.cat, dimoboxw.cer
#   dimobox.inf + x86\, amd64\ (XPDM: 2000/XP/2003/Vista/7), dimobox.cat, dimobox.cer (тестовый сертификат)
# 64-битные Vista/7/8/10 грузят только подписанные драйверы: подпись тестовым сертификатом Dimobox (SHA1 — его
# понимает и Windows 7 без обновлений). DimoboxTools не меняет доверие и параметры загрузки гостя.
# Этот сценарий использует локальные пути автора. Для WDDM x86 см. отдельный wddm32/build-clang.ps1.
# Закрытый ключ — вне репозитория: D:\DimoboxTools\cert\dimobox.pfx (создаётся при первом запуске).
param([switch]$NoBuild)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$ddk = 'D:\DimoboxTools\wdk71\WinDDK\7600.16385.win7_wdk.100208-1538'
$sdkBin = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.28000.0\x64'
$certDir = 'D:\DimoboxTools\cert'
$pfx = "$certDir\dimobox.pfx"
$cer = "$certDir\dimobox.cer"
$subject = 'Dimobox Guest Additions (test)'

if (!$NoBuild)
{
    $ErrorActionPreference = 'Continue'
    & cmd /c "`"$here\xpdm\build.cmd`" >nul 2>nul"
    $ErrorActionPreference = 'Stop'
    if ($LASTEXITCODE -ne 0) { throw 'xpdm build failed' }
    $ErrorActionPreference = 'Continue'
    & cmd /c "`"$here\wddm\build.cmd`" >nul 2>nul"
    $ErrorActionPreference = 'Stop'
    if ($LASTEXITCODE -ne 0) { throw 'wddm build failed' }
}

if (!(Test-Path $pfx))
{
    New-Item -ItemType Directory -Force $certDir | Out-Null
    # самоподписанный сертификат подписи кода, SHA1 (понимает Windows 7 без обновлений); без окон и паролей
    $c = New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=$subject" -HashAlgorithm SHA1 -KeyLength 2048 `
        -KeyExportPolicy Exportable -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears(20)
    $pw = ConvertTo-SecureString -String 'dimobox' -Force -AsPlainText
    Export-PfxCertificate -Cert $c -FilePath $pfx -Password $pw | Out-Null
    Export-Certificate -Cert $c -FilePath $cer | Out-Null
    Remove-Item "Cert:\CurrentUser\My\$($c.Thumbprint)"
}

$out = "$here\out\DIMOBOX"
Remove-Item -Recurse -Force $out -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$out\x86", "$out\amd64" | Out-Null
Copy-Item "$here\xpdm\inf\dimobox.inf" $out
Copy-Item "$here\xpdm\out\x86\*" "$out\x86"
Copy-Item "$here\xpdm\out\amd64\*" "$out\amd64"
Copy-Item $cer $out

$sign = { param($f) & "$sdkBin\signtool.exe" sign /q /fd sha1 /f $pfx /p dimobox $f | Out-Null; if ($LASTEXITCODE -ne 0) { throw "sign $f" } }
Get-ChildItem "$out\x86\*", "$out\amd64\*" | ForEach-Object { & $sign $_.FullName }

# каталог: Inf2Cat из WDK 7.1 (знает 2000 и XP)
& "$ddk\bin\selfsign\Inf2Cat.exe" "/driver:$out" '/os:2000,XP_X86,XP_X64,Server2003_X86,Server2003_X64,Vista_X86,Vista_X64,7_X86,7_X64' | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'inf2cat failed' }
& $sign "$out\dimobox.cat"

Get-ChildItem -Recurse -File $out | Select-Object @{n='File';e={$_.FullName.Substring($out.Length + 1)}}, Length

# Windows 8/10/11 x64: WDDM, каталог — Inf2Cat из WDK 10, подпись SHA256
$outw = "$here\out\DIMOBOXW"
Remove-Item -Recurse -Force $outw -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $outw | Out-Null
Copy-Item "$here\wddm\inf\dimoboxw.inf", "$here\wddm\out\dimoboxw.sys" $outw
Copy-Item $cer "$outw\dimoboxw.cer"
$sign256 = { param($f) & "$sdkBin\signtool.exe" sign /q /fd sha256 /f $pfx /p dimobox $f | Out-Null; if ($LASTEXITCODE -ne 0) { throw "sign $f" } }
& $sign256 "$outw\dimoboxw.sys"
& 'D:\DimoboxTools\wdk10\c\bin\10.0.28000.0\x86\Inf2Cat.exe' "/driver:$outw" '/os:8_X64,6_3_X64,10_X64' | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'inf2cat (wddm) failed' }
& $sign256 "$outw\dimoboxw.cat"
Get-ChildItem -File $outw | Select-Object Name, Length
