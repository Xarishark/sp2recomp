@echo off
start "" /wait "%~dp0sp2recomp-RecompLauncher.exe" --verify-shaders "--data=%~dp0recompdata"
set "verification_exit=%ERRORLEVEL%"
if "%verification_exit%"=="0" (
  echo Shader verification completed. The game was not started.
) else (
  echo Shader verification stopped with code %verification_exit%. See recompdata\logs\shader-preparation.log.
)
pause
exit /b %verification_exit%
