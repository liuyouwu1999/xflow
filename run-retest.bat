@echo off
rem M1 retest pack (run this in YOUR console session). ASCII-only for cmd/GBK safety.
cd /d %~dp0

echo === 1/3 hw-test (~25s, test window will flash) ===
build\local\xstreaming-engine.exe --hw-test > build\local\retest-hwtest.txt 2>&1
type build\local\retest-hwtest.txt

echo.
echo === 2/3 hw-soak (10 minutes, do NOT close) ===
build\local\xstreaming-engine.exe --hw-soak > build\local\retest-soak.txt 2>&1
type build\local\retest-soak.txt

echo.
echo === 3/3 proto gpu-only (600 ticks) ===
build\local\proto.exe --ticks 600 > build\local\retest-proto.txt 2>&1
type build\local\retest-proto.txt

echo.
echo ALL DONE. Results: build\local\retest-hwtest.txt / retest-soak.txt / retest-proto.txt
pause
