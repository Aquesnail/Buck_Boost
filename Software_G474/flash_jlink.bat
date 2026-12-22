@echo off
setlocal
set "JLINK=G:\Environment\JLink_V956\JLink.exe"
set "HEX=%~dp0build\Debug\Buck_Boost_Power_SupplyVer1.1.hex"
set "SCRIPT=%TEMP%\jlink_flash_g474.jlink"

if not exist "%HEX%" (
    echo [ERROR] HEX file not found: %HEX%
    exit /b 1
)

> "%SCRIPT%" (
    echo si SWD
    echo speed 4000
    echo connect
    echo r
    echo h
    echo erase
    echo loadfile "%HEX%"
    echo r
    echo g
    echo exit
)

rem Note: STM32G474RB (128KB) must have DBANK=0 (FLASH_OPTR=0xFFAFF8AA) for contiguous 128KB.
rem Using -Device STM32G474RE works around J-Link V9.56 truncating STM32G474RB Bank 0 to 64KB.
"%JLINK%" -Device STM32G474RE -If SWD -Speed 4000 -AutoConnect 1 -ExitOnError 1 -CommandFile "%SCRIPT%"
set "RC=%ERRORLEVEL%"
del "%SCRIPT%" >nul 2>&1
exit /b %RC%
