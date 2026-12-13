@echo off
rem Builds hg.exe (x86) from hg.cpp + fixture.cpp (run make-fixture.py first).
set "PATH=C:\Program Files (x86)\Microsoft Visual Studio\Installer;C:\Windows\System32;%PATH%"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat" >nul
if not defined UniversalCRTSdkDir (
  set "INCLUDE=%INCLUDE%;C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\ucrt"
  set "LIB=%LIB%;C:\Program Files (x86)\Windows Kits\10\Lib\10.0.26100.0\ucrt\x86"
)
cd /d "%~dp0"
cl /nologo /O2 /MT /D _CRT_SECURE_NO_WARNINGS /I "%~dp0..\.." hg.cpp /Fe:hg.exe advapi32.lib
if errorlevel 1 exit /b 1
cl /nologo /O2 /MT /D _CRT_SECURE_NO_WARNINGS emission.cpp /Fe:emission.exe advapi32.lib
