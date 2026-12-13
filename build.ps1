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

if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw "Visual Studio C++ build tools not found" }
    $envDump = cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set"
    foreach ($line in $envDump) { if ($line -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] } }
}

$extra = if ($CMakeArgs) { $CMakeArgs -split ' ' } else { @() }
cmake -S $root -B "$root/build" -G Ninja "-DCMAKE_BUILD_TYPE=$Config" @extra
if ($LASTEXITCODE) { throw "cmake configure failed" }
cmake --build "$root/build"
if ($LASTEXITCODE) { throw "build failed" }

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
