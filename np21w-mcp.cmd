@echo off
setlocal
rem ROM files and np21x64w.ini are looked up in the current directory.
cd /d "%~dp0np21w-src-rev104\bin\x64\Release" || exit /b 1
.\np21x64w.exe --mcp %*
