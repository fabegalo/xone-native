$ErrorActionPreference = 'Stop'
function Invoke-Checked([scriptblock]$Action) {
    & $Action
    if ($LASTEXITCODE) { throw "Command failed ($LASTEXITCODE): $Action" }
}
$dest = Join-Path $PWD '.local/distribution'
& ./tools/build-windows.ps1 -BuildDirectory .local/build -Version $env:PROJECT_VERSION -Parallel 3
# Only the ephemeral runner gets the test CRT, using the existing fixture workflow.
Invoke-Checked { choco install vcredist2012 --no-progress -y }
$env:XBOXONE_REQUIRE_SYMLINKS = '1'
Invoke-Checked { python tools/bootstrap_cmake.py ctest --test-dir .local/build --output-on-failure --no-tests=error }
New-Item -ItemType Directory -Force $dest | Out-Null
foreach ($name in @('xone-native.exe','xone-launcher.exe','xone-era.exe','xone-era-tls.dll','xone-era-tls-1.dll','xone-era-tls-2.dll','shell','tools')) {
    Copy-Item -LiteralPath ".local/build/$name" -Destination $dest -Recurse
}
# Ship the VC runtime for the Windows ABI, never the build tools.
$runtime = (Get-Item "$env:VCToolsRedistDir/x64/Microsoft.VC*.CRT" -ErrorAction Stop).FullName
if (!(Test-Path "$runtime/msvcp140.dll")) { throw 'Redistributable CRT missing' }
Copy-Item "$runtime/*.dll" -Destination $dest
Copy-Item LICENSE,README.md,README.pt-BR.md -Destination $dest -Force
