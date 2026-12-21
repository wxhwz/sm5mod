# Changelog / 更新日志

[English](#english) | [简体中文](#简体中文)

---

## English

### v0.2.2 (2026-12-22)

First unified public release of **SM5MOD**, consolidating display, high-FPS, graphics remastering, HD texture streaming, audio/video upgrades, *Special* content porting, and the in-game overlay menu into a single zero-config mod.

#### Highlights
- **Zero-Config Installation**: Added `dinput8.dll` pre-entry proxy loader—drop `dinput8.dll` and `_sm5mod/` into the game root and launch the game EXE directly.
- **Dual-Language PC Support**: Full support for both **English (`DW6_WIN.exe`)** and **Traditional Chinese (`SM5_WIN.exe`, including SafeDisc-packed and unpacked EXEs)** with isolated per-language configuration.
- **Display & UI**: Arbitrary resolutions (4K / Ultrawide), Borderless Fullscreen (`Alt+Enter`), Direct3D 9Ex, native 4K/ultrawide HUD scaling, game graphics option lock (`Display.LockGameGraphics`), lossless BMP screenshots (`F12`), and Windows IME/input fixes.
- **High FPS & Engine Fixes**: Unlocked >60 FPS with full camera, skeleton, cloth, particle, and shadow-rate interpolation, ~8.6× faster loading, engine bug fixes, and earliest-stage crash diagnostics (`logs/crashes/`).
- **Modern Graphics**: Extended draw distance, dual-cascade soft shadows (PCSS), hardware MSAA, NVIDIA DLSS / DLAA (via 64-bit `sm5dlss_host64.exe`), FP16 HDR & Bloom, GTAO, PBR materials, physical water, and StageProfile v2 (11 weather groups + 35 per-stage lighting profiles).
- **Audio & Video**: Float32 WASAPI mixer (BGM, 6-slot 3D voices, 228-channel HRTF SFX) and HEVC/MP4 HD cutscene playback via isolated `sm5codecs.dll`.
- **Optional Content & HD Packs**: Symmetric 4-layer `.portpak` VFS for PS2/PS3 *Special* content (35 maps, scenarios, 6 SP movesets & 18 HD weapons, 23-campaign Musou Mode, Meng Huo, Gallery, 43-track BGM) and `.sm5pak` HD texture & BC5 normal map streaming.
- **In-Game Overlay Menu (`Insert`)**: Mouse/keyboard & gamepad navigation, 4 presets (*Ultra / Balanced / Performance / Vanilla+*), English / 简体中文 / 繁體中文 UI, missing asset pack warnings, and live preview (`Alt` / `L3`).

---

## 简体中文

### v0.2.2 (2026-12-22)

**SM5MOD** 首个统一重构公开发布版本，将显示修复、高帧率插值、现代画质重制、高清材质流式加载、音视频升级、*Special* 内容移植与游戏内叠加菜单整合为单一零配置 Mod。

#### 主要内容
- **零配置直接启动**：新增 `dinput8.dll` 入口前代理加载器，将 `dinput8.dll` 与 `_sm5mod/` 放入游戏根目录即可直接双击游戏 EXE 运行。
- **双语 PC 版全量支持**：完整适配**繁体中文版（`SM5_WIN.exe`，兼容原版 SafeDisc 加密版及脱壳版）**与**英文版（`DW6_WIN.exe`）**，各语言配置自动隔离。
- **显示与界面**：支持任意分辨率（4K / 超宽屏）、无边框全屏（`Alt+Enter`）、Direct3D 9Ex、4K/超宽屏 HUD 自适应、原版画质选项锁定（`Display.LockGameGraphics`）、无损 BMP 截图（`F12`）与 Windows 输入法修复。
- **高帧率与引擎修复**：突破 60 FPS 并实现相机 / 骨骼 / 布料 / 特效 / 阴影刷新率解耦插值、载入提速约 8.6 倍、多项原版引擎缺陷修复与全阶段崩溃报告（`logs/crashes/`）。
- **现代画质重制**：大幅扩展视距、双级联软阴影（PCSS）、硬件 MSAA、NVIDIA DLSS / DLAA（通过 64 位 `sm5dlss_host64.exe`）、FP16 HDR 与泛光、GTAO、PBR 材质、物理水面，以及 StageProfile v2（11 天气分组 + 35 单关卡光影配置）。
- **音视频升级**：Float32 WASAPI 混音器（BGM、6 路 3D 语音、228 声道 HRTF 音效）与独立 `sm5codecs.dll` 高清 HEVC/MP4 播片引擎。
- **可选内容与高清材质包**：对称四层 `.portpak` 虚拟文件系统（支持 PS2/PS3 *Special* 35 地图、剧本、6 名 SP 武将模组与 18 把高清武器、23 人无双模式、孟获、扩展鉴赏、43 曲 BGM）以及 `.sm5pak` 高清材质与 BC5 法线流式加载。
- **游戏内叠加菜单（`Insert`）**：支持键鼠与手柄操作、4 档画质预设（*极致 / 均衡 / 性能 / 原版增强*）、简体中文 / 繁體中文 / English 实时切换、缺失资产包提示与按住 `Alt` / `L3` 临时隐藏对比。
