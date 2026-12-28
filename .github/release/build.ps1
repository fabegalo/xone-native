$ErrorActionPreference = 'Stop'
function Invoke-Checked([scriptblock]$Action) {
    & $Action
    if ($LASTEXITCODE) { throw "Command failed ($LASTEXITCODE): $Action" }
}
$vs = (& "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -version '[17.0,18.0)' -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)
if (!$vs) { throw 'Visual Studio 2022 required on the build machine' }
Import-Module "$vs/Common7/Tools/Microsoft.VisualStudio.DevShell.dll"
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64'
$dest = Join-Path $PWD '.local/distribution'
Invoke-Checked { cmake -S . -B .local/build -G Ninja -DCMAKE_BUILD_TYPE=Release "-DNATIVE_VERSION=$env:PROJECT_VERSION" }
Invoke-Checked { cmake --build .local/build --parallel 3 }
# Only the ephemeral runner gets the test CRT, using the existing fixture workflow.
Invoke-Checked { choco install vcredist2012 --no-progress -y }
$env:XBOXONE_REQUIRE_SYMLINKS = '1'
Invoke-Checked { ctest --test-dir .local/build --output-on-failure --no-tests=error }
New-Item -ItemType Directory -Force $dest | Out-Null
foreach ($name in @('xone-native.exe','xone-launcher.exe','xone-era.exe','xone-era-tls.dll','xone-era-tls-1.dll','xone-era-tls-2.dll','shell','tools')) {
    Copy-Item -LiteralPath ".local/build/$name" -Destination $dest -Recurse
}
# Install the redistributable release CRT from the same compiler installation.
$runtime = Join-Path $env:VCToolsRedistDir 'x64/Microsoft.VC143.CRT'
if (!(Test-Path "$runtime/msvcp140.dll")) { throw 'Redistributable CRT missing' }
Copy-Item "$runtime/*.dll" -Destination $dest
Copy-Item LICENSE,README.md,README.pt-BR.md -Destination $dest -Force
