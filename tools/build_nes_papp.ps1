param(
    [string]$ToolchainBin = "",
    [string]$OutputDirectory = "$PSScriptRoot\..\build\nes-papp",
    [ValidateSet("O2", "Os")][string]$Optimization = "O2",
    [switch]$PaletteLut,
    [switch]$Frameskip,
    [switch]$AdaptiveFrameskip,
    [switch]$FrameDiagnostics,
    [switch]$Mmc3Diagnostics,
    [ValidateRange(2, 4)][int]$FrameskipDivisor = 2
)

$ErrorActionPreference = "Stop"
if (-not $ToolchainBin) {
    $found = Get-Command riscv32-esp-elf-gcc.exe -ErrorAction SilentlyContinue
    if (-not $found) { throw "Activate ESP-IDF first (export.ps1) or pass -ToolchainBin" }
    $ToolchainBin = Split-Path $found.Source -Parent
}
$gcc = Join-Path $ToolchainBin "riscv32-esp-elf-gcc.exe"
$objcopy = Join-Path $ToolchainBin "riscv32-esp-elf-objcopy.exe"
$nm = Join-Path $ToolchainBin "riscv32-esp-elf-nm.exe"
$sizeTool = Join-Path $ToolchainBin "riscv32-esp-elf-size.exe"
foreach ($tool in @($gcc, $objcopy, $nm, $sizeTool)) {
    if (-not (Test-Path -LiteralPath $tool)) { throw "Missing tool: $tool" }
}

$project = Split-Path $PSScriptRoot -Parent
$nofrendo = Join-Path $project "nes\vendor\esp32p4-nesemu\main\nofrendo"
$mmc3ExperimentalFiles = @(
    (Join-Path $nofrendo "mappers\map004.c"),
    (Join-Path $nofrendo "nes\nes_ppu.c")
)
$mmc3ExperimentalMarkers = Select-String -Path $mmc3ExperimentalFiles `
    -Pattern 'nes_mmc3_irq\.h|nes_mmc3_ppu_bus_event|ppu_mmc3_scanline_bus'
if ($mmc3ExperimentalMarkers) {
    throw "Refusing to build: experimental synthetic MMC3 A12 hooks are present in the Nofrendo source."
}
if ($Mmc3Diagnostics) {
    throw "MMC3 diagnostic PAPP builds are disabled on the restored scanline/MMC3 baseline."
}

$out = [System.IO.Path]::GetFullPath($OutputDirectory)
if (Test-Path -LiteralPath $out) { throw "Output already exists; choose a new directory: $out" }
New-Item -ItemType Directory -Force -Path $out | Out-Null
@{toolchain=$ToolchainBin;
  renderer='sharp_fused_nearest';
  options=$PSBoundParameters} | ConvertTo-Json -Depth 4 | Set-Content (Join-Path $out 'invocation.json') -Encoding UTF8
$abi = Join-Path $project "papp\include"
$appSources = @(
    (Join-Path $project "nes\nes_papp_adapter.c"),
    (Join-Path $project "nes\ines_parser.c"),
    (Join-Path $project "nes\nofrendo_gui_adapter.c"),
    (Join-Path $project "nes\nofrendo_mapper_list.c")
)
$coreSources = @(
    (Join-Path $nofrendo "cpu\nes6502.c"),
    (Join-Path $nofrendo "nes\nes.c"),
    (Join-Path $nofrendo "nes\nes_ppu.c"),
    (Join-Path $nofrendo "nes\nes_mmc.c"),
    (Join-Path $nofrendo "nes\nes_rom.c"),
    (Join-Path $nofrendo "nes\nesstate.c"),
    (Join-Path $nofrendo "libsnss\libsnss.c"),
    (Join-Path $nofrendo "nes\nes_pal.c"),
    (Join-Path $nofrendo "nes\nesinput.c"),
    (Join-Path $nofrendo "bitmap.c"),
    (Join-Path $nofrendo "vid_drv.c"),
    (Join-Path $nofrendo "sndhrdw\nes_apu.c"),
    (Join-Path $nofrendo "mappers\map000.c"),
    (Join-Path $nofrendo "mappers\map001.c"),
    (Join-Path $nofrendo "mappers\map002.c"),
    (Join-Path $nofrendo "mappers\map003.c"),
    (Join-Path $nofrendo "mappers\map004.c"),
    (Join-Path $nofrendo "mappers\map227.c")
)
$includeDirs = @($nofrendo, $abi, (Join-Path $project "nes")) + @(
    (Join-Path $nofrendo "cpu"),
    (Join-Path $nofrendo "libsnss"),
    (Join-Path $nofrendo "nes"),
    (Join-Path $nofrendo "sndhrdw")
)
$arch = @("-march=rv32imafc_zicsr_zifencei", "-mabi=ilp32f", "-mcmodel=medany")
$common = @("-$Optimization", "-ffunction-sections", "-fdata-sections", "-fno-common",
            "-fno-builtin", "-DPAPP_APP_SIDE=1",
            "-DNES_PAPP_RENDER_FUSED=1")
if ($PaletteLut) { $common += "-DNES_PAPP_PALETTE_LUT=1" }
if ($FrameDiagnostics) { $common += "-DNES_PAPP_ENABLE_FRAME_DIAGNOSTICS=1" }
if ($Mmc3Diagnostics) { $common += "-DNES_PAPP_ENABLE_MMC3_DIAGNOSTICS=1" }
$includeArgs = @()
foreach ($directory in $includeDirs) { $includeArgs += @("-I", $directory) }
$objects = @()
$compileCommands = @()

foreach ($source in $appSources) {
    $object = Join-Path $out (([IO.Path]::GetFileNameWithoutExtension($source)) + ".o")
    $compileCommands += (@($gcc) + $arch + $common + $includeArgs + @('-c',$source,'-o',$object)) -join ' '
    & $gcc @arch @common @includeArgs -c $source -o $object
    if ($LASTEXITCODE -ne 0) { throw "PAPP adapter compile failed: $source" }
    $objects += $object
}

foreach ($source in $coreSources) {
    $name = [IO.Path]::GetFileNameWithoutExtension($source)
    $object = Join-Path $out ("core_" + $name + ".o")
    $coreFlags = @("-DNOFRENDO_PAPP_FRAME_PACING=1", "-DPAPP_ROM_READ_ONLY=1",
                   "-Dmalloc=papp_nof_malloc", "-Dfree=papp_nof_free",
                   "-Drand=papp_nof_rand",
                   "-Wno-int-conversion", "-Wno-pointer-to-int-cast")
    if ($Frameskip) {
        $coreFlags += "-DNOFRENDO_PAPP_FRAMESKIP_DIVISOR=$FrameskipDivisor"
    }
    if ($AdaptiveFrameskip) {
        $coreFlags += "-DNOFRENDO_PAPP_ADAPTIVE_FRAMESKIP=1"
    }
    $compileCommands += (@($gcc) + $arch + $common + $coreFlags + $includeArgs + @('-c',$source,'-o',$object)) -join ' '
    & $gcc @arch @common @coreFlags @includeArgs -c $source -o $object
    if ($LASTEXITCODE -ne 0) { throw "Nofrendo core compile failed: $source" }
    $objects += $object
}

$compileCommands | Set-Content (Join-Path $out 'compile-commands.txt') -Encoding UTF8
$linker = Join-Path $project "papp\papp.ld"
$elf = Join-Path $out "nes.elf"
$bin = Join-Path $out "nes.bin"
$papp = Join-Path $out "nes.papp"
# a PAPP is one loadable segment by design, so the linker's RWX note is expected
& $gcc @arch -nostartfiles -nodefaultlibs -nostdlib "-T$linker" `
    "-Wl,--gc-sections" "-Wl,--no-relax" "-Wl,--no-undefined" "-Wl,--no-warn-rwx-segments" `
    "-Wl,-Map=$out\nes.map" -o $elf @objects -lc -lm -lgcc
if ($LASTEXITCODE -ne 0) { throw "NES PAPP link failed" }

$undefined = & $nm -u $elf
if ($undefined) { throw "Unresolved symbols remain:`n$($undefined -join "`n")" }
& $objcopy -O binary $elf $bin
if ($LASTEXITCODE -ne 0) { throw "NES flat binary conversion failed" }

