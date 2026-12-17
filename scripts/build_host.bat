@echo off
rem Configure + build the desktop bring-up driver with zig cc (clang) and Ninja.
rem Usage: scripts\build_host.bat [Release|RelWithDebInfo|Debug]
setlocal
set ROOT=%~dp0..
set BT=%1
if "%BT%"=="" set BT=RelWithDebInfo
set PATH=%ROOT%\toolchains\ninja;%PATH%
if not exist "%ROOT%\build\host\build.ninja" (
  cmake -S "%ROOT%" -B "%ROOT%\build\host" -G Ninja -DCMAKE_BUILD_TYPE=%BT% ^
    -DCMAKE_C_COMPILER="%ROOT%/scripts/zcc.bat" -DCMAKE_AR="%ROOT%/scripts/zar.bat" -DCMAKE_RANLIB="%ROOT%/scripts/zranlib.bat" || exit /b 1
)
cmake --build "%ROOT%\build\host" || exit /b 1
