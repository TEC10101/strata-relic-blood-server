@echo off
setlocal
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run-strata-blood.ps1" %*
exit /b %ERRORLEVEL%
