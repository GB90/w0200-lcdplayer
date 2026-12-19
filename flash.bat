@echo off
rem Flash out\player.hex to one board using J-Link S/N 69403959
setlocal
cd /d "%~dp0"
"C:\Program Files\SEGGER\JLink_V794h\JLink.exe" -NoGui 1 -ExitOnError 1 -USB 69403959 -device -AT32F403ACCT7 -if SWD -speed 4000 -autoconnect 1 -CommandFile flash.jlink
if errorlevel 1 (echo FLASH FAILED & exit /b 1)
echo FLASH OK
