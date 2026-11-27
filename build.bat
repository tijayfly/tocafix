@echo off
rem Builds tocafix (32-bit) with MSVC. Output: build\tocafix.exe + build\tocafix.dll
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (echo vswhere.exe not found - install Visual Studio Build Tools & exit /b 1)
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo No MSVC x86 toolset found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1

if not exist build mkdir build
set "CFLAGS=/nologo /std:c++17 /O2 /MT /EHsc /W3 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS"

echo Building tocafix.dll...
cl %CFLAGS% /LD /Fobuild\ /Febuild\tocafix.dll runtime\dllmain.cpp runtime\iat.cpp runtime\log.cpp runtime\patch.cpp runtime\comtrace.cpp runtime\input.cpp runtime\widescreen.cpp runtime\extras.cpp runtime\music.cpp runtime\engine.cpp runtime\txn.cpp runtime\rumble.cpp runtime\video.cpp runtime\emu\emu_ddraw.cpp runtime\emu\emu_d3d.cpp runtime\emu\emu_render.cpp ^
   /link /NOLOGO /DEF:runtime\tocafix.def user32.lib winmm.lib gdi32.lib ole32.lib windowscodecs.lib d3d11.lib dxgi.lib dxguid.lib || exit /b 1

echo Building tocafix.exe...
rc /nologo /fo build\tocafix.res launcher\tocafix.rc || exit /b 1
cl %CFLAGS% /Fobuild\ /Febuild\tocafix.exe launcher\main.cpp launcher\disc.cpp launcher\convert.cpp build\tocafix.res ^
   /link /NOLOGO /SUBSYSTEM:WINDOWS user32.lib comdlg32.lib comctl32.lib bcrypt.lib || exit /b 1

del build\*.res build\*.obj build\*.exp build\*.lib 2>nul
echo.
echo Done: build\tocafix.exe and build\tocafix.dll
endlocal
