# Stem6 Companion Panel（伴唱分轨悬浮面板）

> **中文下载与新手引导页**：https://stems-lab.github.io/Stem6-Companion-Panel/ （适合发给不熟悉 GitHub 的普通用户，开启 GitHub Pages 后生效）

一款基于 **纯 C++17 + Win32/GDI+ + ONNX Runtime DirectML (GPU)** 打造的 Windows 实时人声 / 伴奏 / 6 轨音频分离悬浮面板。

- **零 Python、零 Qt、零运行库安装**：单可执行文件约 **1.51 MB**，待机内存仅 **~24 MB**，解压即用。
- **超低延迟实时监听 + 防破音软限幅**：2 轨极速低至 **0.66 秒**，6 轨精细分离低至 **0.89 秒**，内置 `tanh` 软膝限幅杜绝爆音，底部带**实时输入电平表与智能路由诊断**。
- **内置离线音视频精分（免装虚拟声卡也能用）**：直接把本地 **MP3 / WAV / FLAC / M4A / AAC / MP4 / WMA** 拖进悬浮面板（或点 `⋯` 选择），即可用 GPU 50% Hann 窗离线精分导出纯人声 / 纯伴奏 / 6 轨 WAV。
- **托盘常驻 + 全局快捷键**：支持隐藏到右下角系统托盘、右键/`⋯` 手动指定听音耳机、`Ctrl+Alt+S` 启停、`Ctrl+Alt+1/2/3` 全局秒切纯人声/原唱/纯伴奏。
- **无缝吸附音乐软件 + 防双开**：默认支持网易云音乐、QQ音乐、汽水音乐、酷狗音乐、酷我音乐、咪咕音乐及自定义进程；全局互斥锁防双开自动唤醒。

---

## 下载与版本选择（推荐直接下载成品）

