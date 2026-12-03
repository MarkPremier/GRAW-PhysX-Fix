@echo off
REM Builds lmtest.exe (32-bit, like the shim) next to this script.
where cl >nul 2>&1
if %ERRORLEVEL% neq 0 (
    for %%V in (
        "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat"
    ) do if exist %%V if not defined VCINSTALLDIR call %%V
)
cd /d "%~dp0"
cl /nologo /O2 /MT /W3 /D _CRT_SECURE_NO_WARNINGS lmtest.cpp /Fe:lmtest.exe
if %ERRORLEVEL% neq 0 ( echo BUILD FAILED & exit /b 1 )
echo Build OK: lmtest.exe
