param(
    [Parameter(Mandatory=$true)][string]$RemixCore,
    [Parameter(Mandatory=$true)][string]$CompareExe,
    [Parameter(Mandatory=$true)][string]$OutputDirectory
)
$ErrorActionPreference='Stop'
$core=(Resolve-Path -LiteralPath $RemixCore).Path
$compare=(Resolve-Path -LiteralPath $CompareExe).Path
$out=(New-Item -ItemType Directory -Force $OutputDirectory).FullName
$dotnet=(Get-Command dotnet.exe).Source
$base=Split-Path $dotnet
$sdk=(Get-ChildItem "$base/sdk" -Directory | Sort-Object {[version]$_.Name} -Descending | Select-Object -First 1)
$runtime=(Get-ChildItem "$base/shared/Microsoft.NETCore.App/8.*" -Directory |
    Sort-Object {[version]$_.Name} -Descending | Select-Object -First 1)
$refs=Get-ChildItem -Path "$($runtime.FullName)/*.dll" | ForEach-Object {
    try { [void][Reflection.AssemblyName]::GetAssemblyName($_.FullName); "-r:$($_.FullName)" } catch {}
}
Copy-Item -LiteralPath $core -Destination $out -Force
@{runtimeOptions=@{tfm='net8.0';framework=@{name='Microsoft.NETCore.App';version=$runtime.Name}}} |
    ConvertTo-Json -Depth 4 | Set-Content "$out/TransferReference.runtimeconfig.json" -Encoding utf8
& $dotnet "$($sdk.FullName)/Roslyn/bincore/csc.dll" -nologo -nostdlib -target:exe "-out:$out/TransferReference.dll" @refs "-r:$core" "$PSScriptRoot/TransferReference.cs"
if ($LASTEXITCODE) {exit $LASTEXITCODE}
& $dotnet "$out/TransferReference.dll" $out
if ($LASTEXITCODE) {exit $LASTEXITCODE}
Get-FileHash -Algorithm SHA256 -LiteralPath $core,"$out/xy.bin" | ForEach-Object {"$($_.Hash) $($_.Path)"}
& $compare $out
exit $LASTEXITCODE
