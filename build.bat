@echo off
REM Build PhysXLoader.dll shim for GRAW (32-bit x86 -- required; GRAW is 32-bit)
REM Run from a Visual Studio "x86 Native Tools Command Prompt", or this script
REM will try to locate vcvars32.bat itself.

where cl >nul 2>&1
if %ERRORLEVEL% neq 0 (
    for %%V in (
        "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat"
    ) do if exist %%V if not defined VCINSTALLDIR call %%V
)

cl /nologo /O2 /MT /W3 /LD /D _CRT_SECURE_NO_WARNINGS ^
   PhysXLoader.cpp /Fe:PhysXLoader.dll ^
   /link /DEF:PhysXLoader.def advapi32.lib /MACHINE:X86

if %ERRORLEVEL% neq 0 ( echo BUILD FAILED & exit /b 1 )
echo Build OK: PhysXLoader.dll
