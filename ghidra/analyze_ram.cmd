@echo off
rem Import and analyze a flat EE memory image as its own program in the Ghidra
rem project. The image must start at address 0x00100000: either a savestate RAM
rem cut, or a disc-only stage image from tools\build_stage_image.py.
rem
rem Usage: ghidra\analyze_ram.cmd <image> [extra symbol files...]
rem   symbols.txt (executable) is always applied; extra files are applied after it.
rem   ghidra\analyze_ram.cmd disc\stage_ntmenu2.bin symbols_ram.txt   (menu overlay names)
rem   ghidra\analyze_ram.cmd disc\stage_n012a.bin                      (match stage: no menu names)
rem Then:  set MGO_PROG=<image file name>  and use decompile.cmd / run_script.cmd as usual.
setlocal
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "JAVA_HOME=%ROOT%\jdk"
set "PATH=%JAVA_HOME%\bin;%PATH%"
if "%~1"=="" (
  echo usage: %~nx0 ^<ram image starting at 0x00100000^>
  exit /b 1
)
if not exist "%ROOT%\ghidra\out" mkdir "%ROOT%\ghidra\out"

call "%ROOT%\ghidra_12.2_PUBLIC\support\analyzeHeadless.bat" "%ROOT%\ghidra" mgo1 ^
  -import "%~f1" -overwrite ^
  -loader BinaryLoader -loader-baseAddr 0x00100000 ^
  -processor "r5900:LE:32:default" -cspec default ^
  -scriptPath "%ROOT%\ghidra\scripts" ^
  -preScript SetupRamImage.java ^
  -postScript ApplySymbols.java symbols.txt %~2 %~3 %~4 ^
  -postScript ReportStringXrefs.java ^
  -log "%ROOT%\ghidra\out\headless_ram.log" < nul
exit /b %ERRORLEVEL%
