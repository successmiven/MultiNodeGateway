@echo off
setlocal enabledelayedexpansion

set "VCVARS=D:\soft\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
    echo [ERROR] vcvars64.bat not found: %VCVARS%
    exit /b 1
)

cd /d "%~dp0"

echo === init MSVC ===
call "%VCVARS%" >nul 2>&1
if errorlevel 1 (
    echo [ERROR] vcvars64 init failed
    exit /b 1
)

echo === compile ===
cl /nologo /EHsc /std:c++17 /W3 /O2 /MT /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN DshLauncher.cpp /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib advapi32.lib ole32.lib /OUT:DshLauncher.exe

if errorlevel 1 (
    echo.
    echo [FAILED] compile error
    exit /b 1
)

echo.
echo [OK] generated: %~dp0DshLauncher.exe
del /q *.obj >nul 2>&1

endlocal
