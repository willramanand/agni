param(
    [ValidateSet('Debug','Release')][string]$Configuration = 'Debug',
    [string]$PythonExecutable,
    [string]$BuildDirectory,
    [ValidateSet('Off','Generate','Use')][string]$PgoMode = 'Off',
    [string]$PgoDir,
    [string]$PgoProfile,
    [ValidateSet('Off','Thin')][string]$HostLto = 'Off',
    [switch]$EnablePch,
    [switch]$MinimalRuntime,
    [switch]$SkipTests
)
$ErrorActionPreference = 'Stop'
$repoPath = Split-Path -Parent $PSScriptRoot
$vswherePath = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (!(Test-Path -LiteralPath $vswherePath)) { throw 'Install Visual Studio C++ Build Tools and the Windows SDK.' }
$installationPath = & $vswherePath -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$installationPath) { throw 'Visual Studio C++ x64 tools were not found.' }
$vcvarsPath = Join-Path $installationPath 'VC\Auxiliary\Build\vcvars64.bat'
$environmentLines = & $env:ComSpec /d /c ('"{0}" >nul && set' -f $vcvarsPath)
if ($LASTEXITCODE -ne 0) { throw 'Failed to initialize the Visual Studio toolchain.' }
foreach ($line in $environmentLines) {
    if ($line -match '^([^=]+)=(.*)$') { Set-Item -LiteralPath "Env:$($Matches[1])" -Value $Matches[2] }
}
$clangPath = Join-Path $env:ProgramFiles 'LLVM\bin\clang++.exe'
$manifest = Get-Content -Raw -LiteralPath (Join-Path $repoPath 'cmake/HostToolchains.json') | ConvertFrom-Json
$llvmVersion = if ($env:AGNI_LLVM_VERSION) { $env:AGNI_LLVM_VERSION } else { $manifest.local.Windows }
if (!(Test-Path -LiteralPath $clangPath)) { throw "Install LLVM $llvmVersion or configure CMake manually with its clang++ path." }
$pythonOptions = @()
if ($PythonExecutable) { $pythonOptions += "-DPython3_EXECUTABLE=$PythonExecutable" }
else {
    $localPython = Get-ChildItem -Path "$env:USERPROFILE\AppData\Local\Programs\Python\Python*\python.exe","$env:LOCALAPPDATA\Programs\Python\Python*\python.exe" -ErrorAction SilentlyContinue | Sort-Object FullName -Descending | Select-Object -First 1
    if ($localPython) { $pythonOptions += "-DPython3_EXECUTABLE=$($localPython.FullName)" }
}
$buildPath = Join-Path $repoPath ('build' + $(if ($Configuration -eq 'Release') {'-release'} else {''}))
if ($BuildDirectory) { $buildPath = $BuildDirectory }
$pgoOptions = @(
    "-DAGNI_HOST_PGO_MODE=$($PgoMode.ToUpperInvariant())",
    "-DAGNI_HOST_LTO=$($HostLto.ToUpperInvariant())",
    "-DAGNI_ENABLE_PCH=$(if ($EnablePch) {'ON'} else {'OFF'})",
    "-DAGNI_DEV_MINIMAL_RUNTIME=$(if ($MinimalRuntime) {'ON'} else {'OFF'})"
)
if ($PgoDir -or $PgoMode -eq 'Generate') {
    $normalizedPgoDir = if ($PgoDir) { $PgoDir.Replace('\', '/') } else { '' }
    $pgoOptions += "-DAGNI_HOST_PGO_DIR=$normalizedPgoDir"
}
if ($PgoProfile -or $PgoMode -eq 'Use') {
    $normalizedPgoProfile = if ($PgoProfile) { $PgoProfile.Replace('\', '/') } else { '' }
    $pgoOptions += "-DAGNI_HOST_PGO_PROFILE=$normalizedPgoProfile"
}
& cmake -S $repoPath -B $buildPath -G Ninja "-DCMAKE_CXX_COMPILER=$clangPath" "-DAGNI_LLVM_VERSION=$llvmVersion" "-DCMAKE_BUILD_TYPE=$Configuration" @pythonOptions @pgoOptions
if ($LASTEXITCODE -ne 0) { throw 'CMake configuration failed.' }
& cmake --build $buildPath
if ($LASTEXITCODE -ne 0) { throw 'Compiler build failed.' }
if (!$SkipTests) {
    & ctest --test-dir $buildPath --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw 'Conformance tests failed.' }
}
