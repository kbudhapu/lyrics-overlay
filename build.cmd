@echo off
rem Builds the three programs in build\ using the Visual Studio C++ build tools.
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :notools

set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR goto :notools

call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if errorlevel 1 exit /b 1

if not exist build mkdir build
set CLFLAGS=/nologo /std:c++20 /EHsc /O2 /W4 /utf-8 /DUNICODE /D_UNICODE /Fo:build\

rem Diagnostic: logs every report Spotify publishes and the clock error.
cl %CLFLAGS% /Fe:build\track_watcher.exe src\track_watcher.cpp /link windowsapp.lib
if errorlevel 1 exit /b 1

rem Prints the current lyric line in time with Spotify.
cl %CLFLAGS% /Fe:build\lyrics_console.exe src\lyrics_console.cpp src\spotify_session.cpp src\lyrics.cpp /link windowsapp.lib
if errorlevel 1 exit /b 1

rem The overlay itself: an always-on-top strip showing the current line.
cl %CLFLAGS% /Fe:build\lyrics_overlay.exe src\lyrics_overlay.cpp src\spotify_session.cpp src\lyrics.cpp /link /SUBSYSTEM:WINDOWS windowsapp.lib user32.lib gdi32.lib shell32.lib d2d1.lib dwrite.lib
exit /b %errorlevel%

:notools
echo C++ build tools not found. Install Visual Studio Build Tools with the C++ workload.
exit /b 1
