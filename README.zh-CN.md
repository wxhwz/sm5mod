# SM5MOD

[English](README.md) | **简体中文**

**SM5MOD** 是面向 **《真·三国无双 5 / Dynasty Warriors 6》PC 版**的一站式引擎现代化增强、高帧率重构、现代画质重制、音视频升级与主机 ***Special* 内容移植**整合 Mod。

全栈功能整合为单一零配置 `dinput8.dll` 代理 + `_sm5mod/sm5mod.dll`，解压到游戏根目录后直接双击原版 EXE 即可启动，并可通过游戏内叠加菜单（`Insert`）实时调整全部参数。

---

## 实机截图

| 4K 高帧率现代画质重制与高清材质 | 游戏内叠加菜单（`Insert`） |
| :---: | :---: |
| ![4K 实机画质截图](assets/screenshot_gameplay.jpg) | ![游戏内叠加菜单截图](assets/screenshot_menu.jpg) |

---

## 支持的游戏版本

- **繁体中文 PC 版**：`SM5_WIN.exe`（完整兼容原版 SafeDisc 加密版及脱壳版 EXE）
- **英文 PC 版**：`DW6_WIN.exe`

> **4GB 大地址（LAA）提示**：开启高画质特效（HDR / PBR / MSAA / DLSS）或高清材质包时，建议运行 `python _sm5mod\tools\patch_laa.py` 为游戏 EXE 开启 LAA 标志，避免 32 位 2 GB 内存上限导致闪退。

---

## 详细功能介绍

### 显示、分辨率与界面适配
- **任意分辨率与超宽屏**：解除原版 11 档分辨率上限，原生支持 4K、2K、21:9 与 32:9 带鱼屏。
- **Direct3D 9Ex 与无边框全屏**：启用 `FLIPEX` 独立翻转，支持 G-SYNC / VRR、秒切 `Alt+Tab`，按 `Alt+Enter` 无需重置 D3D 设备即可无缝切换无边框全屏与窗口模式。
- **4K / 超宽屏 HUD 全适配**：修复高分下 2D UI 投影错位，自适应全部战斗 HUD、16 个前端菜单、读取画面与过场字幕（支持边缘贴靠 `edge_anchored` 与 16:9 安全区居中）。
- **原版画质选项锁定**：自动将游戏内置图像设置锁定为最佳高画质自定义档位（并关闭原版低效 AA 以配合现代 MSAA / DLSS）。
- **系统与输入修复**：按游戏编码页转换 Unicode 窗口标题与弹窗、拦截游戏内中文输入法卡死（在叠加菜单输入框内自动放行输入）、非独占 DirectInput8、键盘回退以及无损异步 BMP 截图（`F12`）。

