@echo off
rem XFlow dev launcher (run in YOUR console; keep it open while playing).
rem Usage: start-xflow.bat [path\to\XStreaming.exe]
rem ASCII-only for cmd/GBK safety.
setlocal
set ENGINE=%~dp0build\local\xstreaming-engine.exe
rem 应用路径：显式参数 > XSTREAMING_APP 环境变量；都没有时只 attach 已运行的应用
set APP=%XSTREAMING_APP%
if not "%~1"=="" set APP=%~1
if not exist "%ENGINE%" (
  echo [xs-launcher] engine not found: %ENGINE%
  pause
  exit /b 2
)
node "%~dp0app\launch.mjs" --app "%APP%" --engine "%ENGINE%"
pause
