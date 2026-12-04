@echo off
REM Builds fillharness.exe (32-bit, like the shim); first cuts the shim's fill code into fillcode.h.
where cl >nul 2>&1
if %ERRORLEVEL% neq 0 (
    for %%V in (
        "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat"
    ) do if exist %%V if not defined VCINSTALLDIR call %%V
)
cd /d "%~dp0"
python -c "s=open('../../PhysXLoader.cpp',encoding='utf-8',errors='surrogateescape').read(); a=s.index('#define F28_FILL_WIN'); b=s.index('/* The scene and offset whose level ground fills'); open('fillcode.h','w',encoding='utf-8').write(s[a:b])"
if %ERRORLEVEL% neq 0 ( echo could not cut fillcode.h & exit /b 1 )
cl /nologo /O2 /MT /W3 /D _CRT_SECURE_NO_WARNINGS fillharness.cpp /Fe:fillharness.exe
if %ERRORLEVEL% neq 0 ( echo BUILD FAILED & exit /b 1 )
echo Build OK: fillharness.exe
