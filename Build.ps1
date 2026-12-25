param([string]$BuildDir="$PSScriptRoot\build\game", [switch]$Quick)
$ErrorActionPreference='Stop'
Push-Location $PSScriptRoot
try {
    if (!(Test-Path Generated/register_functions.cpp)) { & ./Translate.ps1 }
    $ray=(Resolve-Path Runtime/raylib).Path
    $quickBuild=if ($Quick) { "ON" } else { "OFF" }
    cmake -S Runtime -B $BuildDir -A x64 "-DCREATURE_QUICK_BUILD=$quickBuild" "-DFETCHCONTENT_SOURCE_DIR_RAYLIB=$ray" -DPS2X_BUILD_RECOMP=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF -DPS2X_ENABLE_DEBUG_UI=OFF -DPS2X_ENABLE_FFMPEG=OFF -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_RUNNER_UNITY_BUILD_BATCH_SIZE=96
    if ($LASTEXITCODE) { throw "Configuration failed" }
    cmake --build $BuildDir --config Release --target ps2EntryRunner -j 6
    if ($LASTEXITCODE) { throw "Build failed" }
    Copy-Item "$BuildDir/ps2xRuntime/Release/ps2EntryRunner.exe" Creature.exe -Force
} finally { Pop-Location }

