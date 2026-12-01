@echo off
rem GRAW PhysX fix: let graw.exe use 4 GB of memory. See Enable-4GB.ps1.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Enable-4GB.ps1"
