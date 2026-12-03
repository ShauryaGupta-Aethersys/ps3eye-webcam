@echo off
rem Double-click to remove the "PS3 Eye Camera" virtual camera (asks for admin rights).
rem The WinUSB binding is left in place so the camera keeps working with other WinUSB software.
powershell -NoProfile -Command "Start-Process -Verb RunAs -Wait -FilePath '%ProgramFiles%\PS3EyeCam\ps3eyecam.exe' -ArgumentList 'uninstall'"
