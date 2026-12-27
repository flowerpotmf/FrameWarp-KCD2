# Frame Warp for Kingdom Come: Deliverance II (CryEngine / DX12)

[![Fuel AI Tokens for More Mods](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Fuel%20AI%20Tokens%20for%20More%20Mods-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/flowerpotmf)

A ReShade 6.9.1+ add-on that brings **Reflex 2-style Frame Warp** (late-stage camera reprojection) to **Kingdom Come: Deliverance II** (CryEngine / DX12), engineered to work cleanly alongside:

- **[KCD2 - Native DLSS Frame Generation (DLSS 4 / MFG)](https://www.nexusmods.com/kingdomcomedeliverance2/mods/3942)** (`KCD2FrameGeneration` + NVIDIA Streamline 2.14.x)
- **[RenoDX - HDR - Tonemap - Bloom - Color Grade](https://www.nexusmods.com/kingdomcomedeliverance2/mods/354)** (`renodx-kingdomcome2.addon64`, scRGB FP16 HDR)

---

## Origin & Attribution

This project is built upon **[chasmlol/reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade)** (MIT License), which pioneered Reflex 2 Frame Warp as a ReShade add-on for **Cyberpunk 2077** (REDengine).

Because **Kingdom Come: Deliverance II** runs on **CryEngine** with a different input stack, coordinate system, Streamline integration, and RenoDX HDR pipeline, this mod extends and adapts that core architecture with CryEngine-specific systems:

- **Dynamic Streamline 2.14 Interception** (`src/streamline_hooks.h`) for `KCD2FrameGeneration`'s runtime-loaded `sl.interposer.dll`
- **CryEngine Right-Handed Reversed-Z Camera Math** (`src/camera_math.h`)
- **DirectInput8 + High-Priority Raw Input Synchronization** (`src/cryengine_input.h`)
- **Clean Rotation Warp Compute Engine + Elastic Peripheral Edge Cushion + 4-Frame Temporal Edge History** (`src/framewarp_kcd2.cpp`)
- **Live CryEngine Auto-FOV Overscan (`cl_fov` + `r_DrawNearFoV`)** (`src/cry_fov.h`) for 0% net zoom and 0% edge blur
- **RenoDX HDR Compatibility & DLSS-G HUD Separation Restoration** (`src/framewarp_kcd2.cpp`)

---

## How It Works

### 1. Late-Stage Camera Reprojection (Frame Warp)
When you turn the mouse — especially with DLSS Frame Generation / Multi-Frame Generation (2×–4×) enabled — the frame being presented on screen was rendered using mouse input from 30–60+ ms earlier. Frame Warp captures sub-millisecond hardware mouse motion on a dedicated high-priority Raw Input thread (`RIDEV_INPUTSINK`), synchronizes the exact counts CryEngine consumed via `DirectInput8` hooks (`IDirectInputDevice8::{GetDeviceState, GetDeviceData}`), self-calibrates your exact CryEngine sensitivity (`deg/count`), and reprojects every presented frame (both real and DLSS-G generated) to your **latest mouse angle right before display scanout**.

- **Viewmodel Exclusion**: Uses CryEngine's reversed-Z depth buffer (`0.75 m` default) to keep Henry's hands, weapons, shield, and bow steady without warping or smearing.
- **Zero-Drift Draw Ahead**: Optionally feeds a small velocity-matched lead (`PgUp`/`PgDn`, default `0.65`, strictly capped below `Max warp angle`) into KCD2's camera turn so the engine renders ahead of steady pans, dramatically reducing edge disocclusion without stop-turn rubber-banding.
- **Clean Warp Engine (Default)**: A custom D3D12 compute reprojection pass that replaces `nvngx_latewarp.dll`'s scatter-warp and dithered hole-fill border with crisp bilinear homography reprojection — and works out of the box **without** requiring `nvngx_latewarp.dll`. (NVIDIA's `nvngx_latewarp.dll` remains selectable as an optional engine in ReShade.)

### 2. Zero-Zoom Edge Handling (Elastic Cushion & Live Auto-FOV Overscan)
Two complementary methods eliminate stretched/blurred monitor edges without zooming in your view:

- **Elastic Edge Cushion (Default, 0% Overscan)**: Keeps the central ~80% of the screen 100% rigid (exact aim responsiveness, 0% zoom) and applies a C¹-continuous monotonic cushion across the outermost peripheral border to absorb turn overflow cleanly with real sharp textures instead of smeared streaks.
- **Live Auto-FOV Overscan (`4%`–`6%` Recommended for 0% Edge Blur)**: Dynamically locates CryEngine's `gEnv->pConsole` in `WHGame.dll` via a patch-resilient PE XREF scan of `"cl_fov"` (no hardcoded offsets) and automatically raises both `cl_fov` and `r_DrawNearFoV` (hands/weapons) on the fly by the exact factor matching your overscan crop.
  - Visible framing stays at **0.0% net zoom** (live-tracked every frame via `tan(base_fov/2) / tan(actual_fov/2)` so there is zero zoom jump during KCD2's FOV blend ramp, and narrow cutscenes / bow aiming / horse-dash FOV changes are preserved cleanly).
  - Because CryEngine actually renders an extra ~50–75 px margin along all four borders, **both Frame Warp's turn margin and DLSS-G's own edge-disocclusion blur stay completely off-screen**.
  - Restores your exact original `cl_fov` and `r_DrawNearFoV` automatically whenever Frame Warp is toggled OFF (`F10`), overscan is set to `0%`, or the game exits.

### 3. Working with DLSS 4 Native Frame Gen + RenoDX HDR
When **RenoDX HDR** is installed alongside **KCD2 - Native DLSS Frame Generation**, RenoDX upgrades KCD2's render target to scRGB FP16 (`DXGI_FORMAT_R16G16B16A16_FLOAT`) while the presentation swapchain is HDR10 PQ (`DXGI_FORMAT_R10G10B10A2_UNORM`). Because of that format mismatch, `KCD2FrameGeneration` skips its native HUD capture and passes `HUDLessColor = null` and `UIAlpha = null` to Streamline — causing DLSS-G itself to blur and smear around the compass and health bar on generated frames.

FrameWarp solves this cleanly for **both** DLSS-G and Frame Warp:
- Intercepts KCD2's final HUD composite shaders (`0x7E3AC33A`, `0xD08FBEE8`, `0x655A1131`) via ReShade D3D12 hooks to capture KCD2's raw HUD-less world (`Tx2Tx_Source`) and UI layer (`UITex_Source`).
- Auto-calibrates a power-law + 16-bin PQ residual LUT against RenoDX's `SwapChainPass` so the reconstructed HUD-less world matches RenoDX's exact tonemapping and brightness across shadows, midtones, and highlights.
- **Restores DLSS-G HUD separation** by injecting the calibrated `HUDLessColor` and `UIAlpha` directly back into Streamline's `slSetTagForFrame` — eliminating DLSS-G's HUD blur halo under RenoDX even when Frame Warp itself is toggled OFF.
- **World-Space Text, Vignette, & OSD Handling**:
  - Floating 3D world-space NPC speech barks above heads are deterministically baked into `HUDLessColor` (using KCD2's exact `final_0x7E3AC33A` Reinhard blend) with `UIAlpha = 0`, keeping NPC speech text solid, opaque, and locked to NPCs' heads whether standing still, walking, or panning.
  - Smooth full-screen vignettes (low-stamina greyout, blood, drunk tint) are automatically rejected from HUD zones so screen-wide tints never show rectangular seams.
  - The top-right stats OSD is separated per-pixel from the OSD-free `Tx2Tx_Source` so its background warps and scales seamlessly with the rest of the screen.

---

## Requirements & Recommended Mod Stack

Install these prerequisite mods first (none of their files are modified by FrameWarp):

1. **NVIDIA RTX GPU** with current Game Ready drivers (RTX 40/50 series for DLSS Frame Generation / DLSS 4 Multi-Frame Generation; any RTX GPU for Warp-only mode).
2. **[ReShade 6.9.1+ (with full add-on support)](https://reshade.me/)** installed to `KingdomComeDeliverance2\Bin\Win64MasterMasterSteamPGO\` (`dxgi.dll`, DirectX 12).
3. **[KCD2 - Native DLSS Frame Generation](https://www.nexusmods.com/kingdomcomedeliverance2/mods/3942)** (`d3d12.dll` + `KCD2FrameGeneration\`) — **Required**, as it provides Streamline 2.14 camera matrices, depth buffers, and frame tokens. Enable DLSS + Frame Generation in KCD2's graphics settings.
4. **[RenoDX - HDR - Tonemap - Bloom - Color Grade](https://www.nexusmods.com/kingdomcomedeliverance2/mods/354)** (`renodx-kingdomcome2.addon64`) — **Optional / Fully Supported** (both SDR and RenoDX HDR work out of the box).
5. *(Optional)* **`nvngx_latewarp.dll`** — **Not required** for the default **FrameWarp clean warp** engine. Only needed if you want to switch to the optional `NVIDIA Latewarp` engine in ReShade; it is not redistributed here and can be copied from a local Steam install of *THE FINALS* (`install.bat` auto-detects it if present).

---

## Installation

### Option A: Prebuilt Release (Easiest)
1. Download `FrameWarp-KCD2.addon64` from the [Releases](https://github.com/flowerpotmf/FrameWarp-KCD2/releases) page.
2. Drop `FrameWarp-KCD2.addon64` directly into your KCD2 binary folder:
   ```text
   <SteamLibrary>\steamapps\common\KingdomComeDeliverance2\Bin\Win64MasterMasterSteamPGO\
   ```
   *(Alongside `KingdomCome.exe`, `dxgi.dll`, `d3d12.dll`, and `renodx-kingdomcome2.addon64`.)*

### Option B: Build & Install From Source
Prerequisites: Visual Studio 2019 (16.11+) or 2022+ (or Build Tools) with the **C++ x64** workload, plus Git with Git LFS.

```bat
build.bat --all    :: Fetches deps, builds build\FrameWarp-KCD2.addon64, and runs unit tests
install.bat        :: Auto-detects KCD2 and copies FrameWarp-KCD2.addon64 (and optional nvngx_latewarp.dll)
```

To uninstall later:
```bat
install.bat --uninstall
```

---

## Usage & Recommended Settings

1. Launch KCD2 with **DLSS** and **Frame Generation** enabled in-game (DLSS 4 / MFG 2×–4× or Dynamic via `KCD2FrameGeneration.ini`).
2. Load into first-person gameplay and move your mouse smoothly for ~1–2 seconds so FrameWarp self-calibrates your CryEngine sensitivity (the top-right counter switches from `ON (calibrating mouse...)` to `ON`).
3. Press **`F10`** at any time during gameplay to toggle Frame Warp **ON / OFF**.
4. Open ReShade (**`Home`**) → **Add-ons** → **Frame Warp (KCD2)** to tune settings:

| Setting | Recommended | What it does |
| --- | --- | --- |
| **Frame Warp (F10)** | `ON` | Master toggle (automatically restores KCD2 FOV when OFF). |
| **Warp engine** | `FrameWarp clean warp` | Custom bilinear rotation warp (no dithered border, no `nvngx_latewarp.dll` needed). |
| **Restore DLSS-G HUD separation (RenoDX)** | `ON` | Feeds calibrated `HUDLessColor` + `UIAlpha` back into Streamline under RenoDX HDR, eliminating DLSS-G HUD blur halos even with Frame Warp OFF. |
| **DLSS Frame Generation under Warp** | `ON` (or `OFF` for Warp-only) | Warps all real + DLSS-G generated frames. Uncheck to pause DLSS-G synthesis for pure Warp-only mode while keeping camera/depth tags active. |
| **Edge fill mode** | `Elastic edge cushion` | Smooth C¹ peripheral edge cushion with zero smeared streaks and 0% zoom. |
| **Auto-compensate KCD2 FOV (0% zoom overscan)** | `ON` | Live-adjusts KCD2's `cl_fov` and `r_DrawNearFoV` to match `Edge crop (overscan)` for 0% net zoom. |
| **Edge crop (overscan)** | `4%` or `6%` (with Auto-FOV) / `0%` (without) | Click **`4%`** or **`6%`** with Auto-FOV ON to push both Frame Warp and DLSS-G edge blur completely off-screen with 0% net zoom. Click **`0%`** for pure elastic cushion. |
| **Max warp angle** | `3.5 deg` | Smoothly caps true spherical warp angle across real + FG frames. |
| **Draw ahead (PgUp/PgDn)** | `0.65` | Zero-drift camera lead via DirectInput8 to reduce turn disocclusion. |
| **Viewmodel exclusion (m)** | `0.75 m` | Keeps Henry's hands, weapons, and bow steady during turns (`0` disables). |

### Verifying in `ReShade.log`
Open `Bin\Win64MasterMasterSteamPGO\ReShade.log` and confirm:
- `Frame Warp KCD2: hooked ... Streamline exports in sl.interposer.dll`
- `Frame Warp KCD2: DirectInput8 mouse hooks installed`
- `Frame Warp KCD2: captured KCD2 UITex_Source (t1) ...` and `captured KCD2 Tx2Tx_Source (t0 HUD-less) ...`
- `Frame Warp KCD2: restored DLSS-G HUD separation under RenoDX ...` *(when RenoDX HDR is active)*
- `Frame Warp KCD2: CryEngine FOV bridge resolved ...` *(when Auto-FOV overscan is active)*
- `Frame Warp KCD2 matrix check: ... avg 0.07 px` *(exact alignment with CryEngine's `clipToPrevClip`)*

---

## Building & Running Tests

```bat
build.bat          :: Builds build\FrameWarp-KCD2.addon64
build.bat --tests  :: Compiles and runs unit tests (build\math_tests.exe)
build.bat --all    :: Builds the add-on AND runs all unit tests
```

`scripts\fetch-deps.bat` automatically fetches ReShade `v6.9.1` headers, Dear ImGui `1.93.1` (`IMGUI_VERSION_NUM 19310`), NVIDIA Streamline `v2.14.16` headers + NGX SDK (`nvsdk_ngx_d.lib`), and MinHook into `deps\`.

---

## Support Future Mods & Updates

This mod is 100% free and open-source (MIT) — no paywalls or locked features.

Deep engine work like reverse-engineering CryEngine's DX12/CVar pipeline, calibrating RenoDX HDR HUD separation, and iterating through live shader and Streamline debugging burns through a lot of AI coding tokens. If Frame Warp made your playthrough noticeably smoother and you'd like to help fuel what comes next — keeping KCD2 compatible across game patches and bringing free Frame Warp, HDR, and engine mods to more games — every contribution goes directly toward token budgets for future open-source releases:

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Fuel%20AI%20Tokens%20for%20More%20Mods-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/flowerpotmf)

---

## Credits & Licenses

- **[chasmlol/reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade)** — original Reflex 2 Frame Warp ReShade architecture for Cyberpunk 2077 (MIT License)
- **[KCD2 - Native DLSS Frame Generation](https://www.nexusmods.com/kingdomcomedeliverance2/mods/3942)** — native Streamline / DLSS 4 Frame Generation integration for KCD2
- **[RenoDX for KCD2](https://www.nexusmods.com/kingdomcomedeliverance2/mods/354)** — native HDR pipeline & shader references
- **[ReShade](https://reshade.me/)**, **[Dear ImGui](https://github.com/ocornut/imgui)**, **[MinHook](https://github.com/TsudaKageyu/minhook)**, **[NVIDIA Streamline & NGX SDK](https://github.com/NVIDIA-RTX/Streamline)**

Licensed under the [MIT License](LICENSE).
