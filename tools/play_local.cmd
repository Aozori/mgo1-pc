@echo off
rem Runs tools\play_local.ps1 without changing PowerShell's script execution policy.
rem Usage: tools\play_local.cmd -Iso "D:\path\to\disc2.iso"   (or set MGO_ISO and omit -Iso)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0play_local.ps1" %*
