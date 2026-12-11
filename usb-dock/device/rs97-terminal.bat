@echo off
title RS-97 Plus Terminal (169.254.1.1)
where telnet >nul 2>&1
if %ERRORLEVEL%==0 (
    telnet 169.254.1.1
) else (
    ssh -o StrictHostKeyChecking=no root@169.254.1.1
)
pause
