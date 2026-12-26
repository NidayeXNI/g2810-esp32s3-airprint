@echo off
cd /d "%~dp0"
title G2810 Office-to-PDF Bridge
echo ============================================
echo   G2810 Office-to-PDF Local Bridge
echo   Keep this window open while converting.
echo   Close this window to stop the bridge.
echo ============================================
echo.
python office_bridge.py
echo.
echo Bridge stopped.
pause
