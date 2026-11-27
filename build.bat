@echo off
rem build.bat - builds build\setup.exe (installer.ini parser + WinAPI wizard +
rem archive_engine + shell_integration + c_registry_module) and the
rem archive_engine self test.
rem
rem Usage: build.bat [--no-copy]
rem   --no-copy   compile and link only, do not copy the samples to build\
rem
rem Requirements: mingw-w64 (gcc + windres). Set MINGW_BIN if it is installed
rem somewhere other than C:\VSS\mingw64\bin.
setlocal
if not defined MINGW_BIN (
  if exist "C:\VSS\mingw64\bin\gcc.exe" set "MINGW_BIN=C:\VSS\mingw64\bin"
)
if not defined MINGW_BIN (
  echo ERROR: mingw-w64 not found. Set MINGW_BIN to the folder containing gcc.exe.
  exit /b 1
)
set "CC=%MINGW_BIN%\gcc.exe"
set "WINDRES=%MINGW_BIN%\windres.exe"
set "CFLAGS=-std=c11 -Wall -Wextra -Werror -pedantic -O2 -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN"
set "INCLUDES=-Iconfig_manifest -Iui_app -Iarchive_engine -Ishell_integration -Ic_registry_module"
set "LIBS=-lgdiplus -lcomctl32 -lole32 -luuid -ladvapi32 -lshell32 -lgdi32 -luser32 -lkernel32"

if not exist build mkdir build

%CC% %CFLAGS% %INCLUDES% -c config_manifest\text_encoding.c -o build\text_encoding.o || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c config_manifest\config.c       -o build\config.o       || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c config_manifest\manifest.c     -o build\manifest.o     || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c ui_app\i18n.c                  -o build\i18n.o         || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c ui_app\splash.c                 -o build\splash.o       || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c ui_app\wizard.c                 -o build\wizard.o       || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c ui_app\main.c                   -o build\main.o         || exit /b 1

rem shell_integration: shortcuts, launching, Programs and Features, .reg payloads
rem (through c_registry_module/) and the uninstall flow behind unins000.exe.
%CC% %CFLAGS% %INCLUDES% -c shell_integration\si_util.c      -o build\si_util.o      || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c shell_integration\si_shortcut.c  -o build\si_shortcut.o  || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c shell_integration\si_registry.c  -o build\si_registry.o  || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c shell_integration\si_uninstall.c -o build\si_uninstall.o || exit /b 1

rem c_registry_module: portable .reg engine used by si_registry.c (compiled here
rem instead of linking its own static library so one build.bat stays enough).
%CC% %CFLAGS% %INCLUDES% -c c_registry_module\win_reg_core.c    -o build\win_reg_core.o    || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c c_registry_module\win_reg_parse.c   -o build\win_reg_parse.o   || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c c_registry_module\win_reg_overlay.c -o build\win_reg_overlay.o || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c c_registry_module\win_reg_elevate.c -o build\win_reg_elevate.o || exit /b 1

rem archive_engine: RAR access through UnRAR64.dll (no console tools).
%CC% %CFLAGS% %INCLUDES% -c archive_engine\ae_util.c         -o build\ae_util.o        || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c archive_engine\ae_embedded.c     -o build\ae_embedded.o    || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c archive_engine\ae_rar.c          -o build\ae_rar.o         || exit /b 1
%CC% %CFLAGS% %INCLUDES% -c archive_engine\archive_engine.c  -o build\archive_engine.o || exit /b 1

rem app.rc points at "../icon.ico" (the icon in the project root), so windres
rem has to run with ui_app as the working directory; "-I ." also covers
rem app.manifest, which is referenced without a path.
rem
rem The payload DLL is embedded as RCDATA (IDR_DLL_UNRAR) when it is present in
rem third_party\, which is what makes setup.exe standalone.  Without it the
rem install still works as long as UnRAR64.dll sits next to the executable (the
rem engine falls back to third_party\ there).
set "RC_DEFS="
if exist third_party\winrar\UnRAR64.dll set "RC_DEFS=%RC_DEFS% -D HAVE_UNRAR_DLL"
pushd ui_app
"%WINDRES%" -I . %RC_DEFS% app.rc -O coff -o "..\build\app.res"
if errorlevel 1 (popd & exit /b 1)
popd

rem Note: gcc's link spec always appends the toolchain's default-manifest.o, so
rem ld reports ".rsrc merge failure: multiple non-default manifests" while
rem linking a custom manifest.  Our manifest (app.res) is merged first and is
rem the one embedded; the message is informational and the link still succeeds.
%CC% %CFLAGS% -municode %INCLUDES% -o build\setup.exe ^
     build\main.o build\wizard.o build\splash.o build\i18n.o build\config.o ^
     build\text_encoding.o build\manifest.o build\app.res ^
     build\si_util.o build\si_shortcut.o build\si_registry.o build\si_uninstall.o ^
     build\win_reg_core.o build\win_reg_parse.o build\win_reg_overlay.o ^
     build\win_reg_elevate.o ^
     build\ae_util.o build\ae_embedded.o build\ae_rar.o build\archive_engine.o ^
     -mwindows %LIBS% || exit /b 1

rem Self test of the archive engine (same fixtures as archive_engine\docs).
%CC% %CFLAGS% -municode %INCLUDES% -o build\test_extract.exe ^
     archive_engine\test_extract.c ^
     build\ae_util.o build\ae_embedded.o build\ae_rar.o build\archive_engine.o ^
     -lole32 || exit /b 1

rem setup.exe normally carries UnRAR64.dll inside its resources; the copy in
rem build\third_party\ is still useful for debugging (the engine prefers an
rem external DLL when one is found) and does not affect a standalone setup.exe
rem copied elsewhere.
if not exist build\third_party\winrar mkdir build\third_party\winrar
if exist third_party\winrar\UnRAR64.dll copy /y third_party\winrar\UnRAR64.dll build\third_party\winrar\UnRAR64.dll >nul || exit /b 1

echo Built build\setup.exe and build\test_extract.exe
if /i "%~1"=="--no-copy" exit /b 0
copy /y samples\installer.ini build\installer.ini >nul || exit /b 1
copy /y samples\readme.txt    build\readme.txt    >nul || exit /b 1
copy /y samples\readme_en.txt build\readme_en.txt >nul || exit /b 1
echo Copied samples\installer.ini, readme.txt and readme_en.txt to build\
exit /b 0
