param([string]$Compiler="$PSScriptRoot\Tools\ps2_recomp.exe")
$ErrorActionPreference="Stop"
Push-Location $PSScriptRoot
try {
    if (!(Test-Path Game/SLUS_213.91)) { throw "Game\SLUS_213.91 is missing. Copy the files of your disc into the folder Game." }
    if ((Get-FileHash Game/SLUS_213.91).Hash -ne 'CD1C65EFE630FA23B9DDFBE3525D703A5BA2D4CB548E3C37C5BEDA42A04C1783') { throw "Expected SLUS_213.91 from the USA 1.01 disc" }
    if (!(Test-Path $Compiler)) {
        # The translator's own source is in Runtime/ps2xRecomp. CMake gets its libraries from GitHub.
        cmake -S Runtime -B build/translator -A x64 -DPS2X_BUILD_RECOMP=ON -DPS2X_BUILD_RUNTIME=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF
        if ($LASTEXITCODE) { throw "Configuration of the translator failed" }
        cmake --build build/translator --config Release --target ps2_recomp -j 6
        if ($LASTEXITCODE) { throw "Build of the translator failed" }
        New-Item -ItemType Directory -Force (Split-Path $Compiler) | Out-Null
        Copy-Item build/translator/ps2xRecomp/Release/ps2_recomp.exe $Compiler
    }
    if (Test-Path Generated) { Rename-Item Generated ("Generated-" + (Get-Date -Format yyyyMMddHHmmss)) }
    & $Compiler Creature.toml *> Translation.log
    if ($LASTEXITCODE -or !(Test-Path Generated/register_functions.cpp)) { throw "Translation failed. See Translation.log" }
    Get-Content Translation.log -Tail 10
} finally { Pop-Location }