- **国内网盘直下（含全部 3 个版本，免翻墙）**：[百度网盘下载](https://pan.baidu.com/s/14r8FuRhybyj3sFQoBtYq3g?pwd=qtng)（提取码：`qtng`）
- **GitHub 官方源**：前往本仓库右侧 **[Releases](https://github.com/stems-lab/Stem6-Companion-Panel/releases)** 页面下载对应 `.zip` 压缩包，解压后直接双击 `伴唱分轨.exe` 即可运行：

| 发布版本 | 压缩包内容与体积 | 内置模式 | 实测延迟 (RTX 3060) | 推荐人群 |
| :--- | :---: | :--- | :---: | :--- |
| **版本 1：轻量全能版** *(推荐)* | 约 127 MB | `2轨极速` (Voc_FT 单遍)<br>`2轨高质` (Voc_FT 双遍去噪)<br>`6轨精细` (HTDemucs-6s) | 0.66 s<br>1.18 s<br>0.89 s | 日常听歌 + 扒谱/乐器分轨全能首选 |
| **版本 2：顶级人声全能版** | 约 579 MB | `2轨极速` (Voc_FT 单遍)<br>`2轨顶级` (**MelBand Roformer**)<br>`6轨精细` (HTDemucs-6s) | 0.66 s<br>1.85 s<br>0.89 s | 追求纯人声天花板纯净度（伴奏残留极低） |
| **版本 3：极致轻量纯 2 轨版** | 约 72 MB | `2轨极速` (Voc_FT 单遍)<br>`2轨高质` (Voc_FT 双遍去噪)<br>*(界面自动隐藏 6 轨推子)* | 0.66 s<br>1.18 s | 只需要人声 / 伴奏分离、追求最小体积 |

> **硬件要求**：Windows 10 / 11 (x64)，支持 DirectX 12 的显卡（NVIDIA / AMD / Intel 均可走 DirectML 硬件加速，无独显也可回退 CPU）。

---

## 首次使用 3 步上手

### 第 1 步：安装虚拟声卡 VB-CABLE（免重启电脑）
1. 前往 [VB-Audio 官网](https://vb-audio.com/Cable/) 下载 **VB-CABLE Virtual Audio Device**，解压后右键以管理员身份运行 `VBCABLE_Setup_x64.exe` 安装。
2. 安装完成后无需重启整台电脑：直接双击本目录附带的 **`重启音频服务（免重启电脑）.bat`** 刷新 Windows 音频服务即可生效。

### 第 2 步：配置音乐软件输出
- 打开你的音乐软件（如网易云音乐 / QQ音乐 / 汽水音乐），在「设置 → 音频输出设备」中选择 **`CABLE Input (VB-Audio Virtual Cable)`**。
- **重要提醒**：**Windows 系统默认播放设备必须保持为你正在戴的耳机或扬声器**，不要把系统默认输出改成 `CABLE Input`（否则软件捕获后无法输出到你的耳机）。

### 第 3 步：启动实时分离（或直接拖文件离线精分）
1. 双击 **`伴唱分轨.exe`** 启动悬浮面板，点击 **`▶ 启动分离`**（运行中可直接点顶部彩色模式按钮无缝热切，底部实时显示输入电平条与排查提示）。
2. 拖动主滑块即可在 **纯人声 ↔ 原唱（无损直通） ↔ 纯伴奏** 之间平滑切换，也可使用全局热键 **`Ctrl+Alt+S`**（启停）、**`Ctrl+Alt+1/2/3`**（纯人声/原唱/纯伴奏）。
3. 在 `6轨精细` 模式下点击 **`推子▾`** 展开 **人声 / 钢琴 / 吉他 / 鼓 / 贝斯 / 其他** 6 路独立推子（`M` = 静音该轨，`S` = 独奏该轨，支持一键重置与钢琴吉他等预设）。
4. 点击顶部 **`⋯`**（或右键面板）可手动指定听音耳机/音箱、隐藏到右下角系统托盘、开关全局快捷键，或**直接把本地 MP3 / M4A / WAV / FLAC / MP4 文件拖进面板**进行离线 GPU 精分导出 WAV（免装虚拟声卡也能用）。

---

## 技术架构

- **UI 层（`src/main_ui.cpp`）**：原生 Win32 + GDI+ 分层透明窗口（`UpdateLayeredWindow`），DPI 自适应，全局单实例互斥锁。
- **DSP 信号处理（`src/stft_native.h/.cpp`）**：基于 `pocketfft` 的原生 C++ STFT 与局部窗口切片 iSTFT（仅合成输出片段，显著降低 CPU 开销）。
- **推理与音频引擎（`src/stem_engine.h/.cpp`）**：
  - 通过 `onnxruntime.dll` C API 动态调用 DirectML GPU 推理（针对 HTDemucs-6s 与 MelBand Roformer 自动启用 `ep.dml.disable_graph_fusion=1` 保障 FP16 数值精度）。
  - 基于 `miniaudio` 双独立 WASAPI 采集 / 播放流（20ms × 3 周期），配齐前滚抗抖动缓冲与 5.8ms 微淡入淡出，消除爆音与欠载杂音；原唱位置（增益全为 1.0）走无损原声直通。

---

## 从源码自行编译

本项目无需安装 Visual Studio 或 Python，仅需任意支持 C++17 的 **MinGW-w64 / w64devkit** 编译器：

```powershell
# 若 g++ 与 windres 已在系统 PATH 中：
.\build.ps1

# 或直接指定 w64devkit / MinGW 的 bin 目录：
.\build.ps1 -ToolchainDir "C:\path\to\w64devkit\bin"
```

编译产物位于 `build\伴唱分轨.exe`。运行时需在同目录放置：
- `onnxruntime.dll`（ONNX Runtime DirectML 1.24.x）与 `DirectML.dll`
- `music_apps.json`
- `models/` 目录下对应模式的 ONNX 模型文件（`mdx_voc_ft_fp16.onnx`、`htdemucs_6s_3.9s_wfp16.onnx`、`roformer_vocals_wfp16.onnx`，可直接从 Releases 压缩包获取）。

---

## 开源致谢

本项目在推理引擎、信号处理与分离模型方面受益于以下优秀开源项目：

- [ONNX Runtime](https://github.com/microsoft/onnxruntime) & [DirectML](https://github.com/microsoft/DirectML)
- [Demucs (HTDemucs-6s)](https://github.com/facebookresearch/demucs) — Meta Research (MIT)
- [Ultimate Vocal Remover (UVR-MDX-NET-Voc_FT)](https://github.com/Anjok07/ultimatevocalremovergui)
- [Mel-Band Roformer](https://github.com/ZFTurbo/Music-Source-Separation-Training)
- [miniaudio](https://github.com/mackron/miniaudio) (MIT / Public Domain)
- [pocketfft](https://gitlab.mpcdf.mpg.de/mtr/pocketfft) (BSD-3-Clause)
- [nlohmann/json](https://github.com/nlohmann/json) (MIT)

## License

本项目源代码采用 [MIT License](LICENSE) 开源。Releases 中随包分发的预训练模型权重与运行时库分别遵循其原作者许可协议。