$symbols = & $nm -n $elf
function Get-Symbol([string]$name) {
    foreach ($line in $symbols) {
        if ($line -match "^([0-9a-fA-F]+)\s+\S\s+$([regex]::Escape($name))$") {
            return [Convert]::ToUInt64($Matches[1], 16)
        }
    }
    throw "Missing linker symbol $name"
}
$base = [UInt64]0x4A000000
$textEnd = Get-Symbol "_text_end"
$dataStart = Get-Symbol "_data_start"
$dataEnd = Get-Symbol "_data_end"
$bssStart = Get-Symbol "_bss_start"
$bssEnd = Get-Symbol "_bss_end"
$entry = Get-Symbol "app_entry"
$textSize = [int]($dataStart - $base)
$dataSize = [int]($dataEnd - $dataStart)
$bssSize = [int]($bssEnd - $bssStart)
$entryOffset = [int]($entry - $base)
if ($textEnd -gt $dataStart) { throw "Invalid linker section order" }
$expectedPayload = $textSize + $dataSize
$payloadBytes = [IO.File]::ReadAllBytes($bin)
if ($payloadBytes.Length -gt $expectedPayload) { throw "Flat image exceeds linker segment bounds" }
if ($payloadBytes.Length -lt $expectedPayload) {
    $padded = [Array]::CreateInstance([byte], $expectedPayload)
    [Array]::Copy($payloadBytes, $padded, $payloadBytes.Length)
    [IO.File]::WriteAllBytes($bin, $padded)
}

python (Join-Path $PSScriptRoot "papp_pack.py") pack $bin $papp `
    --text-size $textSize --data-size $dataSize --bss-size $bssSize `
    --entry-offset $entryOffset
if ($LASTEXITCODE -ne 0) { throw "PAPP pack/verifier failed" }
& $sizeTool $elf
Write-Host "Nofrendo core objects: $($coreSources.Count) (CPU, PPU, APU, mappers 0/1/2/3/4/227)."
Write-Host "Profile: optimization=$Optimization renderer=sharp_fused_nearest palette_lut=$PaletteLut frameskip=$(if ($Frameskip) { $FrameskipDivisor } else { 0 }) adaptive_frameskip=$AdaptiveFrameskip audio=native_pcm_dma_zero_fill_on_underrun frame_diagnostics=$FrameDiagnostics region=ROM-header-auto."
Write-Host "NES PAPP: $papp"
Write-Host "No ROM is embedded. No device, flash, SD, or NVS access performed."
