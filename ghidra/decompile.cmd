@echo off
rem Decompile functions from the existing Ghidra project (no re-analysis, read-only).
rem Output: ghidra\out\decomp\<addr>_<name>.c
rem
rem Usage: ghidra\decompile.cmd 00100608 00100950 ...
setlocal
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "JAVA_HOME=%ROOT%\jdk"
set "PATH=%JAVA_HOME%\bin;%PATH%"
rem Target program: MGO_PROG env var (e.g. ram_after.bin); default is the executable.
set "PROG=%MGO_PROG%"
if "%PROG%"=="" set "PROG=MGS3_N.unpacked.elf"
if "%~1"=="" (
  echo usage: %~nx0 ^<hex address^> [more addresses...]
  exit /b 1
)

call "%ROOT%\ghidra_12.2_PUBLIC\support\analyzeHeadless.bat" "%ROOT%\ghidra" mgo1 ^
  -process "%PROG%" -noanalysis -readOnly ^
  -scriptPath "%ROOT%\ghidra\scripts" ^
  -postScript DecompileFunctions.java %* < nul
exit /b %ERRORLEVEL%
