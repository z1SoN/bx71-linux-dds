param(
    [Parameter(Mandatory=$true)][string]$Build,
    [string]$VivadoBin='C:\AMDDesignTools\2026.2\Vivado\bin'
)
# FPGA Manager 要求按 32 位字交换字节顺序。只读取已通过时序门禁的 BX71 数字回环构建。
$ErrorActionPreference='Stop'
$dir=(Resolve-Path -LiteralPath $Build).Path
foreach($name in 'timing_summary.rpt','utilization.rpt','bx71_linux.bit'){
    if(!(Test-Path -LiteralPath (Join-Path $dir $name) -PathType Leaf)){throw "Missing $name"}
}
if(!(Select-String -LiteralPath (Join-Path $dir 'timing_summary.rpt') -SimpleMatch 'All user specified timing constraints are met.' -Quiet)){
    throw 'The routed timing report did not pass'
}
Push-Location $dir
try {
    if(Test-Path -LiteralPath 'bx71_linux.bit.bin'){throw 'Output already exists'}
    'all: { bx71_linux.bit }'|Set-Content -LiteralPath bx71_manager.bif -Encoding ascii
    & "$VivadoBin\bootgen.bat" -arch zynq -image bx71_manager.bif -process_bitstream bin
    if($LASTEXITCODE -or !(Test-Path -LiteralPath 'bx71_linux.bit.bin')){throw 'Bootgen failed'}
    Get-FileHash -Algorithm SHA256 bx71_linux.bit,bx71_linux.bit.bin
}finally{Pop-Location}
