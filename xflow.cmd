@echo off
rem XFlow (XStreaming enhancement) CLI entry (console). All logic lives in app\start.ps1.
rem The user-facing entry is xflow.exe; this file is for manual runs.
rem ASCII-only for cmd/GBK safety.
setlocal
set "HERE=%~dp0"
set "PS=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
"%PS%" -NoProfile -STA -ExecutionPolicy Bypass -File "%HERE%app\start.ps1" %*
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" pause
exit /b %RC%
