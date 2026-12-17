@echo off
setlocal
cd /d "%~dp0"

set "VCVARS="
set "VSWHERE=C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
  for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
)
if defined VSPATH if exist "%VSPATH%\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%VSPATH%\VC\Auxiliary\Build\vcvars64.bat"
if not defined VCVARS set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
call "%VCVARS%" >nul
if errorlevel 1 (echo [build] vcvars64 failed & exit /b 1)

if not exist build mkdir build

echo [build] compiling TAP DLL...
cl /nologo /std:c++17 /utf-8 /O2 /Zi /MT /EHsc /W3 /DUNICODE /D_UNICODE /DNOMINMAX /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /LD Tap\Tap.cpp /Fe:build\SeamBarTap.dll /Fo:build\tap.obj /link /DLL /DEBUG /DEF:Tap\Tap.def ole32.lib oleaut32.lib user32.lib advapi32.lib
if errorlevel 1 exit /b 1

echo [build] resources...
copy /y App\app.rc build\app.rc >nul
copy /y App\app.manifest build\app.manifest >nul
copy /y App\SeamBar.ico build\SeamBar.ico >nul
pushd build
rc /nologo /fo app.res app.rc
if errorlevel 1 (popd & exit /b 1)
popd

echo [build] compiling main exe...
cl /nologo /std:c++17 /utf-8 /O2 /MT /EHsc /W3 /DUNICODE /D_UNICODE /DNOMINMAX /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /Fo:build\ /Fe:build\SeamBar.exe App\main.cpp App\Service.cpp App\Overlay.cpp App\Log.cpp build\app.res /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib ole32.lib dwmapi.lib advapi32.lib
if errorlevel 1 exit /b 1

echo [build] OK: build\SeamBar.exe
endlocal
