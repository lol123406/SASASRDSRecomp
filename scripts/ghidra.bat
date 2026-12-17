@echo off
:: Launch the project's Ghidra 11.2.1 (+ dsd-ghidra) GUI with the bundled JDK 21.
:: Ghidra's launcher needs a "java" on PATH to bootstrap; keep it local to this process.
setlocal
set "ROOT=%~dp0.."
set "PATH=%ROOT%\toolchains\java\jdk21.0.13.1-win_x64\bin;%PATH%"
call "%ROOT%\toolchains\ghidra_11.2.1_PUBLIC\ghidraRun.bat" %*
