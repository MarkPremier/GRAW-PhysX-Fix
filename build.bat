@echo off
REM Build PhysXLoader.dll shim for GRAW
REM Requires Visual Studio (any version with C++ tools) or Build Tools
REM
REM Option 1: Open "x86 Native Tools Command Prompt" and run this script
REM Option 2: Open "Developer Command Prompt" and run this script
REM
REM IMPORTANT: Must build as 32-bit (x86) -- GRAW is a 32-bit game

echo === Building PhysXLoader.dll shim (32-bit) ===

REM Try to set up VS environment if not already set
where cl >nul 2>&1
if %ERRORLEVEL% neq 0 (
    echo cl.exe not found in PATH. Trying to find Visual Studio...

    REM Try VS 2022
    if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat"
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars32.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars32.bat"
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars32.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars32.bat"
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat"
    ) else (
        echo ERROR: Cannot find Visual Studio. Please run from a VS Developer Command Prompt.
        exit /b 1
    )
)

REM Compile and link
cl /nologo /O2 /MT /W3 /LD /D WIN32_LEAN_AND_MEAN /D _CRT_SECURE_NO_WARNINGS ^
   PhysXLoader.cpp /Fe:PhysXLoader.dll /link /DEF:PhysXLoader.def advapi32.lib /MACHINE:X86

if %ERRORLEVEL% neq 0 (
    echo.
    echo BUILD FAILED
    exit /b 1
)

echo.
echo === Build successful ===
echo Output: PhysXLoader.dll
echo.
echo To install:
echo   1. Backup the original PhysXLoader.dll in the GRAW directory
echo   2. Copy the new PhysXLoader.dll to the GRAW directory
echo   3. Run the game -- check PhysXShim.log for diagnostics
