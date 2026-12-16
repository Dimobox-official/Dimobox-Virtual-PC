# Read-only inventory. Presence of an interface is not permission to start a VM.
[CmdletBinding()]
param([string]$Adb = 'adb', [string]$Serial)
$ErrorActionPreference = 'Stop'
$target = @()
if ($Serial) { $target = @('-s', $Serial) }
function Read-DeviceValue([string]$Command) {
    $value = & $Adb @target shell $Command
    if ($LASTEXITCODE -ne 0) { throw "ADB query failed ($Command)" }
    return ($value -join "\n").Trim()
}
$result = [ordered]@{
    model = Read-DeviceValue 'getprop ro.product.model'
    soc = Read-DeviceValue 'getprop ro.soc.model'
    abi = Read-DeviceValue 'getprop ro.product.cpu.abilist'
    androidApi = Read-DeviceValue 'getprop ro.build.version.sdk'
    displaySize = Read-DeviceValue 'wm size'
    avfFeature = (Read-DeviceValue 'pm list features') -match 'feature:android\.software\.virtualization_framework\b'
    avfModuleVisible = (Read-DeviceValue 'if [ -d /apex/com.android.virt ]; then echo yes; else echo no; fi') -eq 'yes'
    hypervisor = Read-DeviceValue 'getprop ro.boot.hypervisor.version'
    protectedVmProperty = Read-DeviceValue 'getprop ro.boot.hypervisor.protected_vm.supported'
    kvmNodeVisible = (Read-DeviceValue 'if [ -e /dev/kvm ]; then echo yes; else echo no; fi') -eq 'yes'
    gunyahNodeVisible = (Read-DeviceValue 'if [ -e /dev/gunyah ]; then echo yes; else echo no; fi') -eq 'yes'
    customWindowsGuest = 'unverified'
}
$result | ConvertTo-Json
