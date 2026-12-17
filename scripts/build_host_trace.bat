@echo off
rem Debug build with the guest function-entry trace (SASR_TRACE) in build\host-trace.
setlocal
set ROOT=%~dp0..
set PATH=%ROOT%\toolchains\ninja;%PATH%
if not exist "%ROOT%\build\host-trace\build.ninja" (
  cmake -S "%ROOT%" -B "%ROOT%\build\host-trace" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSASR_TRACE=ON ^
    -DCMAKE_C_COMPILER="%ROOT%/scripts/zcc.bat" -DCMAKE_AR="%ROOT%/scripts/zar.bat" -DCMAKE_RANLIB="%ROOT%/scripts/zranlib.bat" || exit /b 1
)
cmake --build "%ROOT%\build\host-trace" || exit /b 1
