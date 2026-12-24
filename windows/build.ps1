param(
    [Parameter(Mandatory)][string]$KodiArchive,
    [Parameter(Mandatory)][string]$CefRoot,
    [Parameter(Mandatory)][string]$Work,
    [string]$CMake = 'cmake',
    [string]$Generator = 'Visual Studio 18 2026',
    [string]$Java,
    [string]$Python = "$env:LOCALAPPDATA\Programs\Python\Python312\python.exe",
    [ValidateRange(1, 64)][int]$Jobs = 4,
    [switch]$UsePreparedDependencies
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$archive = (Resolve-Path $KodiArchive).Path
$cef = (Resolve-Path $CefRoot).Path
$workPath = (New-Item -ItemType Directory -Force $Work).FullName
if ($workPath -match '[\s!%&()]') {
    throw 'Use a short work directory without spaces or shell metacharacters; Kodi invokes legacy batch files.'
}
$source = Join-Path $workPath 'source'
$kodiBuild = Join-Path $workPath 'kodi-build'
$addonBuild = Join-Path $workPath 'addons-build'
$install = Join-Path $workPath 'install'
$patches = @(Get-ChildItem "$repo/cefbrowser/kodi-patches/kodi-999.*.patch" | Sort-Object Name) +
    @(Get-Item "$PSScriptRoot/kodi-pcre-cmake4.patch", "$PSScriptRoot/kodi-bridge-pipe.patch",
        "$PSScriptRoot/kodi-mouse-jitter.patch")
$fingerprint = (@((Get-FileHash $archive).Hash) +
    @($patches | ForEach-Object { (Get-FileHash $_.FullName).Hash })) -join ';'
$sourceMarker = Join-Path $source '.kodiweb-source'

function Invoke-BuildStep {
    param([string]$Program, [string[]]$Arguments)
    $command = Get-Command $Program -ErrorAction Stop
    # Windows PowerShell 5 converts redirected native stderr into error records
    # even when the tool succeeds. Use the native exit code instead.
    $ErrorActionPreference = 'Continue'
    & $command @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$Program exited with code $LASTEXITCODE."
    }
}

if (Test-Path $source) {
    if (!(Test-Path $sourceMarker) -or (Get-Content $sourceMarker -Raw).Trim() -ne $fingerprint) {
        throw 'Existing Kodi source does not match the archive and patches. Use a new work directory.'
    }
} else {
    New-Item -ItemType Directory $source | Out-Null
    Invoke-BuildStep tar.exe @('-xf', $archive, '--strip-components', '1', '-C', $source)
    foreach ($patch in $patches) {
        Invoke-BuildStep git @('-C', $source, 'apply', '--whitespace=nowarn', $patch.FullName)
    }
    Set-Content -Encoding ascii $sourceMarker $fingerprint
}

if (!$UsePreparedDependencies) {
    if (!$env:KODI_MIRROR) {
        $env:KODI_MIRROR = 'https://mirrors.kodi.tv'
    }
    $steps = Join-Path $source 'tools/buildsteps/windows/x64'
    foreach ($step in 'download-dependencies.bat', 'download-msys2.bat') {
        Invoke-BuildStep (Join-Path $steps $step) @()
    }
    Invoke-BuildStep (Join-Path $steps 'make-mingwlibs.bat') @('sh', 'noprompt')
    if (!(Test-Path "$source/project/BuildDependencies/mingwlibs/x64/lib/avcodec.lib")) {
        throw 'Kodi did not build its Windows FFmpeg import libraries.'
    }
}

$mirror = if ($env:KODI_MIRROR) { $env:KODI_MIRROR } else { 'https://mirrors.kodi.tv' }
# Legacy bundled libraries predate CMake 4's minimum policy version.
$env:CMAKE_POLICY_VERSION_MINIMUM = '3.5'
if (!$env:MAXTHREADS) {
    $env:MAXTHREADS = '4'
}
$javaOption = @()
if ($Java) {
    $javaOption = @("-DJava_JAVA_EXECUTABLE=$((Resolve-Path $Java).Path)")
}
$vs = @('-G', $Generator, '-A', 'x64', '-T', 'host=x64')
Invoke-BuildStep $CMake (@('-S', $source, '-B', $kodiBuild) + $vs +
    @('-DENABLE_TESTING=OFF', '-DCMAKE_DISABLE_FIND_PACKAGE_ClangFormat=ON', "-DKODI_MIRROR=$mirror") + $javaOption)
Invoke-BuildStep $CMake @('--build', $kodiBuild, '--config', 'Release', '--target', 'kodi', '--parallel', $Jobs)
$bundle = Join-Path $kodiBuild 'Release'
if (!(Test-Path "$bundle/kodi.exe") -or !(Test-Path "$bundle/system/addon-manifest.xml")) {
    throw "Kodi did not produce a complete Release bundle at $bundle."
}
New-Item -ItemType Directory -Force $install | Out-Null
Get-ChildItem $bundle | Where-Object {
    $_.Name -ne 'objs' -and ($_.PSIsContainer -or $_.Extension -notin '.lib', '.exp', '.pdb', '.ilk')
} | Copy-Item -Destination $install -Recurse -Force
Invoke-BuildStep $Python @("$repo/cefbrowser/chorus/patch_chorus.py", '--in-place',
    "$install/addons/webinterface.default")

$sdk = Join-Path $source 'xbmc/addons/kodi-dev-kit/include'
Invoke-BuildStep $CMake (@('-S', $PSScriptRoot, '-B', $addonBuild) + $vs +
    @("-DCEF_ROOT=$cef", "-DKODI_SDK=$sdk"))
Invoke-BuildStep $CMake @('--build', $addonBuild, '--config', 'Release', '--parallel', $Jobs)
Invoke-BuildStep $CMake @('--install', $addonBuild, '--config', 'Release', '--prefix', $install)

$manifestPath = Join-Path $install 'system/addon-manifest.xml'
[xml]$manifest = Get-Content $manifestPath -Raw
foreach ($id in 'script.cefbrowser', 'inputstream.cefbridge', 'webinterface.cefbrowser') {
    if (!$manifest.SelectSingleNode("/*/addon[text()='$id']")) {
        $node = $manifest.CreateElement('addon')
        $node.SetAttribute('optional', 'true')
        $node.InnerText = $id
        $manifest.DocumentElement.AppendChild($node) | Out-Null
    }
}
$manifest.Save($manifestPath)
Write-Output "Run: & '$install/kodi.exe' -p"
