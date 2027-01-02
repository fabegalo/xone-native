# SPDX-License-Identifier: BSD-3-Clause
# Build host only. The distributed launcher never looks for a compiler or SDK.
[CmdletBinding()]
param(
    [string]$BuildDirectory = 'build-clang',
    [string]$LlvmRoot,
    [string]$Version,
    [string[]]$Targets,
    [ValidateRange(1,64)][int]$Parallel = 2
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
# Combine first so this resolves on Windows PowerShell 5.1 too (its GetFullPath
# has no two-argument base overload); Combine keeps an already-absolute path.
$build = [IO.Path]::GetFullPath([IO.Path]::Combine($PWD.Path, $BuildDirectory))
$cmakeBin = & python "$PSScriptRoot/bootstrap_cmake.py"
if ($LASTEXITCODE -or !$cmakeBin) { throw 'CMake bootstrap failed' }
$cmake = Join-Path $cmakeBin 'cmake.exe'
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'Visual Studio C++ build tools and the Windows SDK are required on the build host.' }
Import-Module "$vs/Common7/Tools/Microsoft.VisualStudio.DevShell.dll"
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64'

if (!$LlvmRoot) {
    $LlvmRoot = Join-Path $root '.local/toolchains/llvm-23.1.7'
    if (!(Test-Path "$LlvmRoot/bin/clang-cl.exe")) {
        $stage = "$LlvmRoot-$([guid]::NewGuid())"
        $archive = Join-Path $stage 'llvm.tar.xz'
        $digest = '3e54d03209f260e806a303304766ce1c8451b931f846fbfb94938416c632eac0'
        $url = 'https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.7/clang%2Bllvm-23.1.7-x86_64-pc-windows-msvc.tar.xz'
        New-Item -ItemType Directory -Force (Split-Path $LlvmRoot) | Out-Null
        New-Item -ItemType Directory $stage | Out-Null
        try {
            curl.exe -fL --retry 3 --output $archive $url
            if ($LASTEXITCODE -or (Get-FileHash -LiteralPath $archive).Hash -ne $digest) { throw 'LLVM download failed verification' }
            # CMake has XZ support even on Windows hosts whose system tar lacks it.
            $components = @(
                '*/bin/clang-cl.exe', '*/bin/clang-scan-deps.exe', '*/bin/lld-link.exe',
                '*/bin/llvm-lib.exe', '*/bin/llvm-mt.exe', '*/bin/llvm-rc.exe',
                '*/lib/clang/23/include/*', '*/lib/clang/23/lib/windows/clang_rt.builtins-x86_64.lib'
            )
            Push-Location $stage
            try {
                & $cmake -E tar xf $archive -- @components
                if ($LASTEXITCODE) { throw 'LLVM extraction failed' }
            } finally {
                Pop-Location
            }
            $kit = Get-ChildItem -LiteralPath $stage -Directory | Select-Object -First 1
            if (!$kit -or !(Test-Path "$($kit.FullName)/bin/clang-cl.exe")) { throw 'Missing clang-cl' }
            [IO.Directory]::Move($kit.FullName, $LlvmRoot)
        } finally {
            if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
        }
    }
}
$compiler = (Resolve-Path -LiteralPath "$LlvmRoot/bin/clang-cl.exe").Path
$settings = @('-G','Ninja','-DCMAKE_BUILD_TYPE=Release',"-DCMAKE_CXX_COMPILER:FILEPATH=$compiler")
# The selected C++ installation may not include Ninja. Use another VS
# installation's Ninja when the developer shell does not provide it.
if (!(Get-Command ninja.exe -ErrorAction SilentlyContinue)) {
    $ninja = & $vswhere -all -products '*' -find 'Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe' | Select-Object -First 1
    if (!$ninja) { throw 'Ninja is required on the build host.' }
    $settings += "-DCMAKE_MAKE_PROGRAM:FILEPATH=$ninja"
}
if ($Version) { $settings += "-DNATIVE_VERSION=$Version" }
& $cmake -S $root -B $build @settings
if ($LASTEXITCODE) { throw 'Windows configuration failed' }
$buildArgs = @('--build',$build,'--parallel',$Parallel)
if ($Targets) { $buildArgs += '--target'; $buildArgs += $Targets }
& $cmake @buildArgs
if ($LASTEXITCODE) { throw 'Windows build failed' }
