<#
.SYNOPSIS
    Stage and package a Release build of AssetStudio Native on Windows.

.DESCRIPTION
    Configures the build when needed, builds the Release configuration, installs
    it into a staging prefix, runs windeployqt when a Qt-enabled GUI executable
    is present, and creates a ZIP archive of the staged tree.

    NSIS and WiX installers are intentionally optional and are not built here.
    See the notes at the end of this file and the output printed by the script.

.PARAMETER BuildDir
    CMake build directory, relative to the repository or absolute.
    Default: build-release

.PARAMETER Config
    CMake build configuration. Default: Release

.PARAMETER Prefix
    Install prefix used for staging. Default: <BuildDir>\install

.PARAMETER OutputDir
    Directory for the generated ZIP archive. Default: dist

.PARAMETER Version
    Package version. Default: parsed from CMakeLists.txt (fallback 0.1.0)

.PARAMETER Arch
    Architecture label used in artifact names. Default: x64

.PARAMETER QtBinDir
    Directory containing windeployqt.exe. Default: $env:QT_BIN_DIR or PATH

.PARAMETER GuiExecutable
    Name or path of the Qt GUI executable. Default: auto-detect *gui*.exe

.PARAMETER SkipConfigure
    Reuse an existing configured build directory without running CMake configure.

.PARAMETER SkipBuild
    Reuse the existing build output without invoking CMake build.

.PARAMETER SkipInstall
    Reuse an existing install prefix without invoking CMake install.

.PARAMETER SkipWindeployqt
    Do not deploy the Qt runtime even if a Qt GUI executable is staged.

.PARAMETER SkipZip
    Stage files only; do not create the ZIP archive.

.EXAMPLE
    pwsh -File packaging/windows/package.ps1

.EXAMPLE
    pwsh -File packaging/windows/package.ps1 -QtBinDir C:\Qt\6.8.0\msvc2022_64\bin

.NOTES
    Optional installers (not built by this script):
      NSIS:
        Create an installer.nsi that packages the staged directory, then run:
          makensis installer.nsi
      WiX Toolset v4:
        Create an installer.wxs that harvests the staged directory, then run:
          wix build installer.wxs -o dist\AssetStudio-Native-<version>-<arch>.msi
#>
[CmdletBinding()]
param(
    [string]$BuildDir = "build-release",
    [string]$Config = "Release",
    [string]$Prefix = "",
    [string]$OutputDir = "dist",
    [string]$Version = "",
    [string]$Arch = "x64",
    [string]$QtBinDir = "",
    [string]$GuiExecutable = "",
    [switch]$SkipConfigure,
    [switch]$SkipBuild,
    [switch]$SkipInstall,
    [switch]$SkipWindeployqt,
    [switch]$SkipZip
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

function Write-Info {
    param([string]$Message)
    Write-Host "==> $Message" -ForegroundColor Cyan
}

function Resolve-RepoPath {
    param(
        [Parameter(Mandatory = $true)][string]$PathValue,
        [Parameter(Mandatory = $true)][string]$BasePath
    )
    if ([System.IO.Path]::IsPathRooted($PathValue)) {
        return [System.IO.Path]::GetFullPath($PathValue)
    }
    return [System.IO.Path]::GetFullPath((Join-Path $BasePath $PathValue))
}

$RepoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot "..\..")).Path
$BuildDir = Resolve-RepoPath -PathValue $BuildDir -BasePath $RepoRoot
$OutputDir = Resolve-RepoPath -PathValue $OutputDir -BasePath $RepoRoot
if ([string]::IsNullOrWhiteSpace($Prefix)) {
    $Prefix = Join-Path $BuildDir "install"
}
else {
    $Prefix = Resolve-RepoPath -PathValue $Prefix -BasePath $RepoRoot
}

if (-not (Get-Command "cmake" -ErrorAction SilentlyContinue)) {
    throw "cmake was not found on PATH."
}

if ([string]::IsNullOrWhiteSpace($Version)) {
    $cmakeLists = Join-Path $RepoRoot "CMakeLists.txt"
    if (Test-Path -LiteralPath $cmakeLists) {
        $cmakeText = Get-Content -LiteralPath $cmakeLists -Raw
        $match = [regex]::Match($cmakeText, 'project\s*\([^)]*VERSION\s+([0-9A-Za-z._-]+)')
        if ($match.Success) {
            $Version = $match.Groups[1].Value
        }
    }
    if ([string]::IsNullOrWhiteSpace($Version)) {
        $Version = "0.1.0"
    }
}

