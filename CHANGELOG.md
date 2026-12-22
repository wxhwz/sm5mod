# Changelog / 更新日志

[English](#english) | [简体中文](#简体中文)

---

## English

### v0.2.3 (2026-12-22)

Major update to the **PortMod Self-Build Pipeline** and *Special* content runtime—slashing console ISO requirements from 5 cross-region discs down to **2 same-language ISOs** (+ 1 optional PSP ISO for Meng Huo) with direct read-only `.iso` streaming and zero developer/third-party dependencies.

#### Highlights
- **5 ISOs → 2–3 Same-Language ISOs**:
  - **English PC (`DW6_WIN.exe`)** and **Traditional Chinese PC (`SM5_WIN.exe`)** each build independently using only their own language's PC install + **2 required ISOs** (same-language PS2 *Special* + decrypted PS3 *Empires*, 41 officers / 523 entries)—zero cross-language discs required.
  - **Optional PSP Meng Huo (3-ISO Mode)**: Adding the optional 3rd PSP *Special* (Asia, `ULAS-42213`) ISO unlocks Meng Huo (`cid=41`, 42 officers / 556 entries, 638 voices, 299-row `BulletData`, skill tree & encyclopedia).
- **Direct Thread-Safe `.iso` Reading**: New pure-Python ISO9660/Joliet slice reader (`iso_source.py`) supporting PS2 DVD9 Layer 1 (`LINKMOV1.BIN`) and PS3 Level-3 Multi-Extent (`LINKDATA.BIN`) with zero 20 GB extraction required. Validates PS3 decryption via real file payloads (`PARAM.SFO`, `BGMLink.g1l`, `LINKDATA.BIN`) so `PS3Dec`-decrypted ISOs work out of the box.
- **Zero Commercial / Private Dependencies**:
  - Synthesizes all 6 SP officer 3-tier weapon cards directly from official PS3 HD T0 (`256×168`) + cropped PS2 T1/T2 (`128×83`).
  - Supports retail SafeDisc-packed `SM5_WIN.exe` out of the box, automatically falls back to high-quality Lanczos upscaling when CUDA AI-SR is absent, and falls back to stock Windows fonts (including `Microsoft JhengHei` / PS2 fallback banners) when third-party fonts are not installed.
- **Clean 2-ISO Runtime & Lossless Bidirectional Save Migration**:
  - Running without the optional PSP Meng Huo pack produces **0 errors, 0 warnings, and 0 missing-pack warning popups**, displaying only a subtle `OPTIONAL` note in the overlay menu.
  - `Content.EnableMengHuo=0` cleanly skips mounting `menghuo_*.portpak`, pre-validates `#9 skill.bin` and `#1564 BulletData`, and safely falls back `officer_names[331]` when needed.
  - Bidirectional `41 ↔ 42` Challenge Leaderboard & MidSave normalization lets players switch freely between 2-ISO and 3-ISO modes while preserving `SM5_portmod_ext.sav` v3 progress.
- **One-Click Builder & Clean Release Packaging**: Added `tools/build_portmod.bat` (interactive wizard + CLI passthrough), 1-second Preflight self-check, dual-mode `verify_packs.py` (`base`/`full`), `requirements.txt`, and `package_release.py --with-builder` with automated zero-dev-path and zero-copyright-asset auditing.

---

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

### v0.2.3 (2026-12-22)

**PortMod 自助构建管线**与 *Special* 运行时重磅升级——将构建所需镜像从 5 张跨区 ISO 大幅缩减为**对应语种 2 张必选 ISO + 1 张可选 PSP 孟获 ISO**，支持多线程零解压直读 `.iso`，彻底消除开发机与第三方商业字体/显卡强依赖。

#### 主要内容
- **5 张 ISO 缩减至 2–3 张同语种 ISO**：
  - **繁体中文 PC 版（`SM5_WIN.exe`）**与**英文 PC 版（`DW6_WIN.exe`）**均仅需各自对应语言 PC 原版 + **2 张同语种必选 ISO**（PS2 *Special* + 已解密 PS3 *Empires*），即可构建完整 41 武将 *Special* 基础包（523 项），**零跨语种光盘交叉依赖**。
  - **PSP 孟获完全可选（3-ISO 模式）**：额外提供第 3 张 PSP *Special* 亚版（`ULAS-42213`）ISO 即可解锁第 42 名武将「孟获」（556 项、638 条语音、299 行原生 `BulletData`、技能树与无双事典）。
- **多线程零解压直读 `.iso`**：新增纯 Python 零依赖 ISO9660 / Joliet 切片读取层（`iso_source.py`），完整支持 PS2 DVD9 双层 Layer 1（`LINKMOV1.BIN`）与 PS3 Level-3 多段 Multi-Extent（`LINKDATA.BIN`），无需提前解压 20 GB 镜像；通过真实载荷魔数（`PARAM.SFO` / `BGMLink.g1l` / `LINKDATA.BIN`）校验 PS3 解密态，完美兼容 `PS3Dec` 解密盘。
- **零商业字体 / 零私有依赖**：
  - 6 名 SP 武将 18 张官方武器卡直接由 PS3 高清 T0（`256×168`）与精准裁边 PS2 T1/T2（`128×83`）等比合成。
  - 原生兼容零售版 SafeDisc 加密 `SM5_WIN.exe`；无 CUDA/PyTorch 时自动降级高质量 Lanczos 升频；纯净 Windows 未装第三方商业字体时自动回退系统预装字体（繁中 `微軟正黑體` / 英文 PS2 回退横幅）并全部通过校验门禁。
- **2-ISO 洁净运行与双向无损存档迁移**：
  - 未安装可选 PSP 孟获包时，运行期 **0 错误、0 警告、0 误报缺失弹窗**，仅在叠加菜单 `EnableMengHuo` 项下展示温和的 `可选` 状态提示。
  - `Content.EnableMengHuo=0` 挂载期主动跳过 `menghuo_*.portpak`，前置校验 `#9 skill.bin` / `#1564 BulletData`，并安全兜底伊籍名称槽位。
  - 支持挑战榜与中途存档 `41 ↔ 42` 双向规范化，2-ISO 与 3-ISO 可随时无损切换并完整保留 `SM5_portmod_ext.sav` v3 进度。
- **一键构建器与纯净打包审计**：新增 `tools/build_portmod.bat`（双击向导 + 命令行透传）、1 秒 Preflight 自检、双模式 `verify_packs.py`（`base`/`full`）、`requirements.txt` 以及 `package_release.py --with-builder` 全量零硬路径/零版权资产审计。

---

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
