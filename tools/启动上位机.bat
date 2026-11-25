@echo off
rem ESP-12S TCP console launcher (ASCII only, safe with non-ASCII paths)
set "PY=C:\Users\86185\AppData\Local\Programs\Python\Python312\pythonw.exe"

if not exist "%PY%" (
    echo [ERROR] Python with tkinter not found:
    echo     %PY%
    echo Install Python 3.12 with "tcl/tk and IDLE" checked.
    pause
    exit /b 1
)

start "" "%PY%" "%~dp0esp_tcp_console.py"
