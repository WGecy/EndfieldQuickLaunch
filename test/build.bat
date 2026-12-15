@echo off
setlocal
cd /d "%~dp0"
set "CXXFLAGS=-std=c++20 -O2 -municode -DUNICODE -D_UNICODE -Wall -Wextra -Wpedantic -Wshadow -finput-charset=UTF-8 -fexec-charset=UTF-8 -static"

echo [1/2] Building selfcheck.exe ...
g++ %CXXFLAGS% -o selfcheck.exe selfcheck.cpp
if errorlevel 1 (
  echo [ERROR] Build failed: selfcheck.
  exit /b 1
)

echo [2/2] Building unit.exe ...
g++ %CXXFLAGS% -Wno-unused-function -o unit.exe unit.cpp -lwintrust -lcrypt32 -lshell32 -ladvapi32
if errorlevel 1 (
  echo [ERROR] Build failed: unit.
  exit /b 1
)

echo [OK] selfcheck.exe and unit.exe built.
endlocal