### 高帧率、载入加速与原版缺陷修复
- **60 Hz 逻辑解耦与高帧率插值**：突破原版 60 FPS 锁帧（支持 120 / 144 / 165 / 240 FPS 或不锁帧），对 1P/2P 镜头、人物骨骼、布料物理、粒子/武器拖尾、风场水面与近/远景阴影刷新率全链路插值，兼顾高刷丝滑与原版战斗判定。
- **载入提速约 8.6 倍**：无锁 `OVERLAPPED` 直读 `LINKDATA`、内联 LZP2 解压、1 ms 高精定时器与异步加载即时响应。
- **原版引擎 Bug 修复与崩溃诊断**：BattleHeap 扩容至 24 MB 根治大场面爆内存闪退，修复战场初始化/天气表/网格截断/据点刷兵/无双武将上限/水面反射等原版缺陷，内置全阶段崩溃日志与 MiniDump（`_sm5mod\logs\crashes\`）。

### 现代画质重制
- **超远视距与同屏人数扩展**：大幅推远地形、建筑、草木与士兵剔除距离，解除近处草丛隐藏，扩展可见队列与单位池上限。
- **双级联软阴影（PCSS）**：近/远景双级联阴影与接触软化，大幅扩展阴影覆盖范围并补全道具/据点阴影。
- **现代抗锯齿与超分**：支持硬件 **2x / 4x / 8x MSAA**（含 Z-Replay）或 **NVIDIA DLSS / DLAA**（RTX 显卡通过 64 位伴生进程 `sm5dlss_host64.exe` 与动态速度缓冲驱动）。
- **现代光照、材质与物理水体**：FP16 HDR + 6 级泛光（GT7 / AgX 色调映射 + CAS 锐化）、GTAO 环境光遮蔽与接触阴影、GGX PBR 材质（原生支持 BC5 法线贴图）、物理水体（折射、SSR 反射、焦散与岸边泡沫）、大气雾效，以及 **StageProfile v2**（11 组天气预设 + 35 关独立光影/雾效/水质配置）。
- **高清材质与法线流式引擎（`.sm5pak`）** *(可选包)*：异步渐进 Mip 流式加载，并将伴生 BC5 法线直接接入 PBR 渲染管线。

### 音视频升级
- **Float32 WASAPI 混音器**：4 总线浮点混音与 `-0.5 dBFS` 软限幅防破音、双轨 BGM 无缝淡入淡出、并发 3D 语音槽位从 2 路扩至 6 路、228 声道双耳 HRTF 空间音效与户外战场混响。
- **主机战斗混音配置**：支持在原版 PC、PS3《帝国》与 PS2《Special》战斗音效方案间切换，近身打击/格挡 2D 清晰化并抑制重音削波。
- **高清播片引擎**：基于独立 `sm5codecs.dll` 的纯软解 HEVC/MP4 播片引擎，支持音频时钟 PLL 精准锁帧与原比例画面适配。

### 游戏内叠加菜单（`Insert`）
- 完整支持键鼠与手柄（XInput + DirectInput）操作、关键词及离线拼音检索、4 档调校画质预设（*极致 / 均衡 / 性能 / 原版增强*）、35 关交互式光影表格编辑器、按住 `Alt` / `L3` 透视对比画面、原子写回配置，以及 **简体中文 / 繁體中文 / English** 实时切换。

---

## *Special* 内容移植详解与自助构建指南（PS2 / PS3 / PSP）

可选的 ***Special* 内容移植包**将主机版《真·三国无双 5 Special》（PS2 / PSP）的全部独占玩法内容与 PS3《帝国》高清场景/模型素材深度融合进 PC 版。

### 移植内容一览

| 模块 | 2-ISO 基础版 *（41 武将，523 项完整内容）* | + 可选第 3 张 PSP ISO *（42 武将，556 项）* |
|---|---|---|
| **35 张战场地图** | 完整新增 PS2 *Special* 全部 5 张新地图（**江东、河北、潼关、濡须口、街亭**），含 PS3 高清地表贴图、水体参数与机关，外加 7 处复用战场变体 | 同左 |
| **63 场剧本与事件引擎** | 完整 63 槽 PS2 *Special* 剧本引擎、18 条新增事件指令、20 势力扩容、原版关 Hybrid/PurePC/ForceSP 路由、36×4 自由模式选关与 v3 侧车存档 | 追加 11 关原版战场伊籍槽位兼容补丁（`cid 41 → 331`），为孟获让出 41 号槽 |
| **6 名 SP 武将模组与 18 把高清武器** | 完整恢复 **张郃、曹丕、太史慈、凌统、马超、月英** 6 人在 PS2 *Special* 中的独立模组招式、3 阶高清武器、官方武器卡、特效与专属音效 | 同左 |
| **23 人无双模式** | 新增全部 6 名 SP 武将无双剧本、7 人 3D 选人环、旁白行军地图与专属结局 | 同左 |
| **过场动画、鉴赏与 BGM** | 63 段 *Special* 剧情过场（60 fps 字幕 + 可选 63 段高清 5.1 声道 MP4）、410 槽扩展鉴赏、585 条新增战斗语音与 **43 曲 BGM**（新增潼关/濡须口/街亭曲目） | 追加 53 条孟获语音（共 638 条）与扩展鉴赏/无双事典条目 |
| **第 42 名武将：孟获** | *未安装* — 洁净 41 武将模式，运行零报错、零误报缺失弹窗 | **完整解锁（`cid=41`）**：可在自由/挑战模式出战，含独立招式、3 阶武器、技能树、事典条目与专属呐喊音效 Bank |

### 所需镜像清单与参考搜索关键词（零跨语种交叉依赖）

为避免版权问题，SM5MOD 不直接分发主机原版素材，而是提供本地自助构建器：玩家只需使用自己拥有的**对应语言 PC 原版 + 同语种 2 张主机 ISO** 即可构建完整 41 武将 Special 资产包；如需解锁第 42 名武将「孟获」，再额外提供第 3 张 PSP ISO 即可。构建器支持多线程安全直读 `.iso`，**无需提前解压 20 GB 镜像**。

| 平台 | 适用 PC 版本 | 参考 ISO 文件名 | 参考搜索关键词 | 用途 |
|---|---|---|---|---|
| **PS2** | 繁体中文 PC 版（`SM5_WIN.exe`） | `Zhen San Guo Wu Shuang 5 Special (Taiwan).iso` *（SLAJ-35007）* | `"dynasty warriors 6 special ps2 rom"` | 必选（2-ISO 基础版） |
| **PS3** *（需已解密）* | 繁体中文 PC 版（`SM5_WIN.exe`） | `Shin Sangoku Musou 5 - Empires (Asia).iso` *（BLAS-50114）* | `"dynasty warriors 6 empires rom"` | 必选（2-ISO 基础版） |
| **PS2** | 英文 PC 版（`DW6_WIN.exe`） | `Dynasty Warriors 6 (USA).iso` *（SLUS-21774）* | `"dynasty warriors 6 ps2 rom"` | 必选（2-ISO 基础版） |
| **PS3** *（需已解密）* | 英文 PC 版（`DW6_WIN.exe`） | `Dynasty Warriors 6 - Empires (Europe) (En,Fr,De).iso` *（BLES-00531）* | `"dynasty warriors 6 empires rom"` | 必选（2-ISO 基础版） |
| **PSP** | 繁中 / 英文通用 | `Shin Sangoku Musou 5 Special (Asia).iso` *（ULAS-42213）* | `"Shin Sangoku Musou 5 Special (Asia) rom"` | 可选第 3 张 ISO（+孟获） |

> **PS3 镜像解密提示**：原始 Redump PS3 ISO 默认经过 AES 加密，需先解密后才能读取（任选其一）：
> 1. **PS3Dec** *（最省空间，保留单文件）*：使用对应光盘密钥解密生成 `.iso.dec`（或解密后 `.iso`），直接传给 `--ps3` 即可。
> 2. **ExtractPS3ISO / 3k3y IsoTools**：解密并解包为包含 `PS3_GAME\USRDIR\` 的目录，传给 `--ps3`。
> 3. **RPCS3**：解密提取光盘后，将解密后的 `PS3_GAME\USRDIR\` 目录传给 `--ps3`。

### 快速构建步骤

1. **获取构建工具**（二选一）：
   - **方式 1 — Git Clone 拉取仓库**：
     ```bat
     git clone https://github.com/wxhwz/sm5mod.git
     cd sm5mod
     ```
     *（从克隆目录构建时，可附加 `--out-dir "<游戏根目录>\_sm5mod"` 直接输出 `packs/`、`packs_<lang>/`、`movies_<lang>/` 到游戏目录，或在构建完成后手动拷贝过去。）*
   - **方式 2 — 下载含构建器的发布包**：下载 `SM5MOD-v0.2.3-core-with-builder.zip` 并解压到游戏根目录（构建脚本位于 `_sm5mod\tools\`）。
2. **安装 Python 3.9+** 及构建依赖：
   ```bat
   python -m pip install -r tools\port_assets\requirements.txt
   ```
   *（若已解压至游戏根目录，路径为 `_sm5mod\tools\port_assets\requirements.txt`。）*
3. **准备 3 个外部工具**，放入 `tools\bin\`（或 `_sm5mod\tools\bin\`，或加入系统 `PATH`）：
   - `texconv.exe`（[Microsoft DirectXTex](https://github.com/microsoft/DirectXTex/releases)）
   - `ffmpeg.exe` 与 `ffprobe.exe`（[FFmpeg Windows Essentials](https://ffmpeg.org/download.html)）
   - *无需 NVIDIA 显卡、PyTorch 或商业字体——未安装时会自动降级为高质量 Lanczos 升频与 Windows 系统预装字体。*
4. **运行构建器**：
   - **双击向导（最简单）**：直接双击 `tools\build_portmod.bat`（或 `_sm5mod\tools\build_portmod.bat`），按提示选择语言并将 `.iso` 文件拖入命令行窗口即可。
   - **命令行一行构建（繁体中文 2-ISO 基础版）**：
     ```bat
     tools\build_portmod.bat --lang tw --pc-dir "D:\PC\Shin Sangoku Musou 5" --ps2 "D:\ISOs\Zhen San Guo Wu Shuang 5 Special (Taiwan).iso" --ps3 "D:\ISOs\Shin Sangoku Musou 5 - Empires (Asia).iso.dec"
     ```
   - **命令行一行构建（繁体中文 3-ISO 含孟获）**：
     ```bat
     tools\build_portmod.bat --lang tw --pc-dir "D:\PC\Shin Sangoku Musou 5" --ps2 "D:\ISOs\Zhen San Guo Wu Shuang 5 Special (Taiwan).iso" --ps3 "D:\ISOs\Shin Sangoku Musou 5 - Empires (Asia).iso.dec" --psp "D:\ISOs\Shin Sangoku Musou 5 Special (Asia).iso"
     ```
   - **常用可选参数**：
     - `--preflight-only`：仅执行 1 秒环境、光盘区域与 PS3 解密态预检
     - `--upgrade-stock-bgm-from-ps3`：同步用 PS3 高品质音轨升级全部 40 首原版 PC BGM（0..39）
     - `--skip-movies`：跳过英文版 63 段 MP4 播片转码以缩短构建时间
     - `--clean-stale-menghuo`：从 3-ISO 退回 2-ISO 时自动清理残留孟获包
     - `--out-dir <目录>`：将生成的 `packs/`、`packs_<lang>/`、`movies_<lang>/` 与 `work/` 输出到指定目录（例如 `<游戏根目录>\_sm5mod`）

### 2-ISO 与 3-ISO 自由切换及存档安全
- **双向无损存档迁移**：Special 扩展进度（SP 关卡、无双解锁、鉴赏/BGM 解锁及孟获等级武器）保存在 `save.dat` 同目录的侧车存档 `SM5_portmod_ext.sav` 中。你可以随时从 **2-ISO 升级至 3-ISO**（补传 `--psp` 重建）或从 **3-ISO 降级回 2-ISO**（加 `--clean-stale-menghuo` 或在叠加菜单中关闭 `EnableMengHuo`），运行时自动双向规范化存档哨兵，不丢进度、不坏档。
- **构建常见问题排查**：
  - 提示 `PS3 ISO is ENCRYPTED`：说明 PS3 镜像尚未解密，请先用 `PS3Dec` / `ExtractPS3ISO` / `RPCS3` 解密。
  - 提示 `region mismatch`：请核对 PC、PS2、PS3 三个输入属于同一语种（`--lang tw` 需繁中 PC + 台湾 PS2 + 亚版 PS3；`--lang en` 需英文 PC + 美版 PS2 + 欧版 PS3）。
  - 提示缺少依赖或外部工具：运行 `pip install -r tools\port_assets\requirements.txt`，并将 `texconv.exe`、`ffmpeg.exe`、`ffprobe.exe` 放入 `tools\bin\` 或系统 `PATH`。

---

## 安装方法

1. **解压核心程序包**到游戏根目录（`SM5_WIN.exe` 或 `DW6_WIN.exe` 所在目录）。
2. *(可选)* 按上方指引自行构建 Special 内容包，或将高清材质 `.sm5pak` 包放入 `_sm5mod\packs\`。
3. **直接双击运行游戏 EXE 即可。** 无需额外启动器，`dinput8.dll` 会自动加载 Mod。

### 目录结构

```text
<游戏根目录>/
├── SM5_WIN.exe（或 DW6_WIN.exe）
├── dinput8.dll                  # 自动加载代理（必需）
└── _sm5mod/
    ├── sm5mod.dll               # Mod 主程序
    ├── sm5codecs.dll            # 音视频解码模块
    ├── sm5dlss_host64.exe       # 64 位 DLSS/DLAA 伴生进程（RTX 显卡）
    ├── config/
    │   ├── lang/                # 叠加菜单多语言翻译包（zh-CN / zh-TW / en-US）
    │   └── presets/             # 画质预设（Ultra / Balanced / Performance / Vanilla+）
    ├── tools/                   # [含构建器发布包] Special 资产自助构建脚本
    ├── packs/                   # [可选] 通用 Special 资产包与高清材质 .sm5pak
    ├── packs_tw/                # [可选] 繁体中文 Special 资产包（英文版为 packs_en/）
    └── movies_tw/               # [可选] 繁体中文高清播片（英文版为 movies_en/）
