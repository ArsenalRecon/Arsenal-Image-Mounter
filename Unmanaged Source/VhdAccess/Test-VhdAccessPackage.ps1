#requires -Version 5.1
# Check the staged or freshly extracted AIM package without installing drivers.
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string] $PackageRoot
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# Updating an existing archive can retain files no longer copied by bld.cmd.
foreach ($file in Get-ChildItem -LiteralPath (Join-Path $PackageRoot 'Win7') -File -Recurse -Force) {
    if ($file.Name -in 'VhdAccess.sys', 'VhdAccess.pdb') {
        throw "Unexpected Windows 7 payload: $($file.FullName)"
    }
}

foreach ($platform in 'Win7', 'Win8', 'Win8.1') {
    $root = Join-Path $PackageRoot $platform
    $inf = Join-Path $root 'phdskmnt.inf'
    # Keep repeated directives such as AddService. Only the AIM INF syntax is needed.
    $sections = @{}
    $section = ''
    foreach ($line in Get-Content -LiteralPath $inf) {
        $entry = ($line -split ';', 2)[0] -replace '\s', ''
        if (!$entry) { continue }
        if ($entry -match '^\[(.+)\]$') {
            $section = $Matches[1]
            $sections[$section] = @()
            continue
        }
        if ($platform -eq 'Win7' -and $entry -match 'VhdAccess') {
            throw "Unexpected Windows 7 directive in ${inf}: $entry"
        }
        $sections[$section] += $entry
    }

    $models = $sections['ARSENALRECON.NTamd64']
    if (!$models -or $models[0] -notmatch '=([^,]+),ROOT\\PhDskMnt$') {
        throw "Missing x64 AIM model in $inf"
    }
    $install = $Matches[1]
    $copy = $sections[$install] -match '^CopyFiles='
    if (!$copy) { throw "Missing x64 CopyFiles in $inf" }
    $lists = $copy[0] -split '[=,]'

    $files = @{
        PhysicalDiskMounterSysFiles = @('phdskmnt.sys', 'aimwrfltr.sys', 'awealloc.sys', 'deviodrv.sys')
        SvcFiles = @('deviosvc.exe')
    }
    if ($platform -ne 'Win7') {
        $files['VhdAccessSysFiles'] = @('VhdAccess.sys')
    }
    foreach ($list in $files.Keys) {
        $dir = if ($list -eq 'SvcFiles') { '11' } else { '12' }
        if ($lists -notcontains $list -or $sections['DestinationDirs'] -notcontains "$list=$dir") {
            throw "Missing x64 copy list or destination for $list in $inf"
        }
        foreach ($file in $files[$list]) {
            if ($sections[$list] -notcontains $file -or
                $sections['SourceDisksFiles.amd64'] -notcontains "$file=1,x64" -or
                !(Test-Path -LiteralPath (Join-Path $root "x64\$file") -PathType Leaf)) {
                throw "Missing x64 file or copy directive for $file in $root"
            }
            $name = [IO.Path]::GetFileNameWithoutExtension($file)
            $service = $sections["$install.Services"] -match "^AddService=$name,"
            if (!$service -or $service.Count -ne 1 -or
                $sections[($service[0] -split ',')[2]] -notcontains "ServiceBinary=%$dir%\$file") {
                throw "Missing or incorrect x64 service for $name in $inf"
            }
        }
    }
    Write-Output "Verified $platform x64 package layout in $root"
}
