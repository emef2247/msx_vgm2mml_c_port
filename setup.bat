@echo off
rem setup.bat - launcher for setup.ps1 (native Windows build).
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0setup.ps1" %*
