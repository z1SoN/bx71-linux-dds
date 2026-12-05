param([string]$VivadoBin='C:\AMDDesignTools\2026.2\Vivado\bin',
      [string]$OutDir="$PSScriptRoot/../../../build/fabric-io-xsim")
$ErrorActionPreference='Stop'
$rtl=(Resolve-Path "$PSScriptRoot/../rtl").Path
$sim=New-Item -ItemType Directory -Force $OutDir
Push-Location $sim.FullName
try {
    & "$VivadoBin\xvlog.bat" -sv -i $rtl "$rtl/bx71_integrator.v" "$rtl/bx71_tone_windows.v" `
        "$rtl/bx71_tone_plan.v" "$rtl/bx71_halfband.v" "$rtl/bx71_fabric_io.v" "$rtl/bx71_parallel_codec.v" "$PSScriptRoot/tb_fabric_io.sv"
    if ($LASTEXITCODE) { throw 'stream compile failed' }
    & "$VivadoBin\xelab.bat" tb_fabric_io -s converter_test
    if ($LASTEXITCODE) { throw 'stream elaboration failed' }
    & "$VivadoBin\xsim.bat" converter_test -runall -log result.log
    if ($LASTEXITCODE -or !(Select-String -LiteralPath result.log -SimpleMatch CONVERTER_PASS -Quiet)) {
        throw 'stream verification failed'
    }
} finally {
    Pop-Location
}
