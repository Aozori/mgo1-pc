@echo off
rem Re-import and auto-analyze the unpacked MGO executable in Ghidra headless mode.
rem Uses the project-local JDK and Ghidra; writes the project to ghidra\mgo1.* and
rem reports/logs to ghidra\out\.
rem
rem Usage: ghidra\analyze.cmd            (full re-import, overwrites the project)
setlocal
rem Resolve to a clean absolute path: Ghidra rejects ".." in project paths.
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set JAVA_HOME=%ROOT%\jdk
set PATH=%JAVA_HOME%\bin;%PATH%
if not exist "%ROOT%\ghidra\out" mkdir "%ROOT%\ghidra\out"

call "%ROOT%\ghidra_12.2_PUBLIC\support\analyzeHeadless.bat" "%ROOT%\ghidra" mgo1 ^
  -import "%ROOT%\disc\MGS3_N.unpacked.elf" -overwrite ^
  -processor "r5900:LE:32:default" -cspec default ^
  -scriptPath "%ROOT%\ghidra\scripts" ^
  -preScript SetupMgoImage.java ^
  -postScript ApplySymbols.java ^
  -postScript ReportStringXrefs.java ^
  -log "%ROOT%\ghidra\out\headless.log" < nul
exit /b %ERRORLEVEL%
