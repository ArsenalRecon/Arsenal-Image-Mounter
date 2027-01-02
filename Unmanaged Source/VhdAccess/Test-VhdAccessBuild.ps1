#requires -Version 5.1
# Inspect a local, unsigned MSVC build without loading the driver.
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidateSet('x64', 'ARM64')]
    [string] $Platform,

    [string] $OutputDirectory = (Join-Path $PSScriptRoot "build\$Platform\Release")
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$sys = (Get-Item -LiteralPath (Join-Path $OutputDirectory 'VhdAccess.sys')).FullName
$pdb = (Get-Item -LiteralPath (Join-Path $OutputDirectory 'VhdAccess.pdb')).FullName
$map = Get-Content -LiteralPath (Join-Path $OutputDirectory 'VhdAccess.map') -Raw
$image = [IO.File]::ReadAllBytes($sys)

function Read-U16([int] $Offset) { [BitConverter]::ToUInt16($image, $Offset) }
function Read-U32([int] $Offset) { [BitConverter]::ToUInt32($image, $Offset) }
function Read-U64([int] $Offset) { [BitConverter]::ToUInt64($image, $Offset) }

# Resolve an RVA against the raw data of the PE sections, without mapping the image.
function Get-FileOffset([long] $Rva, [int] $Length = 1) {
    for ($i = 0; $i -lt $sectionCount; ++$i) {
        $section = $sections + 40 * $i
        $delta = $Rva - (Read-U32 ($section + 12))
        if ($delta -ge 0 -and $delta + $Length -le (Read-U32 ($section + 16))) {
            $offset = (Read-U32 ($section + 20)) + $delta
            if ($offset + $Length -le $image.Length) { return [int] $offset }
        }
    }
    throw "RVA $Rva is outside the file-backed sections"
}

function Read-ImageString([long] $Rva) {
    $offset = Get-FileOffset $Rva
    $end = [Array]::IndexOf($image, [byte] 0, $offset)
    if ($end -le $offset) { throw "Invalid import name at RVA $Rva" }
    [Text.Encoding]::ASCII.GetString($image, $offset, $end - $offset)
}

function Get-MapAddress([string] $Symbol) {
    # LINK's public symbol table contains segment:offset, name, then RVA+Base.
    if ($map -notmatch "(?m)^\s*[0-9a-f]+:[0-9a-f]+\s+$Symbol\s+([0-9a-f]+)\s") {
        throw "Missing $Symbol in linker map"
    }
    [Convert]::ToUInt64($Matches[1], 16)
}

$pe = Read-U32 0x3c
$opt = $pe + 24
$machine = @{ x64 = 0x8664; ARM64 = 0xaa64 }[$Platform]
if ((Read-U16 0) -ne 0x5a4d -or (Read-U32 $pe) -ne 0x4550 -or
    (Read-U16 ($pe + 4)) -ne $machine -or (Read-U16 $opt) -ne 0x20b -or
    (Read-U16 ($pe + 20)) -lt 240 -or (Read-U32 ($opt + 108)) -ne 16) {
    throw "Expected a $Platform PE32+ image"
}
$sectionCount = Read-U16 ($pe + 6)
$sections = $opt + (Read-U16 ($pe + 20))
# Require EXECUTABLE_IMAGE, reject DLL, UP_SYSTEM_ONLY and WDM_DRIVER.
if (((Read-U16 ($pe + 22)) -band 0x6002) -ne 2 -or
    ((Read-U16 ($opt + 70)) -band 0x2000) -or
    (Read-U16 ($opt + 68)) -ne 1 -or (Read-U32 ($opt + 48)) -ne 10) {
    throw 'Expected a multiprocessor, non-WDM native driver with subsystem version 10.00'
}
$directories = $opt + 112
foreach ($index in 0, 4, 9, 11, 13, 14) {
    if (Read-U64 ($directories + 8 * $index)) {
        throw "Unexpected PE data directory $index in unsigned driver"
    }
}

$base = Read-U64 ($opt + 24)
$entry = Read-U32 ($opt + 16)
if (!$entry -or $base + $entry -ne (Get-MapAddress 'GsDriverEntry')) {
    throw 'Entry point differs from GsDriverEntry'
}
$null = Get-FileOffset $entry
$loadConfig = $directories + 8 * 10
$load = Get-FileOffset (Read-U32 $loadConfig) 96
$cookie = Read-U64 ($load + 88)
if ((Read-U32 ($loadConfig + 4)) -lt 96 -or (Read-U32 $load) -lt 96 -or
    $cookie -le $base -or $cookie -ne (Get-MapAddress '__security_cookie')) {
    throw 'Missing or inconsistent /GS security cookie'
}
$null = Get-FileOffset ($cookie - $base) 8

