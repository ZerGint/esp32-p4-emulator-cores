# Builds one emulator application. Run in a PowerShell with ESP-IDF v6.0.2 activated (export.ps1).
param(
    [Parameter(Mandatory = $true)][ValidateSet('gba', 'gbc', 'md', 'snes')][string]$App,
    [string]$OutputDirectory
)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$folder = @{ gba = 'gba'; gbc = 'gbc'; md = 'md-noncommercial'; snes = 'snes-noncommercial' }[$App]
$image = @{ gba = 'gba_ota.bin'; gbc = 'gbc_ota.bin'; md = 'md_ota3.bin'; snes = 'snes_ota.bin' }[$App]
$project = Join-Path $root $folder
if (-not $OutputDirectory) { $OutputDirectory = Join-Path $root "build\$App" }
$output = [IO.Path]::GetFullPath($OutputDirectory)

if (-not $env:IDF_PATH) { throw 'Activate ESP-IDF first (run its export.ps1)' }
$header = Join-Path $env:IDF_PATH 'components\esp_lcd\dsi\include\esp_lcd_mipi_dsi.h'
if (-not (Select-String -LiteralPath $header -Pattern 'on_fb_switch_done' -Quiet)) {
    throw "ESP-IDF lacks the display patch: git -C `$env:IDF_PATH apply $root\patches\idf-6.0.2-fb-switch.patch"
}
$gcc = Get-Command riscv32-esp-elf-gcc.exe -ErrorAction SilentlyContinue
if (-not $gcc) { throw 'The RISC-V toolchain of ESP-IDF is not in PATH' }
# C++ headers of the picolibc multilib used by the P4
$toolchain = Split-Path (Split-Path $gcc.Source -Parent) -Parent
$multilib = Get-ChildItem -Path (Join-Path $toolchain 'picolibc\riscv32-esp-elf\include\c++') -Directory | Select-Object -First 1
if ($multilib) {
    $inc = Join-Path $multilib.FullName 'riscv32-esp-elf\rv32imafc_zicsr_zifencei_zaamo_zalrsc\ilp32f'
    $env:EXTRA_CXXFLAGS = "-isystem $($inc.Replace('\','/'))"
}
$env:ESP_IDF_VERSION = '6.0'    # esp_wifi_remote selects its Kconfig by major.minor

New-Item -ItemType Directory -Force -Path $output | Out-Null
$sdkconfig = Join-Path $output 'sdkconfig'
Copy-Item -LiteralPath (Join-Path $project 'sdkconfig.release') -Destination $sdkconfig -Force
$build = Join-Path $output 'build'
$ErrorActionPreference = 'Continue'      # idf.py writes notes to stderr during a good build
& python (Join-Path $env:IDF_PATH 'tools\idf.py') -C $project -B $build -D "SDKCONFIG=$sdkconfig" build
$code = $LASTEXITCODE
$ErrorActionPreference = 'Stop'
if ($code -ne 0) { throw "Build of $App failed" }
$bin = Join-Path $build $image
$size = (Get-Item -LiteralPath $bin).Length
if ($size -gt 0x200000) { throw "The application is $size bytes; its OTA partition holds 2 MB" }
Write-Host "OK: $bin ($size bytes)"
