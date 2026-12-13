# Install/uninstall the VG-STC auto-load service. Run as Administrator.
param([switch]$Uninstall)

$ErrorActionPreference = 'Stop'
$dest = Join-Path $env:ProgramFiles 'VG-STC-FWLoader'
$exe  = Join-Path $dest 'firmwareloader.exe'

$isAdmin = ([Security.Principal.WindowsPrincipal] `
    [Security.Principal.WindowsIdentity]::GetCurrent()
    ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) { throw 'Run this script as Administrator.' }

if ($Uninstall) {
    if (Test-Path $exe) { & $exe --uninstall-service }
    if (Test-Path $dest) { Remove-Item $dest -Recurse -Force }
    Write-Host 'VG-STC firmware loader removed.'
    exit 0
}

New-Item -ItemType Directory -Force -Path (Join-Path $dest 'firmware') | Out-Null
Copy-Item (Join-Path $PSScriptRoot 'firmwareloader.exe') $dest -Force
Get-ChildItem $PSScriptRoot -Filter '*.dll' | Copy-Item -Destination $dest -Force
# firmware: prefer a firmware\ folder in the release, else repo-root blobs
$fwSrc = Join-Path $PSScriptRoot 'firmware'
if (-not (Test-Path $fwSrc)) { $fwSrc = $PSScriptRoot }
foreach ($name in 'raptor_firmware.img','FalconFW.bin','FalconPlus_FW.bin','Heron_Ext_FW.bin') {
    Copy-Item (Join-Path $fwSrc $name) (Join-Path $dest 'firmware') -Force
}
& $exe --install-service
Write-Host "Installed to $dest"
Write-Host 'Plug the camera in - firmware loads automatically.'
Write-Host 'Log: %ProgramData%\VG-STC-FWLoader\loader.log'
