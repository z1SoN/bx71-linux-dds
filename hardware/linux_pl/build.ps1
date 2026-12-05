param(
    [string]$VivadoBin='C:\AMDDesignTools\2026.2\Vivado\bin',
    [string]$Output="$PSScriptRoot/../../build/v5-release"
)
# 独立重建采集版。禁止把上次的时序报告或镜像混入本次交付。
$ErrorActionPreference='Stop'
if (Test-Path -LiteralPath $Output) { throw "Choose a new build directory: $Output" }
$base=(New-Item -ItemType Directory -Path $Output).FullName
$pl=Join-Path $base 'pl'
Push-Location $base
try {
    & "$VivadoBin/vivado.bat" -mode batch -source "$PSScriptRoot/build_bx71_linux.tcl" -tclargs loopback $pl
    if ($LASTEXITCODE) { throw 'Capture-only PL build failed' }
    if ((Select-String -Quiet -Pattern 'VIOLATED' -LiteralPath "$pl/bus_skew.rpt") -or
        !(Select-String -Quiet -Pattern 'nets with routing errors.*: +0 :' -LiteralPath "$pl/route.rpt") -or
        (Select-String -Quiet -Pattern 'xfft|fft_wide|axi_dma_fft' -LiteralPath "$pl/modules.rpt") -or
        !(Select-String -Quiet -SimpleMatch 'axi_dma_awg' -LiteralPath "$pl/modules.rpt")) {
        throw 'Unexpected PL modules, routing or bus skew'
    }
    & "$PSScriptRoot/make_image.ps1" -VivadoBin $VivadoBin -Build $pl
} finally { Pop-Location }
