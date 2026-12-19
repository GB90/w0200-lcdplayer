@echo off
rem Build with Keil ARM Compiler 5. Output: out\player.hex
setlocal
set CC=C:\Keil_v5\ARM\ARMCC\bin
cd /d "%~dp0"
if not exist out mkdir out
"%CC%\armcc.exe" --c99 --cpu=Cortex-M4 --fpu=softvfp -O2 -c main.c -o out\main.o || exit /b 1
"%CC%\armcc.exe" --c99 --cpu=Cortex-M4 --fpu=softvfp -O2 -c ..\LcdDemo\startup.c -o out\startup.o || exit /b 1
"%CC%\armlink.exe" --cpu=Cortex-M4 --fpu=softvfp --scatter=..\LcdDemo\lcd.sct --entry=__main --map --list=out\player.map --symbols out\startup.o out\main.o -o out\player.axf || exit /b 1
"%CC%\fromelf.exe" --i32 --output=out\player.hex out\player.axf || exit /b 1
echo Build OK
