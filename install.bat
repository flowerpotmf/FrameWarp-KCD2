@echo off
rem Installs FrameWarp-KCD2.addon64 (and locates nvngx_latewarp.dll from a local
rem install of THE FINALS if not already present) into Kingdom Come: Deliverance II.
rem
rem Usage:
rem   install.bat                          Auto-detect KCD2 Steam folder and install
rem   install.bat "C:\Path\To\Win64MasterMasterSteamPGO"   Install to custom path
rem   install.bat --uninstall              Remove FrameWarp-KCD2.addon64 from KCD2
setlocal EnableDelayedExpansion

set "UNINSTALL=0"
set "CUSTOM_DIR="
if /i "%~1"=="--uninstall" (
    set "UNINSTALL=1"
    set "CUSTOM_DIR=%~2"
) else if not "%~1"=="" (
    set "CUSTOM_DIR=%~1"
)

set "KCD2_BIN="
if defined CUSTOM_DIR (
    if exist "%CUSTOM_DIR%\KingdomCome.exe" set "KCD2_BIN=%CUSTOM_DIR%"
    if not defined KCD2_BIN if exist "%CUSTOM_DIR%\Bin\Win64MasterMasterSteamPGO\KingdomCome.exe" set "KCD2_BIN=%CUSTOM_DIR%\Bin\Win64MasterMasterSteamPGO"
)

if not defined KCD2_BIN (
    for %%D in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do (
        if not defined KCD2_BIN if exist "%%D:\Program Files (x86)\Steam\steamapps\common\KingdomComeDeliverance2\Bin\Win64MasterMasterSteamPGO\KingdomCome.exe" (
            set "KCD2_BIN=%%D:\Program Files (x86)\Steam\steamapps\common\KingdomComeDeliverance2\Bin\Win64MasterMasterSteamPGO"
        )
        if not defined KCD2_BIN if exist "%%D:\SteamLibrary\steamapps\common\KingdomComeDeliverance2\Bin\Win64MasterMasterSteamPGO\KingdomCome.exe" (
            set "KCD2_BIN=%%D:\SteamLibrary\steamapps\common\KingdomComeDeliverance2\Bin\Win64MasterMasterSteamPGO"
        )
        if not defined KCD2_BIN if exist "%%D:\Steam\steamapps\common\KingdomComeDeliverance2\Bin\Win64MasterMasterSteamPGO\KingdomCome.exe" (
            set "KCD2_BIN=%%D:\Steam\steamapps\common\KingdomComeDeliverance2\Bin\Win64MasterMasterSteamPGO"
        )
    )
)

if not defined KCD2_BIN (
    echo ERROR: Could not locate KingdomCome.exe.
    echo Pass the path to Bin\Win64MasterMasterSteamPGO explicitly:
    echo   install.bat "C:\Program Files (x86)\Steam\steamapps\common\KingdomComeDeliverance2\Bin\Win64MasterMasterSteamPGO"
    exit /b 1
)

echo Target KCD2 folder: %KCD2_BIN%

if "%UNINSTALL%"=="1" (
    if exist "!KCD2_BIN!\FrameWarp-KCD2.addon64" (
        del /f /q "!KCD2_BIN!\FrameWarp-KCD2.addon64" || exit /b 1
        echo Removed FrameWarp-KCD2.addon64.
    ) else (
        echo FrameWarp-KCD2.addon64 was not installed.
    )
    echo Note: nvngx_latewarp.dll, ReShade, RenoDX, and KCD2FrameGeneration were left untouched.
    exit /b 0
)

set "ADDON_SRC=%~dp0build\FrameWarp-KCD2.addon64"
if not exist "%ADDON_SRC%" (
    echo ERROR: %ADDON_SRC% not found. Run build.bat first.
    exit /b 1
)

