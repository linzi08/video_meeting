@echo off
rem Build script: init VS BuildTools env (clang-cl needs INCLUDE/LIB) then build.
rem Usage: build_release.bat   (run from anywhere)
call "D:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
"D:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" --build build %*
