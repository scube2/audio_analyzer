# audio_analyzer 构建脚本（-O3）
# 用法：在仓库根目录双击 build.bat，或运行 powershell -ExecutionPolicy Bypass -File build.ps1
# 产物：release\audio_analyzer.exe + release\audio_core.dll
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

$gxx = 'C:\Program Files (x86)\Dev-Cpp\MinGW64\bin\g++.exe'
$cmd = Get-Command g++ -ErrorAction SilentlyContinue
if ($cmd) { $gxx = $cmd.Source }
if (-not (Test-Path -LiteralPath $gxx)) {
    Write-Output "[build failed] 未找到 g++：请安装 MinGW-w64 / TDM-GCC，并把 g++ 加入 PATH，或安装到默认目录 $gxx"
    exit 1
}

$srcDir = Join-Path $root 'src'
$coreDir = Join-Path $srcDir 'audio_core'
$outDir = Join-Path $root 'release'
$tmpDir = Join-Path $root 'build_tmp'
New-Item -ItemType Directory -Force $outDir, $tmpDir | Out-Null

$coreCpp = Join-Path $coreDir 'audio_core.cpp'
$coreDll = Join-Path $outDir 'audio_core.dll'
$implib = Join-Path $tmpDir 'libaudio_core.a'
$exeOut = Join-Path $outDir 'audio_analyzer.exe'

# 1) audio_core.dll：解码（Media Foundation）+ 逐帧 FFT 分析
$a1 = @('-O3', '-std=c++11', '-Wall', '-Wextra', '-shared', $coreCpp, '-o', $coreDll,
        '-static-libgcc', '-static-libstdc++', "-Wl,--out-implib,$implib", '-lole32')
& $gxx @a1
if ($LASTEXITCODE -ne 0) {
    Write-Output '[build failed] audio_core.dll'
    Remove-Item $tmpDir -Recurse -Force -ErrorAction SilentlyContinue
    exit 1
}
Write-Output '[build ok] release\audio_core.dll'

# 2) audio_analyzer.exe：界面程序，链接上面的导入库
$a2 = @('-O3', '-std=c++11', '-Wall', '-Wextra', '-mwindows', '-I', $coreDir,
        (Join-Path $srcDir 'audio_analyzer.cpp'), '-o', $exeOut,
        '-L', $tmpDir, '-laudio_core', '-lwinmm', '-lole32', '-lcomdlg32', '-lshell32',
        '-lgdi32', '-luser32', '-lmfplat', '-lmfuuid', '-static-libgcc', '-static-libstdc++')
& $gxx @a2
if ($LASTEXITCODE -ne 0) {
    Write-Output '[build failed] audio_analyzer.exe'
    Remove-Item $tmpDir -Recurse -Force -ErrorAction SilentlyContinue
    exit 1
}
Write-Output '[build ok] release\audio_analyzer.exe (+ release\audio_core.dll)'

Remove-Item $tmpDir -Recurse -Force -ErrorAction SilentlyContinue
Write-Output '[done] 运行 release\audio_analyzer.exe（audio_core.dll 必须与 exe 同目录）'