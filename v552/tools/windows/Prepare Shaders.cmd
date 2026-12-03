@echo off
start "" /wait "%~dp0sp2recomp-RecompLauncher.exe" --compile-shaders-only "--data=%~dp0recompdata"
set "preparation_exit=%ERRORLEVEL%"
if not "%preparation_exit%"=="0" (
  echo Shader preparation stopped with code %preparation_exit%. See recompdata\logs\shader-preparation.log.
  pause
)
exit /b %preparation_exit%
