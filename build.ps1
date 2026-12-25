<#
.SYNOPSIS
  Builds the GPU Capture GDExtension and hook with MSVC + Ninja.
.EXAMPLE
  ./build.ps1                       # Release build, staged into demo/addons/gpu_capture/bin
  ./build.ps1 -Package              # ...and zip the addon into dist/
  ./build.ps1 -CMakeArgs "-DGODOT_CPP_DIR=C:/src/godot-cpp"
#>
param(
    [string]$Config = "Release",
    [string]$CMakeArgs = "",
    [switch]$Package
)
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "Visual Studio C++ build tools not found" }
$cleanEnv = @{}
Get-ChildItem env: | ForEach-Object { $cleanEnv[$_.Name] = $_.Value }

function Use-Compiler([string]$VcVars) {
    foreach ($name in $cleanEnv.Keys) { Set-Item "env:$name" $cleanEnv[$name] }
    $envDump = cmd /c "`"$vs\VC\Auxiliary\Build\$VcVars.bat`" >nul && set"
    foreach ($line in $envDump) { if ($line -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] } }
}

function Invoke-Build([string]$Dir, [string[]]$Arguments) {
    cmake -S $root -B $Dir -G Ninja "-DCMAKE_BUILD_TYPE=$Config" @Arguments
    if ($LASTEXITCODE) { throw "cmake configure failed" }
    cmake --build $Dir
    if ($LASTEXITCODE) { throw "build failed" }
}

$extra = if ($CMakeArgs) { $CMakeArgs -split ' ' } else { @() }
Use-Compiler "vcvars64"
Invoke-Build "$root/build" $extra
# The hook for 32-bit applications, from the same sources.
$fetched = @()
foreach ($dep in @{ SPOUT2_DIR = "spout2-src"; DETOURS_DIR = "detours-src" }.GetEnumerator()) {
    $source = "$root/build/_deps/$($dep.Value)"
    if (Test-Path $source) { $fetched += "-D$($dep.Key)=$source" }
}
Use-Compiler "vcvarsamd64_x86"
Invoke-Build "$root/build/x86" ($fetched + $extra)

if ($Package) {
    $version = (Select-String -Path "$root/CMakeLists.txt" -Pattern 'project\(godot_gpu_capture VERSION ([0-9.]+)').Matches[0].Groups[1].Value
    $stage = "$root/build/package"
    Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
    cmake --install "$root/build" --prefix $stage
    if ($LASTEXITCODE) { throw "install failed" }
    New-Item -ItemType Directory -Force "$root/dist" | Out-Null
    $zip = "$root/dist/godot-gpu-capture-$version.zip"
    Remove-Item $zip -ErrorAction SilentlyContinue
    Compress-Archive -Path "$stage/addons" -DestinationPath $zip
    Write-Host "Packaged $zip"
}
