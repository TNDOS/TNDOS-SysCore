# Make a VirtualBox copy of the boot image with a FIXED disk UUID.
#
# Why this exists:
#   VirtualBox remembers the UUID of every disk it has seen, in VirtualBox.xml.
#   make-vhd.ps1 regenerates build\esp.vhd from scratch on every build, so the
#   UUID inside the VHD changes -- and VirtualBox refuses to attach it with
#   "the UUID ... does not match the value stored in the media registry".
#
#   Pinning the UUID once means you can rebuild as often as you like and just
#   re-run this script; the VM keeps working.
#
# Usage:  tools\make-vbox.ps1

$ErrorActionPreference = 'Stop'

$Root  = Split-Path -Parent $PSScriptRoot
$Build = Join-Path $Root 'build'
$Src   = Join-Path $Build 'esp.vhd'
$Dst   = Join-Path $Build 'esp-vbox.vhd'

# Fixed, arbitrary, and never to be changed again -- it is the identity of
# 'the TNDDOS boot disk' as far as VirtualBox is concerned.
$FixedUuid = '744e444f-5300-4d4f-0000-00000000d05f'

if (-not (Test-Path $Src)) { throw ('missing ' + $Src + ' -- run tools\make-vhd.ps1 first') }

Copy-Item $Src $Dst -Force
Write-Host ('  copied  ' + $Dst + '  ' + (Get-Item $Dst).Length + ' bytes')

$vb = 'C:\Program Files\Oracle\VirtualBox\VBoxManage.exe'
if (-not (Test-Path $vb)) {
    Write-Host '  VBoxManage not found -- the copy is made but its UUID is whatever qemu-img wrote.'
    Write-Host '  (VirtualBox will then complain about a UUID mismatch; re-add the disk by hand.)'
    exit 0
}

& $vb internalcommands sethduuid $Dst $FixedUuid | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'sethduuid failed' }

Write-Host ('  uuid    ' + $FixedUuid)
Write-Host '  attach this file in VirtualBox: build\esp-vbox.vhd'