# Check the ordinary build's provider list and known downlevel exclusions.
$excluded = @('ExAllocatePool2', 'ExAllocatePool3', 'MmGetPhysicalMemoryRangesEx2')
if ($Platform -eq 'x64') { $excluded += 'KeInitializeSpinLock' }
$importRva = Read-U32 ($directories + 8)
$importSize = Read-U32 ($directories + 12)
$providers = @()
for ($i = 0; ; $i += 20) {
    if ($i + 20 -gt $importSize) { throw 'Missing or unterminated import table' }
    $descriptor = Get-FileOffset ($importRva + $i) 20
    $lookup = Read-U32 $descriptor
    $name = Read-U32 ($descriptor + 12)
    if (!$lookup -and !$name) { break }
    $provider = Read-ImageString $name
    if ($provider -notin 'ntoskrnl.exe', 'hal.dll' -or $provider -in $providers) {
        throw "Unexpected import provider $provider"
    }
    $providers += $provider
    for ($j = 0; ; $j += 8) {
        $thunk = Read-U64 (Get-FileOffset ($lookup + $j) 8)
        if (!$thunk) { break }
        if ($thunk -gt [uint32]::MaxValue) { throw "Ordinal import from $provider" }
        $symbol = Read-ImageString ($thunk + 2)
        if ($symbol -in $excluded) { throw "Unexpected $Platform import $provider!$symbol" }
    }
}
if ('ntoskrnl.exe' -notin $providers) { throw 'Missing kernel imports' }

$header = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'src\kernel\vhdaccess_version.h') -Raw
$expected = foreach ($part in 'MAJOR', 'MINOR', 'PATCH', 'BUILD') {
    if ($header -notmatch "(?m)^#define\s+VHDACCESS_VERSION_$part\s+(\d+)\s*$") {
        throw "Missing version component $part"
    }
    $Matches[1]
}
$version = [Diagnostics.FileVersionInfo]::GetVersionInfo($sys)
if ($version.OriginalFilename -cne 'VhdAccess.sys' -or
    $version.FileVersion -ne ($expected -join '.') -or $version.ProductVersion -ne ($expected -join '.')) {
    throw 'Driver version resource differs from vhdaccess_version.h or original filename'
}

if (-not ('VhdAccess.BuildInfo' -as [type])) {
    Add-Type -Namespace VhdAccess -Name BuildInfo -MemberDefinition @'
[StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
public struct IndexInfo {
    public uint SizeOfStruct;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 261)] public string File;
    public int Stripped;
    public uint TimeStamp, ImageSize;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 261)] public string DbgFile;
    [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 261)] public string PdbFile;
    public Guid Guid;
    public uint Signature, Age;
}

[DllImport("dbghelp.dll", CharSet = CharSet.Unicode, ExactSpelling = true, SetLastError = true)]
private static extern bool SymSrvGetFileIndexInfoW(string file, ref IndexInfo info, uint flags);

public static IndexInfo ReadIndex(string file) {
    var info = new IndexInfo();
    info.SizeOfStruct = (uint)Marshal.SizeOf(typeof(IndexInfo));
    if (!SymSrvGetFileIndexInfoW(file, ref info, 0))
        throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
    return info;
}

[DllImport("imagehlp.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
public static extern uint MapFileAndCheckSumW(string file, out uint stored, out uint calculated);
'@
}

[uint32] $stored = 0
[uint32] $calculated = 0
$result = [VhdAccess.BuildInfo]::MapFileAndCheckSumW($sys, [ref] $stored, [ref] $calculated)
if ($result -ne 0 -or !$stored -or $stored -ne $calculated) { throw "Driver checksum check failed ($result)" }

$codeView = [VhdAccess.BuildInfo]::ReadIndex($sys)
$symbols = [VhdAccess.BuildInfo]::ReadIndex($pdb)
if ($codeView.Guid -eq [guid]::Empty -or $codeView.Guid -ne $symbols.Guid -or $codeView.Age -ne $symbols.Age) {
    throw 'SYS and PDB GUID or age mismatch'
}
[pscustomobject] @{
    Platform = $Platform
    Driver = $sys
    Version = $version.FileVersion
    SHA256 = (Get-FileHash -LiteralPath $sys -Algorithm SHA256).Hash
    PdbGuid = $symbols.Guid
    PdbAge = $symbols.Age
    Imports = $providers -join ', '
}
