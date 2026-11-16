@echo off
rem Configure and build the runtime with the project-local toolchain (toolchain\).
rem Usage: runtime\build.cmd            -> runtime\build\mgo1-run.exe
setlocal
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "PATH=%ROOT%\toolchain\llvm-mingw-20261104-ucrt-x86_64\bin;%ROOT%\toolchain\cmake-4.5.0-windows-x86_64\bin;%ROOT%\toolchain\ninja;%PATH%"
if not exist "%ROOT%\runtime\build\build.ninja" (
  cmake -S "%ROOT%\runtime" -B "%ROOT%\runtime\build" -G Ninja ^
    -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=RelWithDebInfo || exit /b 1
)
cmake --build "%ROOT%\runtime\build" || exit /b 1
