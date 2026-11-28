@echo off
rem Runs the heap logic unit tests on Windows with LLVM (clang on the PATH).
cd /d "%~dp0"
if not exist ..\out mkdir ..\out
clang -O1 -w -fms-extensions -fdeclspec -o ..\out\scf_test.exe test_heap.c || exit /b 1
..\out\scf_test.exe
