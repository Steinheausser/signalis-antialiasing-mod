# SIGNALIS Anti-Aliasing Mod (FSR 4 / FSR 3.1 / DLSS Native AA)

> [!WARNING]
> **This is not the original art style.** Vanilla SIGNALIS intentionally renders without anti-aliasing for a raw, crisp PS1/retro look. This mod is **strictly for experimentation** and personal preference—expect temporal smoothing of raw pixel edges that differs from the developers' original presentation.

A **ReShade 6.x Add-on** (inspired by [Luma-Framework](https://github.com/Filoppi/Luma-Framework) and [OptiScaler](https://github.com/cdozdil/OptiScaler)) that adds **temporal Native Anti-Aliasing (DLAA)** to **SIGNALIS** using **AMD FSR 4**, **AMD FSR 3.1**, or **NVIDIA DLSS**—while keeping the game's `640×360` render grid and **coexisting seamlessly with [RenoDX HDR](https://github.com/clshortfuse/renodx)**.

> **Why does SIGNALIS need this?**  
> Vanilla SIGNALIS renders its 3D world directly into a `640×360` render target (`MainScreen`) with **no anti-aliasing** (`MSAA = 0`, no TAA/FXAA/SMAA). On modern high-resolution displays, thin 3D lines, diagonal edges, and distant geometry shimmer and crawl heavily whenever the camera moves.  
>
> Instead of upscaling away the retro pixel grid, this mod runs **1:1 Native AA (`640×360 → 640×360`)** *before* Bloom, Color Grading/RenoDX HDR, CRT scanlines, Film Grain, and UI—eliminating jagged edge crawling while keeping every chunky 360p pixel, scanline, and UI sprite intact.

---

## Visual Comparison (3× Nearest-Neighbor Zoom, `DET_Detention`)

![3x comparison grid of Vanilla 360p vs FSR 4.1.2 vs FSR 3.1.5 vs Moving Camera](docs/comparison_3x.png)

| Quadrant | Mode | Notes |
| :--- | :--- | :--- |
| **Top-Left** | **Vanilla 360p (No AA)** | Raw 3D render before post-processing — jagged stairsteps on the horizontal trim, broken/dotted thin diagonal grid lines, and heavy pixel crawl in motion. |
| **Top-Right** | **AMD FSR 4.1.2 Native AA (Static)** | `640×360 → 640×360` DLAA — continuous diagonal lines, smooth trim, cleaner `AEON-ANLAGE S-23` lettering, exact 360p pixel grid preserved. |
| **Bottom-Left** | **AMD FSR 3.1.5 Native AA (Static)** | `640×360 → 640×360` fallback for non-RDNA4 GPUs — eliminates aliasing (slightly softer than FSR 4.1.2). |
| **Bottom-Right** | **AMD FSR 4.1.2 Native AA (Moving Camera)** | Smooth 3D camera pan with hardware-depth motion vector reprojection (`MotionVectorFillCS`) — sharp edges with zero ghosting or smearing. |

*(Captures taken directly from the `640×360` `MainScreen` buffer before CRT/Bloom/Grain, brightness-boosted 2.5× so the dark Sierpinski wall edges are easy to inspect.)*

---

## Downloads

Download the ready-to-use release package from the **[GitHub Releases page](https://github.com/Steinheausser/signalis-antialiasing-mod/releases/latest)**:

- **`SIGNALIS-DLAA-v1.1.0.zip`** includes:
  - `signalis-dlaa.addon64` — The ReShade add-on
  - `amd_fidelityfx_loader_dx12.dll` — AMD FidelityFX SDK 2.0 loader
  - `amd_fidelityfx_upscaler_dx12.dll` — AMD FidelityFX SDK 2.0 upscaler (FSR 4.1.2 + FSR 3.1.5)
  - `README_INSTALL.txt` & `LICENSE`

---

## Installation Instructions

### Step 1: Install ReShade (with Full Add-on Support)
1. Download **ReShade with full add-on support** (v6.x, 64-bit) from **[https://reshade.me](https://reshade.me)** *(scroll down to the "Download ReShade with full add-on support" button — standard ReShade will NOT load `.addon64` files)*.
2. Run the ReShade installer, select `SIGNALIS.exe` (inside your SIGNALIS install folder), and choose **DirectX 10/11/12**.
   - *(Tip: If you already use **RenoDX HDR** via ReShade or [RHI](https://github.com/RankFTW/RHI), you already have ReShade with add-on support installed—skip straight to Step 3!)*

### Step 2 (Optional): Install RenoDX HDR for Unity Engine
This mod is designed and verified to work alongside **RenoDX HDR10**:
- Install **`renodx-unityengine.addon64`** into your SIGNALIS folder using either:
  - **[RenoDX Mods Wiki](https://github.com/clshortfuse/renodx/wiki/Mods)** / **[NotVoosh/renodx-unity](https://github.com/NotVoosh/renodx-unity)** (Unity Engine HDR addon), **or**
  - **[RHI — ReShade HDR Installer](https://github.com/RankFTW/RHI)** (automated 1-click installer for ReShade + RenoDX Unity Engine).

### Step 3: Install SIGNALIS Anti-Aliasing Mod
1. Download **`SIGNALIS-DLAA-v1.1.0.zip`** from **[Releases](https://github.com/Steinheausser/signalis-antialiasing-mod/releases/latest)**.
2. Extract **`signalis-dlaa.addon64`**, **`amd_fidelityfx_loader_dx12.dll`**, and **`amd_fidelityfx_upscaler_dx12.dll`** directly into your SIGNALIS game directory (the same folder as `SIGNALIS.exe` and `dxgi.dll`).
3. *(NVIDIA RTX users only)*: DLSS/DLAA automatically loads `_nvngx.dll` from your NVIDIA driver. No extra DLLs are required unless you want to drop a specific `nvngx_dlss.dll` / OptiScaler next to `SIGNALIS.exe`.

Your SIGNALIS folder should look like this:
```text
SIGNALIS/
├── SIGNALIS.exe
├── dxgi.dll                            (ReShade 6.x with full add-on support)
├── renodx-unityengine.addon64          (optional: RenoDX HDR)
├── signalis-dlaa.addon64               <-- from this mod
├── amd_fidelityfx_loader_dx12.dll      <-- from this mod
└── amd_fidelityfx_upscaler_dx12.dll    <-- from this mod
```

### Step 4: Launch & Configure In-Game
1. Launch SIGNALIS normally.
2. Press **`Home`** to open the ReShade overlay → go to the **Add-ons** tab → expand **SIGNALIS DLAA (FSR 4 / DLSS)**.
3. Verify the status line shows your active backend (e.g. `Status: FSR 4 (4.1.2 *)` on AMD RDNA 4, `DLSS (DLAA)` on NVIDIA RTX, or `FSR 3.1 (3.1.5)` fallback) and `3D Camera: ... (640x360 -> 640x360 Native AA)`.

#### Available Overlay Settings
- **Enable DLAA**: Instant live on/off A/B toggle.
- **Upscaler Backend**: `Auto (FSR 4 -> DLSS -> FSR 3.1)`, `FSR 4`, `DLSS`, `FSR 3.1`, or `Off`.
- **Linearize LDR to FP16 HDR** *(default: On)*: Converts the game's gamma-encoded scene buffer to linear FP16 before FSR 4 and back after for physically accurate anti-aliasing.
- **Unclipped HDR scene** *(default: On, restart to apply)*: The game renders in 8-bit and composites into `R16G16B16A16_UNORM`, which clips everything at SDR white before RenoDX sees it. This promotes those targets to FP16.
- **HDR Highlight Boost** *(default: 12, 1 = Off)*: Expands the brightest parts of the 3D scene (lamps, screens) before bloom and CRT. 2D art, text and menus are not touched, and the boost fades out when much of the frame is bright. Needs RenoDX for real HDR output; leave its Tone Mapper off "Vanilla", which clips at Game Brightness.
- **HDR Boost Start** *(default: 0.55)*: How bright a pixel must be before the boost begins.
- **Jitter Scale** *(default: `1.00`)*: Scales Halton sub-pixel jitter amplitude (`0.00–1.50`).
- **RCAS Sharpness** *(default: `-0.05` / Off)*: Set `≥ 0.0` to enable AMD RCAS sharpening (left off by default to avoid ringing on 360p pixel art).
- **DLSS Preset** *(NVIDIA only)*: `Default`, `Preset E`, `Preset J`, or `Preset K`.

Settings are saved automatically in `ReShade.ini` under `[signalis-dlaa]` (leaving `[renodx]` untouched).

---

## How It Works Technically

1. **Unity IL2CPP Camera Bridge (`src/il2cpp_bridge.cpp`)**:
   - Connects directly to `GameAssembly.dll`'s IL2CPP C API on Unity's main thread (no BepInEx required).
   - Automatically detects the active 3D camera targeting `MainScreen`: the orthographic `Main Camera` used in normal gameplay, or a perspective one (e.g., `Camera_1` in cutscenes, `Camera Snowstorm` in first-person segments). The 2D UI, VHS, and overlay cameras are ignored: they are orthographic too, but the game never requests a depth texture on them.
   - Enables `DepthTextureMode.Depth | DepthTextureMode.MotionVectors`, applies Halton `(2, 3)` sub-pixel jitter to `Camera.projectionMatrix` (calibrated for Unity DX11's Y-inverted `RenderTexture`), preserves `Camera.nonJitteredProjectionMatrix`, and triggers temporal history resets on camera cuts/room transitions.
2. **Luma-Style Hardware-Depth Motion Vector Fill (`MotionVectorFillCS`)**:
   - Because SIGNALIS's custom shaders don't populate Unity's `_CameraDepthTexture` prepass, Unity's built-in `Internal-MotionVectors` pass outputs zero MVs for static geometry.
   - A DX11 compute shader reconstructs exact pixel-space camera motion vectors (`prevPx - currPx`) from the populated `640×360 R32G8X24` hardware depth buffer and `VP_prev * inv(VP_curr)` while preserving Unity's per-object motion vectors for dynamic/skinned meshes.
3. **DX11 → DX12 Interop & Per-Device Isolation (`src/d3d12_interop.cpp`, `src/fsr4_backend.cpp`, `src/dlss_backend.cpp`)**:
   - Stores backends per `reshade::api::device*` so Unity's secondary `VIDEO_SUPPORT` D3D11 device never collides with the main render device.
   - Intercepts `MainScreen` right after 3D rendering finishes and immediately before the first post-processing pass reads it as an SRV (`DSV == null`), ensuring Bloom, RenoDX HDR tonemapping, CRT scanlines, Film Grain, and UI are never smeared or interfered with.

---

## Building from Source

Requires **Windows 10/11**, **MSVC (Visual Studio 2022 / 18 x64)**, and **Windows 10/11 SDK**.
All required headers (`third_party/reshade`, `third_party/ffx_api`, `third_party/ngx`, `third_party/stb_image_write.h`) are included in the repository.

```bash
# From WSL (adjust MSVC_DIR / SDK paths in build.sh if needed):
./build.sh signalis_dlaa
```

Output: `build/signalis-dlaa.addon64`.

---

## Credits & Inspirations

- **[Luma-Framework](https://github.com/Filoppi/Luma-Framework)** (Filoppi & contributors) — Architectural inspiration for DX11→DX12 FidelityFX FSR 4 interop and hardware-depth `MotionVectorFill`.
- **[OptiScaler](https://github.com/cdozdil/OptiScaler)** — Inspiration for multi-upscaler DX11/DX12 bridging.
- **[ReShade](https://github.com/crosire/reshade)** (crosire) — Add-on API and ImGui overlay.
- **[RenoDX](https://github.com/clshortfuse/renodx)** (clshortfuse & NotVoosh) — Unity Engine HDR10 mod.
- **AMD FidelityFX SDK 2.0** & **NVIDIA DLSS / NGX SDK**.

## License

Source code is licensed under the [MIT License](LICENSE). Third-party headers and redistributable runtime DLLs remain subject to their respective licenses.