```

> 所有大型资产包均完全可选。**仅安装核心程序包**即可正常体验全部画质、高帧率、HUD、音频升级与 Bug 修复。

---

## 常用快捷键

| 按键 | 功能 |
|---|---|
| `Insert` | 打开 / 关闭游戏内 Mod 菜单 |
| `Alt + Enter` | 切换无边框全屏 / 窗口模式 |
| `F12` | 截取无损 BMP 画面 |
| 按住 `Alt` *（或手柄 `L3`）* | 临时隐藏菜单，实时对比画面变化 |

---

## 常见问题

- **修改的设置保存在哪里？**
  Mod 默认参数已内置在程序中，首次运行无需手动建配置文件。你在菜单（`Insert`）中点击**保存**后，个人配置会写入 `_sm5mod\config\sm5mod.ini`（繁体版）或 `_sm5mod\config\sm5mod.en.local.ini`（英文版），自定义关卡光影会写入 `_sm5mod\config\stage_profiles.ini`。日后更新 Mod 覆盖文件时不会冲掉你的设置。
- **菜单提示缺少资产包怎么办？**
  这仅表示未安装对应的可选 Special 内容包或高清材质包，不影响核心功能；你可以按需构建/补装资产包，或在菜单中关闭对应开关。*（注：2-ISO 基础版未装可选 PSP 孟获包时不会弹出任何缺失告警。）*
- **DLSS / DLAA 无法开启？**
  需要 NVIDIA RTX 系列显卡与较新驱动，且不能与 MSAA 同时开启。
- **遇到闪退如何反馈？**
  请前往 [GitHub](https://github.com/wxhwz/sm5mod) 提交 Issue，并附上 `_sm5mod\sm5mod.log` 以及 `_sm5mod\logs\crashes\` 目录下最新的崩溃报告。
