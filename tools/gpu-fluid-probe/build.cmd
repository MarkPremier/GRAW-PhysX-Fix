@echo off
rem Builds gpuprobe.exe (x86). No SDK headers needed: it uses the 2.8 ABI directly.
set "PATH=C:\Program Files (x86)\Microsoft Visual Studio\Installer;C:\Windows\System32;%PATH%"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars32.bat" >nul
if not defined UniversalCRTSdkDir (
  set "INCLUDE=%INCLUDE%;C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0\ucrt"
  set "LIB=%LIB%;C:\Program Files (x86)\Windows Kits\10\Lib\10.0.26100.0\ucrt\x86"
)
cd /d "%~dp0"
cl /nologo /O2 /MT /EHsc /D _CRT_SECURE_NO_WARNINGS gpuprobe.cpp /Fe:gpuprobe.exe version.lib
