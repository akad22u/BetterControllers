@echo off
rem build.bat        -> BetterControllers.exe
rem build.bat test   -> build\test\BetterControllersTest.exe
setlocal
cd /d "%~dp0"
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
for /f "usebackq delims=" %%i in (`vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS echo Visual C++ build tools not found & exit /b 1
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul
set "OUT=BetterControllers.exe" & set "DEF=" & set "OBJ=build\release"
if "%1"=="test" set "OUT=build\test\BetterControllersTest.exe" & set "DEF=/DTESTING" & set "OBJ=build\test"
if not exist %OBJ% mkdir %OBJ%
rc /nologo /fo %OBJ%\app.res src\app.rc || exit /b 1
cl /nologo /MP /std:c++20 /utf-8 /EHsc /O2 /GL /Gy /MT /W4 /DUNICODE /D_UNICODE /DNOMINMAX /DNDEBUG %DEF% /Fo%OBJ%\ src\main.cpp src\devices.cpp src\engine.cpp src\vpad.cpp %OBJ%\app.res /Fe:%OUT% ^
 /link /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /MANIFEST:NO /DELAYLOAD:bthprops.cpl /DELAYLOAD:dwmapi.dll /DELAYLOAD:xinput1_4.dll delayimp.lib ^
 user32.lib gdi32.lib shell32.lib advapi32.lib ole32.lib oleaut32.lib d2d1.lib dwrite.lib dwmapi.lib cfgmgr32.lib hid.lib bthprops.lib xinput.lib windowsapp.lib
