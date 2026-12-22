@echo off
cd /d "%~dp0"
py -3 build_gui.py
if errorlevel 1 pause
