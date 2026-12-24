param(
    [Parameter(Mandatory)][string]$Work,
    [string]$Python = "$env:LOCALAPPDATA\Programs\Python\Python312\python.exe",
    [switch]$SkipSync
)

# Builds the patched Windows x64 CEF (Kodi media bridge + video holes) whose
# directory build.ps1 then consumes as -CefRoot. One-time cost: a full
# Chromium/CEF sync (~100 GB) and a libcef build (hours).
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$workPath = (New-Item -ItemType Directory -Force $Work).FullName
if ($workPath -match '[\s!%&()]') {
    throw 'Use a short work directory without spaces or shell metacharacters.'
}
$download = Join-Path $workPath 'chromium_git'
$src = Join-Path $download 'chromium/src'
$out = Join-Path $src 'out/Release_GN_x64'
$distrib = Join-Path $src 'cef/binary_distrib_win'
$cefRevision = '8c29be240971eebee960ac92114d3ecccb5780ff'

function Invoke-Step {
    param([string]$Program, [string[]]$Arguments, [string]$Dir = $PWD.Path)
    $command = Get-Command $Program -ErrorAction Stop
    Push-Location $Dir
    try {
        # Windows PowerShell 5 turns redirected native stderr into error
        # records even on success; rely on the native exit code instead.
        $ErrorActionPreference = 'Continue'
        & $command @Arguments
        if ($LASTEXITCODE -ne 0) {
            throw "$Program exited with code $LASTEXITCODE."
        }
    } finally {
        Pop-Location
        $ErrorActionPreference = 'Stop'
    }
}

$env:DEPOT_TOOLS_WIN_TOOLCHAIN = '0'
if (!$env:vs2026_install) {
    throw 'Set vs2026_install to the Visual Studio 2026 installation directory (e.g. C:\Program Files\Microsoft Visual Studio\18\Community).'
}

if (!$SkipSync) {
    $automate = Join-Path $workPath 'automate-git.py'
    if (!(Test-Path $automate)) {
        Invoke-Step curl.exe @('-fLsS', '--retry', '3',
            "https://raw.githubusercontent.com/chromiumembedded/cef/$cefRevision/tools/automate/automate-git.py",
            '-o', $automate)
    }
    Invoke-Step $Python @($automate,
        "--download-dir=$download",
        "--depot-tools-dir=$(Join-Path $workPath 'depot_tools')",
        '--branch=8127', "--checkout=$cefRevision", '--x64-build', '--no-debug-build', '--no-build', '--no-distrib',
        '--no-chromium-history')
}
if (!(Test-Path "$src/cef/BUILD.gn")) {
    throw "CEF checkout not found at $src; run without -SkipSync first."
}
$env:PATH = "$(Join-Path $workPath 'depot_tools');$env:PATH"

# CEF's own hook applies its Chromium patches, writes args.gn from
# GN_DEFINES and runs gn gen. Ours go on top: the bridge and the viz video
# holes, their compositor geometry, and the Kodi settings inherited by
# sandboxed Windows renderers.
$env:GN_DEFINES = 'is_official_build=true proprietary_codecs=true ffmpeg_branding="Chrome" chrome_pgo_phase=0 use_thin_lto=false is_cfi=false symbol_level=0'
$env:GN_OUT_CONFIGS = 'Release_GN_x64'
Invoke-Step $Python @('tools/gclient_hook.py') "$src/cef"
Invoke-Step $Python @("$repo/cef-patches/apply_kodi_bridge.py", $src)
Invoke-Step $Python @("$repo/cef-patches/apply_video_hole.py", $src)
Invoke-Step $Python @("$repo/cef-patches/apply_video_geometry.py", $src, '--windows')
Invoke-Step $Python @("$repo/cef-patches/apply_bridge_env.py", $src)
Invoke-Step $Python @("$repo/cef-patches/apply_windows_fonts.py", $src)
Invoke-Step autoninja @('-C', $out, 'cefsimple', 'bootstrap', 'bootstrapc')
Invoke-Step $Python @("$src/cef/tools/make_distrib.py", "--output-dir=$distrib",
    '--allow-partial', '--ninja-build', '--x64-build', '--minimal', '--no-docs') "$src/cef/tools"
$root = Get-ChildItem $distrib -Directory -Filter '*_windows64_minimal' |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (!$root -or !(Test-Path "$($root.FullName)/Release/libcef.dll") -or
    !(Test-Path "$($root.FullName)/Release/libcef.lib") -or
    !(Test-Path "$($root.FullName)/Release/bootstrapc.exe")) {
    throw "Distribution incomplete at $distrib."
}
Write-Output "CEF_ROOT=$($root.FullName)"