echo.
echo Checking installed prerequisite mods ^(none will be modified^):
if exist "%KCD2_BIN%\dxgi.dll" (
    echo   [OK] ReShade ^(dxgi.dll^) detected
) else (
    echo   [WARN] dxgi.dll ^(ReShade with full add-on support^) not found in KCD2 folder!
)
if exist "%KCD2_BIN%\renodx-kingdomcome2.addon64" (
    echo   [OK] RenoDX HDR ^(renodx-kingdomcome2.addon64^) detected ^(scRGB FP16 HDR supported^)
)
if exist "%KCD2_BIN%\KCD2FrameGeneration\KCD2FrameGeneration.dll" (
    echo   [OK] KCD2 - Native DLSS Frame Generation detected
) else (
    echo   [WARN] KCD2FrameGeneration\KCD2FrameGeneration.dll not found!
    echo          FrameWarp requires KCD2 - Native DLSS Frame Generation ^(Nexus mod 3942^) to provide camera, depth, and HUD tags.
)

echo.
echo Copying FrameWarp-KCD2.addon64 ...
copy /y "%ADDON_SRC%" "%KCD2_BIN%\FrameWarp-KCD2.addon64" >nul || exit /b 1
echo   [OK] Installed %KCD2_BIN%\FrameWarp-KCD2.addon64

set "LW_SRC="
if exist "%KCD2_BIN%\nvngx_latewarp.dll" set "LW_SRC=%KCD2_BIN%\nvngx_latewarp.dll"
for %%D in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do (
    if not defined LW_SRC if exist "%%D:\Program Files (x86)\Steam\steamapps\common\The Finals\Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64\nvngx_latewarp.dll" (
        set "LW_SRC=%%D:\Program Files (x86)\Steam\steamapps\common\The Finals\Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64\nvngx_latewarp.dll"
    )
    if not defined LW_SRC if exist "%%D:\SteamLibrary\steamapps\common\The Finals\Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64\nvngx_latewarp.dll" (
        set "LW_SRC=%%D:\SteamLibrary\steamapps\common\The Finals\Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64\nvngx_latewarp.dll"
    )
    if not defined LW_SRC if exist "%%D:\Steam\steamapps\common\The Finals\Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64\nvngx_latewarp.dll" (
        set "LW_SRC=%%D:\Steam\steamapps\common\The Finals\Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64\nvngx_latewarp.dll"
    )
)

if defined LW_SRC (
    echo Using nvngx_latewarp.dll from:
    echo   !LW_SRC!
    if /i not "!LW_SRC!"=="!KCD2_BIN!\nvngx_latewarp.dll" (
        copy /y "!LW_SRC!" "!KCD2_BIN!\nvngx_latewarp.dll" >nul || exit /b 1
        echo   [OK] Copied to !KCD2_BIN!\nvngx_latewarp.dll
    ) else (
        echo   [OK] Present at !KCD2_BIN!\nvngx_latewarp.dll
    )
    if exist "!KCD2_BIN!\KCD2FrameGeneration\runtime" (
        copy /y "!LW_SRC!" "!KCD2_BIN!\KCD2FrameGeneration\runtime\nvngx_latewarp.dll" >nul || exit /b 1
        echo   [OK] Copied to !KCD2_BIN!\KCD2FrameGeneration\runtime\nvngx_latewarp.dll
    )
    if exist "!KCD2_BIN!\..\Win64Shared" (
        copy /y "!LW_SRC!" "!KCD2_BIN!\..\Win64Shared\nvngx_latewarp.dll" >nul || exit /b 1
        echo   [OK] Copied to !KCD2_BIN!\..\Win64Shared\nvngx_latewarp.dll
    )
) else (
    echo.
    echo   [ACTION NEEDED] nvngx_latewarp.dll was not found automatically.
    echo   Copy nvngx_latewarp.dll from THE FINALS ^(free on Steam^):
    echo     ^<SteamLibrary^>\steamapps\common\The Finals\Engine\Plugins\Runtime\Nvidia\StreamlineCore\Binaries\ThirdParty\Win64\nvngx_latewarp.dll
    echo   into BOTH:
    echo     !KCD2_BIN!\KCD2FrameGeneration\runtime\nvngx_latewarp.dll
    echo     !KCD2_BIN!\..\Win64Shared\nvngx_latewarp.dll
)

:done
echo.
echo Installation complete! Launch KCD2, press F10 in gameplay to toggle Frame Warp,
echo and open ReShade ^(Home^) -^> Add-ons -^> Frame Warp ^(KCD2^) to configure settings.
exit /b 0
