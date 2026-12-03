@echo off
REM Builds the recorder as out\PhysXLoader.dll (32-bit). Needs Visual Studio (x86 tools).
where cl >nul 2>&1
if %ERRORLEVEL% neq 0 (
    for %%V in (
        "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat"
    ) do if exist %%V if not defined VCINSTALLDIR call %%V
)
cd /d "%~dp0"
if not exist out mkdir out
cl /nologo /O2 /MT /W3 /LD /D _CRT_SECURE_NO_WARNINGS PhysXRecorder.cpp /Fo:out\ /Fe:out\PhysXLoader.dll /link /DEF:PhysXLoader.def /MACHINE:X86
if %ERRORLEVEL% neq 0 ( echo BUILD FAILED & exit /b 1 )
echo Build OK: out\PhysXLoader.dll
