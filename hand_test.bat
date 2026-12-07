@echo off
rem hand_test.bat list, or hand_test.bat N [--show]: the hand-test pack in docs\HAND_TESTS.md.
rem The logic is in hand_test.py (Python 3.12 through the py launcher).
setlocal
cd /d "%~dp0"
py -3.12 "%~dp0hand_test.py" %*
endlocal
