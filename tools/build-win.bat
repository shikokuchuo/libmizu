@echo off
rem Windows build: direct clang-cl invocations. clang-cl is the supported
rem Windows toolchain — MSVC's C11 atomics remain experimental and the
rem lock-free paths carry no second atomics implementation. clang-cl is
rem preinstalled on GitHub Windows runners (LLVM).
rem
rem Usage: tools\build-win.bat [test]
rem   (no args)  build mizu.lib (static) and mizu.dll (shared)
rem   test       also build and run the unit tier, plus the ext surface
rem              proof against the DLL (the Windows-side ABI check)

setlocal enabledelayedexpansion
cd /d "%~dp0\.."

rem MSVC environment: clang-cl auto-detects the toolchain to compile,
rem but lib.exe/link.exe want vcvars on PATH. vswhere ships with any
rem VS2017+ installer.
for /f "usebackq delims=" %%v in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSINSTALL=%%v
if not defined VSINSTALL (echo error: Visual Studio C++ tools not found & goto :fail)
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul

rem /W4, not -Wall: clang-cl maps -Wall to /Wall (-Weverything), which
rem misfires -Wpre-c11-compat on C11 constructs even with the standard
rem set; /W4 maps to clang's -Wall -Wextra.
set CFLAGS=-nologo /std:c11 -O2 /W4 -Werror -Iinclude -Isrc -D_CRT_SECURE_NO_WARNINGS
set TESTCFLAGS=%CFLAGS% -DMIZU_DEBUG -DMIZU_TEST_HOOKS
set DLLFLAGS=-nologo /std:c11 -O2 /W4 -Werror -Iinclude -Isrc -DMIZU_SHARED -DMIZU_BUILDING -D_CRT_SECURE_NO_WARNINGS
rem Every TU is platform-guarded internally; a foreign platform's file
rem compiles empty — so the source set is the src\*.c glob, as in the
rem Makefile (a hand-maintained list silently drops new TUs at link).

if exist build rmdir /s /q build
mkdir build

for %%f in (src\*.c) do (
  clang-cl %CFLAGS% -c %%f -Fobuild\ || goto :fail
)

lib -nologo -out:build\mizu.lib build\*.obj || goto :fail

rem The DLL needs its own object set: dllexport is a compile-time
rem attribute (MIZU_API defaults to empty — objects compiled without
rem MIZU_SHARED carry no exports), and the link's default import library
rem name would clobber the static mizu.lib.
mkdir build\dll
for %%f in (src\*.c) do (
  clang-cl %DLLFLAGS% -c %%f -Fobuild\dll\ || goto :fail
)
clang-cl -nologo -LD build\dll\*.obj -Fe:build\mizu.dll -link -IMPLIB:build\mizu-dll.lib || goto :fail

if "%~1"=="test" (
  rem Unit tests use their own debug + hook objects. test_go_live.c's direct
  rem pool.c inclusion receives the same defines; the archive's pool.obj is
  rem not pulled because that TU already resolves the pool symbols.
  mkdir build\test
  for %%f in (src\*.c) do (
    clang-cl %TESTCFLAGS% -c %%f -Fobuild\test\ || goto :fail
  )
  lib -nologo -out:build\mizu-test.lib build\test\*.obj || goto :fail
  for %%t in (tests\unit\*.c) do (
    clang-cl %TESTCFLAGS% %%t build\mizu-test.lib -Fe:build\%%~nt.exe || goto :fail
    build\%%~nt.exe || goto :fail
  )
  rem The ext surface in its exported-symbol form, linked against the
  rem DLL's import library and run against the DLL: every mizu_ext.h
  rem symbol must be dllexport'ed (check-exports.sh's Windows twin).
  clang-cl %CFLAGS% /DEXT_PROBE_EXPORTS tests\ext_surface.c build\mizu-dll.lib -Fe:build\ext_surface.exe || goto :fail
  set "PATH=%CD%\build;!PATH!"
  build\ext_surface.exe || goto :fail
  clang-cl %TESTCFLAGS% tests\abi_manifest.c -Fe:build\abi-debug.exe || goto :fail
  clang-cl %CFLAGS% tests\abi_manifest.c -Fe:build\abi-release.exe || goto :fail
  build\abi-debug.exe > build\abi-debug.txt || goto :fail
  build\abi-release.exe > build\abi-release.txt || goto :fail
  fc /b build\abi-debug.txt build\abi-release.txt >nul || goto :fail
  python tools\abi_manifest.py check --baseline abi\baseline.manifest --current build\abi-release.txt --records abi\compatibility.json || goto :fail
  python tools\test_abi_manifest.py || goto :fail
)

echo build-win: ok
endlocal
exit /b 0

rem Failure path: the exit must run at top level — exit /b inside a
rem for/if block can lose the code to the invoking shell (a failing test
rem then reports as a green CI step), so failures goto here.
:fail
endlocal
exit /b 1
