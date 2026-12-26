@echo off
rem Fetches third-party build dependencies into deps\ (not kept in git):
rem   - ReShade 6.9.1 add-on headers (BSD 3-Clause), matching KCD2's installed ReShade 6.9.1.
rem   - Dear ImGui 1.93.1 (MIT) at the exact commit ReShade 6.9.1 requires (IMGUI_VERSION_NUM 19310).
rem   - NVIDIA Streamline v2.14.16 headers + external/ngx-sdk (matches KCD2FrameGeneration's SL 2.14.16).
rem   - MinHook (BSD 2-Clause) for dynamic hooking of sl.interposer.dll and DirectInput8.
setlocal
set "DEPS=%~dp0..\deps"

where git >nul 2>nul || (echo Git was not found. Install Git for Windows. & exit /b 1)

if not exist "%DEPS%\reshade\include\reshade.hpp" (
    echo Fetching ReShade 6.9.1 add-on headers ...
    git clone --quiet --depth 1 --branch v6.9.1 --filter=blob:none --sparse -c advice.detachedHead=false -c core.longpaths=true https://github.com/crosire/reshade.git "%DEPS%\reshade" || exit /b 1
    git -C "%DEPS%\reshade" sparse-checkout set include || exit /b 1
)

if not exist "%DEPS%\imgui\imgui.h" (
    echo Fetching Dear ImGui 1.93.1 ^(commit 144727fa^)...
    git init --quiet "%DEPS%\imgui" || exit /b 1
    git -C "%DEPS%\imgui" config core.longpaths true || exit /b 1
    git -C "%DEPS%\imgui" fetch --quiet --depth 1 https://github.com/ocornut/imgui.git 144727fad6ded3055d388dadc4072c9c25ee1891 || exit /b 1
    git -C "%DEPS%\imgui" -c advice.detachedHead=false checkout --quiet FETCH_HEAD || exit /b 1
)

set "SL=%DEPS%\Streamline"
set "NGX=%SL%\external\ngx-sdk"
if not exist "%NGX%\include\nvsdk_ngx.h" (
    echo Fetching NVIDIA Streamline v2.14.16 headers and NGX SDK ...
    git lfs version >nul 2>nul || (echo Git LFS was not found. Install it ^(ships with Git for Windows^) and run again. & exit /b 1)
    git clone --quiet --depth 1 --branch v2.14.16 --filter=blob:none --sparse -c advice.detachedHead=false -c core.longpaths=true https://github.com/NVIDIA-RTX/Streamline.git "%SL%" || exit /b 1
    git -C "%SL%" sparse-checkout set include external/ngx-sdk || exit /b 1
)

for %%f in ("%NGX%\lib\Windows_x86_64\nvsdk_ngx_d.lib") do set "LIBSIZE=%%~zf"
if not defined LIBSIZE (echo %NGX%\lib\Windows_x86_64\nvsdk_ngx_d.lib is missing. Delete deps\Streamline and run again. & exit /b 1)
if %LIBSIZE% LSS 10000 (
    echo nvsdk_ngx_d.lib is a Git LFS pointer, not the real library.
    echo Run "git lfs install", delete deps\Streamline, and run again.
    exit /b 1
)

if not exist "%DEPS%\minhook\include\MinHook.h" (
    echo Fetching MinHook ...
    git clone --quiet --depth 1 -c advice.detachedHead=false https://github.com/TsudaKageyu/minhook.git "%DEPS%\minhook" || exit /b 1
)

exit /b 0
