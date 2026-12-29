@echo off
rem build.bat        builds build\SimpleNotchMusic.exe
rem build.bat test   runs the request tests and renders every state to build\shots, without building the app
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto no_compiler
rem -all is the fallback: vswhere hides an installation that Windows marked incomplete even when its compiler works.
set "VS="
for %%a in ("" -all) do if not defined VS for /f "usebackq delims=" %%i in (`"%VSWHERE%" %%~a -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS goto no_compiler
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1

set CFLAGS=/nologo /std:c++17 /W4 /EHsc /O1 /MT /utf-8 /DUNICODE /D_UNICODE
set LIBS=user32.lib gdi32.lib d2d1.lib dwrite.lib ole32.lib windowscodecs.lib dwmapi.lib shcore.lib shell32.lib advapi32.lib windowsapp.lib
if /i "%~1"=="test" goto test

rem oleacc.dll serves screen readers only, so it loads when one first asks about the window.
set ACCESS=imm32.lib oleacc.lib oleaut32.lib delayimp.lib /DELAYLOAD:oleacc.dll
rem People open the exe from their Downloads folder, so its DLLs come from System32 only.
set SYSTEM_DLLS=/DEPENDENTLOADFLAG:0x800
if not exist build\obj mkdir build\obj
rc /nologo /fo build\obj\notch.res src\notch.rc || exit /b 1
cl %CFLAGS% /MP /Fobuild\obj\ /Febuild\SimpleNotchMusic.exe src\*.cpp build\obj\notch.res /link /SUBSYSTEM:WINDOWS /MANIFEST:NO %SYSTEM_DLLS% %LIBS% %ACCESS% || exit /b 1
exit /b 0

:test
if not exist build\obj\tests mkdir build\obj\tests
cl %CFLAGS% /Fobuild\obj\tests\ /Febuild\request_test.exe tests\request_test.cpp /link user32.lib || exit /b 1
build\request_test.exe || exit /b 1
cl %CFLAGS% /MP /Fobuild\obj\tests\ /Febuild\shots.exe tests\shots.cpp src\view.cpp src\draw.cpp /link %LIBS% || exit /b 1
build\shots.exe build\shots || exit /b 1
exit /b 0

:no_compiler
echo Visual Studio C++ build tools were not found. Install "Desktop development with C++".
exit /b 1
