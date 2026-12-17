@echo off
:: Headless Ghidra (analyzeHeadless) with the bundled JDK 21.
:: Usage: scripts\ghidra_headless.bat <project_dir> <project_name> [analyzeHeadless args...]
setlocal
set "ROOT=%~dp0.."
set "PATH=%ROOT%\toolchains\java\jdk21.0.13.1-win_x64\bin;%PATH%"
call "%ROOT%\toolchains\ghidra_11.2.1_PUBLIC\support\analyzeHeadless.bat" %*
