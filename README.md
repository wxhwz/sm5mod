# SM5MOD

**English** | [简体中文](README.zh-CN.md)

An all-in-one modern enhancement, high-FPS, remastered graphics, and *Special* content port mod for **Dynasty Warriors 6 / Shin Sangoku Musou 5** (PC).

---

## Screenshots

| 4K High-FPS Remastered Graphics & HD Textures | In-Game Overlay Menu (`Insert`) |
| :---: | :---: |
| ![4K Remastered Gameplay](assets/screenshot_gameplay.jpg) | ![In-Game Overlay Menu](assets/screenshot_menu.jpg) |

---

## Supported Game Versions

- **English PC**: `DW6_WIN.exe`
- **Traditional Chinese PC**: `SM5_WIN.exe` (including SafeDisc-packed and unpacked EXEs)

---

## Features

- **Display & HUD**: Arbitrary resolutions (4K & Ultrawide), Borderless Fullscreen (`Alt+Enter`), Direct3D 9Ex, native 4K/ultrawide HUD adaptation, and Windows IME/input fixes.
- **High FPS & Performance**: Smooth >60 FPS gameplay with camera, skeleton, cloth, and particle interpolation, ~8.6× faster loading, engine bug fixes, and built-in crash reports.
- **Modern Graphics**: Extended draw distance, dual-cascade soft shadows (PCSS), MSAA, NVIDIA DLSS / DLAA (RTX GPUs), FP16 HDR & Bloom, GTAO, PBR materials, physical water reflections/refractions, and per-stage lighting profiles.
- **Upgraded Audio & Video**: Float32 WASAPI mixer (BGM, 6-slot 3D voices, 228-channel HRTF SFX) and hardware-friendly HEVC/MP4 HD cutscene playback.
- **PS2/PS3 *Special* Content Port** *(optional pack)*: 35 stages, *Special* scenarios, 6 SP character movesets & 18 HD weapons, expanded 23-campaign Musou Mode, Meng Huo, extended Gallery, and 43-track BGM.
- **In-Game Overlay Menu (`Insert`)**: Adjust settings live with mouse/keyboard or gamepad, switch between 4 presets (*Ultra / Balanced / Performance / Vanilla+*), and switch UI language (*English / 简体中文 / 繁體中文*).

---

## Installation

1. **Extract the Core Package** into your game root folder (where `DW6_WIN.exe` or `SM5_WIN.exe` is located).
2. *(Optional)* Extract any optional asset packs into `_sm5mod\` as shown below.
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
    │   ├── lang/                # Overlay UI translations
    │   └── presets/             # Ultra / Balanced / Performance / Vanilla+
    ├── packs/                   # [Optional] Shared Special content & HD .sm5pak packs
    ├── packs_en/                # [Optional] English Special content pack (use packs_tw/ for TC)
    └── movies_en/               # [Optional] English HD cutscenes (use movies_tw/ for TC)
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
  This simply means the optional *Special* content or HD texture packs are not installed. You can either install those packs or disable the corresponding option in the menu.
- **DLSS / DLAA is greyed out or unavailable.**
  DLSS / DLAA requires an NVIDIA RTX GPU with up-to-date drivers and cannot be enabled simultaneously with MSAA.
- **The game crashed—how do I report a bug?**
  Open an issue on [GitHub](https://github.com/wxhwz/sm5mod) and attach `_sm5mod\sm5mod.log` along with the latest report from `_sm5mod\logs\crashes\`.
