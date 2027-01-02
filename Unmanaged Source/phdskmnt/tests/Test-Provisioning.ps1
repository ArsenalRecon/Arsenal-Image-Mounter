# Run in an x64 Visual Studio developer PowerShell with the matching SDK and WDK.
param([string]$KitVersion = '10.0.22621.0')
$ErrorActionPreference = 'Stop'
$driver = Split-Path $PSScriptRoot
$kit = "${env:ProgramFiles(x86)}\Windows Kits\10\Include\$KitVersion"
$out = New-Item -ItemType Directory -Force "$env:TEMP\phdskmnt-tests"

# Compile the real response handlers without linking unrelated kernel entry points.
$source = Get-Content -LiteralPath "$driver\scsi.cpp" -Raw
$handlers = foreach ($name in 'ScsiOpVPDDiskUnit', 'ScsiOpReadCapacity') {
    $match = [regex]::Match($source, "(?ms)^VOID\r?\n$name\(.*?^}")
    if (!$match.Success) { throw "Cannot find $name in scsi.cpp" }
    $match.Value
}
$handlers | Set-Content -LiteralPath "$out\provisioning-under-test.inc" -Encoding ASCII

foreach ($port in 'STORPORT','SCSIPORT') {
    cl /nologo /W4 /WX /O2 "/FI$kit\shared\warning.h" `
        /D_AMD64_ /D_NT_TARGET_VERSION=0xA00 /DNTDDI_VERSION=0x0A000000 /D_MSC_PLATFORM_TOOLSET=143 `
        "/external:I$kit\shared" "/external:I$kit\km" /external:W3 "/I$kit\km\crt" `
        "/I$driver\inc" "/I$out" "/DUSE_$port=1" "$PSScriptRoot\provisioning.cpp" `
        "/Fo$out\provisioning-$port.obj" "/Fe:$out\provisioning-$port.exe"
    if ($LASTEXITCODE) { throw "Compilation failed for $port" }
    & "$out\provisioning-$port.exe"
    if ($LASTEXITCODE) { throw "Provisioning test failed for $port" }
}
