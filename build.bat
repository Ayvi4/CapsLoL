@echo off
echo Building CapsLoL.exe...

gcc capslol.c -luser32 -mwindows -municode -o CapsLoL.exe
if errorlevel 1 (
    echo Build failed.
) else (
    echo Build succeeded.
)

pause