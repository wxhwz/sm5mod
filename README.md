# SM5MOD

**English** | [简体中文](README.zh-CN.md)

**SM5MOD** is an all-in-one engine modernization, high-FPS overhaul, modern graphics remaster, audio/video upgrade, and console ***Special* content port** for **Dynasty Warriors 6 / Shin Sangoku Musou 5 (PC)**.

Everything is consolidated into a single zero-config `dinput8.dll` proxy + `_sm5mod/sm5mod.dll` installation—drop it into your game directory and launch the game EXE directly, with live configuration through a built-in in-game overlay menu (`Insert`).

---

## Screenshots

| 4K High-FPS Remastered Graphics & HD Textures | In-Game Overlay Menu (`Insert`) |
| :---: | :---: |
| ![4K Remastered Gameplay](assets/screenshot_gameplay.jpg) | ![In-Game Overlay Menu](assets/screenshot_menu.jpg) |

---

## Supported Game Versions

- **English PC**: `DW6_WIN.exe`
- **Traditional Chinese PC**: `SM5_WIN.exe` (fully compatible with both retail SafeDisc-packed and unpacked EXEs)

> **Tip (4GB LAA)**: If you enable modern graphics features (HDR, PBR, MSAA/DLSS) or HD texture packs, patching your game EXE to be Large-Address-Aware (`python _sm5mod\tools\patch_laa.py`) prevents 2 GB virtual-address out-of-memory crashes.

---

## Detailed Feature Overview

### Display, Resolution & HUD
- **Arbitrary Resolutions & Aspect Ratios**: Removes the vanilla 11-mode cap and natively supports 4K, 1440p, 21:9, and 32:9 displays.
- **Direct3D 9Ex & Borderless Fullscreen**: `D3DSWAPEFFECT_FLIPEX` presentation for Hardware Independent Flip, G-SYNC/VRR, instant Alt+Tab, and zero-reset `Alt+Enter` borderless/windowed toggling.
- **4K & Ultrawide HUD Adaptation**: Fixes 2D projection scaling at high resolutions and adapts all battle HUD elements, 16 frontend menus, loading screens, and movie subtitles for ultrawide monitors (`edge_anchored` / `center_16_9`).
- **Built-In Graphics Option Lock**: Automatically locks the vanilla PC graphics menu to optimal custom-high settings (while keeping vanilla MSAA off so modern AA/DLSS works cleanly).
- **Platform & Input Fixes**: Unicode window/dialog conversion, Windows IME/TSF popup blocking (automatically yielding when typing in the overlay), non-exclusive DirectInput8, keyboard fallback, and lossless asynchronous BMP screenshots (`F12`).

