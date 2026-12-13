# Copies the Windows build of SampleCloud Chameleon into one folder, the input of the zip and of the
# installer (chameleon.iss): the CLAP, the VST3 bundle, the standalone app and its scanner, and the
# license texts of the code the binaries are built from (THIRD_PARTY_NOTICES.md).
#
#   pwsh packaging/windows/stage.ps1 -BuildDir build -Config Release -OutDir dist/stage

param(
    [string]$BuildDir = 'build',
    [string]$Config = 'Release',
    [Parameter(Mandatory = $true)][string]$OutDir
)
$ErrorActionPreference = 'Stop'
$root = Resolve-Path "$PSScriptRoot/../.."
Push-Location $root
try {
    $name = 'SampleCloud Chameleon'
    $clap = "$BuildDir/plugins/CLAP/$Config/$name.clap"
    $vst3 = "$BuildDir/plugins/VST3/$name.vst3"
    $app = Get-ChildItem -Path "$BuildDir/plugins" -Recurse -Filter "$name.exe" | Select-Object -First 1
    foreach ($f in @($clap, $vst3)) { if (-not (Test-Path $f)) { throw "missing $f (build the plugin first)" } }
    if (-not $app) { throw "missing $name.exe (build SampleCloudChameleon_standalone first)" }
    $scanner = Join-Path $app.DirectoryName 'scc-scan.exe'
    if (-not (Test-Path $scanner)) { throw "missing $scanner" }

    if (Test-Path $OutDir) { Remove-Item -Recurse -Force $OutDir }
    New-Item -ItemType Directory -Force "$OutDir/licenses" | Out-Null
    Copy-Item $clap $OutDir
    Copy-Item -Recurse $vst3 $OutDir
    Copy-Item $app.FullName, $scanner $OutDir
    Copy-Item LICENSE, THIRD_PARTY_NOTICES.md, TRADEMARKS.md $OutDir
    # symbols stay in the build folder (the build writes a .pdb beside each binary, the VST3's in its bundle)
    Get-ChildItem $OutDir -Recurse -Filter *.pdb | Remove-Item -Force

    # Where FetchContent put each dependency: build/_deps, or a local checkout the cache points at.
    $cache = @{}
    Get-Content "$BuildDir/CMakeCache.txt" | ForEach-Object {
        if ($_ -match '^([A-Za-z0-9_-]+):[A-Z]+=(.*)$') { $cache[$Matches[1]] = $Matches[2] }
    }
    function Get-Candidates([string]$dep, [string[]]$extra) {
        $list = @("$BuildDir/_deps/$dep-src")
        $override = $cache["FETCHCONTENT_SOURCE_DIR_$($dep.ToUpper())"]
        if ($override) { $list += $override }
        return $list + $extra
    }
    $deps = [ordered]@{
        'vst3sdk'         = Get-Candidates 'vst3sdk' @()
        'clap-wrapper'    = Get-Candidates 'clap-wrapper' @()
        'clap'            = @("$BuildDir/_deps/clap-wrapper-build/cpm/clap", $cache['CLAP_SDK_ROOT'])
        'imgui'           = Get-Candidates 'imgui' @()
        'samplecloud-cpp' = Get-Candidates 'samplecloud' @()
        'nlohmann-json'   = Get-Candidates 'nlohmann_json' @()
        'miniz'           = Get-Candidates 'miniz' @()
        'cpp-httplib'     = Get-Candidates 'httplib' @()
        'ibm-plex'        = @('resources/fonts')
        'wil'             = @("$BuildDir/cpm/wil", $cache['CPM_PACKAGE_wil_SOURCE_DIR']) # the standalone app's window
    }
    foreach ($d in $deps.GetEnumerator()) {
        $f = $null
        foreach ($dir in $d.Value) {
            if (-not $dir -or -not (Test-Path $dir)) { continue }
            $f = Get-ChildItem -File -Path $dir | Where-Object { $_.Name -match '^(LICEN[CS]E|COPYING|OFL)' } | Select-Object -First 1
            if ($f) { break }
        }
        if (-not $f) { throw "no license file for $($d.Key) in $($d.Value -join ', ')" }
        Copy-Item $f.FullName "$OutDir/licenses/$($d.Key)-$($f.Name)"
    }
    Get-ChildItem -Recurse $OutDir | Select-Object FullName, Length | Format-Table -AutoSize
}
finally {
    Pop-Location
}
