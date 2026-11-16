@echo off
rem Run a Ghidra script against the existing project (no re-analysis; changes are saved).
rem Usage: ghidra\run_script.cmd ApplySymbols.java [script args...]
setlocal
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "JAVA_HOME=%ROOT%\jdk"
set "PATH=%JAVA_HOME%\bin;%PATH%"
rem Target program: MGO_PROG env var (e.g. ram_after.bin); default is the executable.
set "PROG=%MGO_PROG%"
if "%PROG%"=="" set "PROG=MGS3_N.unpacked.elf"
if "%~1"=="" (
  echo usage: %~nx0 ^<Script.java^> [args...]
  exit /b 1
)

call "%ROOT%\ghidra_12.2_PUBLIC\support\analyzeHeadless.bat" "%ROOT%\ghidra" mgo1 ^
  -process "%PROG%" -noanalysis ^
  -scriptPath "%ROOT%\ghidra\scripts" ^
  -postScript %* < nul
exit /b %ERRORLEVEL%
