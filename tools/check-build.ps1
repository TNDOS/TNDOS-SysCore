# ============================================================================
# check-build.ps1 -- compile every kernel source and link them, without QEMU
#
# Why this exists: on 2026-10-31 fat.c lost two functions to a truncated file
# write. Every single .c still compiled on its own, so nothing complained --
# the missing symbols only showed up at link time, inside build-run.ps1's
# output, where they were easy to miss. This script makes that a 3-second
# check instead of a 90-second VM boot.
#
# Pure ASCII on purpose: PowerShell 5.1 reads UTF-8 .ps1 as ANSI and mangles it.
# ============================================================================
param([switch]$Verbose)
$ErrorActionPreference = 'Stop'

$Root    = Split-Path -Parent $PSScriptRoot
$LLVM    = $(if ($env:TNDDOS_LLVM_BIN) { $env:TNDDOS_LLVM_BIN } else { 'E:\LLVM\bin' })
$Clang   = Join-Path $LLVM 'clang.exe'
$Inc     = Join-Path $Root 'src\include'
$ObjDir  = Join-Path $Root 'build\obj\check'
New-Item -ItemType Directory -Force -Path $ObjDir | Out-Null

# Kernel sources. Keep in step with build-run.ps1's kernel.efi list.
$Kernel = @('kernel','trap','module','vfs','pmm','paging','heap','drv','tnx',
            'api','conf','shell','pci','blk','fat','fbwc') |
          ForEach-Object { Join-Path $Root ('src\kernel\' + $_ + '.c') }
$Lib    = @('log','util','utf8','uni','font','status','file','guid',
            'con_uefi','con_fb','fontvga','time') |
          ForEach-Object { Join-Path $Root ('src\lib\' + $_ + '.c') }

$Srcs = @($Kernel) + @($Lib)
$Missing = @($Srcs | Where-Object { -not (Test-Path $_) })
if ($Missing.Count -gt 0) {
    Write-Host '  MISSING SOURCES:'
    $Missing | ForEach-Object { Write-Host ('    ' + $_) }
    exit 2
}

$Out = Join-Path $Root 'build\kernel-check.efi'
$a = @('-target','x86_64-pc-windows-msvc','-O2','-ffreestanding','-fno-builtin',
       '-fshort-wchar','-nostdlib','-fno-stack-protector','-mno-red-zone',
       '-Wl,/subsystem:efi_application,/entry:efi_main','-Wl,/machine:x64',
       '-I',$Inc) + $Srcs + @('-o',$Out)

$raw = & $Clang @a 2>&1
$code = $LASTEXITCODE

$errs = @($raw | Where-Object { $_ -match 'error|LNK[0-9]' })
$warn = @($raw | Where-Object { $_ -match 'warning' })

if ($code -ne 0) {
    Write-Host ('  FAIL  (' + $errs.Count + ' error lines)')
    $errs | Select-Object -First 12 | ForEach-Object { Write-Host ('    ' + $_) }
    exit 1
}

if ($Verbose -and $warn.Count -gt 0) {
    Write-Host ('  warnings: ' + $warn.Count)
    $warn | Select-Object -First 20 | ForEach-Object { Write-Host ('    ' + $_) }
}

Write-Host ('  OK  ' + $Srcs.Count + ' sources -> ' + (Get-Item $Out).Length + ' bytes' +
           $(if ($warn.Count) { '   (' + $warn.Count + ' warnings)' } else { '' }))
exit 0
