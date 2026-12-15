@echo off
setlocal
cd /d "%~dp0"
call build.bat
if errorlevel 1 exit /b 1
echo.
echo [1/2] Running unit.exe ...
unit.exe
if errorlevel 1 (
  echo [ERROR] Unit tests failed.
  exit /b 1
)
echo.
echo [2/2] Running selfcheck.exe ...
selfcheck.exe
if errorlevel 1 (
  echo [ERROR] Selfcheck failed.
  exit /b 1
)
echo.
echo [OK] All tests passed.
endlocal
