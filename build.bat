@echo off
rem Builds FrameWarp-KCD2.addon64 and optionally runs unit tests (build.bat --tests).
rem Requires Visual Studio 2019 (16.11+) or 2022+ (or Build Tools) with C++ x64 tools,
rem plus Git with Git LFS.
setlocal

call "%~dp0scripts\fetch-deps.bat" || exit /b 1

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo Visual Studio was not found. Install Visual Studio or its Build Tools with the C++ workload.
    exit /b 1
)
set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo No Visual Studio installation with the C++ x64 tools was found.
    exit /b 1
)
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

cd /d "%~dp0"
if not exist build mkdir build
if not exist build\obj mkdir build\obj
if not exist build\minhook mkdir build\minhook

set "SL=deps\Streamline"
set "NGX=%SL%\external\ngx-sdk"
set "MH=deps\minhook"

if /i "%~1"=="--tests" goto :build_tests

echo [1/2] Compiling MinHook (x64)...
cl /nologo /c /O2 /MD /W3 /D_CRT_SECURE_NO_WARNINGS /I "%MH%\include" "%MH%\src\buffer.c" "%MH%\src\hook.c" "%MH%\src\trampoline.c" "%MH%\src\hde\hde64.c" /Fo:build\minhook\ || exit /b 1

echo [2/2] Compiling FrameWarp-KCD2.addon64 ...
cl /nologo /std:c++20 /O2 /EHsc /MD /LD /W3 /permissive- /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /I deps\reshade\include /I deps\imgui /I "%SL%\include" /I "%NGX%\include" /I "%MH%\include" src\framewarp_kcd2.cpp src\latewarp.cpp build\minhook\buffer.obj build\minhook\hook.obj build\minhook\trampoline.obj build\minhook\hde64.obj /Fo:build\obj\ /Fe:build\FrameWarp-KCD2.addon64 /link /NOLOGO /IMPLIB:build\FrameWarp-KCD2.lib "%NGX%\lib\Windows_x86_64\nvsdk_ngx_d.lib" d3d12.lib d3dcompiler.lib dxgi.lib dxguid.lib user32.lib advapi32.lib version.lib || exit /b 1

echo.
echo Built %~dp0build\FrameWarp-KCD2.addon64
if /i "%~1"=="--all" goto :build_tests
exit /b 0

:build_tests
echo [Tests] Compiling and running math/input unit tests...
cl /nologo /std:c++20 /O2 /EHsc /MD /W4 /permissive- /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /I src /I "%NGX%\include" tests\math_tests.cpp src\latewarp.cpp /Fo:build\obj\ /Fe:build\math_tests.exe /link /NOLOGO "%NGX%\lib\Windows_x86_64\nvsdk_ngx_d.lib" d3d12.lib advapi32.lib user32.lib || exit /b 1
build\math_tests.exe || exit /b 1
exit /b 0
