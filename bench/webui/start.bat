@echo off
chcp 65001 >nul
title Jarvis - voice bench
cd /d "%~dp0..\.."
set PYTHONIOENCODING=utf-8
rem open the browser once the server answers (in background)
start "" /b powershell -NoProfile -WindowStyle Hidden -Command "for($i=0;$i -lt 60;$i++){try{Invoke-WebRequest -UseBasicParsing http://127.0.0.1:8770/api/voices -TimeoutSec 2 >$null; Start-Process http://127.0.0.1:8770; break}catch{Start-Sleep 1}}"
python bench\webui\app.py
pause
