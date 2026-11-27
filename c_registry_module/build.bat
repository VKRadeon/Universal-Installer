@echo off
rem c_registry_module\build.bat - mingw-w64 build driver and self-test runner.
rem
rem Usage: build.bat [--no-run]
rem   --no-run   compile and link only, do not execute the tests
setlocal
if not defined MINGW_BIN (
  if exist "C:\VSS\mingw64\bin\gcc.exe" set "MINGW_BIN=C:\VSS\mingw64\bin"
)
if not defined MINGW_BIN (
  echo ERROR: mingw-w64 not found. Set MINGW_BIN to the folder containing gcc.exe.
  exit /b 1
)
set "CC=%MINGW_BIN%\gcc.exe"
set "AR=%MINGW_BIN%\ar.exe"
set "CFLAGS=-std=c11 -Wall -Wextra -Werror -pedantic -O2 -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -I."
if not exist build mkdir build
%CC% %CFLAGS% -c win_reg_core.c    -o build\win_reg_core.o    || exit /b 1
%CC% %CFLAGS% -c win_reg_parse.c   -o build\win_reg_parse.o   || exit /b 1
%CC% %CFLAGS% -c win_reg_overlay.c -o build\win_reg_overlay.o || exit /b 1
%CC% %CFLAGS% -c win_reg_elevate.c -o build\win_reg_elevate.o || exit /b 1
%AR% rcs build\libwin_reg_core.a build\win_reg_core.o build\win_reg_parse.o ^
      build\win_reg_overlay.o build\win_reg_elevate.o || exit /b 1
%CC% %CFLAGS% -municode test_runner.c build\libwin_reg_core.a ^
      -ladvapi32 -lshell32 -o build\test_runner.exe || exit /b 1
if /i "%~1"=="--no-run" exit /b 0
build\test_runner.exe %2 %3 %4
exit /b %ERRORLEVEL%
