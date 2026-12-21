# SM5MOD

[English](README.md) | **简体中文**

**《真·三国无双 5 / Dynasty Warriors 6》PC 版**一站式现代化增强、高帧率、画质重制与 *Special* 内容移植 Mod。

---

## 实机截图

| 4K 高帧率现代画质重制与高清材质 | 游戏内叠加菜单（`Insert`） |
| :---: | :---: |
| ![4K 实机画质截图](assets/screenshot_gameplay.jpg) | ![游戏内叠加菜单截图](assets/screenshot_menu.jpg) |

---

## 支持的游戏版本

- **繁体中文 PC 版**：`SM5_WIN.exe`（兼容原版 SafeDisc 加密版及脱壳版 EXE）
- **英文 PC 版**：`DW6_WIN.exe`

---

## 主要特性

- **显示与界面**：任意分辨率（4K / 带鱼屏超宽屏）、无边框全屏（`Alt+Enter` 无缝切换）、Direct3D 9Ex、4K / 超宽屏 HUD 自适应、Windows 输入法防卡死修复。
- **高帧率与性能**：突破 60 FPS 限制并实现相机 / 骨骼 / 布料 / 特效全插值、载入提速约 8.6 倍、多项原版引擎 Bug 修复及内置崩溃报告。
- **现代画质增强**：大幅提升视距、双级联软阴影（PCSS）、硬件 MSAA、NVIDIA DLSS / DLAA（需 RTX 显卡）、FP16 HDR 与泛光、GTAO 环境光遮蔽、PBR 材质、物理水面反射折射、分天气与分关卡光影配置。
- **音视频升级**：Float32 WASAPI 混音器（BGM、6 路 3D 语音、228 声道 HRTF 音效）以及高清 HEVC/MP4 播片支持。
- **PS2 / PS3 *Special* 内容移植** *(可选资产包)*：35 张战场地图、Special 剧本、6 名 SP 武将模组与 18 把高清武器、23 人无双模式、孟获完整移植、扩展鉴赏与 43 曲 BGM。
- **游戏内叠加菜单（`Insert`）**：支持键鼠与手柄实时调参、内置 4 档画质预设（*极致 / 均衡 / 性能 / 原版增强*），支持简体中文 / 繁體中文 / English 实时切换。

---

## 安装方法

1. **解压核心程序包**到游戏根目录（`SM5_WIN.exe` 或 `DW6_WIN.exe` 所在目录）。
2. *(可选)* 按下方目录结构，将 Special 内容包、高清材质包或高清播片包解压到 `_sm5mod\` 对应子目录。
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
    │   ├── lang/                # 叠加菜单多语言翻译包
    │   └── presets/             # 画质预设（Ultra / Balanced / Performance / Vanilla+）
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
  这仅表示未安装对应的可选 Special 内容包或高清材质包，不影响核心功能；你可以按需补装资产包，或在菜单中关闭对应开关。
- **DLSS / DLAA 无法开启？**
  需要 NVIDIA RTX 系列显卡与较新驱动，且不能与 MSAA 同时开启。
- **遇到闪退如何反馈？**
  请前往 [GitHub](https://github.com/wxhwz/sm5mod) 提交 Issue，并附上 `_sm5mod\sm5mod.log` 以及 `_sm5mod\logs\crashes\` 目录下最新的崩溃报告。
