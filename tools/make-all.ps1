# ============================================================================
# make-all.ps1 -- 一条命令出全部可交付物
#
#   1  编译（内核 + 驱动 + 程序）
#   2  esp.img -> esp.vhd（VMware）
#   3  esp-vbox.vhd（VirtualBox，固定 UUID）
#   4  dist\usb-esp\（拷进 FAT32 U 盘根目录）
#   5  打印 sha256 与时间戳
#
# 用法：  powershell -File tools\make-all.ps1
# 环境变量（与 build-run.ps1 相同）：
#   TNDDOS_LLVM_BIN  TNDDOS_QEMU  TNDDOS_TOOLKIT  TNDDOS_SDK  TNDDOS_SYSAPP
# ============================================================================

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)

function Step($name, $block) {
    Write-Host ""
    Write-Host "=== $name ===" 
    & $block
}

if (-not $env:TNDDOS_LLVM_BIN) { $env:TNDDOS_LLVM_BIN = "E:\LLVM\bin" }
if (-not $env:TNDDOS_QEMU)     { $env:TNDDOS_QEMU     = "C:\qemu\qemu-system-x86_64.exe" }
if (-not $env:TNDDOS_TOOLKIT)  { $env:TNDDOS_TOOLKIT  = "E:\TNDOS\repos\TNDOS-ToolsKit" }
if (-not $env:TNDDOS_SDK)      { $env:TNDDOS_SDK      = "E:\TNDOS\repos\TNDOS-SDK" }
if (-not $env:TNDDOS_SYSAPP)   { $env:TNDDOS_SYSAPP   = "E:\TNDOS\repos\TNDOS-SysApp" }

Step "build" {
    $all = & "$root\tools\build-run.ps1" -NoRun *>&1
    if ($all -match "EXC:") { $all | Select-Object -Last 8 | ForEach-Object { "  " + $_ }; throw "build failed" }
    $all | Select-Object -Last 3 | ForEach-Object { "  " + $_ }
}

Step "vhd (VMware)" { & "$root\tools\make-vhd.ps1" 2>&1 | Select-Object -Last 4 | ForEach-Object { "  " + $_ } }
Step "vhd (VirtualBox)" { & "$root\tools\make-vbox.ps1" 2>&1 | Select-Object -Last 2 | ForEach-Object { "  " + $_ } }

Step "usb payload" {
    $dst = "$root\dist\usb-esp"
    Remove-Item $dst -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force -Path $dst | Out-Null
    Copy-Item "$root\build\esp\EFI" $dst -Recurse -Force
    $f = Get-ChildItem $dst -Recurse -File
    "  {0} files, {1} KB" -f $f.Count, [Math]::Round(($f | Measure-Object Length -Sum).Sum/1KB)
}

Step "artifacts" {
    Get-ChildItem "$root\build\esp.vhd","$root\build\esp-vbox.vhd" -ErrorAction SilentlyContinue |
        ForEach-Object { "  {0}  {1}  {2}" -f $_.Name, $_.LastWriteTime.ToString("MM-dd HH:mm"), $_.Length }
    Get-ChildItem "$root\dist\*.vhd" -ErrorAction SilentlyContinue |
        ForEach-Object { "  {0}  {1}" -f $_.Name, $_.LastWriteTime.ToString("MM-dd HH:mm") }
}
