# 音频分析器（audio_analyzer）

> **简介**：Windows 音频分析器：以 1 ms/帧解析频谱、主导频率、加权近似频率与响度，支持流式播放、变速不变调，以及改分量、插无声、改响度和导出 WAV/MP3/M4A。

Windows 桌面端的音频时间线分析 / 编辑工具：把音频解码成固定 **1 ms 一帧（1000 帧/秒）**，逐帧展示频谱、主导频率、加权近似频率与响度，并可在内存里修改音频后保存为 WAV / MP3 / M4A（AAC）。纯 Win32 + C++，不依赖第三方库。

支持 mp3 / wav / m4a / wma / flac / aac / ogg 等系统解码器能解的格式（不只分析 mp3）。窗口标题显示为“文件名 - 音频分析器”。

## 下载与更新

- 直接使用：打开 [最新 Release](https://github.com/scube2/audio_analyzer/releases/latest)，下载 `audio_analyzer-win64.zip`，解压后运行 `audio_analyzer.exe`（`audio_core.dll` 必须与 exe 同目录）。
- 固定最新版直链：`https://github.com/scube2/audio_analyzer/releases/latest/download/audio_analyzer-win64.zip`。
- 更新：下载最新 Release 压缩包，解压并覆盖旧文件即可，不需要自行编译。
- 仓库内只放源码（`src\`）、已编译程序（`release\`）、README、许可证与构建脚本；每次更新的压缩包上传到 GitHub Releases，不提交进仓库。

## 目录结构

```text
audio_analyzer/
├─ README.md                 项目说明
├─ LICENSE                   MIT 许可证
├─ build.bat / build.ps1     一键编译脚本
├─ src/
│  ├─ audio_analyzer.cpp     主程序：Win32 界面、分析视图、播放、编辑
│  └─ audio_core/
│     ├─ audio_core.cpp / .h 解码 + 逐帧 FFT 分析（编译为 audio_core.dll）
│     └─ wsola_player.h      流式播放 + WSOLA 变速不变调
└─ release/                  直接双击 audio_analyzer.exe 运行
   ├─ audio_analyzer.exe
   └─ audio_core.dll         必须与 exe 同目录
```

## 界面

窗口自上而下是四个横条，横轴为时间（每帧 1 ms），总高为可视区的 1.5 倍，用右侧竖滚动条或 PageUp / PageDown 上下查看；底部有横向滚动条。

1. **选中帧频谱**：当前帧检测到的频率分量按频率从小到大排列，纵轴为强度（dBFS，-66 ~ 0）。
2. **主导频率**：每帧强度最高分量的频率；纵轴可按 `M` 在曲线（默认）与线性之间切换，曲线单位 `n`（默认 270）显示在标题右侧。
3. **加权近似频率**：位于主导频率下方，每帧按强度权重加权平均频率 `f = Σ(fi·Ai) / ΣAi`，`Ai = 10^(dBi/20)`；纵轴默认曲线，按 `N` 切换线性 / 曲线。
4. **响度**：每帧 RMS 响度与峰值，纵轴 -48 ~ 0 dBFS。

底部状态栏用小号字体显示时间 / 时长、主导频率、加权近似频率、RMS 与峰值响度、帧号；信息放不下时文字下方出现横向拖动条。右下角是“保存”、“另存为…”、“编辑模式:开/关”和倍速控件。

## 播放与视图快捷键

| 操作 | 说明 |
|---|---|
| 空格 | 播放 / 暂停；只有按空格进入播放状态才会发声 |
| ← / → | 光标帧 −1 / +1 帧（1 ms）；Shift 为 ±10 帧 |
| ↑ / ↓ | 光标 ±5 秒 |
| Home / End | 跳到曲首 / 曲尾 |
| 普通左键按住拖动（时间线条上） | 移动播放头；连续平滑跟手，不发声 |
| 鼠标滚轮 | 上下滚动四条横条；`Ctrl` + 滚轮以鼠标位置缩放时间轴 |
| `+` / `-` / `F` | 缩放 / 适应全曲 |
| `A` | 自动跟随开关（默认关；打开后播放头到右侧留白时视图平滑连续跟随，不整页跳动） |
| `M` / `N` | 主导频率 / 加权近似频率纵轴：曲线 ↔ 线性 |
| 右侧竖滚动条、PageUp / PageDown | 上下查看全部横条 |
| 底部横滚动条 | 放大后左右平移 |
| `Ctrl+H` | 打开帮助窗口（可滚动） |

倍速框与 `n` 框使用自绘输入框：点击落光标、拖动选字、双击全选、`Ctrl+A`、`-` 号与小数点输入、右侧 ▲▼ 步进、回车提交、Esc 取消。输入框处于编辑状态时会屏蔽页面级快捷键，不会拦截正常字符输入。

## 编辑模式

所有音频修改都在编辑模式中进行，并通过弹窗完成；主页面不直接放修改控件。

- 用 `Ctrl+E` 或状态栏“编辑模式”按钮进入 / 退出。
- 进入后状态栏出现 `改分量…`、`插无声…`、`改响度…` 按钮。

| 操作 | 说明 |
|---|---|
| `Ctrl` + 左键点频谱竖条 | 选中该频率分量 |
| `Ctrl` + 左键时间线 / `Ctrl` + `Shift` 拖动 | 选一帧 / 划选一段帧（黄色边条） |
| `Ctrl` + ← / →，`Ctrl` + `Shift` + ← / →，`Ctrl+A`，Esc | 选相邻帧 / 扩缩选区 / 全选 / 取消选择 |
| `Enter`（`Shift+Enter` 预置强度）或“改分量…” | 打开修改频率分量弹窗（频率 1 ~ 10000 Hz，强度 -66 ~ 0 dBFS） |
| `Insert` / `Delete` | 给当前帧加分量（默认 1 Hz、0 dBFS）/ 删除选中分量 |
| `Shift+Insert` 或“插无声…” | 打开插入无声帧弹窗，在当前帧后插入若干 1 ms 静音帧 |
| `Ctrl+L` 或“改响度…” | 打开改变响度弹窗：填起始帧、结束帧（都包含）与 dB 变化量（-60 ~ +24），支持“填入当前帧 / 填入选区 / 填入全曲” |
| `Ctrl+C` / `Ctrl+V` / `Ctrl+Delete` | 复制选区帧 / 粘贴到当前帧后 / 删除选区帧 |
| `Ctrl+I` | 插入另一个音频文件的全部内容到当前帧后（自动统一采样率与声道） |
| `Ctrl+Z` / `Ctrl+Shift+Z`（或 `Ctrl+Y`） | 撤销 / 重做；操作名称会显示在提示中 |

修改只作用于内存中的 PCM，标题文件名后的 `*` 表示内容与最初打开的音频不同（用增量内容指纹判断，改回原样或全部撤销后自动消失）。

- `Ctrl+S` / “保存”：若当前文件尚未创建则弹出另存为并创建保存；已打开文件则原地保存回当前文件（按扩展名编码为 WAV / MP3 / M4A，成功后标题里的 `*` 消失，不弹成功提示）。无法直接写回的格式（如 ogg）会提示改用“另存为…”。“另存为…”只有按钮、没有快捷键：把当前项目另存到另一个 WAV / MP3 / M4A 文件，另存后仍保持原打开文件与修改状态，不切换文件，也不弹成功提示。
- `Ctrl+O`：打开新文件（有未保存修改时先询问）。
- 关闭窗口：有未保存修改时先询问。

## 文件与编码

- 解码：Media Foundation（`mfplat.dll` / `mfreadwrite.dll`）。
- 固定帧：解码后如采样率不是 1000 的整数倍，会重采样到最接近的 1000 倍数，因此恒为 1000 帧/秒、每帧严格 1 ms。
- 分析：每帧 Hann 窗 FFT、Hann 窗精确插值求峰值频率、相对门限筛选谱峰；每帧最多 48 个分量。
- 播放：`waveOut` 流式输出，倍速使用 WSOLA 时间伸缩，变速不变调；倍速 1.00 时逐样本直通。
- 导出 WAV 时编码为 16 位交错 PCM。

命令行：

```text
release\audio_analyzer.exe 曲子.mp3                 打开图形界面
release\audio_analyzer.exe                          弹出文件选择框
release\audio_analyzer.exe 曲子.mp3 --dump out.csv  不开窗口，导出逐帧 CSV
```

## 运行与编译环境

- 运行环境：Windows 7 SP1 及以上（推荐 Windows 10 / 11）。程序使用 Media Foundation 解码与编码；Windows 7 需具备系统 Media Foundation 组件，部分编码器的可用性取决于系统版本，缺失时保存对应格式会失败并提示。
- 编译环境：Windows + PowerShell，以及 MinGW-w64 / TDM-GCC 的 `g++`（C++11）。

## 编译

```bat
build.bat
```

脚本先编译 `src\audio_core\audio_core.cpp` 为 `release\audio_core.dll`，再编译 `src\audio_analyzer.cpp` 并链接生成 `release\audio_analyzer.exe`。`audio_core.dll` 必须与 exe 放在同一目录。MP3 保存使用系统自带的 Media Foundation MP3 编码器，M4A 保存使用 Media Foundation AAC 编码器，无需额外安装编码库。构建前请先关闭正在运行的 `audio_analyzer.exe`。

## 发布更新（维护者）

仓库中只保留源码、编译好的程序和说明文档；新的可执行包通过 GitHub Releases 分发。每次更新按以下流程操作：

1. 修改源码后运行 `build.bat`，生成新的 `release\audio_analyzer.exe` 与 `release\audio_core.dll`。
2. 将 `release\audio_analyzer.exe`、`release\audio_core.dll`、`README.md`、`LICENSE` 一起压缩为 `audio_analyzer-win64.zip`，压缩包内不要多套一层文件夹。
3. 提交并推送源码、README 和新的 `release\` 文件：
   ```bat
   git add .
   git commit -m "更新说明"
   git push
   ```
4. 打开 GitHub 仓库右侧的 **Releases → Create a new release**：Tag 填一个日期（例如 `2026.12.20`），Title 填 `音频分析器`，把 `audio_analyzer-win64.zip` 拖入 **Attach binaries**，勾选 **Set as the latest release**，然后点击 **Publish release**。
5. 以后每次都把附件命名为 `audio_analyzer-win64.zip`；固定直链 `https://github.com/scube2/audio_analyzer/releases/latest/download/audio_analyzer-win64.zip` 会自动指向最新一次发布的压缩包。右侧的 **Packages** 用于 npm / Docker 等包管理，本项目不使用，保持 `No packages published` 即可。

## 许可证

本项目原创代码、构建脚本与文档以 MIT 许可证开源，详见 [LICENSE](LICENSE)。`release\audio_core.dll` 由本仓库 `src\audio_core\` 编译而来，适用于同一许可证。