param(
    [string]$VivadoBin='C:\AMDDesignTools\2026.2\Vivado\bin',
    [string]$OutDir="$PSScriptRoot/../../../build/fabric-xsim",
    [switch]$MaxDiv
)
$ErrorActionPreference='Stop'
$rtl=(Resolve-Path "$PSScriptRoot/../rtl").Path
$sim=New-Item -ItemType Directory -Force $OutDir
Push-Location $sim.FullName
try {
    # 各测量顶层共享同一次编译。先验收整机记录，再验收滤波和积分的数值边界。
    & "$VivadoBin\xvlog.bat" -sv -i $rtl "$rtl/bx71_fabric.v" "$rtl/bx71_integrator.v" "$rtl/bx71_pl_ctrl.v" `
        "$rtl/bx71_tone_windows.v" "$rtl/bx71_tone_plan.v" "$rtl/bx71_halfband.v" `
        "$PSScriptRoot/tb_tone_plan.sv" "$PSScriptRoot/tb_halfband.sv" `
        "$PSScriptRoot/tb_fabric.sv" "$PSScriptRoot/tb_monitor_pair.sv" "$PSScriptRoot/tb_integrator.sv"
    if ($LASTEXITCODE) { throw 'fabric compile failed' }
    $cases = [ordered]@{tb_fabric='FABRIC_PASS'; tb_monitor_pair='MONITOR_PAIR_PASS'; tb_integrator='INTEGRATOR_PASS'; tb_tone_plan='TONE_PLAN_PASS'; tb_halfband='HALFBAND_PASS'}
    $failed = @()
    foreach ($top in $cases.Keys) {
        $log = if ($top -eq 'tb_fabric') { 'result.log' } else { "$top.log" }
        $options = @()
        if ($MaxDiv -and $top -eq 'tb_monitor_pair') { $options = @('-testplusarg','max_div') }
        & "$VivadoBin\xelab.bat" $top -s "${top}_test"
        if ($LASTEXITCODE) { $failed += $top; continue }
        & "$VivadoBin\xsim.bat" "${top}_test" -runall -log $log @options
        if ($LASTEXITCODE -or !(Select-String -LiteralPath $log -SimpleMatch $cases[$top] -Quiet) -or
            (Select-String -LiteralPath $log -Pattern '^(Fatal|Error|ERROR):' -Quiet)) { $failed += $top }
    }
    if ($failed.Count) { throw "Failed: $($failed -join ', ')" }
} finally {
    Pop-Location
}