### High FPS, Fast Loading & Engine Fixes
- **Decoupled >60 FPS Gameplay**: Runs battle rendering at 120 / 144 / 165 / 240+ FPS (or uncapped) while keeping the 60 Hz game simulation stable, with full interpolation across 1P/2P cameras, character skeletons, cloth physics, particles/trails, water/wind shaders, and decoupled near/far shadow refresh rates.
- **~8.6× Faster Loading**: Direct lock-free `OVERLAPPED` `LINKDATA` reading, inline LZP2 decompression, 1 ms timer resolution, and synchronous AsyncIO D3D9 handshake pumping.
- **Vanilla Engine Bug Fixes & Diagnostics**: Expands BattleHeap to 24 MB to eliminate OOM crashes, fixes stage-init/weather-table/grid-clamp/base-spawn/musou-variant overflows and water-reflection artifacts, and includes an earliest-stage crash reporter (`_sm5mod\logs\crashes\`).

### Modern Graphics Remaster
- **Extended Draw Distance & Unit Cap**: Massively pushes back terrain, object, grass, and soldier pop-in, expands visible unit/slot/effect pools, and removes near-grass culling.
- **Dual-Cascade Soft Shadows (PCSS)**: Hardware-accelerated near/far shadow cascades with percentage-closer soft shadows, extended coverage, and prop/item shadows.
- **Modern Anti-Aliasing & Upscaling**: Choose between hardware **2x/4x/8x MSAA** (with Z-Replay) or **NVIDIA DLSS / DLAA** (for RTX GPUs via the 64-bit `sm5dlss_host64.exe` companion process with dynamic motion vectors).
- **Modern Lighting, Materials & Water**: FP16 HDR & 6-level Bloom (GT7/AgX tonemapping + CAS sharpening), GTAO ambient occlusion & contact shadows, GGX PBR shading with BC5 normal map support, physical water (refraction, SSR reflections, caustics, shoreline foam), atmospheric fog, and **StageProfile v2** (11 weather groups + 35 per-stage lighting/fog/water overrides).
- **HD Texture Streaming (`.sm5pak`)** *(optional pack)*: Progressive asynchronous mip streaming with companion BC5 normal maps feeding directly into the PBR shader pipeline.

### Audio & Video Overhaul
- **Float32 WASAPI Mixer**: Shared-mode Float32 audio backend with true-peak soft limiter (`-0.5 dBFS`), dual-deck BGM crossfading, 6 concurrent 3D battle voice channels (up from 2), and a 228-channel binaural HRTF sound-effect engine with outdoor battlefield reverb.
- **Console Combat SFX Profiles**: Switch between vanilla PC, PS3 *Empires*, and PS2 *Special* combat mix profiles with near-field melee/guard clarity and anti-clipping deduplication.
- **HD Video Engine**: Software HEVC/MP4 cutscene playback isolated in `sm5codecs.dll` with exact-FPS audio-clock PLL pacing and proper aspect-ratio framing.

### In-Game Overlay Menu (`Insert`)
- Full mouse/keyboard and gamepad (XInput + DirectInput) navigation with live search, 4 tuned presets (*Ultra / Balanced / Performance / Vanilla+*), an interactive 35-stage StageProfile table editor, hold `Alt` / `L3` peek-through preview, atomic config saving, and live switching between **English**, **简体中文**, and **繁體中文**.

---

## *Special* Content Port Guide (PS2 / PS3 / PSP)

The optional ***Special* Content Port** brings the complete console-exclusive content of *Dynasty Warriors 6: Special* (PS2/PSP) combined with HD assets from *Dynasty Warriors 6: Empires* (PS3) into the PC version.

### What Is Included

| Feature | 2-ISO Base Build *(41 Officers, 523 Entries)* | + Optional 3rd PSP ISO *(42 Officers, 556 Entries)* |
|---|---|---|
| **35 Battlefields** | All 5 PS2 *Special* stages (**Jiangdong**, **Hebei**, **Tong Gate**, **Ruxukou**, **Jieting**) with PS3 HD terrain/textures, water profiles & stage gimmicks + 7 reused-map variants | Same |
| **63 Scenarios & Event Engine** | Full PS2 *Special* 63-slot scenario engine, 18 new event opcodes, 20 factions, Hybrid/PurePC/ForceSP routing, 36×4 Free Mode layout & sidecar save v3 | +11 vanilla-stage Yi Ji (`cid 41 → 331`) compatibility patches for Meng Huo |
| **6 SP Movesets & 18 HD Weapons** | Unique PS2 *Special* movesets, 3-tier HD weapons, official weapon cards, VFX & SFX for **Zhang He**, **Cao Pi**, **Taishi Ci**, **Ling Tong**, **Ma Chao**, and **Yueying** | Same |
| **23-Campaign Musou Mode** | All 6 SP officer Musou campaigns, 7-character 3D selection ring, narration maps & expanded endings | Same |
| **Cutscenes, Gallery & BGM** | 63 subtitled *Special* cutscenes (60 fps subtitles + optional 63 HEVC 5.1 MP4s), 410-slot Gallery, 585 battle voice clips & **43-track BGM** (Tong Gate / Ruxukou / Jieting) | +53 Meng Huo voice clips (638 total) & expanded Gallery / Encyclopedia entries |
| **42nd Officer: Meng Huo** | *Not included* — clean 41-officer mode with zero warnings or popups | **Unlocked (`cid=41`)**: playable in Free & Challenge Mode with full moveset, 3-tier weapons, skill tree, encyclopedia & shout SE Bank |

### Required Discs (Zero Cross-Language Dependency)

Because SM5MOD does not redistribute copyrighted console assets, you build the *Special* packs locally from your own PC game + **2 same-language console ISOs** (plus an optional 3rd PSP ISO if you want Meng Huo). The builder reads `.iso` files directly in thread-safe read-only mode—**no 20 GB unpacking required**.

| Platform | Target Language | Reference ISO Filename | Reference Search Keyword | Role |
|---|---|---|---|---|
| **PS2** | English PC (`DW6_WIN.exe`) | `Dynasty Warriors 6 (USA).iso` *(SLUS-21774)* | `"dynasty warriors 6 ps2 rom"` | Required (2-ISO Base) |
| **PS3** *(Decrypted)* | English PC (`DW6_WIN.exe`) | `Dynasty Warriors 6 - Empires (Europe) (En,Fr,De).iso` *(BLES-00531)* | `"dynasty warriors 6 empires rom"` | Required (2-ISO Base) |
| **PS2** | Traditional Chinese PC (`SM5_WIN.exe`) | `Zhen San Guo Wu Shuang 5 Special (Taiwan).iso` *(SLAJ-35007)* | `"dynasty warriors 6 special ps2 rom"` | Required (2-ISO Base) |
| **PS3** *(Decrypted)* | Traditional Chinese PC (`SM5_WIN.exe`) | `Shin Sangoku Musou 5 - Empires (Asia).iso` *(BLAS-50114)* | `"dynasty warriors 6 empires rom"` | Required (2-ISO Base) |
| **PSP** | Both (EN & TC) | `Shin Sangoku Musou 5 Special (Asia).iso` *(ULAS-42213)* | `"Shin Sangoku Musou 5 Special (Asia) rom"` | Optional 3rd ISO (+Meng Huo) |

> **PS3 Decryption Note**: Raw Redump PS3 ISOs are AES-encrypted and cannot be read until decrypted. Use any one method:
> 1. **PS3Dec** *(fastest, keeps a single file)*: Decrypt your ISO with its disc key to produce a `.iso.dec` (or decrypted `.iso`) and pass it directly to `--ps3`.
> 2. **ExtractPS3ISO / 3k3y IsoTools**: Decrypt & extract to a folder containing `PS3_GAME\USRDIR\` and pass that folder to `--ps3`.
> 3. **RPCS3**: Decrypt/dump the disc and pass the decrypted `PS3_GAME\USRDIR\` folder to `--ps3`.

### How to Build the *Special* Packs

1. **Get the builder scripts** (choose either option):
   - **Option 1 — Git Clone**:
     ```bat
     git clone https://github.com/wxhwz/sm5mod.git
     cd sm5mod
     ```
     *(When building from a cloned repo, you can pass `--out-dir "<Game Root>\_sm5mod"` to output `packs/`, `packs_<lang>/`, and `movies_<lang>/` directly into your game's `_sm5mod\` folder, or copy the generated folders over afterward.)*
   - **Option 2 — Release Archive**: Download `SM5MOD-v0.2.3-core-with-builder.zip` and extract it directly into your game root folder (scripts live under `_sm5mod\tools\`).
2. **Install Python 3.9+** and the required packages:
   ```bat
   python -m pip install -r tools\port_assets\requirements.txt
   ```
   *(If extracted into your game root, use `_sm5mod\tools\port_assets\requirements.txt`.)*
3. **Place 3 external CLI tools** in `tools\bin\` (or `_sm5mod\tools\bin\`, or add them to your system `PATH`):
   - `texconv.exe` ([Microsoft DirectXTex](https://github.com/microsoft/DirectXTex/releases))
   - `ffmpeg.exe` and `ffprobe.exe` ([FFmpeg Windows Essentials](https://ffmpeg.org/download.html))
   - *No NVIDIA GPU, PyTorch, or third-party fonts are required—the builder automatically falls back to high-quality Lanczos upscaling and Windows system fonts.*
4. **Run the builder**:
   - **Interactive Wizard (Recommended)**: Double-click `tools\build_portmod.bat` (or `_sm5mod\tools\build_portmod.bat`) and follow the prompts (you can drag and drop `.iso` files directly into the window).
   - **Command Line (2-ISO Base, English)**:
     ```bat
     tools\build_portmod.bat --lang en --pc-dir "D:\PC\Dynasty Warriors 6" --ps2 "D:\ISOs\Dynasty Warriors 6 (USA).iso" --ps3 "D:\ISOs\Dynasty Warriors 6 - Empires (Europe) (En,Fr,De).iso.dec"
     ```
   - **Command Line (3-ISO + Meng Huo, English)**:
     ```bat
     tools\build_portmod.bat --lang en --pc-dir "D:\PC\Dynasty Warriors 6" --ps2 "D:\ISOs\Dynasty Warriors 6 (USA).iso" --ps3 "D:\ISOs\Dynasty Warriors 6 - Empires (Europe) (En,Fr,De).iso.dec" --psp "D:\ISOs\Shin Sangoku Musou 5 Special (Asia).iso"
     ```
   - **Useful optional flags**:
     - `--preflight-only`: 1-second environment, disc region, and PS3 decryption self-check
     - `--upgrade-stock-bgm-from-ps3`: also upgrade all 40 vanilla PC BGM tracks (0..39) from the PS3 disc
     - `--skip-movies`: skip transcoding the 63 English PS2 cutscenes (`movies_en/*.mp4`) to save time
     - `--clean-stale-menghuo`: automatically clean old 3-ISO packs when switching down to 2-ISO
     - `--out-dir <DIR>`: write generated `packs/`, `packs_<lang>/`, `movies_<lang>/`, and `work/` into a custom folder (e.g., `<Game Root>\_sm5mod`)

### Switching Between 2-ISO and 3-ISO & Save Safety
- **Lossless Bidirectional Save Migration**: Your extended progress (SP stages, Musou unlocks, Gallery/BGM unlocks, and Meng Huo stats/weapons) is stored in `SM5_portmod_ext.sav` alongside `save.dat`. You can freely upgrade from **2-ISO → 3-ISO** (by re-running with `--psp`) or downgrade from **3-ISO → 2-ISO** (with `--clean-stale-menghuo` or setting `EnableMengHuo=0` in the overlay menu) without losing progress or corrupting saves.
- **Common Build Troubleshooting**:
  - `PS3 ISO is ENCRYPTED`: Decrypt your PS3 `.iso` with `PS3Dec`, `ExtractPS3ISO`, or `RPCS3` first.
  - `region mismatch`: Ensure PC, PS2, and PS3 inputs match the same language (`--lang en` = EN PC + USA PS2 + EU PS3; `--lang tw` = TC PC + Taiwan PS2 + Asia PS3).
  - `Missing Python packages` / `Required tool not found`: Run `pip install -r tools\port_assets\requirements.txt` and place `texconv.exe`, `ffmpeg.exe`, `ffprobe.exe` in `tools\bin\` or on `PATH`.

---

## Installation

1. **Extract the Core Package** into your game root folder (where `DW6_WIN.exe` or `SM5_WIN.exe` is located).
2. *(Optional)* Build the *Special* content packs (above) or extract optional HD texture `.sm5pak` packs into `_sm5mod\packs\`.
3. **Launch the game EXE normally.** No external launcher is needed—`dinput8.dll` loads the mod automatically.

### Folder Layout

```text
<Game Root>/
├── DW6_WIN.exe (or SM5_WIN.exe)
├── dinput8.dll                  # Auto-loader proxy (required)
└── _sm5mod/
    ├── sm5mod.dll               # Main mod binary
    ├── sm5codecs.dll            # Audio/video codec module
    ├── sm5dlss_host64.exe       # 64-bit DLSS/DLAA helper (RTX GPUs)
    ├── config/
    │   ├── lang/                # Overlay UI translations (en-US / zh-CN / zh-TW)
    │   └── presets/             # Ultra / Balanced / Performance / Vanilla+
    ├── tools/                   # [With-Builder Release] Self-build scripts & requirements
    ├── packs/                   # [Optional] Shared Special packs & HD .sm5pak packs
    ├── packs_en/                # [Optional] English Special packs (packs_tw/ for TC)
    └── movies_en/               # [Optional] English HD cutscenes (movies_tw/ for TC)
```

> All optional packs are independent. You can run the **Core Package alone** for full graphics, high-FPS, HUD, audio, and bugfix improvements.

---

## Shortcuts

| Key | Action |
|---|---|
| `Insert` | Open / close the in-game mod menu |
| `Alt + Enter` | Toggle Borderless Fullscreen / Windowed |
| `F12` | Take a lossless BMP screenshot |
| Hold `Alt` *(or `L3`)* | Peek at the game behind the menu |

---

## FAQ & Troubleshooting

- **Where are my settings saved?**
  Default settings are built into the mod. Once you click **Save** in the in-game menu (`Insert`), your custom settings are saved to `_sm5mod\config\sm5mod.en.local.ini` (English) or `_sm5mod\config\sm5mod.ini` (Traditional Chinese), and custom stage lighting tweaks are saved to `_sm5mod\config\stage_profiles.ini`. Updating the mod will not overwrite your personal settings.
- **The menu warns about missing asset packs.**
  This simply means the optional *Special* content or HD texture packs are not installed. You can either build/install those packs or disable the corresponding option in the menu. *(Note: in 2-ISO mode without the optional PSP Meng Huo pack, no warning popup is shown.)*
- **DLSS / DLAA is greyed out or unavailable.**
  DLSS / DLAA requires an NVIDIA RTX GPU with up-to-date drivers and cannot be enabled simultaneously with MSAA.
- **The game crashed—how do I report a bug?**
  Open an issue on [GitHub](https://github.com/wxhwz/sm5mod) and attach `_sm5mod\sm5mod.log` along with the latest report from `_sm5mod\logs\crashes\`.