if (-not $SkipConfigure) {
    $cacheFile = Join-Path $BuildDir "CMakeCache.txt"
    if (-not (Test-Path -LiteralPath $cacheFile)) {
        Write-Info "Configuring $Config build in $BuildDir"
        & cmake -S $RepoRoot -B $BuildDir -G Ninja `
            "-DCMAKE_BUILD_TYPE=$Config" `
            "-DASSETSTUDIO_ENABLE_GUI=AUTO" `
            "-DASSETSTUDIO_ENABLE_VULKAN=AUTO" `
            "-DASSETSTUDIO_ENABLE_IO_URING=OFF" `
            "-DASSETSTUDIO_BUILD_TESTS=OFF" `
            "-DASSETSTUDIO_BUILD_BENCHMARKS=OFF" `
            "-DASSETSTUDIO_NATIVE=OFF"
        if ($LASTEXITCODE -ne 0) {
            throw "CMake configure failed with exit code $LASTEXITCODE."
        }
    }
}

if (-not $SkipBuild) {
    if (-not (Test-Path -LiteralPath (Join-Path $BuildDir "CMakeCache.txt"))) {
        throw "Build directory is not configured: $BuildDir (omit -SkipConfigure to configure it)."
    }
    Write-Info "Building $Config configuration"
    & cmake --build $BuildDir --config $Config --parallel
    if ($LASTEXITCODE -ne 0) {
        throw "CMake build failed with exit code $LASTEXITCODE."
    }
}

if (-not $SkipInstall) {
    Write-Info "Installing into $Prefix"
    & cmake --install $BuildDir --config $Config --prefix $Prefix
    if ($LASTEXITCODE -ne 0) {
        throw "CMake install failed with exit code $LASTEXITCODE."
    }
}

if (-not (Test-Path -LiteralPath $Prefix)) {
    throw "Install prefix does not exist: $Prefix"
}

$installedExes = @()
$binDir = Join-Path $Prefix "bin"
if (Test-Path -LiteralPath $binDir) {
    $installedExes = @(Get-ChildItem -LiteralPath $binDir -Filter "*.exe" -File -ErrorAction SilentlyContinue)
}
if ($installedExes.Count -eq 0) {
    $installedExes = @(Get-ChildItem -LiteralPath $Prefix -Recurse -Filter "*.exe" -File -ErrorAction SilentlyContinue)
}
if ($installedExes.Count -eq 0) {
    throw "No .exe files found in the install prefix: $Prefix"
}
if (-not ($installedExes | Where-Object { $_.Name -ieq "assetstudio.exe" })) {
    Write-Warning "assetstudio.exe was not found in the staged files; packaging the available executables."
}

# Validate the staging path before removing anything.
$stageRoot = Join-Path $BuildDir "package-stage"
$stageDir = Join-Path $stageRoot ("AssetStudio-Native-{0}-{1}" -f $Version, $Arch)
$pathRoot = [System.IO.Path]::GetPathRoot($stageDir)
if ([string]::IsNullOrWhiteSpace($stageDir) -or $stageDir -eq $pathRoot) {
    throw "Refusing to use unsafe staging directory: $stageDir"
}
if (Test-Path -LiteralPath $stageDir) {
    Remove-Item -LiteralPath $stageDir -Recurse -Force
}
New-Item -ItemType Directory -Path $stageDir -Force | Out-Null

Write-Info "Staging files in $stageDir"
Get-ChildItem -LiteralPath $Prefix -Force | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $stageDir -Recurse -Force
}

$licensePath = Join-Path $RepoRoot "LICENSE"
if (Test-Path -LiteralPath $licensePath) {
    Copy-Item -LiteralPath $licensePath -Destination (Join-Path $stageDir "LICENSE") -Force
}
$stageDocs = Join-Path $stageDir "docs"
New-Item -ItemType Directory -Path $stageDocs -Force | Out-Null
foreach ($docName in @("USER_GUIDE.md", "THIRD_PARTY_LICENSES.md")) {
    $docPath = Join-Path (Join-Path $RepoRoot "docs") $docName
    if (Test-Path -LiteralPath $docPath) {
        Copy-Item -LiteralPath $docPath -Destination (Join-Path $stageDocs $docName) -Force
    }
}

$stagedExes = @(Get-ChildItem -LiteralPath $stageDir -Recurse -Filter "*.exe" -File -ErrorAction SilentlyContinue)
$qtExe = $null
if (-not [string]::IsNullOrWhiteSpace($GuiExecutable)) {
    if (Test-Path -LiteralPath $GuiExecutable) {
        $qtExe = Get-Item -LiteralPath $GuiExecutable
    }
    else {
        $candidateName = Split-Path -Leaf $GuiExecutable
        $qtExe = $stagedExes | Where-Object { $_.Name -ieq $candidateName } | Select-Object -First 1
    }
    if (-not $qtExe) {
        throw "GuiExecutable was not found in the staged tree: $GuiExecutable"
    }
}
else {
    $qtExe = $stagedExes | Where-Object { $_.Name -imatch 'gui' } | Select-Object -First 1
}

$qtCacheEnabled = $false
$cachePath = Join-Path $BuildDir "CMakeCache.txt"
if (Test-Path -LiteralPath $cachePath) {
    $cacheText = Get-Content -LiteralPath $cachePath -Raw
    if ($cacheText -match '(?m)^Qt6[A-Za-z0-9_]*_DIR:') {
        $qtCacheEnabled = $true
    }
}

if ($SkipWindeployqt) {
    if ($qtExe) {
        Write-Warning "Skipping windeployqt at user request; Qt DLLs may be missing from the package."
    }
    else {
        Write-Info "Qt GUI executable not present; nothing to deploy."
    }
}
elseif ($qtExe) {
    $exeDir = Split-Path -Parent $qtExe.FullName
    $deployTool = $null
    $qtSearchDirs = @()
    if (-not [string]::IsNullOrWhiteSpace($QtBinDir)) {
        $qtSearchDirs += (Resolve-RepoPath -PathValue $QtBinDir -BasePath $RepoRoot)
    }
    if (-not [string]::IsNullOrWhiteSpace($env:QT_BIN_DIR)) {
        $qtSearchDirs += $env:QT_BIN_DIR
    }
    foreach ($dir in $qtSearchDirs) {
        $candidate = Join-Path $dir "windeployqt.exe"
        if (Test-Path -LiteralPath $candidate) {
            $deployTool = $candidate
            break
        }
    }
    if (-not $deployTool) {
        $command = Get-Command "windeployqt.exe" -ErrorAction SilentlyContinue
        if ($command) {
            $deployTool = $command.Source
        }
    }
    if (-not $deployTool) {
        throw "windeployqt.exe was not found for $($qtExe.Name). Pass -QtBinDir, put Qt bin on PATH, or use -SkipWindeployqt."
    }
    Write-Info "Deploying Qt runtime with $deployTool"
    & $deployTool "--release" "--no-translations" "--dir" $exeDir $qtExe.FullName
    if ($LASTEXITCODE -ne 0) {
        throw "windeployqt failed with exit code $LASTEXITCODE."
    }
}
elseif ($qtCacheEnabled) {
    Write-Warning "Qt6 was detected in the build cache but no GUI executable was found; skipping windeployqt."
}
else {
    Write-Info "No Qt GUI executable detected; skipping windeployqt."
}

$zipPath = Join-Path $OutputDir ("AssetStudio-Native-{0}-{1}.zip" -f $Version, $Arch)
if (-not $SkipZip) {
    New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null
    if (Test-Path -LiteralPath $zipPath) {
        Remove-Item -LiteralPath $zipPath -Force
    }
    Write-Info "Creating ZIP archive: $zipPath"
    Compress-Archive -Path (Join-Path $stageDir "*") -DestinationPath $zipPath -CompressionLevel Optimal
    if (-not (Test-Path -LiteralPath $zipPath)) {
        throw "ZIP archive was not created: $zipPath"
    }
}

Write-Host ""
Write-Host "Staged files: $stageDir"
if (-not $SkipZip) {
    Write-Host "ZIP archive:   $zipPath"
}
Write-Host ""
Write-Host "Optional installers (not built by this script):"
Write-Host "  NSIS: create an installer.nsi that packages '$stageDir', then run 'makensis installer.nsi'."
Write-Host "  WiX:  create an installer.wxs that references '$stageDir', then run"
Write-Host "        'wix build installer.wxs -o `"$OutputDir\AssetStudio-Native-$Version-$Arch.msi`"'."
