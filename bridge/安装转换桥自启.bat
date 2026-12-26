@echo off
cd /d "%~dp0"
python office_bridge.py --install-autostart
echo.
echo Done. The bridge now starts automatically at Windows logon (hidden).
pause
