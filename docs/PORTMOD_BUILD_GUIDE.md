# SM5MOD PortMod Self-Build Guide / Special 资产包自助构建指南

[English](#english-guide) | [简体中文](#简体中文指南)

---

<a id="english-guide"></a>
## English Guide

Because SM5MOD does not redistribute copyrighted console game assets, the optional **PS2 / PS3 *Special* Content Port** packs (`packs/`, `packs_en/`, `packs_tw/`, `movies_en/`) are built locally from your own PC game installation and **2 console ISOs** (plus an optional 3rd PSP ISO if you want the 42nd officer, Meng Huo).

> **Direct `.iso` reading**: You do **not** need to unpack 20 GB of console archives. The builder reads PS2 (including DVD9 Layer 1), decrypted PS3 (including Level-3 Multi-Extent), and PSP `.iso` images directly in read-only mode, or extracted folders if you already unpacked them.

### 1. Required Discs / Sources

| Platform | Target PC Game | Reference ISO Filename | Reference Search Keyword | Role |
|---|---|---|---|---|
| **PS2** | English PC (`DW6_WIN.exe`) | `Dynasty Warriors 6 (USA).iso` (`SLUS-21774`) | `"dynasty warriors 6 ps2 rom"` | Required (2-ISO Base) |
| **PS3 (Decrypted)** | English PC (`DW6_WIN.exe`) | `Dynasty Warriors 6 - Empires (Europe) (En,Fr,De).iso` (`BLES-00531`) | `"dynasty warriors 6 empires rom"` | Required (2-ISO Base) |
| **PS2** | Traditional Chinese PC (`SM5_WIN.exe`) | `Zhen San Guo Wu Shuang 5 Special (Taiwan).iso` (`SLAJ-35007`) | `"dynasty warriors 6 special ps2 rom"` | Required (2-ISO Base) |
| **PS3 (Decrypted)** | Traditional Chinese PC (`SM5_WIN.exe`) | `Shin Sangoku Musou 5 - Empires (Asia).iso` (`BLAS-50114`) | `"dynasty warriors 6 empires rom"` | Required (2-ISO Base) |
| **PSP** | Both (EN & TC) | `Shin Sangoku Musou 5 Special (Asia).iso` (`ULAS-42213`) | `"Shin Sangoku Musou 5 Special (Asia) rom"` | Optional 3rd ISO (+Meng Huo) |

- **No cross-language discs required**: Building English needs zero Chinese discs; building Traditional Chinese needs zero English discs.
- **2-ISO vs. 3-ISO**: Everything except Meng Huo (all 35 stages including Jieting, 6 SP character movesets & 18 HD weapons, 23 Musou campaigns, *Special* scenarios, extended Gallery, 43-track BGM, and 63 English HD cutscenes) is included in the **2-ISO Base Build**. Adding the PSP ISO unlocks Meng Huo (character slot #42, playable in Free & Challenge Mode with 11 vanilla stage Yi Ji slot-remapping patches, 53 voice clips, and extended gallery/encyclopedia entries).

### 2. Decrypting Your PS3 ISO (If Needed)

Raw Redump PS3 ISOs are AES-encrypted and cannot be read until decrypted. Choose any one method:

1. **PS3Dec** *(fastest, keeps single `.iso` file)*: Decrypt your ISO with its disc key to produce a `.iso.dec` (or decrypted `.iso`). Pass that file directly to `--ps3`.
2. **ExtractPS3ISO / 3k3y IsoTools**: Decrypt and extract to a folder containing `PS3_GAME\USRDIR\`. Pass the disc root or `USRDIR` folder to `--ps3`.
3. **RPCS3**: Decrypt/dump the disc and pass the decrypted `PS3_GAME\USRDIR\` folder to `--ps3`.

> The builder's Preflight check validates actual file payloads (`PARAM.SFO`, `BGMLink.g1l`, `LINKDATA.BIN`) rather than disc headers alone, so `PS3Dec`-decrypted ISOs work out of the box.

### 3. Prerequisites

1. **Python 3.9+** (64-bit recommended; check *"Add python.exe to PATH"* during installation).
2. **Install Python dependencies**:
   ```bat
   python -m pip install -r _sm5mod\tools\port_assets\requirements.txt
   ```
   *(Installs `numpy`, `Pillow`, `scipy`, and `opencv-python-headless`.)*
3. **External CLI tools** — place the following 3 executables in `_sm5mod\tools\bin\` (or make sure they are on your system `PATH`):
   - `texconv.exe` — from Microsoft [DirectXTex](https://github.com/microsoft/DirectXTex/releases)
   - `ffmpeg.exe` and `ffprobe.exe` — from [FFmpeg](https://ffmpeg.org/download.html) (Windows release essentials build)
4. **No NVIDIA GPU or PyTorch required**: If CUDA AI super-resolution is not configured, the builder automatically falls back to high-quality Lanczos upscaling with zero errors.

### 4. Quick Start

#### Option A: Interactive Wizard (Easiest)

Double-click `_sm5mod\tools\build_portmod.bat` and follow the 4 prompts (you can drag and drop your `.iso` files directly onto the terminal window).

#### Option B: Command Line

Run from `_sm5mod\`:

- **English — 2-ISO Base (41 officers)**:
  ```bat
  tools\build_portmod.bat --lang en --pc-dir "D:\PC\Dynasty Warriors 6" --ps2 "D:\ISOs\DW6_USA_PS2.iso" --ps3 "D:\ISOs\DW6_Empires_EU_PS3.iso.dec"
  ```
- **English — 3-ISO Full (+Meng Huo, 42 officers)**:
  ```bat
  tools\build_portmod.bat --lang en --pc-dir "D:\PC\Dynasty Warriors 6" --ps2 "D:\ISOs\DW6_USA_PS2.iso" --ps3 "D:\ISOs\DW6_Empires_EU_PS3.iso.dec" --psp "D:\ISOs\SM5_Special_Asia_PSP.iso"
  ```
- **Traditional Chinese — 2-ISO Base (41 officers)**:
  ```bat
  tools\build_portmod.bat --lang tw --pc-dir "D:\PC\Shin Sangoku Musou 5" --ps2 "D:\ISOs\SM5_Special_TW_PS2.iso" --ps3 "D:\ISOs\SM5_Empires_Asia_PS3.iso.dec"
  ```
- **Traditional Chinese — 3-ISO Full (+Meng Huo, 42 officers)**:
  ```bat
  tools\build_portmod.bat --lang tw --pc-dir "D:\PC\Shin Sangoku Musou 5" --ps2 "D:\ISOs\SM5_Special_TW_PS2.iso" --ps3 "D:\ISOs\SM5_Empires_Asia_PS3.iso.dec" --psp "D:\ISOs\SM5_Special_Asia_PSP.iso"
  ```

#### Useful Optional Flags

| Flag | Description |
|---|---|
| `--preflight-only` | Run the 1-second environment, disc region, and PS3 decryption self-check without building |
| `--upgrade-stock-bgm-from-ps3` | Also upgrade all 40 vanilla PC BGM tracks (0..39) from the PS3 disc (higher audio quality, slightly slower) |
| `--clean-stale-menghuo` | Automatically remove old 3-ISO Meng Huo packs when switching down to a 2-ISO base build |
| `--skip-movies` | Skip transcoding the 63 English PS2 cutscenes (`movies_en/*.mp4`) to save time |
| `--no-ai` | Force Lanczos upscaling immediately without probing for CUDA AI-SR |
| `--out-dir <DIR>` | Write generated `packs/`, `packs_<lang>/`, `movies_<lang>/`, and `work/` into a custom output folder |

### 5. Switching Between 2-ISO and 3-ISO

- **2-ISO -> 3-ISO**: Re-run the builder with `--psp <PSP.iso>`. Your existing save file upgrades seamlessly.
- **3-ISO -> 2-ISO**: Re-run the builder without `--psp` and add `--clean-stale-menghuo` (or delete `_sm5mod\packs\menghuo_hd.portpak` and `_sm5mod\packs_<lang>\menghuo_<lang>.portpak`). The runtime automatically normalizes save data safely in both directions.

### 6. Troubleshooting

- **`PS3 ISO is ENCRYPTED`**: Your PS3 `.iso` is still AES-encrypted. Decrypt it with `PS3Dec`, `ExtractPS3ISO`, or `RPCS3` first (see Section 2).
- **`region mismatch`**: Make sure your PC, PS2, and PS3 sources match the same language (`--lang en` uses EN PC + USA PS2 + EU PS3; `--lang tw` uses TW PC + Taiwan PS2 + Asia PS3).
- **`Missing Python packages: cv2 / scipy`**: Run `python -m pip install -r _sm5mod\tools\port_assets\requirements.txt`.
- **`Required tool 'texconv' / 'ffmpeg' not found`**: Place `texconv.exe`, `ffmpeg.exe`, and `ffprobe.exe` in `_sm5mod\tools\bin\` or add them to your system `PATH`.
- **Retail SafeDisc `SM5_WIN.exe` (TW)**: Fully supported out of the box—the builder automatically falls back to built-in CP950 validation and Windows system fonts when commercial fonts are not installed.

---

<a id="简体中文指南"></a>
## 简体中文指南

为避免分发受版权保护的主机原版素材，SM5MOD 的可选 **PS2 / PS3 *Special* 内容移植包**（`packs/`、`packs_tw/`、`packs_en/`、`movies_en/`）采用**本地自助构建**方式：玩家只需使用自己拥有的 PC 原版游戏目录 + **2 张主机镜像 ISO** 即可构建完整 41 武将 *Special* 资产包；如需解锁第 42 名武将「孟获」，再额外提供第 3 张 PSP 镜像即可。

> **零解压直读 `.iso`**：无需手工解压 20 GB 镜像文件。构建器支持多线程安全只读切片，直接读取 PS2（含 DVD9 双层 Layer 1）、已解密 PS3（含 Level-3 多段 Multi-Extent）以及 PSP 的 `.iso` 镜像，也兼容已解包目录。

### 1. 所需镜像与参考搜索关键词

| 平台 | 目标 PC 游戏 | 参考 ISO 文件名 | 参考搜索关键词 | 用途 |
|---|---|---|---|---|
| **PS2** | 繁体中文 PC 版（`SM5_WIN.exe`，兼容零售加密与脱壳版） | `Zhen San Guo Wu Shuang 5 Special (Taiwan).iso`（`SLAJ-35007`） | `"dynasty warriors 6 special ps2 rom"` | 必选（2-ISO 基础版） |
| **PS3（需已解密）** | 繁体中文 PC 版（`SM5_WIN.exe`） | `Shin Sangoku Musou 5 - Empires (Asia).iso`（`BLAS-50114`） | `"dynasty warriors 6 empires rom"` | 必选（2-ISO 基础版） |
| **PS2** | 英文 PC 版（`DW6_WIN.exe`） | `Dynasty Warriors 6 (USA).iso`（`SLUS-21774`） | `"dynasty warriors 6 ps2 rom"` | 必选（2-ISO 基础版） |
| **PS3（需已解密）** | 英文 PC 版（`DW6_WIN.exe`） | `Dynasty Warriors 6 - Empires (Europe) (En,Fr,De).iso`（`BLES-00531`） | `"dynasty warriors 6 empires rom"` | 必选（2-ISO 基础版） |
| **PSP** | 繁中 / 英文通用 | `Shin Sangoku Musou 5 Special (Asia).iso`（`ULAS-42213`） | `"Shin Sangoku Musou 5 Special (Asia) rom"` | 可选第 3 张 ISO（+孟获） |

- **零跨语种依赖**：构建繁中版无需任何英文盘；构建英文版无需任何中文盘。
- **2-ISO 与 3-ISO 差异**：**2-ISO 基础版**已包含除孟获外的全部 *Special* 内容（全 35 张战场含街亭、6 名 SP 武将模组与 18 把高清武器、23 人无双模式、Special 剧本与语音、扩展鉴赏、43 首 BGM、英文版 63 段高清播片）；加选 PSP 镜像可额外解锁孟获（42 号武将槽、可在自由与挑战模式出战并附带 11 关伊籍槽位兼容补丁、53 条语音及扩展事典/鉴赏）。

### 2. PS3 镜像解密说明（如使用原盘 Redump ISO）

原始 Redump PS3 ISO 默认经过 AES 加密，需先解密后才能读取（任选以下一种方式）：

1. **PS3Dec** *（最省空间，保留单文件）*：使用对应光盘密钥解密生成 `.iso.dec`（或解密后 `.iso`），直接传给 `--ps3` 即可。
2. **ExtractPS3ISO / 3k3y IsoTools**：解密并解包为包含 `PS3_GAME\USRDIR\` 的目录，传给 `--ps3`。
3. **RPCS3**：解密提取光盘后，将解密后的 `PS3_GAME\USRDIR\` 目录传给 `--ps3`。

> 构建器的前置自检严格按真实文件载荷魔数（`PARAM.SFO`、`BGMLink.g1l`、`LINKDATA.BIN`）判断解密状态，不会误判 `PS3Dec` 解密盘。

### 3. 运行环境准备

1. **Python 3.9+**（推荐 64 位，安装时勾选 *"Add python.exe to PATH"*）。
2. **安装 Python 依赖**：
   ```bat
   python -m pip install -r _sm5mod\tools\port_assets\requirements.txt
   ```
   *（安装 `numpy`、`Pillow`、`scipy`、`opencv-python-headless`。）*
3. **准备 3 个外部命令行工具**，放入 `_sm5mod\tools\bin\` 目录（或加入系统 `PATH`）：
   - `texconv.exe` — 微软 [DirectXTex](https://github.com/microsoft/DirectXTex/releases)
   - `ffmpeg.exe` 与 `ffprobe.exe` — [FFmpeg](https://ffmpeg.org/download.html)（Windows release essentials 版即可）
4. **无需 NVIDIA 显卡或 PyTorch**：未配置 CUDA AI 超分环境时，构建器会自动降级为高质量 Lanczos 升频，全程零报错。
5. **无需商业字体**：未安装「文鼎隸書DB」时，繁中构建器会自动按顺序回退到 Windows 系统预装字体（標楷體 / 楷體 / 微軟正黑體）。

### 4. 快速开始

#### 方式 A：双击向导（最简单）

直接双击运行 `_sm5mod\tools\build_portmod.bat`，按提示选择语言并将 2–3 个 `.iso` 文件直接拖入命令行窗口即可。

#### 方式 B：一行命令构建

在 `_sm5mod\` 目录下执行：

- **繁体中文 — 2-ISO 基础版（41 武将）**：
  ```bat
  tools\build_portmod.bat --lang tw --pc-dir "D:\PC\Shin Sangoku Musou 5" --ps2 "D:\ISOs\SM5_Special_TW_PS2.iso" --ps3 "D:\ISOs\SM5_Empires_Asia_PS3.iso.dec"
  ```
- **繁体中文 — 3-ISO 完整版（+孟获，42 武将）**：
  ```bat
  tools\build_portmod.bat --lang tw --pc-dir "D:\PC\Shin Sangoku Musou 5" --ps2 "D:\ISOs\SM5_Special_TW_PS2.iso" --ps3 "D:\ISOs\SM5_Empires_Asia_PS3.iso.dec" --psp "D:\ISOs\SM5_Special_Asia_PSP.iso"
  ```
- **英文 — 2-ISO 基础版（41 武将）**：
  ```bat
  tools\build_portmod.bat --lang en --pc-dir "D:\PC\Dynasty Warriors 6" --ps2 "D:\ISOs\DW6_USA_PS2.iso" --ps3 "D:\ISOs\DW6_Empires_EU_PS3.iso.dec"
  ```
- **英文 — 3-ISO 完整版（+孟获，42 武将）**：
  ```bat
  tools\build_portmod.bat --lang en --pc-dir "D:\PC\Dynasty Warriors 6" --ps2 "D:\ISOs\DW6_USA_PS2.iso" --ps3 "D:\ISOs\DW6_Empires_EU_PS3.iso.dec" --psp "D:\ISOs\SM5_Special_Asia_PSP.iso"
  ```

#### 常用可选参数

| 参数 | 说明 |
|---|---|
| `--preflight-only` | 仅执行 1 秒环境、光盘区域与 PS3 解密态自检，不启动构建 |
| `--upgrade-stock-bgm-from-ps3` | 同步用 PS3 高品质音轨升级全部 40 首原版 PC BGM（0..39，音质更好，耗时略增） |
| `--clean-stale-menghuo` | 从 3-ISO 切换回 2-ISO 时自动清理残留的孟获包，防止混装 |
| `--skip-movies` | 跳过英文版 63 段 PS2 播片转码（`movies_en/*.mp4`）以缩短构建时间 |
| `--no-ai` | 直接使用 Lanczos 升频，跳过 CUDA AI 超分探测 |
| `--out-dir <目录>` | 将生成的 `packs/`、`packs_<lang>/`、`movies_<lang>/` 与 `work/` 输出到指定目录 |

### 5. 2-ISO 与 3-ISO 自由切换

- **2-ISO 升级 3-ISO**：补传 `--psp <PSP镜像>` 重新运行即可，现有存档无缝升级。
- **3-ISO 降级 2-ISO**：去掉 `--psp` 并附加 `--clean-stale-menghuo` 重新运行（或手动删除 `_sm5mod\packs\menghuo_hd.portpak` 与 `_sm5mod\packs_<lang>\menghuo_<lang>.portpak`）。运行时支持双向存档安全规范化，不会损坏存档。

### 6. 常见问题排查

- **提示 `PS3 ISO is ENCRYPTED`**：说明 PS3 镜像尚未解密，请先用 `PS3Dec` / `ExtractPS3ISO` / `RPCS3` 解密（见第 2 节）。
- **提示 `region mismatch`**：请检查 PC、PS2、PS3 三个输入是否属于同一语种（`--lang tw` 需繁中 PC + 台湾 PS2 + 亚版 PS3；`--lang en` 需英文 PC + 美版 PS2 + 欧版 PS3）。
- **提示缺少 `cv2` / `scipy`**：请运行 `python -m pip install -r _sm5mod\tools\port_assets\requirements.txt`。
- **提示找不到 `texconv` / `ffmpeg`**：请将 `texconv.exe`、`ffmpeg.exe`、`ffprobe.exe` 放到 `_sm5mod\tools\bin\` 或加入系统 `PATH`。
- **零售版加密 `SM5_WIN.exe`**：完全兼容，无需手动脱壳，构建器会自动使用内置 CP950 字表校验。
