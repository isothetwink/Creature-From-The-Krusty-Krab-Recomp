@echo off
setlocal
cd /d "%~dp0Game"
if not exist "..\Creature.exe" (
  echo Creature.exe is missing. Run Build.ps1 first.
  pause
  exit /b 1
)
"..\Creature.exe" "%CD%\SLUS_213.91"
if errorlevel 1 pause
