param([string]$VivadoBin='C:\AMDDesignTools\2026.2\Vivado\bin',[string]$OutDir="$PSScriptRoot/../../../build/decim/xsim")
$ErrorActionPreference='Stop'
$rtl=(Resolve-Path "$PSScriptRoot/../rtl").Path
Push-Location (New-Item -ItemType Directory -Force $OutDir).FullName
try {
    & "$VivadoBin/xvlog.bat" -sv -i $rtl "$rtl/bx71_halfband.v" "$PSScriptRoot/tb_precision.sv"
    if ($LASTEXITCODE) {throw 'compile failed'}
    & "$VivadoBin/xelab.bat" tb_precision -s precision_test
    if ($LASTEXITCODE) {throw 'elaboration failed'}
    & "$VivadoBin/xsim.bat" precision_test -runall -log result.log
    if ($LASTEXITCODE -or !(Select-String -LiteralPath result.log -SimpleMatch PRECISION_DECIM_PASS -Quiet) -or
        (Select-String -LiteralPath result.log -Pattern '^(Fatal|Error|ERROR):' -Quiet)) {throw 'precision simulation failed'}
} finally {Pop-Location}
