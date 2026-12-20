# 更新方式说明（audio_analyzer）

本文说明如何修改源码、重新构建程序、验证以及发布到 GitHub。

## 1. 环境要求

- Windows 10 / 11（程序使用 Win32、Media Foundation、waveOut）。
- PowerShell（Windows 自带即可）。
- MinGW-w64 的 `g++`，支持 C++11；已在 TDM-GCC 4.9.2 上验证。
  - 脚本优先从 `PATH` 中查找 `g++`；找不到时使用默认路径 `C:\Program Files (x86)\Dev-Cpp\MinGW64\bin\g++.exe`。
  - 如需更换编译器路径，修改 `build.ps1` 顶部的 `$gxx` 默认值即可。

## 2. 目录说明

| 路径 | 作用 |
|---|---|
| `src/audio_analyzer.cpp` | 主程序：界面、播放、编辑、文件读写 |
| `src/audio_core/audio_core.cpp`、`audio_core.h` | 解码与逐帧 FFT 分析，编译为 `audio_core.dll` |
| `src/audio_core/wsola_player.h` | 流式播放与 WSOLA 变速不变调 |
| `release/audio_analyzer.exe` | 可直接运行的程序 |
| `release/audio_core.dll` | 运行必需组件，必须和 exe 同目录 |
| `build.ps1` / `build.bat` | 一键构建脚本 |

## 3. 修改与本地构建

1. 关闭正在运行的 `release\audio_analyzer.exe`（否则链接时可能无法覆盖 exe）。
2. 修改 `src\` 下的源码；如改了 `audio_core.cpp` / `audio_core.h`，无需手动同步 DLL，构建脚本会一起重编。
3. 在仓库根目录运行：

   ```bat
   build.bat
   ```

   或：

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
   ```

4. 脚本会生成新的 `release\audio_analyzer.exe` 与 `release\audio_core.dll`，临时文件 `build_tmp\` 在成功后自动清理。
5. 如构建失败，检查 `build.ps1` 输出的 `[build failed]` 提示；常见原因是未找到 `g++` 或程序仍在运行。

## 4. 本地验证

- 双击 `release\audio_analyzer.exe`，打开一首 mp3 / wav 验证界面、频谱、播放、缩放与编辑弹窗。
- 命令行回归：

  ```text
  release\audio_analyzer.exe 曲子.mp3 --dump out.csv
  ```

- 检查 `release\` 中同时存在 `audio_analyzer.exe` 与 `audio_core.dll`。
- 修改功能后，建议同步更新 `README.md` 中对应的界面、快捷键或编辑操作说明。

## 5. 发布到 GitHub

1. 确认工作区干净并只包含需要的文件：

   ```bat
   git status
   ```

   `release\` 中的 exe 和 dll 需要随仓库提交，方便直接下载运行；`build_tmp\` 不应提交。

2. 提交并推送：

   ```bat
   git add .
   git commit -m "说明本次修改"
   git push origin main
   ```

   （如果默认分支名是 `master`，把 `main` 换成 `master`。）

3. 如果使用 GitHub Releases 发布可执行文件：在仓库页面 `Releases` → `Draft a new release`，填写版本标签与说明，上传 `release\audio_analyzer.exe` 和 `release\audio_core.dll`（两个文件需一起下载并放在同一目录）。

4. 首次上传前在 GitHub 新建同名空仓库（Repository name 填 `audio_analyzer`），**不要勾选 Add README、Add .gitignore、Add license**（本地已包含 README 与 `.gitignore`，避免产生分叉提交），然后在本目录关联远程仓库：

   ```bat
   git init
   git branch -M main
   git remote add origin https://github.com/<你的用户名>/audio_analyzer.git
   git add .
   git commit -m "Initial commit"
   git push -u origin main
   ```

## 6. 注意事项

- `audio_analyzer.exe` 与 `audio_core.dll` 必须成对更新、放在同一目录。
- 不要提交 `build_tmp\`、个人音频样本或临时测试输出。
- 发布前请确认 README 中的目录结构与实际文件一致。