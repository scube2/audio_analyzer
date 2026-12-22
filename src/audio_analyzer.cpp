// ============================================================================
//  audio_analyzer.cpp —— 音频分析器：音高(频率) / 响度 时间线分析（界面层，Win32 + GDI）
//  （v13 起由 mp3_analyzer 改名：它不只分析 mp3，wav / m4a / wma / flac 等都一样分析）
//
//  代码分成几块（v9 起不再堆在一个 cpp 里）：
//    · audio_core.h / audio_core.cpp  → 编译成 audio_core.dll：解码（Media Foundation）
//      + 逐帧 FFT 分析（响度、谱峰分量、主导频率），对外是 C API（ac_decode / ac_analyzer_*）。
//    · wsola_player.h                 → 流式播放器 + WSOLA 变速（保音高）。
//    · audio_analyzer.cpp（本文件）   → 窗口、绘制、交互、编辑、撤销/另存。
//
//  编译见 build.bat：先编 audio_core.dll，再编本文件并链接导入库 libaudio_core.a
//  用法：
//    audio_analyzer.exe 曲子.mp3              打开图形界面（支持 mp3 / wav / m4a / wma / flac 等）
//    audio_analyzer.exe                       弹出文件选择框
//    audio_analyzer.exe 曲子.mp3 --dump a.csv 不开窗口，把逐帧数据导出为 CSV
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <mmsystem.h>
#include <commdlg.h>
#include <shellapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <mfreadwrite.h>

#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <cstdint>
#include <vector>
#include <string>
#include <algorithm>

#include "audio_core.h"
#include "wsola_player.h"

// ---------------------------------------------------------------------------
// 0. 常量与小工具
// ---------------------------------------------------------------------------
static const double DB_LO          = -48.0;  // 响度条显示下限 (dBFS)
static const double DB_HI          = 0.0;    // 响度条显示上限
static const double SPEC_DB_LO     = -66.0;  // 选中帧频谱条显示下限 (dBFS)
static const double DOM_HZ_HI      = 2000.0; // 主导频率条显示上限 (Hz)
static const double F_MIN_HZ       = 40.0;   // 谱峰检测 / 频谱配色 的频率下限 (Hz)
static const double F_MAX_HZ       = 10000.0;// 谱峰检测 / 频谱配色 的频率上限 (Hz)
static const double COMP_F_MIN_HZ  = 1.0;    // 手动编辑分量时允许的最小频率 (Hz)
static const double COMP_F_MAX_HZ  = 10000.0;// 手动编辑分量时允许的最大频率 (Hz)
static const int    MAX_COMPS      = AC_MAX_COMPS; // 每帧最多保留的分量数 (48)
static const int    GUTTER_W       = 66;     // 左侧刻度栏宽度
static const int    PAD            = 16;
static const int    BAND_H         = 24;     // 每个横条顶部标题带高度
static const int    STRIP_GAP      = 12;     // 横条之间的间距
static const double CONTENT_SCALE  = 1.5;    // 条带总高 = 可视区高度 × 1.5
static const double PI_D           = 3.14159265358979323846;

// 关窗时置 1，让后台加载线程尽快收工（在 App 定义之前就要用到）
static volatile LONG g_abortLoad = 0;

#define WM_APP_LOAD_DONE (WM_APP + 1)   // wParam: 1 = 成功，0 = 失败

// UTF-8 窄字符串 → UTF-16 宽字符串（支持中文）
static std::wstring W(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

static std::string TimeStr(double t, int decimals) {
    if (t < 0) t = 0;
    int m = (int)(t / 60.0);
    double s = t - m * 60.0;
    char buf[64];
    if (decimals == 2)      snprintf(buf, sizeof buf, "%02d:%05.2f", m, s);
    else if (decimals == 1) snprintf(buf, sizeof buf, "%02d:%04.1f", m, s);
    else                    snprintf(buf, sizeof buf, "%02d:%02d", m, (int)s);
    return buf;
}

static std::wstring BaseName(const std::wstring& p) {
    size_t k = p.find_last_of(L"\\/");
    return k == std::wstring::npos ? p : p.substr(k + 1);
}

// v7：本程序窗口不使用系统输入法（相当于强制英文键盘）：窗口与输入法上下文解除关联后，
// 按键不再经过中文输入法组词，直接以 ASCII 字符（WM_CHAR：0-9 . 等）送进窗口。
// 动态加载 imm32.dll，免得改链接参数。
typedef HANDLE (WINAPI *PFN_ImmAssociateContext)(HWND, HANDLE);
static HMODULE g_hImm = nullptr;
static PFN_ImmAssociateContext g_pImmAssoc = nullptr;
static void DisableImeForWindow(HWND hwnd) {
    if (!g_pImmAssoc) {
        g_hImm = LoadLibraryW(L"imm32.dll");
        if (g_hImm) g_pImmAssoc = (PFN_ImmAssociateContext)(void*)GetProcAddress(g_hImm, "ImmAssociateContext");
    }
    if (g_pImmAssoc && hwnd) g_pImmAssoc(hwnd, nullptr);
}

// ---------------------------------------------------------------------------
// 1. 解码（解码器在 audio_core.dll 的 ac_decode 里；这里把它给的 PCM 搬进 AudioData）
// ---------------------------------------------------------------------------
struct AudioData {
    std::vector<int16_t> pcm;   // 交错多声道 16bit PCM
    UINT32 sampleRate;
    UINT32 channels;
    AudioData() : sampleRate(0), channels(0) {}
    double Duration() const { return sampleRate ? (double)pcm.size() / channels / sampleRate : 0.0; }
};

static void DecodeProgressCb(void* user, int permille) {
    // v19：audio_core 的解码回调已改为 0..1000；本程序总进度里“解码”占前 30%，换算到 0..300
    volatile LONG* p = (volatile LONG*)user;
    if (p) {
        if (permille < 0) permille = 0;
        if (permille > 1000) permille = 1000;
        *p = (LONG)(((long long)permille * 300 + 500) / 1000);
    }
}

// v14：为了做到“1 帧严格 = 1 ms（每秒恰好 1000 帧）”的整数帧率，采样率必须是 1000 的整数倍。
// 解码出来不是的话（最常见 44100，之前 hop = 44100/1000 = 44 取整，实际 44100/44 = 1002.27 帧/秒，
// 界面显示 1002 帧/秒，和 PhiraEditer 的 1 帧 = 1 ms 对不齐），就在解码后重采样到最接近的
// 1000 的倍数（44100 → 44000，22050 → 22000，48000/96000 本来就整除则不动）。
// 用 Catmull-Rom 三次插值（不是线性插值，避免高频失真）；之后 hop = sr/1000 是整数，
// 帧 i 的时间槽严格是 [i/1000, (i+1)/1000) 秒，频谱分析仍按新的真实采样率换算，音高读数不变。
static void ResampleToFixedFps(AudioData& a) {
    if (a.sampleRate == 0 || a.channels == 0) return;
    if (a.sampleRate % 1000 == 0) return;                 // 已经是整数 1000 帧/秒
    UINT32 nsr = (a.sampleRate + 500) / 1000 * 1000;      // 取最接近的 1000 的倍数
    if (nsr < 8000) nsr = 8000;
    UINT32 ch = a.channels;
    size_t inFrames = a.pcm.size() / ch;
    if (inFrames < 2 || inFrames > 100000000) return;
    size_t outFrames = (size_t)floor((double)inFrames * (double)nsr / (double)a.sampleRate + 0.5);
    if (outFrames < 1) outFrames = 1;
    std::vector<int16_t> out(outFrames * ch);
    double ratio = (double)a.sampleRate / (double)nsr;
    const int16_t* src = &a.pcm[0];
    for (size_t j = 0; j < outFrames; j++) {
        double pos = (double)j * ratio;
        size_t i1 = (size_t)floor(pos);
        if (i1 >= inFrames) i1 = inFrames - 1;
        double f = pos - (double)i1;
        size_t im1 = i1 > 0 ? i1 - 1 : 0;
        size_t ip1 = i1 + 1 < inFrames ? i1 + 1 : inFrames - 1;
        size_t ip2 = i1 + 2 < inFrames ? i1 + 2 : inFrames - 1;
        for (UINT32 c = 0; c < ch; c++) {
            double p0 = src[im1 * ch + c], p1 = src[i1 * ch + c];
            double p2 = src[ip1 * ch + c], p3 = src[ip2 * ch + c];
            double v = 0.5 * ((2.0 * p1) + (-p0 + p2) * f + (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * f * f + (-p0 + 3.0 * p1 - 3.0 * p2 + p3) * f * f * f);
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            out[j * ch + c] = (int16_t)floor(v + 0.5);
        }
    }
    a.pcm.swap(out);
    a.sampleRate = nsr;
}

static bool DecodeAudio(const wchar_t* path, AudioData& out, std::wstring& err, volatile LONG* permille = nullptr) {
    out.pcm.clear(); out.sampleRate = 0; out.channels = 0;
    wchar_t eb[AC_ERR_CAP];
    eb[0] = 0;
    AcAudio raw;
    memset(&raw, 0, sizeof(raw));
    int ok = ac_decode(path, &raw, eb, AC_ERR_CAP, permille ? DecodeProgressCb : nullptr, const_cast<LONG*>(permille));
    if (!ok || !raw.pcm || raw.channels <= 0 || raw.sampleRate <= 0 || raw.frameCount <= 0) {
        err = eb[0] ? std::wstring(eb) : std::wstring(L"解码失败。");
        ac_free_audio(&raw);
        return false;
    }
    out.sampleRate = (UINT32)raw.sampleRate;
    out.channels = (UINT32)raw.channels;
    out.pcm.assign(raw.pcm, raw.pcm + (size_t)raw.frameCount * (size_t)raw.channels);
    ac_free_audio(&raw);
    ResampleToFixedFps(out);        // v14：保证采样率是 1000 的倍数 → 严格 1000 帧/秒
    return true;
}

// ---------------------------------------------------------------------------
// 2. 数据结构（AcComp / AcFrame 来自 audio_core.h，这里起别名沿用旧名字）
// ---------------------------------------------------------------------------
typedef AcComp  Comp;       // 一个谱峰（一帧里出现的一个频率分量）：freq  Hz / db 强度 dBFS
typedef AcFrame FrameInfo;  // 一帧的分析结果：rms / db / peakDb / domFreq / domDb / onset

// 自绘数字输入框的编辑状态（不建子窗口 EDIT，因为父窗口重绘会把子窗口盖住）
// 选择区间用 Windows EDIT 的方式表示：anchor = 起点（鼠标按下 / Shift+方向键），cursor = 活动端；
// anchor == -1 或 anchor == cursor 表示没有选中。
struct EditBox {
    bool editing;
    int anchor;             // 选择锚点；-1 = 无选择
    std::string buf;        // 编辑中的文字
    int cursor;             // 光标位置：0 .. buf.size()
    EditBox() : editing(false), anchor(-1), cursor(0) {}
};

// v7：剪贴板（复制的若干帧：PCM 切片 + 分析数据）
struct FrameClip {
    int nFrames;
    std::vector<int16_t> pcm;
    std::vector<FrameInfo> frames;
    std::vector<Comp> comps;
    std::vector<int> offsets;   // 相对偏移，size = nFrames + 1，offsets[0] = 0
    FrameClip() : nFrames(0) {}
};

// v8：撤销 / 重做历史里的一份完整音频状态（PCM + 逐帧分析结果 + 分量表）。
// history[0] 永远是“打开时的根音频”（原样），当前状态总是 history[histIdx]；
// 所以 histIdx != 0 就等价于“当前音频与根音频不同”（界面与窗口标题上打 *）。
struct HistoryState {
    std::vector<int16_t> pcm;
    std::vector<FrameInfo> frames;
    std::vector<Comp> comps;
    std::vector<int> compOffsets;
    std::wstring label;             // 产生这份状态的操作名（预留显示用）
    unsigned long long fpA, fpB;    // v16：该状态 PCM 内容的 128 位指纹
    // 音频格式（采样率 / 声道数）与由此派生的分析参数：格式调整也要能撤销 / 重做
    UINT32 sampleRate, channels;
    int frameLen, hop;
    HistoryState() : fpA(0), fpB(0), sampleRate(0), channels(0), frameLen(0), hop(0) {}
};

struct App {
    HWND hwnd;
    AudioData audio;
    std::vector<FrameInfo> frames;
    std::vector<Comp> comps;        // 所有帧的谱峰按帧顺序平铺存放
    std::vector<int> compOffsets;   // compOffsets[i]..compOffsets[i+1] 是第 i 帧的分量
    std::wstring fileName;
    std::wstring filePath;

    // 分析参数
    int sr, frameLen, hop, nFrames;

    Player player;
    bool playerOK;
    bool playing, paused;
    double curTime;
    double speed;           // 播放倍速（0.01 ~ 4.00）
    EditBox speedBox;       // 倍速输入框
    RECT rcSpeedEdit, rcSpeedUp, rcSpeedDown;
    double domN;            // 主导频率“曲线”纵轴的单位 n（Hz）：公式里的 f = 频率 ÷ n，默认 270
    EditBox nBox;           // n 输入框
    RECT rcNEdit, rcNUp, rcNDown;
    int dragEdit;           // 正在按住鼠标选择文字的输入框：0 = 无，1 = 倍速框，2 = n 框，3 = 频率框，4 = 强度框，5 = 插帧数框，6 = 响度增益框
    bool dragResumePlay;    // 按下拖动播放头时音频正在放 → 松开后从新位置续播
    int vertCenterDx;       // 竖排数字（270° 字体）水平居中所需的 x 偏移（启动时量出来的）

    // v7：帧/频谱编辑状态（v8：全部只在“编辑模式”下可见 / 可用）
    EditBox freqBox, dbBox, insBox;   // 选中分量的频率、强度；插无声帧的帧数（都和倍速框同款输入框）
    RECT rcFreqEdit, rcDbEdit, rcInsEdit;
    int specCtlLeft;        // 频谱标题带右侧编辑控件的最左 x（左侧标题文字裁到这里为止）
    double insCount;        // 插入无声帧的帧数（默认 1）
    // v19：响度编辑（响度条标题带右端：增益输入框 + 本帧 / 选区 / 全曲 三个应用按钮）
    EditBox loudBox;
    RECT rcLoudEdit, rcLoudBtnFrame, rcLoudBtnSel, rcLoudBtnAll;
    int loudCtlLeft;        // 响度条标题带右侧响度控件最左 x（左侧标题文字裁到这里）
    double loudDb;          // 本次应用的变化量（dB，+ 更响 / - 更轻）
    int selComp;            // “选中帧频谱”里点中的竖条（帧内下标），-1 = 没选中
    int selCompFrame;       // 选中该竖条时所在的帧号
    int selA, selB;         // 帧选区两端（含端点）；selA < 0 = 没有选区
    FrameClip clip;         // 复制下来的帧

    // v8：编辑模式 / 选择 / 撤销重做 / 另存
    bool editMode;          // 编辑模式（Ctrl+E 或状态栏按钮切换）；只有在这个模式下才能选择与编辑
    RECT rcEditBtn, rcSaveBtn, rcSaveAsBtn;   // 状态栏里的“编辑模式”按钮、“保存”按钮与“另存为…”按钮
    RECT rcBtnComp, rcBtnIns, rcBtnLoud;  // 编辑模式的三个“打开修改界面”按钮（改分量… / 插无声… / 改响度…）
    RECT rcBtnFmt;                        // 编辑模式的“音频格式…”按钮（采样率 / 声道数）
    int dragMode;           // 拖动时的模式：0 = 普通左键定位，1 = Ctrl+左键 选单帧，2 = Ctrl+Shift+左键 选一段
    int swallowChar;        // 用键盘打开输入框后，吞掉随之而来的那一个 WM_CHAR（回车 / Tab）
    std::vector<HistoryState> history;  // 撤销历史：history[histIdx] = 当前状态，history[0] = 根音频
    int histIdx;            // 当前状态下标；0 = 仍是打开时的原音频
    bool modified;          // v16：当前 PCM 指纹 != 根 PCM 指纹（显示 *）；改回原样会自动消失
    unsigned long long fpA, fpB;        // 当前 PCM 内容的 128 位增量指纹（O(k) 更新）
    unsigned long long rootFpA, rootFpB;// 打开时根音频的指纹（基准）
    std::vector<std::wstring> importedPaths;  // 插入过的音频文件（另存时也不允许覆盖它们）

    // 视图参数
    double zoom;            // 每帧占多少像素
    double scrollFrame;     // 绘图区最左边对应的帧号（可为小数）
    int vScroll;            // 三个横条的竖直滚动量（像素）
    bool autoFollow;
    bool userZoomed;        // 用户是否手动缩放过（加载中就不再自动适应全曲）
    bool dragging;

    // v13：状态栏信息文字（音频复杂时很长，窗口放不下）——缩小字体 + 横向拖动条查看
    int statusScroll;       // 状态文字向左滚动的像素
    int statusTextW;        // 状态文字总宽（每次绘制时量出，供滚轮 / 夹取用）
    bool dragStatus;        // 正在拖状态栏横向滚动条的滑块
    int dragStatusGrab;     // 按下点相对滑块左边的偏移（px）
    int dragStatusL;        // 拖动开始时滚动条轨道左边 x
    int dragStatusTravel;   // 拖动开始时滑块可移动的行程（px）
    int dragStatusMax;      // 拖动开始时的最大滚动量（px）

    int curW, curH;

    HFONT fontTitle, fontUI, fontSmall, fontVert;
    HBRUSH brPitch[64], brLoud[64];
    HBRUSH brBg, brHeader, brStatus, brPanel, brGutter, brGrid, brBorder, brUnvoiced, brTick, brPlayhead, brLoadFill, brArrow, brGap, brSel, brStatusThumb;

    // 帮助窗口状态
    HWND helpWnd;
    int helpScroll, helpContentH, helpPageH;

    // 后台加载状态（worker 线程写，UI 线程读；靠 WM_APP 消息做同步点）
    HANDLE loader;
    volatile LONG loadStage;     // 0 = 解码中，1 = 分析中，2 = 完成，3 = 出错
    volatile LONG loadPermille;  // 总体进度 0..1000（解码占 0..300，分析占 300..1000）
    volatile LONG framesReady;   // 已算完的帧数（worker 逐个发布，UI 只读这部分）
    volatile LONG loadAbort;     // 关窗时置 1，让 worker 尽快退出
    bool loadOk;
    std::wstring loadErr;
    int domMode;                 // 主导频率条纵轴：0 = 线性，1 = 曲线 (1/f)^(1/(f-1))（f 以 n·Hz 计），默认 1 曲线
    int avgMode;                 // 加权近似频率条纵轴：0 = 线性，1 = 曲线，默认 1 曲线

    App()
        : hwnd(nullptr), sr(44000), frameLen(1024), hop(44), nFrames(0),
          playerOK(false), playing(false), paused(false), curTime(0.0), speed(1.0),
          domN(270.0), dragEdit(0), dragResumePlay(false), vertCenterDx(0),
          specCtlLeft(0), insCount(1.0), loudCtlLeft(0), loudDb(3.0), selComp(-1), selCompFrame(-1), selA(-1), selB(-1),
          editMode(false), dragMode(0), swallowChar(0), histIdx(0), modified(false),
          fpA(0), fpB(0), rootFpA(0), rootFpB(0),
          zoom(1.0), scrollFrame(0.0), vScroll(0), autoFollow(false), userZoomed(false), dragging(false),
          statusScroll(0), statusTextW(0), dragStatus(false), dragStatusGrab(0), dragStatusL(0), dragStatusTravel(0), dragStatusMax(0),
          curW(0), curH(0), fontTitle(nullptr), fontUI(nullptr), fontSmall(nullptr), fontVert(nullptr),
          brBg(nullptr), brHeader(nullptr), brStatus(nullptr), brPanel(nullptr), brGutter(nullptr),
          brGrid(nullptr), brBorder(nullptr), brUnvoiced(nullptr), brTick(nullptr), brPlayhead(nullptr), brLoadFill(nullptr), brArrow(nullptr), brGap(nullptr), brSel(nullptr), brStatusThumb(nullptr),
          helpWnd(nullptr), helpScroll(0), helpContentH(0), helpPageH(0),
          loader(nullptr), loadStage(0), loadPermille(0), framesReady(0),
          loadOk(false), domMode(1), avgMode(1) {
        memset(&rcSpeedEdit, 0, sizeof(rcSpeedEdit));
        memset(&rcSpeedUp, 0, sizeof(rcSpeedUp));
        memset(&rcSpeedDown, 0, sizeof(rcSpeedDown));
        memset(&rcNEdit, 0, sizeof(rcNEdit));
        memset(&rcNUp, 0, sizeof(rcNUp));
        memset(&rcNDown, 0, sizeof(rcNDown));
        memset(&rcFreqEdit, 0, sizeof(rcFreqEdit));
        memset(&rcDbEdit, 0, sizeof(rcDbEdit));
        memset(&rcInsEdit, 0, sizeof(rcInsEdit));
        memset(&rcLoudEdit, 0, sizeof(rcLoudEdit));
        memset(&rcLoudBtnFrame, 0, sizeof(rcLoudBtnFrame));
        memset(&rcLoudBtnSel, 0, sizeof(rcLoudBtnSel));
        memset(&rcLoudBtnAll, 0, sizeof(rcLoudBtnAll));
        memset(&rcEditBtn, 0, sizeof(rcEditBtn));
        memset(&rcSaveBtn, 0, sizeof(rcSaveBtn));
        memset(&rcSaveAsBtn, 0, sizeof(rcSaveAsBtn));
        memset(&rcBtnComp, 0, sizeof(rcBtnComp));
        memset(&rcBtnIns, 0, sizeof(rcBtnIns));
        memset(&rcBtnLoud, 0, sizeof(rcBtnLoud));
        memset(&rcBtnFmt, 0, sizeof(rcBtnFmt));
        for (int i = 0; i < 64; i++) brPitch[i] = brLoud[i] = nullptr;
    }
};

static App g;

// 按当前 g.audio 重新打开播放器（wsola_player.h 里的 Player 只认裸 PCM 指针 + 格式）
static bool OpenPlayer() {
    return g.player.Open(g.audio.pcm.empty() ? nullptr : &g.audio.pcm[0], g.audio.pcm.size(),
                         (int)g.audio.sampleRate, (int)g.audio.channels);
}

// ---------------------------------------------------------------------------
// 4. 分析（FFT 与谱峰检测在 audio_core.dll 里；这里负责逐帧汇总与进度发布）
// ---------------------------------------------------------------------------
static void AnalyzeAudio() {
    const int sr = (int)g.audio.sampleRate;
    int totalSamples = (int)(g.audio.pcm.size() / g.audio.channels);
    int N = 1024, hop = 441;
    ac_frame_params(sr, &N, &hop);
    g.sr = sr; g.frameLen = N; g.hop = hop;
    int nFrames = (totalSamples + hop - 1) / hop;
    if (nFrames < 1) nFrames = 1;
    g.nFrames = nFrames;
    // v7：把 PCM 补齐到整数帧（每帧恰好 hop 个采样），这样“帧 ↔ 采样段”严格一一对应，
    // 帧级编辑（插入 / 删除 / 复制 / 粘贴）都按整帧切片，不会错位（最多多补不到 10 ms 的静音）。
    {
        size_t need = (size_t)nFrames * hop * (size_t)g.audio.channels;
        if (g.audio.pcm.size() < need) g.audio.pcm.resize(need, 0);
        totalSamples = nFrames * hop;
    }
    g.frames.assign(nFrames, FrameInfo());
    g.compOffsets.assign(nFrames + 1, 0);
    // 一次性预留好全部容量：worker 用 push_back 写、UI 同时读，容量固定才不会搬家
    g.comps.clear();
    g.comps.reserve((size_t)nFrames * MAX_COMPS);
    g.framesReady = 0;

    AcAnalyzer* an = ac_analyzer_create(&g.audio.pcm[0], totalSamples, (int)g.audio.channels, sr, N, hop);
    if (!an) { g.loadPermille = 1000; g.framesReady = nFrames; return; }

    AcComp tmp[AC_MAX_COMPS];
    for (int i = 0; i < nFrames; i++) {
        if (g_abortLoad) break;
        FrameInfo fi;
        int nc = 0;
        ac_analyzer_frame(an, i, &fi, tmp, AC_MAX_COMPS, &nc);
        // 追加到全局分量数组
        for (int k = 0; k < nc; k++) g.comps.push_back(tmp[k]);
        g.compOffsets[i + 1] = (int)g.comps.size();

        g.frames[i] = fi;
        // 顺序很重要：分量 → compOffsets[i+1] → frames[i] → 最后才发布 framesReady
        g.framesReady = i + 1;
        g.loadPermille = 300 + (LONG)((long long)(i + 1) * 700 / nFrames);
    }
    ac_analyzer_destroy(an);
    g.loadPermille = 1000;
}

// 帧号 ↔ 时间：第 i 帧独占时间槽 [i/fps, (i+1)/fps)（fps = 100 帧/秒，槽宽 10 ms）。
// 竖条就画在这个槽上，所以相邻两根竖条的分界线正好是两帧的分界线；
// 播放头 / 标尺 / 点击选择都用同一个映射，不会再差半帧。
static double FramesPerSec() { return (double)g.sr / g.hop; }
static double TimeOfFrameD(double f) { return (f + 0.5) / FramesPerSec(); }   // 槽中心时刻
static double FrameOfTimeD(double t) { return t * FramesPerSec(); }           // 时间 → 帧坐标（槽边界为整数）

static int CurrentFrameIndex() {
    if (g.nFrames <= 0) return -1;
    int fi = (int)floor(g.curTime * FramesPerSec());
    if (fi < 0) fi = 0;
    if (fi > g.nFrames - 1) fi = g.nFrames - 1;
    return fi;
}

// 已经分析好、可以安全绘制的帧数（加载过程中是逐步增长的）
static int ReadyFrames() {
    int n = (int)g.framesReady;
    if (n > g.nFrames) n = g.nFrames;
    return n < 0 ? 0 : n;
}

// ---------------------------------------------------------------------------
// 5. 资源（字体 / 画刷 / 渐变色）
// ---------------------------------------------------------------------------
static COLORREF LerpColor(COLORREF a, COLORREF b, double t) {
    int ar = GetRValue(a), ag = GetGValue(a), ab = GetBValue(a);
    int br = GetRValue(b), bg = GetGValue(b), bb = GetBValue(b);
    return RGB((int)(ar + (br - ar) * t + 0.5), (int)(ag + (bg - ag) * t + 0.5), (int)(ab + (bb - ab) * t + 0.5));
}

// 频率条色带：低频 → 高频：天蓝 → 靛蓝 → 粉紫
static COLORREF FreqColor(double t) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    COLORREF c0 = RGB(56, 189, 248), c1 = RGB(129, 140, 248), c2 = RGB(244, 114, 182);
    return t < 0.5 ? LerpColor(c0, c1, t / 0.5) : LerpColor(c1, c2, (t - 0.5) / 0.5);
}

// 响度条色带：按 dBFS 从静到爆：绿 → 黄绿 → 黄 → 橙 → 红
static COLORREF LoudColor(double db) {
    struct Stop { double db; COLORREF c; };
    static const Stop stops[] = {
        { DB_LO, RGB( 52, 211, 153) },
        { -30.0, RGB(163, 230,  53) },
        { -20.0, RGB(250, 204,  21) },
        { -12.0, RGB(251, 146,  60) },
        {  -4.0, RGB(248, 113, 113) },
        {   0.0, RGB(220,  38,  38) },
    };
    const int n = (int)(sizeof(stops) / sizeof(stops[0]));
    if (db <= stops[0].db) return stops[0].c;
    if (db >= stops[n - 1].db) return stops[n - 1].c;
    for (int i = 0; i < n - 1; i++) {
        if (db >= stops[i].db && db <= stops[i + 1].db) {
            double t = (db - stops[i].db) / (stops[i + 1].db - stops[i].db);
            return LerpColor(stops[i].c, stops[i + 1].c, t);
        }
    }
    return stops[n - 1].c;
}

// 频率 40..10000 Hz 对数映射到 0..1，用于选色
static double FreqT(double hz) {
    if (hz < F_MIN_HZ) hz = F_MIN_HZ;
    if (hz > F_MAX_HZ) hz = F_MAX_HZ;
    return (log10(hz) - log10(F_MIN_HZ)) / (log10(F_MAX_HZ) - log10(F_MIN_HZ));
}

// 主导频率条纵轴：曲线模式的高度比例 h(f) = (1/f)^(1/(f-1))，f=1 时取 1/e（极限）
// f→0+ 时 h→0，f→∞ 时 h→1，在 (0,∞) 上单调递增，所以可以二分反解
static double DomCurveFrac(double f) {
    if (!(f > 0.0)) return 0.0;
    if (fabs(f - 1.0) < 1e-12) return exp(-1.0);
    return pow(1.0 / f, 1.0 / (f - 1.0));
}

// 反解：给出高度比例 h ∈ (0,1)，求对应频率（几何二分，200 次足够）
static double DomCurveInverse(double h) {
    if (h <= 0.0) return 0.0;
    if (h >= 1.0) return 1.0e6;
    double lo = 1e-5, hi = 1.0e6;
    for (int i = 0; i < 200; i++) {
        double mid = sqrt(lo * hi);
        if (DomCurveFrac(mid) < h) lo = mid; else hi = mid;
    }
    return sqrt(lo * hi);
}

// 曲线模式的“单位”：公式里的 f 以 n·Hz 计（f = 频率 ÷ n），n 可在主导频率横条标题右侧的输入框里调，默认 270（▲/▼ 每次 ±10）。
static double DomCurveScale() { return g.domN > 0.0 ? g.domN : 270.0; }

// 频率条：某个频率对应的竖条高度比例（0..1）；mode 0 = 线性 0..2000 Hz，1 = 曲线
static double FreqFracMode(double hz, int mode) {
    if (!(hz > 0.0)) return 0.0;
    if (mode == 1) {
        double f = hz / DomCurveScale();
        if (f > 1.0e6) f = 1.0e6;
        double t = DomCurveFrac(f);
        if (t > 1.0) t = 1.0;
        if (t < 0.0) t = 0.0;
        return t;
    }
    double t = hz / DOM_HZ_HI;
    if (t > 1.0) t = 1.0;
    return t;
}

// 频率数值的简短写法（不带单位）：0.11 / 3.3 / 47 / 1250
static std::wstring FreqNum(double hz) {
    char b[32];
    if (hz < 10.0)       snprintf(b, sizeof b, "%.2f", hz);
    else if (hz < 100.0) snprintf(b, sizeof b, "%.1f", hz);
    else                 snprintf(b, sizeof b, "%.0f", hz);
    return W(b);
}

// ---------------------------------------------------------------------------
// 4.5 自绘数字输入框（状态栏右下的“倍速”与主导频率标题带里的“曲线单位 n”共用）
//     不用子窗口 EDIT：父窗口整幅重绘时会把子窗口盖住、显示旧值。
// ---------------------------------------------------------------------------
static void FillCol(HDC dc, const RECT& r, HBRUSH br);

static double RoundTo(double v, int dec) {
    double p = pow(10.0, (double)dec);
    if (!(p > 0.0)) return v;
    return floor(v * p + 0.5) / p;
}

static std::string NumToText(double v, int decimals, bool trimZeros) {
    char b[64];
    snprintf(b, sizeof b, "%.*f", decimals, v);
    std::string s = b;
    if (trimZeros && s.find('.') != std::string::npos) {
        while (!s.empty() && s[s.size() - 1] == '0') s.erase(s.size() - 1);
        if (!s.empty() && s[s.size() - 1] == '.') s.erase(s.size() - 1);
    }
    return s;
}

// 进入编辑：保留当前数值的文字（不整体替换），光标落在末尾（或鼠标点到的字符位置）
static void BoxBeginEdit(EditBox& e, double value, int decimals, bool trimZeros, int cursorPos) {
    e.editing = true;
    e.anchor = -1;
    e.buf = NumToText(value, decimals, trimZeros);
    if (cursorPos < 0 || cursorPos > (int)e.buf.size()) cursorPos = (int)e.buf.size();
    e.cursor = cursorPos;
}

static void BoxEndEdit(EditBox& e) {
    e.editing = false;
    e.anchor = -1;
    e.cursor = 0;
}

// 当前是否有选中文字；有则给出 [a, b)
static bool BoxSel(const EditBox& e, int& a, int& b) {
    if (e.anchor < 0 || e.anchor == e.cursor) return false;
    if (e.anchor < e.cursor) { a = e.anchor; b = e.cursor; }
    else                     { a = e.cursor; b = e.anchor; }
    if (a < 0) a = 0;
    int len = (int)e.buf.size();
    if (b > len) b = len;
    return a < b;
}

// 删除选中的文字，光标落到选区起点（= 选中第一个字符的位置），选择取消
static void BoxDeleteSel(EditBox& e) {
    int a, b;
    if (!BoxSel(e, a, b)) return;
    e.buf.erase(a, b - a);
    e.cursor = a;
    e.anchor = -1;
}

// 解析输入框里的文字并夹到 [lo, hi]；解析不出数字就保留原值
static double BoxParse(const EditBox& e, double oldValue, double lo, double hi, int decimals) {
    std::string s = e.buf;
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return oldValue;
    size_t b = s.find_last_not_of(" \t");
    s = s.substr(a, b - a + 1);
    char* endp = nullptr;
    double v = strtod(s.c_str(), &endp);
    if (endp == s.c_str() || !(v == v)) return oldValue;
    if (*endp != 0) return oldValue;               // 有多余字符（如 "1.2.3"）视为无效
    v = RoundTo(v, decimals);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

// 光标/选择操作（方向键、Home/End、Delete、Ctrl+A，shift = 是否按住 Shift 扩选）。返回 true = 已处理。
// 注意：退格键不在这里处理 —— 它通过 WM_CHAR(8) 走 BoxChar，避免一次按键删两个字符。
static bool BoxKeyDown(EditBox& e, WPARAM vk, bool ctrl, bool shift) {
    if (!e.editing) return false;
    int len = (int)e.buf.size();
    int sa, sb;
    bool hasSel = BoxSel(e, sa, sb);
    switch (vk) {
    case VK_LEFT:
        if (hasSel && !shift) { e.cursor = sa; e.anchor = -1; }
        else {
            if (shift) { if (e.anchor < 0) e.anchor = e.cursor; }
            else e.anchor = -1;
            if (e.cursor > 0) e.cursor--;
        }
        return true;
    case VK_RIGHT:
        if (hasSel && !shift) { e.cursor = sb; e.anchor = -1; }
        else {
            if (shift) { if (e.anchor < 0) e.anchor = e.cursor; }
            else e.anchor = -1;
            if (e.cursor < len) e.cursor++;
        }
        return true;
    case VK_HOME:
        if (shift) { if (e.anchor < 0) e.anchor = e.cursor; }
        else e.anchor = -1;
        e.cursor = 0;
        return true;
    case VK_END:
        if (shift) { if (e.anchor < 0) e.anchor = e.cursor; }
        else e.anchor = -1;
        e.cursor = len;
        return true;
    case VK_DELETE:
        if (hasSel) BoxDeleteSel(e);
        else if (e.cursor < len) { e.buf.erase(e.cursor, 1); e.anchor = -1; }
        return true;
    case 'A':
        if (ctrl) { e.anchor = 0; e.cursor = len; return true; }
        return false;
    }
    return false;
}

// 字符输入：数字、小数点（allowDot）、负号（allowMinus）、退格（8）。有选中时先把选中的删掉再输入。返回 true = 已处理。
static bool BoxChar(EditBox& e, wchar_t ch, int maxLen, bool allowDot, bool allowMinus = false) {
    if (!e.editing) return false;
    if (ch == 8) {
        int sa, sb;
        if (BoxSel(e, sa, sb)) BoxDeleteSel(e);
        else if (e.cursor > 0) { e.buf.erase(e.cursor - 1, 1); e.cursor--; }
        return true;
    }
    if (ch >= L'0' && ch <= L'9') {
        BoxDeleteSel(e);
        if ((int)e.buf.size() < maxLen) { e.buf.insert(e.buf.begin() + e.cursor, (char)ch); e.cursor++; }
        return true;
    }
    if (ch == L'.' && allowDot) {
        int sa, sb;
        bool hadSel = BoxSel(e, sa, sb);
        BoxDeleteSel(e);
        if ((hadSel || e.buf.find('.') == std::string::npos) && (int)e.buf.size() < maxLen) {
            e.buf.insert(e.buf.begin() + e.cursor, '.');
            e.cursor++;
        }
        return true;
    }
    if (ch == L'-' && allowMinus) {
        int sa, sb;
        bool hadSel = BoxSel(e, sa, sb);
        BoxDeleteSel(e);
        if ((hadSel || e.buf.find('-') == std::string::npos) && (int)e.buf.size() < maxLen) {
            e.buf.insert(e.buf.begin() + e.cursor, '-');
            e.cursor++;
        }
        return true;
    }
    return false;
}

// 文字左端 x：非编辑态与编辑态都右对齐到框的右内边距（进入编辑时字符原地不动，不会突然靠左弹跳）。
// 编辑态下如果文字比框宽，就把文字向左滚，保证光标始终可见（一直可输入）。
static int BoxTextLeft(HDC dc, const std::string& buf, const RECT& rc, int tw, int caretIdx, bool editing) {
    int minX = rc.left + 4;
    int x0 = (rc.right - 4) - tw;
    if (x0 >= minX) return x0;
    if (!editing) return minX;
    std::wstring ws = W(buf);
    SIZE sz; sz.cx = 0;
    if (caretIdx > 0) GetTextExtentPoint32W(dc, ws.c_str(), caretIdx, &sz);
    int scrolled = (rc.right - 5) - sz.cx;          // 光标贴右内边距
    if (scrolled < x0) scrolled = x0;               // 不滚过头
    if (scrolled > minX) scrolled = minX;
    return scrolled;
}

// 鼠标点在输入框里 → 离点击位置最近的字符边界
static int BoxCursorFromX(HDC dc, const EditBox& e, const RECT& rc, int x) {
    HGDIOBJ of = SelectObject(dc, g.fontUI);
    std::wstring ws = W(e.buf);
    SIZE full; full.cx = 0;
    if (!ws.empty()) GetTextExtentPoint32W(dc, ws.c_str(), (int)ws.size(), &full);
    int x0 = BoxTextLeft(dc, e.buf, rc, full.cx, -1, false);
    int best = 0, bestDist = 1 << 30;
    int len = (int)e.buf.size();
    for (int i = 0; i <= len; i++) {
        SIZE sz; sz.cx = 0;
        if (i > 0) GetTextExtentPoint32W(dc, ws.c_str(), i, &sz);
        int px = x0 + sz.cx;
        int d = px - x; if (d < 0) d = -d;
        if (d < bestDist) { bestDist = d; best = i; }
    }
    SelectObject(dc, of);
    return best;
}

static int TextW(HDC dc, HFONT font, const wchar_t* text);

// arrows = 是否画右侧的 ▲/▼ 按钮（倍速框、n 框有；频谱标题带里的编辑框没有）
// enabled = false 且未编辑时画成灰色的“—”占位（如没有选中分量时的频率/强度框）
static void DrawEditBox(HDC dc, const RECT& rc, const RECT& rcUp, const RECT& rcDown, const EditBox& e,
                        double value, int decimals, bool trimZeros, bool arrows = true, bool enabled = true) {
    FillCol(dc, rc, g.brPanel);
    FrameRect(dc, &rc, e.editing ? g.brArrow : g.brBorder);
    int sv = SaveDC(dc);
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, g.fontUI);
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    int th = tm.tmHeight;
    int ty = rc.top + ((rc.bottom - rc.top) - th) / 2;
    // 编辑态画 buf；非编辑态画格式化后的数值 —— 两者用同一套位置算法，所以切入编辑时字符不移动
    std::wstring ws = e.editing ? W(e.buf) : W(NumToText(value, decimals, trimZeros));
    if (!enabled && !e.editing) ws = L"—";
    int tw = TextW(dc, g.fontUI, ws.c_str());
    int x0 = BoxTextLeft(dc, e.editing ? e.buf : std::string(), rc, tw, e.cursor, e.editing);
    RECT clipr = rc; clipr.left += 2; clipr.right -= 1; clipr.top += 1; clipr.bottom -= 1;
    IntersectClipRect(dc, clipr.left, clipr.top, clipr.right, clipr.bottom);
    if (e.editing) {
        int sa, sb;
        bool hasSel = BoxSel(e, sa, sb);
        if (hasSel) {
            SIZE p0, p1; p0.cx = 0; p1.cx = 0;
            if (sa > 0) GetTextExtentPoint32W(dc, ws.c_str(), sa, &p0);
            if (sb > 0) GetTextExtentPoint32W(dc, ws.c_str(), sb, &p1);
            RECT sr; sr.left = x0 + p0.cx; sr.right = x0 + p1.cx; sr.top = ty; sr.bottom = ty + th;
            FillCol(dc, sr, g.brSel);                       // 蓝底
            SetTextColor(dc, RGB(255, 255, 255));
        } else {
            SetTextColor(dc, RGB(255, 226, 150));
        }
        TextOutW(dc, x0, ty, ws.c_str(), (int)ws.size());
        SIZE psz; psz.cx = 0;
        if (e.cursor > 0) GetTextExtentPoint32W(dc, ws.c_str(), e.cursor, &psz);
        int cxp = x0 + psz.cx;
        if (cxp < rc.left + 2) cxp = rc.left + 2;
        if (cxp > rc.right - 3) cxp = rc.right - 3;
        RECT cr; cr.left = cxp; cr.right = cxp + 1; cr.top = ty; cr.bottom = ty + th;
        FillCol(dc, cr, g.brPlayhead);
    } else {
        SetTextColor(dc, enabled ? RGB(230, 240, 250) : RGB(70, 86, 104));
        TextOutW(dc, x0, ty, ws.c_str(), (int)ws.size());
    }
    RestoreDC(dc, sv);

    if (!arrows) return;
    for (int k = 0; k < 2; k++) {
        RECT r = (k == 0) ? rcUp : rcDown;
        FillCol(dc, r, g.brPanel);
        FrameRect(dc, &r, g.brBorder);
        int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        POINT p[3];
        if (k == 0) { p[0].x = cx - 4; p[0].y = cy + 3; p[1].x = cx + 4; p[1].y = cy + 3; p[2].x = cx; p[2].y = cy - 2; }
        else        { p[0].x = cx - 4; p[0].y = cy - 3; p[1].x = cx + 4; p[1].y = cy - 3; p[2].x = cx; p[2].y = cy + 2; }
        HBRUSH ob = (HBRUSH)SelectObject(dc, g.brArrow);
        HPEN op = (HPEN)SelectObject(dc, GetStockObject(NULL_PEN));
        Polygon(dc, p, 3);
        SelectObject(dc, ob);
        SelectObject(dc, op);
    }
}

static void InitResources() {
    g.fontTitle = CreateFontW(-22, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"微软雅黑");
    g.fontUI = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"微软雅黑");
    g.fontSmall = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"微软雅黑");
    // 竖排小字（90° 顺时针）：竖条太窄横排放不下数值时，塞进竖条内部
    g.fontVert = CreateFontW(-11, 0, 2700, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"微软雅黑");

    g.brBg        = CreateSolidBrush(RGB(12, 16, 22));
    g.brHeader    = CreateSolidBrush(RGB(17, 23, 32));
    g.brStatus    = CreateSolidBrush(RGB(17, 23, 32));
    g.brPanel     = CreateSolidBrush(RGB(15, 21, 30));
    g.brGutter    = CreateSolidBrush(RGB(12, 17, 24));
    g.brGrid      = CreateSolidBrush(RGB(28, 40, 54));
    g.brBorder    = CreateSolidBrush(RGB(38, 52, 68));
    g.brUnvoiced  = CreateSolidBrush(RGB(48, 64, 84));
    g.brTick      = CreateSolidBrush(RGB(253, 224, 71));
    g.brPlayhead  = CreateSolidBrush(RGB(248, 250, 252));
    g.brLoadFill  = CreateSolidBrush(RGB(56, 189, 248));
    g.brArrow     = CreateSolidBrush(RGB(150, 170, 194));
    g.brGap       = CreateSolidBrush(RGB(244, 247, 251));   // 主导频率 / 响度条里相邻竖条之间的 1px 白色分隔
    g.brSel       = CreateSolidBrush(RGB(37, 99, 235));     // 输入框里选中文字的蓝底
    g.brStatusThumb = CreateSolidBrush(RGB(96, 120, 148));  // v13：状态栏横向滚动条的滑块

    // 量一下竖排字体（270°，顺时针 90°）里数字墨迹相对 TextOut 起点的水平范围：
    // 旋转后“向上”的方向变成了屏幕 +x，墨迹并不以起点为中心，直接用 cx 画会左右偏。
    g.vertCenterDx = 0;
    if (g.fontVert) {
        const int MW = 128, MH = 72;
        BITMAPINFO bi;
        memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = MW;
        bi.bmiHeader.biHeight = -MH;                 // 负数 = 自上而下
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC sdc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp && bits) {
            HGDIOBJ ob = SelectObject(sdc, bmp);
            RECT r; r.left = 0; r.top = 0; r.right = MW; r.bottom = MH;
            HBRUSH wb = CreateSolidBrush(RGB(255, 255, 255));
            FillRect(sdc, &r, wb);
            DeleteObject(wb);
            HGDIOBJ of = SelectObject(sdc, g.fontVert);
            SetBkMode(sdc, TRANSPARENT);
            SetTextColor(sdc, RGB(0, 0, 0));
            const wchar_t* sample = L"0123456789.-";
            const int ox = 64, oy = 6;
            TextOutW(sdc, ox, oy, sample, (int)wcslen(sample));
            SelectObject(sdc, of);
            GdiFlush();
            const unsigned char* px = (const unsigned char*)bits;
            int minX = MW, maxX = -1;
            for (int y = 0; y < MH; y++) {
                for (int x = 0; x < MW; x++) {
                    const unsigned char* p = px + ((size_t)y * MW + x) * 4;
                    if (p[0] < 200 && p[1] < 200 && p[2] < 200) {
                        if (x < minX) minX = x;
                        if (x > maxX) maxX = x;
                    }
                }
            }
            if (maxX >= minX) g.vertCenterDx = ox - (minX + maxX) / 2;
            SelectObject(sdc, ob);
            DeleteObject(bmp);
        }
        DeleteDC(sdc);
    }

    for (int i = 0; i < 64; i++) {
        double t = i / 63.0;
        g.brPitch[i] = CreateSolidBrush(FreqColor(t));
        g.brLoud[i] = CreateSolidBrush(LoudColor(DB_LO + (DB_HI - DB_LO) * t));
    }
}

static void DestroyResources() {
    HFONT fonts[4] = { g.fontTitle, g.fontUI, g.fontSmall, g.fontVert };
    for (int i = 0; i < 4; i++) if (fonts[i]) { DeleteObject(fonts[i]); }
    g.fontTitle = g.fontUI = g.fontSmall = g.fontVert = nullptr;
    HBRUSH* single[15] = { &g.brBg, &g.brHeader, &g.brStatus, &g.brPanel, &g.brGutter, &g.brGrid, &g.brBorder, &g.brUnvoiced, &g.brTick, &g.brPlayhead, &g.brLoadFill, &g.brArrow, &g.brGap, &g.brSel, &g.brStatusThumb };
    for (int i = 0; i < 15; i++) { if (*single[i]) DeleteObject(*single[i]); *single[i] = nullptr; }
    for (int i = 0; i < 64; i++) {
        if (g.brPitch[i]) { DeleteObject(g.brPitch[i]); g.brPitch[i] = nullptr; }
        if (g.brLoud[i])  { DeleteObject(g.brLoud[i]);  g.brLoud[i] = nullptr; }
    }
}

// ---------------------------------------------------------------------------
// 6. 布局：三个横条（总高 = 可视区 1.5 倍，竖向滚动）+ 固定页眉/标尺/状态栏
// ---------------------------------------------------------------------------
struct View {
    int W, H;
    RECT rcHeader, rcStatus, rcRuler;
    int pad, gutterW;                 // 随窗口宽度收窄：窄窗口用更小的边距 / 刻度栏
    int plotX0, plotX1, plotW;
    int viewTop, viewBottom, viewH;   // 横条可视区域（客户区坐标）
    int virtualH, vScroll;            // 横条虚拟总高 / 当前滚动量
    RECT rcSpec, rcDom, rcAvg, rcLoud; // 四个横条当前在客户区的位置（已减滚动量，可部分超出可视区）
    int specPlotTop, specBaseY, specMaxH;
    int domPlotTop, domBaseY, domMaxH;
    int avgPlotTop, avgBaseY, avgMaxH;
    int loudPlotTop, loudBaseY, loudMaxH;
};

// 布局完全由当前客户区尺寸算出来：窗口怎么缩放都重新排一遍，不会留下写死的像素位置。
// 窗口的最小尺寸由 WM_GETMINMAXINFO 保证（800×560），所以这里只需要处理“更大”和“略小”。
static View ComputeLayout(int W, int H) {
    View v;
    memset(&v, 0, sizeof(v));
    if (W < 1) W = 1;
    if (H < 1) H = 1;
    v.W = W; v.H = H;
    v.pad = (W < 900) ? 10 : PAD;
    v.gutterW = (W < 900) ? 56 : GUTTER_W;
    int headerH = (H < 430) ? 52 : 60;
    v.rcHeader.left = 0; v.rcHeader.top = 0; v.rcHeader.right = W; v.rcHeader.bottom = headerH;
    v.rcStatus.left = 0; v.rcStatus.top = H - 32; v.rcStatus.right = W; v.rcStatus.bottom = H;
    int rulerTop = v.rcStatus.top - 22;
    if (rulerTop < headerH + 60) rulerTop = headerH + 60;
    v.rcRuler.left = v.pad; v.rcRuler.top = rulerTop; v.rcRuler.right = W - v.pad; v.rcRuler.bottom = rulerTop + 20;
    v.plotX0 = v.pad + v.gutterW;
    v.plotX1 = W - v.pad - 2;
    v.plotW = v.plotX1 - v.plotX0;
    if (v.plotW < 20) { v.plotX1 = v.plotX0 + 20; v.plotW = 20; }

    v.viewTop = headerH + 8;
    v.viewBottom = rulerTop - 6;
    v.viewH = v.viewBottom - v.viewTop;
    if (v.viewH < 30) v.viewH = 30;
    v.virtualH = (int)(v.viewH * CONTENT_SCALE + 0.5);   // 四个横条的总高 = 1.5 × 可视高度
    int inner = v.virtualH - STRIP_GAP * 3;
    if (inner < 30) inner = 30;
    int specH = (int)(inner * 0.26 + 0.5);
    int domH  = (int)(inner * 0.24 + 0.5);
    int avgH  = (int)(inner * 0.24 + 0.5);
    int loudH = inner - specH - domH - avgH;

    int maxScroll = v.virtualH - v.viewH;
    if (maxScroll < 0) maxScroll = 0;
    int vs = g.vScroll;
    if (vs < 0) vs = 0;
    if (vs > maxScroll) vs = maxScroll;
    v.vScroll = vs;

    int y0 = v.viewTop - vs;
    v.rcSpec.left = v.pad; v.rcSpec.top = y0; v.rcSpec.right = W - v.pad; v.rcSpec.bottom = y0 + specH;
    int yDom = y0 + specH + STRIP_GAP;
    v.rcDom.left = v.pad; v.rcDom.top = yDom; v.rcDom.right = W - v.pad; v.rcDom.bottom = yDom + domH;
    int yAvg = yDom + domH + STRIP_GAP;
    v.rcAvg.left = v.pad; v.rcAvg.top = yAvg; v.rcAvg.right = W - v.pad; v.rcAvg.bottom = yAvg + avgH;
    int yLoud = yAvg + avgH + STRIP_GAP;
    v.rcLoud.left = v.pad; v.rcLoud.top = yLoud; v.rcLoud.right = W - v.pad; v.rcLoud.bottom = yLoud + loudH;

    v.specPlotTop = v.rcSpec.top + BAND_H;
    v.specBaseY = v.rcSpec.bottom - 22;                 // 底部留 20px 写横轴频率标签
    v.specMaxH = v.specBaseY - (v.specPlotTop + 12);    // 顶部留 12px 给最高刻度文字
    if (v.specMaxH < 8) v.specMaxH = 8;

    v.domPlotTop = v.rcDom.top + BAND_H;
    v.domBaseY = v.rcDom.bottom - 2;
    v.domMaxH = v.domBaseY - (v.domPlotTop + 12);
    if (v.domMaxH < 8) v.domMaxH = 8;

    v.avgPlotTop = v.rcAvg.top + BAND_H;
    v.avgBaseY = v.rcAvg.bottom - 2;
    v.avgMaxH = v.avgBaseY - (v.avgPlotTop + 12);
    if (v.avgMaxH < 8) v.avgMaxH = 8;

    v.loudPlotTop = v.rcLoud.top + BAND_H;
    v.loudBaseY = v.rcLoud.bottom - 2;
    v.loudMaxH = v.loudBaseY - (v.loudPlotTop + 12);
    if (v.loudMaxH < 8) v.loudMaxH = 8;
    return v;
}

// 曲线单位 n 的输入框：画在主导频率横条标题带的右端（只在曲线模式显示）。
// 返回它当前是否可见（可见时才画、才接受点击）。rect 为 nullptr 时只查询可见性。
static bool DomNLayout(const View& v, RECT* e, RECT* u, RECT* d) {
    if (g.domMode != 1) return false;
    int eh = 18, ew = 66, bw = 16;          // 输入框宽 66：6 位整数（如 100000）也能完整放下
    int bandTop = v.rcDom.top, bandBot = v.rcDom.top + BAND_H;
    int y = bandTop + (BAND_H - eh) / 2;
    int xBtn = v.rcDom.right - 8 - 18 - 4 - bw;     // 最右留 18px 写 "Hz"
    if (u) { u->left = xBtn;      u->right = xBtn + bw; u->top = y;          u->bottom = y + eh / 2; }
    if (d) { d->left = xBtn;      d->right = xBtn + bw; d->top = y + eh / 2; d->bottom = y + eh; }
    int xe = xBtn - 3 - ew;
    if (e) { e->left = xe; e->right = xe + ew; e->top = y; e->bottom = y + eh; }
    return (bandTop >= v.viewTop && bandBot <= v.viewBottom);
}

// 状态栏里“倍速”输入框的位置（窗口尺寸变了就重排；纯算术，随时可调）
static void SpeedBoxLayout(int W, int H, RECT& e, RECT& u, RECT& d) {
    int eh = 20, ew = 58, bw = 18;
    int y = H - 32 + (32 - eh) / 2;
    int xBtn = W - 12 - bw;
    d.left = xBtn; d.right = xBtn + bw; d.top = y + eh / 2; d.bottom = y + eh;
    u.left = xBtn; u.right = xBtn + bw; u.top = y;          u.bottom = y + eh / 2;
    e.left = xBtn - 4 - ew; e.right = xBtn - 4; e.top = y; e.bottom = y + eh;
}

// v8：选中帧频谱标题带右侧的编辑控件布局（只在编辑模式下出现；按钮全部去掉，改为快捷键）
// 从左到右：频率[Hz] 强度[dB] 插帧[ ]（插帧数给 Shift+Insert 用）
// 只有“编辑模式 + 选中帧频谱”横条的标题带完整露出来（并且分析已完成）才布局；否则各 rect 置空（不画、不响应点击）。
static void SpecEditLayout(const View& v) {
    RECT z; memset(&z, 0, sizeof(z));
    g.rcFreqEdit = g.rcDbEdit = g.rcInsEdit = z;
    g.specCtlLeft = v.rcSpec.right + 1;
    if (!g.editMode) return;
    if ((int)g.loadStage < 2 || g.nFrames <= 0) return;
    // 主页面上不再放任何修改输入框：频率/强度/插帧数/响度一律在“改分量… / 插无声… / 改响度…”弹窗里改。
    // 这两个布局函数保留但不再产生控件（各 rect 清零，标题带完整显示）。
    (void)v;
}

// v19：响度条标题带右侧的响度编辑控件布局（只在编辑模式 + 分析完成且标题带完整可见时显示）
// 从左到右：响度 [增益 dB 输入框] dB [本帧] [选区] [全曲]；不满足条件时各 rect 置空（不画也不响应点击）。
static void LoudEditLayout(const View& v) {
    RECT z; memset(&z, 0, sizeof(z));
    g.rcLoudEdit = g.rcLoudBtnFrame = g.rcLoudBtnSel = g.rcLoudBtnAll = z;
    g.loudCtlLeft = v.rcLoud.right + 1;
    (void)v;
}

// 让两个滑动条的范围/滑块位置与当前视图同步
static void UpdateScrollBars() {
    if (!g.hwnd) return;
    View v = ComputeLayout(g.curW, g.curH);
    SCROLLINFO si;
    memset(&si, 0, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    // 竖向：三个横条虚拟高度
    si.nMin = 0;
    si.nMax = v.virtualH - 1;
    if (si.nMax < 0) si.nMax = 0;
    si.nPage = v.viewH;
    si.nPos = v.vScroll;
    SetScrollInfo(g.hwnd, SB_VERT, &si, TRUE);
    // 横向：时间轴内容宽度（像素）
    int contentW = (int)ceil(g.zoom * g.nFrames);
    if (contentW < v.plotW) contentW = v.plotW;
    si.nMin = 0;
    si.nMax = contentW - 1;
    si.nPage = v.plotW;
    int pos = (int)floor(g.scrollFrame * g.zoom + 0.5);
    if (pos < 0) pos = 0;
    if (pos > si.nMax) pos = si.nMax;
    si.nPos = pos;
    SetScrollInfo(g.hwnd, SB_HORZ, &si, TRUE);
}

// ---------------------------------------------------------------------------
// 7. 绘制
// ---------------------------------------------------------------------------
static void FillCol(HDC dc, const RECT& r, HBRUSH br) { FillRect(dc, &r, br); }

static void DrawTextAt(HDC dc, HFONT font, COLORREF color, int x, int y, const wchar_t* text) {
    HGDIOBJ old = SelectObject(dc, font);
    SetTextColor(dc, color);
    SetBkMode(dc, TRANSPARENT);
    TextOutW(dc, x, y, text, (int)wcslen(text));
    SelectObject(dc, old);
}

static int TextW(HDC dc, HFONT font, const wchar_t* text) {
    HGDIOBJ old = SelectObject(dc, font);
    SIZE sz;
    GetTextExtentPoint32W(dc, text, (int)wcslen(text), &sz);
    SelectObject(dc, old);
    return sz.cx;
}

// 把文字画在 [x, rightLimit) 内，超出部分裁掉（窗口变窄时靠它保证不越界、不压到别的文字上）
static void DrawTextClip(HDC dc, HFONT font, COLORREF color, int x, int y, const wchar_t* text, int rightLimit) {
    if (!text || !text[0]) return;
    if (rightLimit <= x + 4) return;
    int saved = SaveDC(dc);
    IntersectClipRect(dc, x, 0, rightLimit, 4096);
    DrawTextAt(dc, font, color, x, y, text);
    RestoreDC(dc, saved);
}

// 在矩形里右对齐画文字（用于页眉右侧提示、横条标题带右端的标签等）
static void DrawTextRightClip(HDC dc, HFONT font, COLORREF color, int rightX, int y, const wchar_t* text, int leftLimit) {
    if (!text || !text[0]) return;
    int tw = TextW(dc, font, text);
    int x = rightX - tw;
    if (x < leftLimit) return;          // 放不下就不画，免得和左侧文字重叠
    DrawTextAt(dc, font, color, x, y, text);
}

static void DrawPanelWithGutter(HDC dc, const View& v, const RECT& R, int plotTop) {
    FillCol(dc, R, g.brPanel);
    RECT gut; gut.left = R.left + 1; gut.top = plotTop; gut.right = v.plotX0; gut.bottom = R.bottom - 1;
    FillCol(dc, gut, g.brGutter);
    RECT sep; sep.left = R.left + 1; sep.right = R.right - 1; sep.top = plotTop - 1; sep.bottom = plotTop;
    FillCol(dc, sep, g.brGrid);
}

// 竖条够宽时在竖条“上面”写出它的数值（不带单位）；上方没空间就写在竖条内部顶端；
// 横排放不下时，竖条够高就把数字顺时针旋转 90° 竖着塞进竖条里（左右严格居中于竖条）。
static void DrawBarValue(HDC dc, int cx, int barW, int barTop, int baseY, int plotTop,
                         const wchar_t* txt, COLORREF aboveCol, COLORREF insideCol) {
    if (!txt || !txt[0]) return;
    int tw = TextW(dc, g.fontSmall, txt);
    if (barW < tw + 4) {
        int h = baseY - barTop;
        if (h >= 30 && barW >= 9 && g.fontVert) {
            int saved = SaveDC(dc);
            IntersectClipRect(dc, cx - barW / 2, barTop, cx - barW / 2 + barW, baseY);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(250, 252, 255));
            HFONT of = (HFONT)SelectObject(dc, g.fontVert);
            // 旋转 270°（顺时针 90°）的字体：字身朝 +x 展开，用启动时量出的墨迹偏移把数字水平居中到 cx
            TextOutW(dc, cx + g.vertCenterDx, barTop + 4, txt, (int)wcslen(txt));
            SelectObject(dc, of);
            RestoreDC(dc, saved);
        }
        return;
    }
    int tx = cx - tw / 2;
    int ty = barTop - 15;
    if (ty >= plotTop + 1) {
        DrawTextAt(dc, g.fontSmall, aboveCol, tx, ty, txt);
    } else if (baseY - barTop >= 15) {
        DrawTextAt(dc, g.fontSmall, insideCol, tx, barTop + 2, txt);
    }
}

// 帧坐标 f（帧的槽起点，可为小数）→ 客户区 x：帧 f 的竖条占 [XOfFrame(f), XOfFrame(f+1))，
// 因此相邻两帧的分界线 = 两根竖条的分界线
static int XOfFrame(const View& v, double f) {
    return (int)floor(v.plotX0 + (f - g.scrollFrame) * g.zoom + 0.5);
}

// ---------------- 7.1 选中帧频谱条（横轴 = 该帧出现的频率，纵轴 = 强度 dBFS） ----------------
static void DrawSpecBase(HDC dc, const View& v) {
    const RECT& R = v.rcSpec;
    DrawPanelWithGutter(dc, v, R, v.specPlotTop);
    RECT axis; axis.left = v.plotX0; axis.right = v.plotX1; axis.top = v.specBaseY; axis.bottom = v.specBaseY + 1;
    FillCol(dc, axis, g.brBorder);
    for (int db = 0; db >= (int)SPEC_DB_LO + 6; db -= 12) {
        double f = (db - SPEC_DB_LO) / (0.0 - SPEC_DB_LO);
        int y = v.specBaseY - (int)(f * v.specMaxH + 0.5);
        RECT lr; lr.left = v.plotX0; lr.right = v.plotX1; lr.top = y; lr.bottom = y + 1;
        FillCol(dc, lr, g.brGrid);
        char b[24]; snprintf(b, sizeof b, "%d dB", db);
        std::wstring ws = W(b);
        int tw = TextW(dc, g.fontSmall, ws.c_str());
        int ty = y - 8;
        if (ty < v.specPlotTop + 1) ty = v.specPlotTop + 1;
        if (ty > v.specBaseY - 18) ty = v.specBaseY - 18;
        DrawTextAt(dc, g.fontSmall, RGB(110, 132, 156), v.plotX0 - tw - 10, ty, ws.c_str());
    }
}

// v7：当前在“选中帧频谱”里点中的竖条（只读查询；帧换了或下标越界就返回 false）
static bool SelCompIdx(int& ci) {
    int fi = CurrentFrameIndex();
    if (g.selComp < 0 || g.selCompFrame != fi) return false;
    if (fi < 0 || fi >= g.nFrames || fi >= ReadyFrames()) return false;
    int n = g.compOffsets[fi + 1] - g.compOffsets[fi];
    if (g.selComp >= n) return false;
    ci = g.selComp;
    return true;
}

static void DrawSpecBars(HDC dc, const View& v) {
    int fi = CurrentFrameIndex();
    if (fi < 0 || fi >= ReadyFrames()) return;
    const int a = g.compOffsets[fi], b = g.compOffsets[fi + 1];
    const int n = b - a;
    const RECT& R = v.rcSpec;
    int saved = SaveDC(dc);
    IntersectClipRect(dc, v.plotX0, v.specPlotTop, v.plotX1, R.bottom - 1);
    if (n <= 0) {
        DrawTextAt(dc, g.fontUI, RGB(110, 132, 156), v.plotX0 + 14, (v.specPlotTop + v.specBaseY) / 2 - 9,
                   L"该帧没有检测到明显的频率分量（静音 / 纯噪声）");
        RestoreDC(dc, saved);
        return;
    }
    double slot = (double)v.plotW / n;
    int barW = (int)(slot * 0.62 + 0.5);
    if (barW < 3) barW = 3;
    if (barW > 44) barW = 44;
    // 第一遍：画竖条
    for (int i = 0; i < n; i++) {
        const Comp& c = g.comps[a + i];
        double f = (c.db - SPEC_DB_LO) / (0.0 - SPEC_DB_LO);
        if (f < 0.0) f = 0.0;
        if (f > 1.0) f = 1.0;
        int h = (int)(f * v.specMaxH + 0.5);
        if (h < 2) h = 2;
        int cx = v.plotX0 + (int)((i + 0.5) * slot);
        int x0 = cx - barW / 2;
        int idx = (int)(FreqT(c.freq) * 63.0 + 0.5);
        if (idx < 0) idx = 0;
        if (idx > 63) idx = 63;
        RECT r; r.left = x0; r.right = x0 + barW; r.top = v.specBaseY - h; r.bottom = v.specBaseY;
        FillRect(dc, &r, g.brPitch[idx]);
    }
    // v7：选中的分量画一圈黄色描边（在竖条外侧 3px），一眼能看出在调哪一根
    {
        int ci = -1;
        if (SelCompIdx(ci) && ci >= 0 && ci < n) {
            const Comp& c = g.comps[a + ci];
            double f = (c.db - SPEC_DB_LO) / (0.0 - SPEC_DB_LO);
            if (f < 0.0) f = 0.0;
            if (f > 1.0) f = 1.0;
            int h = (int)(f * v.specMaxH + 0.5);
            if (h < 2) h = 2;
            int cx = v.plotX0 + (int)((ci + 0.5) * slot);
            int x0 = cx - barW / 2, x1 = x0 + barW;
            int yt = v.specBaseY - h;
            RECT r;
            r.left = x0 - 3; r.right = x1 + 3; r.top = yt - 3; r.bottom = yt;            FillCol(dc, r, g.brTick);
            r.left = x0 - 3; r.right = x0;     r.top = yt - 3; r.bottom = v.specBaseY + 2; FillCol(dc, r, g.brTick);
            r.left = x1;     r.right = x1 + 3; r.top = yt - 3; r.bottom = v.specBaseY + 2; FillCol(dc, r, g.brTick);
            r.left = x0;     r.right = x1;     r.top = v.specBaseY; r.bottom = v.specBaseY + 2; FillCol(dc, r, g.brTick);
        }
    }
    // 第二遍：竖条够宽就把“强度”写在竖条上方（第二遍画，避免被旁边的竖条盖住）
    for (int i = 0; i < n; i++) {
        const Comp& c = g.comps[a + i];
        if (barW < 3) continue;
        double f = (c.db - SPEC_DB_LO) / (0.0 - SPEC_DB_LO);
        if (f < 0.0) f = 0.0;
        if (f > 1.0) f = 1.0;
        int h = (int)(f * v.specMaxH + 0.5);
        if (h < 2) h = 2;
        int cx = v.plotX0 + (int)((i + 0.5) * slot);
        char nb[24]; snprintf(nb, sizeof nb, "%.1f", c.db);
        std::wstring num = W(nb);
        DrawBarValue(dc, cx, barW, v.specBaseY - h, v.specBaseY, v.specPlotTop, num.c_str(),
                     RGB(226, 236, 246), RGB(10, 14, 20));
    }
    // 横轴频率标签：每个竖条下面写它的频率（Hz）；太挤就隔几个写一个
    int labelStep = 1;
    if (slot < 54.0) labelStep = (int)ceil(54.0 / slot);
    for (int i = 0; i < n; i += labelStep) {
        const Comp& c = g.comps[a + i];
        char buf[32];
        snprintf(buf, sizeof buf, "%d Hz", (int)floor(c.freq + 0.5));
        std::wstring ws = W(buf);
        int tw = TextW(dc, g.fontSmall, ws.c_str());
        int cx = v.plotX0 + (int)((i + 0.5) * slot);
        int tx = cx - tw / 2;
        if (tx < v.plotX0) tx = v.plotX0;
        if (tx + tw > v.plotX1) tx = v.plotX1 - tw;
        DrawTextAt(dc, g.fontSmall, RGB(150, 170, 192), tx, v.specBaseY + 3, ws.c_str());
    }
    RestoreDC(dc, saved);
}

// ---------------- 7.2 频率类时间线条（主导频率 / 加权近似频率 共用） ----------------
// 主导频率条高度 = 该帧强度最高分量的频率；加权近似频率条高度 = 该帧各分量频率按强度
// （线性幅度 10^(dB/20)）加权平均得到的近似频率。两条都各有 线性 / 曲线 两种纵轴。
static void DrawFreqBase(HDC dc, const View& v, const RECT& R, int plotTop, int baseY, int maxH, int mode) {
    DrawPanelWithGutter(dc, v, R, plotTop);
    if (mode != 0) {
        // 曲线模式：刻度在高度上等间隔，频率标签由 h(f) 反解得到
        double scale = DomCurveScale();
        for (int k = 0; k <= 9; k++) {
            double u = k / 10.0;
            int y = baseY - (int)(u * maxH + 0.5);
            RECT lr; lr.left = v.plotX0; lr.right = v.plotX1; lr.top = y; lr.bottom = y + 1;
            FillCol(dc, lr, g.brGrid);
            if (k == 0) continue;
            std::wstring ws = FreqNum(DomCurveInverse(u) * scale) + L" Hz";
            int tw = TextW(dc, g.fontSmall, ws.c_str());
            int ty = y - 8;
            if (ty < plotTop + 1) ty = plotTop + 1;
            if (ty > baseY - 16) ty = baseY - 16;
            DrawTextAt(dc, g.fontSmall, RGB(110, 132, 156), v.plotX0 - tw - 10, ty, ws.c_str());
        }
        return;
    }
    for (int hz = 0; hz <= (int)DOM_HZ_HI; hz += 500) {
        double f = hz / DOM_HZ_HI;
        int y = baseY - (int)(f * maxH + 0.5);
        RECT lr; lr.left = v.plotX0; lr.right = v.plotX1; lr.top = y; lr.bottom = y + 1;
        FillCol(dc, lr, g.brGrid);
        char b[24]; snprintf(b, sizeof b, "%d Hz", hz);
        std::wstring ws = W(b);
        int tw = TextW(dc, g.fontSmall, ws.c_str());
        int ty = y - 8;
        if (ty < plotTop + 1) ty = plotTop + 1;
        if (ty > baseY - 16) ty = baseY - 16;
        DrawTextAt(dc, g.fontSmall, RGB(110, 132, 156), v.plotX0 - tw - 10, ty, ws.c_str());
    }
}

// 频率竖条的高度（像素）：有值按纵轴映射，没有就画 3px 灰短柱
static int FreqBarHeight(int maxH, float hz, int mode) {
    if (hz > 0.0f) {
        double f = FreqFracMode((double)hz, mode);
        int h = (int)(f * maxH + 0.5);
        if (h < 2) h = 2;
        return h;
    }
    return 3;
}

// 画一根频率竖条（列范围 [x0, x1] 闭区间）
static void DrawFreqBar(HDC dc, int baseY, int maxH, int x0, int x1, float hz, int mode, int h) {
    RECT r; r.left = x0; r.right = x1 + 1; r.bottom = baseY; r.top = baseY - h;
    if (hz > 0.0f) {
        double f = FreqFracMode((double)hz, mode);
        int idx = (int)(f * 63.0 + 0.5);
        if (idx < 0) idx = 0;
        if (idx > 63) idx = 63;
        FillRect(dc, &r, g.brPitch[idx]);
    } else {
        FillRect(dc, &r, g.brUnvoiced);
    }
}

static float FreqLaneValue(const FrameInfo& fi, bool avg) { return avg ? fi.avgFreq : fi.domFreq; }

static void DrawFreqBars(HDC dc, const View& v, const RECT& R, int plotTop, int baseY, int maxH, int mode, bool avg) {
    int n = ReadyFrames();
    if (n <= 0) return;
    int saved = SaveDC(dc);
    IntersectClipRect(dc, v.plotX0, plotTop, v.plotX1, R.bottom - 1);
    static FrameInfo kNo;
    memset(&kNo, 0, sizeof(kNo));
    bool wantLabels = (g.zoom >= 12.0);
    if (g.zoom >= 1.0) {
        int f0 = (int)floor(g.scrollFrame); if (f0 < 0) f0 = 0;
        int f1 = (int)ceil(g.scrollFrame + v.plotW / g.zoom) + 1; if (f1 > n - 1) f1 = n - 1;
        // 竖条占本帧的时间槽 [XOfFrame(f), XOfFrame(f+1))：左右边界就是帧边界。
        // 1px 白缝的时机与“竖条开始标数值”相同（wantLabels，每帧 ≥ 12 像素）：此时把槽的最右
        // 1px 留成白色分隔，于是相邻竖条之间至少有 1px 白缝，白缝本身也落在帧边界上；
        // 没放大到标数值的程度时竖条是连续的，不画白缝。
        bool gaps = wantLabels;
        std::vector<int> hs((size_t)(f1 - f0 + 1), 0);
        for (int f = f0; f <= f1; f++) {
            int x0 = XOfFrame(v, f);
            int x1 = XOfFrame(v, f + 1) - 1;
            if (x1 < x0) x1 = x0;
            int xb = (gaps && x1 > x0) ? x1 - 1 : x1;
            float hz = FreqLaneValue(g.frames[f], avg);
            int h = FreqBarHeight(maxH, hz, mode);
            hs[(size_t)(f - f0)] = h;
            DrawFreqBar(dc, baseY, maxH, x0, xb, hz, mode, h);
        }
        if (gaps) {
            for (int f = f0; f <= f1; f++) {
                int x0 = XOfFrame(v, f);
                int x1 = XOfFrame(v, f + 1) - 1;
                if (x1 <= x0) continue;                       // 这根竖条只有 1px 宽，没地方留缝
                int hHere = hs[(size_t)(f - f0)];
                int hNext = (f + 1 <= f1) ? hs[(size_t)(f + 1 - f0)] : hHere;
                int hMax = hHere > hNext ? hHere : hNext;
                RECT gr; gr.left = x1; gr.right = x1 + 1; gr.top = baseY - hMax; gr.bottom = baseY;
                FillRect(dc, &gr, g.brGap);
            }
        }
        if (wantLabels) {
            for (int f = f0; f <= f1; f++) {
                const FrameInfo& fi = g.frames[f];
                float hz = FreqLaneValue(fi, avg);
                if (!(hz > 0.0f)) continue;
                int x0 = XOfFrame(v, f);
                int x1 = XOfFrame(v, f + 1) - 1;
                if (x1 < x0) x1 = x0;
                if (gaps && x1 > x0) x1 -= 1;
                int h = FreqBarHeight(maxH, hz, mode);
                std::wstring num = FreqNum((double)hz);
                DrawBarValue(dc, (x0 + x1) / 2, x1 - x0 + 1, baseY - h, baseY, plotTop, num.c_str(),
                             RGB(226, 236, 246), RGB(10, 14, 20));
            }
        }
    } else {
        for (int px = 0; px < v.plotW; px++) {
            double fa = g.scrollFrame + px / g.zoom;
            double fb = g.scrollFrame + (px + 1) / g.zoom;
            int ia = (int)floor(fa), ib = (int)floor(fb);
            if (ib <= ia) ib = ia + 1;
            if (ia < 0) ia = 0;
            if (ib > n) ib = n;
            float bestRms = -1.0f; int bestF = -1;
            for (int f = ia; f < ib; f++) {
                if (FreqLaneValue(g.frames[f], avg) > 0.0f && g.frames[f].rms > bestRms) { bestRms = g.frames[f].rms; bestF = f; }
            }
            int x = v.plotX0 + px;
            const FrameInfo& fi = (bestF >= 0) ? g.frames[bestF] : kNo;
            float hz = FreqLaneValue(fi, avg);
            DrawFreqBar(dc, baseY, maxH, x, x, hz, mode, FreqBarHeight(maxH, hz, mode));
        }
    }
    RestoreDC(dc, saved);
}

static void DrawDomBase(HDC dc, const View& v) {
    DrawFreqBase(dc, v, v.rcDom, v.domPlotTop, v.domBaseY, v.domMaxH, g.domMode);
}
static void DrawDomBars(HDC dc, const View& v) {
    DrawFreqBars(dc, v, v.rcDom, v.domPlotTop, v.domBaseY, v.domMaxH, g.domMode, false);
}
static void DrawAvgBase(HDC dc, const View& v) {
    DrawFreqBase(dc, v, v.rcAvg, v.avgPlotTop, v.avgBaseY, v.avgMaxH, g.avgMode);
}
static void DrawAvgBars(HDC dc, const View& v) {
    DrawFreqBars(dc, v, v.rcAvg, v.avgPlotTop, v.avgBaseY, v.avgMaxH, g.avgMode, true);
}

// ---------------- 7.3 响度时间线条 ----------------
static void DrawLoudBase(HDC dc, const View& v) {
    const RECT& R = v.rcLoud;
    DrawPanelWithGutter(dc, v, R, v.loudPlotTop);
    for (int db = 0; db >= (int)DB_LO; db -= 12) {
        double f = (db - DB_LO) / (DB_HI - DB_LO);
        int y = v.loudBaseY - (int)(f * v.loudMaxH + 0.5);
        RECT lr; lr.left = v.plotX0; lr.right = v.plotX1; lr.top = y; lr.bottom = y + 1;
        FillCol(dc, lr, g.brGrid);
        char b[24]; snprintf(b, sizeof b, "%d dB", db);
        std::wstring ws = W(b);
        int tw = TextW(dc, g.fontSmall, ws.c_str());
        int ty = y - 8;
        if (ty < v.loudPlotTop + 1) ty = v.loudPlotTop + 1;
        if (ty > v.loudBaseY - 16) ty = v.loudBaseY - 16;
        DrawTextAt(dc, g.fontSmall, RGB(110, 132, 156), v.plotX0 - tw - 10, ty, ws.c_str());
    }
}

// 响度竖条的高度（像素）
static int LoudBarHeight(const View& v, double db) {
    double f = (db - DB_LO) / (DB_HI - DB_LO);
    if (f < 0.0) f = 0.0;
    if (f > 1.0) f = 1.0;
    int h = (int)(f * v.loudMaxH + 0.5);
    if (h < 1) h = 1;
    return h;
}

// 画一根响度竖条（列范围 [x0, x1] 闭区间）
static void DrawLoudBar(HDC dc, const View& v, int x0, int x1, double db, int h) {
    double f = (db - DB_LO) / (DB_HI - DB_LO);
    if (f < 0.0) f = 0.0;
    if (f > 1.0) f = 1.0;
    int idx = (int)(f * 63.0 + 0.5);
    if (idx < 0) idx = 0;
    if (idx > 63) idx = 63;
    RECT r; r.left = x0; r.right = x1 + 1; r.bottom = v.loudBaseY; r.top = v.loudBaseY - h;
    FillRect(dc, &r, g.brLoud[idx]);
}

static void DrawLoudBars(HDC dc, const View& v) {
    int n = ReadyFrames();
    if (n <= 0) return;
    int saved = SaveDC(dc);
    IntersectClipRect(dc, v.plotX0, v.loudPlotTop, v.plotX1, v.rcLoud.bottom - 1);
    if (g.zoom >= 1.0) {
        int f0 = (int)floor(g.scrollFrame); if (f0 < 0) f0 = 0;
        int f1 = (int)ceil(g.scrollFrame + v.plotW / g.zoom) + 1; if (f1 > n - 1) f1 = n - 1;
        bool gaps = (g.zoom >= 12.0);        // 与主导频率条一致：放大到竖条开始标数值时才留 1px 白缝
        std::vector<int> hs((size_t)(f1 - f0 + 1), 0);
        for (int f = f0; f <= f1; f++) {
            int x0 = XOfFrame(v, f);
            int x1 = XOfFrame(v, f + 1) - 1;
            if (x1 < x0) x1 = x0;
            int xb = (gaps && x1 > x0) ? x1 - 1 : x1;
            int h = LoudBarHeight(v, g.frames[f].db);
            hs[(size_t)(f - f0)] = h;
            DrawLoudBar(dc, v, x0, xb, g.frames[f].db, h);
        }
        if (gaps) {
            for (int f = f0; f <= f1; f++) {
                int x0 = XOfFrame(v, f);
                int x1 = XOfFrame(v, f + 1) - 1;
                if (x1 <= x0) continue;
                int hHere = hs[(size_t)(f - f0)];
                int hNext = (f + 1 <= f1) ? hs[(size_t)(f + 1 - f0)] : hHere;
                int hMax = hHere > hNext ? hHere : hNext;
                RECT gr; gr.left = x1; gr.right = x1 + 1; gr.top = v.loudBaseY - hMax; gr.bottom = v.loudBaseY;
                FillRect(dc, &gr, g.brGap);
            }
        }
        if (g.zoom >= 12.0) {
            for (int f = f0; f <= f1; f++) {
                double db = g.frames[f].db;
                int h = LoudBarHeight(v, db);
                int x0 = XOfFrame(v, f);
                int x1 = XOfFrame(v, f + 1) - 1;
                if (x1 < x0) x1 = x0;
                if (gaps && x1 > x0) x1 -= 1;
                char nb[24]; snprintf(nb, sizeof nb, "%.1f", db);
                std::wstring num = W(nb);
                DrawBarValue(dc, (x0 + x1) / 2, x1 - x0 + 1, v.loudBaseY - h, v.loudBaseY, v.loudPlotTop, num.c_str(),
                             RGB(226, 236, 246), RGB(10, 14, 20));
            }
        }
    } else {
        for (int px = 0; px < v.plotW; px++) {
            double fa = g.scrollFrame + px / g.zoom;
            double fb = g.scrollFrame + (px + 1) / g.zoom;
            int ia = (int)floor(fa), ib = (int)floor(fb);
            if (ib <= ia) ib = ia + 1;
            if (ia < 0) ia = 0;
            if (ib > n) ib = n;
            double maxDb = -120.0;
            for (int f = ia; f < ib; f++) if (g.frames[f].db > maxDb) maxDb = g.frames[f].db;
            int x = v.plotX0 + px;
            DrawLoudBar(dc, v, x, x, maxDb, LoudBarHeight(v, maxDb));
        }
    }
    RestoreDC(dc, saved);
}

// v8：频谱标题带右侧的编辑控件（只在编辑模式下出现）：选中分量的 频率 / 强度 输入框
// （和倍速框同款自绘框）+ 插帧数输入框。增删分量、插无声 / 插文件都改用快捷键，不再画小按钮。
static void DrawSpecControls(HDC dc, const View& v) {
    (void)v;
    if (g.rcFreqEdit.right <= g.rcFreqEdit.left) return;    // 非编辑模式 / 标题带没露出来 / 还没加载完
    int fi = CurrentFrameIndex();
    bool ready = (fi >= 0 && fi < ReadyFrames());
    int ci = -1;
    bool hasSel = ready && SelCompIdx(ci);
    double fv = hasSel ? (double)g.comps[g.compOffsets[fi] + ci].freq : 0.0;
    double dv = hasSel ? (double)g.comps[g.compOffsets[fi] + ci].db : 0.0;
    const COLORREF labCol = RGB(150, 168, 190);
    int ty = g.rcFreqEdit.top + 2;

    // 频率 [Hz]
    DrawEditBox(dc, g.rcFreqEdit, g.rcFreqEdit, g.rcFreqEdit, g.freqBox, fv, 2, false, false, hasSel);
    DrawTextRightClip(dc, g.fontSmall, labCol, g.rcFreqEdit.left - 4, ty, L"频率", v.plotX0);
    DrawTextAt(dc, g.fontSmall, labCol, g.rcFreqEdit.right + 3, ty, L"Hz");
    // 强度 [dB]
    DrawEditBox(dc, g.rcDbEdit, g.rcDbEdit, g.rcDbEdit, g.dbBox, dv, 1, false, false, hasSel);
    DrawTextRightClip(dc, g.fontSmall, labCol, g.rcDbEdit.left - 4, ty, L"强度", v.plotX0);
    DrawTextAt(dc, g.fontSmall, labCol, g.rcDbEdit.right + 3, ty, L"dB");
    // 插帧数 [ ]（Shift+Insert 插入这么多帧无声）
    DrawEditBox(dc, g.rcInsEdit, g.rcInsEdit, g.rcInsEdit, g.insBox, g.insCount, 0, false, false, true);
    DrawTextRightClip(dc, g.fontSmall, labCol, g.rcInsEdit.left - 4, ty, L"插帧", v.plotX0);
}

static void DrawStatusButton(HDC dc, const RECT& r, const wchar_t* txt, bool on);

// v19：响度条标题带右侧的响度编辑控件：响度 [增益 dB] dB [本帧] [选区] [全曲]
static void DrawLoudControls(HDC dc) {
    if (g.rcLoudEdit.right <= g.rcLoudEdit.left) return;    // 非编辑模式 / 标题带没露出来 / 还没加载完
    const COLORREF labCol = RGB(150, 168, 190);
    int ty = g.rcLoudEdit.top + 2;
    DrawEditBox(dc, g.rcLoudEdit, g.rcLoudEdit, g.rcLoudEdit, g.loudBox, g.loudDb, 1, false, false, true);
    DrawTextRightClip(dc, g.fontSmall, labCol, g.rcLoudEdit.left - 4, ty, L"响度", g.loudCtlLeft);
    DrawTextAt(dc, g.fontSmall, labCol, g.rcLoudEdit.right + 3, ty, L"dB");
    DrawStatusButton(dc, g.rcLoudBtnFrame, L"本帧", false);
    DrawStatusButton(dc, g.rcLoudBtnSel, L"选区", false);
    DrawStatusButton(dc, g.rcLoudBtnAll, L"全曲", false);
}

// ---------------- 7.4 三条的边框 + 顶部标题带 ----------------
// 主界面上的文字从简（详细含义、公式都在 Ctrl+H 帮助里），并且全部按可用宽度裁剪，
// 窗口缩窄时不会越界、也不会压到别的文字。
static void DrawStripFrames(HDC dc, const View& v) {
    RECT b = v.rcSpec; FrameRect(dc, &b, g.brBorder);
    b = v.rcDom; FrameRect(dc, &b, g.brBorder);
    b = v.rcAvg; FrameRect(dc, &b, g.brBorder);
    b = v.rcLoud; FrameRect(dc, &b, g.brBorder);

    SpecEditLayout(v);               // v7：频谱标题带右侧编辑控件的位置（先算，正文要给它让位）
    LoudEditLayout(v);               // v19：响度条标题带右侧响度控件的位置

    int fi = CurrentFrameIndex();
    bool ready = (fi >= 0 && fi < ReadyFrames());
    int ncomp = ready ? (g.compOffsets[fi + 1] - g.compOffsets[fi]) : 0;
    char buf[128];
    if (ready) {
        snprintf(buf, sizeof buf, " · 帧 #%d @ %s · %d 分量", fi + 1, TimeStr(TimeOfFrameD((double)fi), 2).c_str(), ncomp);
    } else if (fi >= 0) {
        snprintf(buf, sizeof buf, " · 帧 #%d 尚未分析到", fi + 1);
    } else {
        buf[0] = 0;
    }
    std::wstring t1 = std::wstring(L"选中帧频谱 SPECTRUM") + W(buf);
    if (g.selA >= 0 && g.selB >= 0 && g.nFrames > 0) {
        int sa = g.selA < g.selB ? g.selA : g.selB;
        int sb = g.selA < g.selB ? g.selB : g.selA;
        char sbuf[96];
        snprintf(sbuf, sizeof sbuf, " · 选区 #%d–#%d（%d 帧）", sa + 1, sb + 1, sb - sa + 1);
        t1 += W(sbuf);
    }
    int t1Right = v.rcSpec.right - 6;
    if (g.specCtlLeft < t1Right) t1Right = g.specCtlLeft;
    DrawTextClip(dc, g.fontSmall, RGB(125, 211, 252), v.plotX0 + 8, v.rcSpec.top + 5, t1.c_str(), t1Right);
    DrawSpecControls(dc, v);

    // 主导频率标题带：文字从简，右端留给 n 输入框（只在曲线模式出现）
    int t2Right = v.rcDom.right - 6;
    RECT ne, nu, nd;
    if (DomNLayout(v, &ne, &nu, &nd)) {
        const wchar_t* lab = L"曲线单位 n =";
        int lw = TextW(dc, g.fontSmall, lab);
        DrawTextAt(dc, g.fontSmall, RGB(150, 168, 220), ne.left - 6 - lw, v.rcDom.top + 5, lab);
        DrawTextRightClip(dc, g.fontSmall, RGB(150, 168, 220), v.rcDom.right - 6, v.rcDom.top + 5, L"Hz", nu.right + 4);
        DrawEditBox(dc, ne, nu, nd, g.nBox, g.domN, 3, true);
        t2Right = ne.left - 6 - lw - 8;
    }
    const wchar_t* t2 = (g.domMode == 1)
        ? L"主导频率 DOMINANT FREQUENCY · 曲线纵轴 · M 切换"
        : L"主导频率 DOMINANT FREQUENCY · 线性纵轴 0–2000 Hz · M 切换";
    DrawTextClip(dc, g.fontSmall, RGB(165, 180, 252), v.plotX0 + 8, v.rcDom.top + 5, t2, t2Right);

    // 加权近似频率标题带：Σ(频率×强度)/Σ强度；纵轴默认曲线（n 与主导频率条共用），N 切换
    const wchar_t* tA = (g.avgMode == 1)
        ? L"加权近似频率 WEIGHTED FREQ · 曲线纵轴（单位 n 同上）· N 切换"
        : L"加权近似频率 WEIGHTED FREQ · 线性纵轴 0–2000 Hz · N 切换";
    DrawTextClip(dc, g.fontSmall, RGB(103, 232, 249), v.plotX0 + 8, v.rcAvg.top + 5, tA, v.rcAvg.right - 6);

    int tLoudRight = v.rcLoud.right - 6;
    if (g.loudCtlLeft < tLoudRight) tLoudRight = g.loudCtlLeft;
    DrawTextClip(dc, g.fontSmall, RGB(134, 239, 172), v.plotX0 + 8, v.rcLoud.top + 5,
                 L"响度 LOUDNESS · 越高越响（-48~0 dBFS）", tLoudRight);
    DrawLoudControls(dc);
}

// 加载中的进度条 + 提示（盖在三条上方）
static void DrawLoadBanner(HDC dc, const View& v) {
    int stage = (int)g.loadStage;
    if (stage >= 2) return;
    int pm = (int)g.loadPermille;
    if (pm < 0) pm = 0;
    if (pm > 1000) pm = 1000;

    RECT bg; bg.left = v.plotX0; bg.top = v.viewTop + 2; bg.right = v.plotX1; bg.bottom = v.viewTop + 40;
    FillCol(dc, bg, g.brHeader);
    FrameRect(dc, &bg, g.brBorder);

    // 进度条
    RECT track; track.left = v.plotX0 + 12; track.top = v.viewTop + 26; track.right = v.plotX1 - 12; track.bottom = v.viewTop + 34;
    FillCol(dc, track, g.brGutter);
    int w = (int)((track.right - track.left) * (pm / 1000.0) + 0.5);
    if (w > 0) {
        RECT fillr = track; fillr.right = track.left + w;
        FillCol(dc, fillr, g.brLoadFill);
    }

    wchar_t wtxt[220];
    if (stage == 0) {
        _snwprintf(wtxt, 220, L"正在解码… %d%%", pm / 10);
    } else if (stage == 1) {
        _snwprintf(wtxt, 220, L"正在分析… %d%%   已就绪 %d / %d 帧", pm / 10, ReadyFrames(), g.nFrames);
    } else {
        _snwprintf(wtxt, 220, L"加载失败：%s", g.loadErr.c_str());
    }
    wtxt[219] = 0;
    DrawTextClip(dc, g.fontSmall, stage == 3 ? RGB(248, 113, 113) : RGB(186, 230, 253),
                 v.plotX0 + 12, v.viewTop + 8, wtxt, v.plotX1 - 12);
}

// ---------------- 7.5 标尺 / 播放头 / 页眉 / 状态栏 ----------------
static void DrawRuler(HDC dc, const View& v) {
    RECT base; base.left = v.plotX0; base.right = v.plotX1; base.top = v.rcRuler.bottom - 1; base.bottom = v.rcRuler.bottom;
    FillCol(dc, base, g.brBorder);
    DrawTextAt(dc, g.fontSmall, RGB(90, 110, 132), PAD + 4, v.rcRuler.top + 1, L"时间");
    if (g.nFrames <= 0) return;                 // 只是还没解码完，时间轴先空着

    const double fps = FramesPerSec();
    double t0 = g.scrollFrame / fps;                         // 视窗左边界对应的时刻
    double t1 = (g.scrollFrame + v.plotW / g.zoom) / fps;
    static const double steps[] = { 0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600 };
    double step = 600.0;
    for (unsigned k = 0; k < sizeof(steps) / sizeof(steps[0]); k++) {
        if (steps[k] * fps * g.zoom >= 76.0) { step = steps[k]; break; }
    }
    double ts = floor(t0 / step) * step;
    if (ts < 0) ts = 0;
    for (double t = ts; t <= t1 + step * 0.001; t += step) {
        double fd = FrameOfTimeD(t);
        double xd = v.plotX0 + (fd - g.scrollFrame) * g.zoom;
        int x = (int)floor(xd + 0.5);
        if (x < v.plotX0 || x > v.plotX1) continue;
        RECT tick; tick.left = x; tick.right = x + 1; tick.top = v.rcRuler.bottom - 7; tick.bottom = v.rcRuler.bottom;
        FillCol(dc, tick, g.brBorder);
        // 小数位数跟着刻度步长走：0.05 s 的刻度必须给两位小数，否则会出现连续相同的标签
        int dec = (step >= 1.0 - 1e-9) ? 0 : (step >= 0.1 - 1e-9 ? 1 : 2);
        std::string s = TimeStr(t, dec);
        DrawTextAt(dc, g.fontSmall, RGB(110, 132, 156), x + 4, v.rcRuler.top, W(s).c_str());
    }
}

// v10：文本太长时从中间截断并补一个省略号“…”（页眉文件名靠它保证不压到右侧提示上）
static std::wstring EllipsizeText(HDC dc, HFONT font, const std::wstring& s, int maxW) {
    if (maxW <= 0) return L"";
    if (TextW(dc, font, s.c_str()) <= maxW) return s;
    std::wstring t = s + L"…";
    while (t.size() > 1 && TextW(dc, font, t.c_str()) > maxW) t.erase(t.size() - 2, 1);
    return t;
}

// v10：页眉右上角的快捷键说明——每条一个浅白色细矩形框，免得一长串糊在一起看混
static const int HINT_BOX_PADX = 3;    // 框内左右留白
static const int HINT_BOX_GAP  = 3;    // 框与框的间距
static const int HINT_BOX_H    = 21;   // 框高

static const wchar_t* const kHintItemsNormal[] = {
    L"Ctrl+H 帮助", L"空格 播放", L"←→ 1 帧", L"左键 定位", L"Ctrl+滚轮 缩放",
    L"Ctrl+E 编辑模式", L"Ctrl+O 打开", L"F 全曲", L"A 跟随", L"M/N 纵轴"
};
static const wchar_t* const kHintItemsEdit[] = {
    L"编辑", L"Ctrl+左键 选分量/帧", L"Ctrl+Shift+左键 划选一段", L"Enter 改分量…", L"Ctrl+L 改响度…",
    L"Ins 加分量", L"Del 删除", L"Ctrl+C/V 复制粘贴", L"Shift+Ins 插无声…", L"Ctrl+Z 撤销"
};

// 量出从 rightX 往左最多能放下几条（放不下的整条丢掉；leftLimit 之左留给文件名）
// widths 输出每条框宽；返回条数；outItems 指向当前模式的条目数组
static int HeaderHintCount(HDC dc, bool editMode, int rightX, int leftLimit, int* widths, const wchar_t* const** outItems) {
    const wchar_t* const* items = editMode ? kHintItemsEdit : kHintItemsNormal;
    const int nAll = (int)(sizeof(kHintItemsEdit) / sizeof(kHintItemsEdit[0]));
    *outItems = items;
    int n = nAll, total = 0;
    for (int i = 0; i < nAll; i++) {
        widths[i] = TextW(dc, g.fontSmall, items[i]) + 2 * HINT_BOX_PADX;
        total += widths[i] + (i > 0 ? HINT_BOX_GAP : 0);
    }
    while (n > 0 && rightX - total < leftLimit) {
        n--;
        total -= widths[n] + (n > 0 ? HINT_BOX_GAP : 0);
    }
    return n;
}

static void DrawHeaderHint(HDC dc, int boxTop, int rightX, const int* widths, const wchar_t* const* items, int n) {
    if (n <= 0) return;
    static HBRUSH brBoxFill = nullptr, brBoxEdge = nullptr;
    if (!brBoxFill) {
        brBoxFill = CreateSolidBrush(RGB(22, 32, 46));
        brBoxEdge = CreateSolidBrush(RGB(205, 216, 230));   // 浅白色细框
    }
    int total = 0;
    for (int i = 0; i < n; i++) total += widths[i] + (i > 0 ? HINT_BOX_GAP : 0);
    int x = rightX - total;
    for (int i = 0; i < n; i++) {
        RECT rc; rc.left = x; rc.right = x + widths[i]; rc.top = boxTop; rc.bottom = boxTop + HINT_BOX_H;
        FillRect(dc, &rc, brBoxFill);
        FrameRect(dc, &rc, brBoxEdge);
        COLORREF col;
        if (g.editMode) col = (i == 0) ? RGB(251, 146, 60) : RGB(226, 202, 150);
        else            col = RGB(176, 194, 214);
        DrawTextAt(dc, g.fontSmall, col, x + HINT_BOX_PADX, boxTop + 3, items[i]);
        x += widths[i] + HINT_BOX_GAP;
    }
}

static void DrawHeader(HDC dc, const View& v) {
    FillCol(dc, v.rcHeader, g.brHeader);
    RECT l; l.left = 0; l.right = v.W; l.top = v.rcHeader.bottom - 1; l.bottom = v.rcHeader.bottom;
    FillCol(dc, l, g.brBorder);

    const int pad = v.pad;
    bool compact = (v.rcHeader.bottom - v.rcHeader.top) < 58;
    int titleY = compact ? 3 : 6;
    const wchar_t* title = L"音频分析器 · 音高 / 响度 时间线";
    DrawTextAt(dc, g.fontTitle, RGB(230, 240, 250), pad, titleY, title);
    int tw = TextW(dc, g.fontTitle, title);

    // 右侧状态行（第二行）先量好，它跟上面的提示框不冲突
    std::wstring h2 = std::wstring(L"自动跟随：") + (g.autoFollow ? L"开" : L"关");
    h2 += (g.domMode == 1) ? L" · 纵轴：曲线" : L" · 纵轴：线性";
    if (g.editMode) h2 += L" · 编辑模式";
    if (g.playing) h2 += g.paused ? L" · 已暂停" : L" · 播放中";
    if (int(g.loadStage) < 2) h2 += L" · 加载中";
    if (g.nFrames > 0 && !g.playerOK) h2 += L" · 仅查看";
    int h2w = TextW(dc, g.fontSmall, h2.c_str());

    // v10：右上角快捷键提示 = 一条一个浅白框；文件名与提示框之间留 12px，绝不被提示压住
    int fileX = pad + tw + 14;
    int minFileW = 92;                        // 文件名至少保留这么宽，放不下的部分用“…”截掉
    int rightX = v.W - pad;
    int boxTop = compact ? 5 : 10;
    int hintW[16];
    const wchar_t* const* hintItems = nullptr;
    int hn = HeaderHintCount(dc, g.editMode, rightX, fileX + minFileW, hintW, &hintItems);
    int hintUsed = 0;
    for (int i = 0; i < hn; i++) hintUsed += hintW[i] + (i > 0 ? HINT_BOX_GAP : 0);
    int fileRight = (hn > 0) ? (rightX - hintUsed - 12) : rightX;

    // v8：当前音频不同于根音频时，文件名后面打一个 *（窗口标题里也有）
    std::wstring fname = g.fileName;
    if (g.modified) fname += L" *";
    std::wstring fnameShow = EllipsizeText(dc, g.fontUI, fname, fileRight - fileX);
    DrawTextClip(dc, g.fontUI, g.modified ? RGB(253, 186, 116) : RGB(125, 211, 252), fileX, titleY + 7, fnameShow.c_str(), fileRight);
    DrawHeaderHint(dc, boxTop, rightX, hintW, hintItems, hn);

    // 第二行：音频参数（左） + 运行状态（右）
    char b[256];
    if (g.nFrames > 0 && g.audio.sampleRate > 0) {
        snprintf(b, sizeof b, "%u Hz · %u 声道 · 时长 %s · %.0f 帧/秒 · 共 %d 帧",
                 g.audio.sampleRate, g.audio.channels, TimeStr(g.audio.Duration(), 2).c_str(), FramesPerSec(), g.nFrames);
    } else if ((int)g.loadStage >= 2) {
        snprintf(b, sizeof b, "空音频 · 0 帧 · Ctrl+O 打开文件 / Ctrl+E 编辑从零制作");
    } else {
        snprintf(b, sizeof b, "正在读取音频…");
    }
    int subY = v.rcHeader.bottom - 22;
    int h2Y = v.rcHeader.bottom - 26;
    int subW = TextW(dc, g.fontSmall, W(b).c_str());
    bool h2Fits = (pad + subW + 20 + h2w <= v.W - pad);
    int subRight = h2Fits ? (v.W - pad - h2w - 16) : (v.W - pad);
    DrawTextClip(dc, g.fontSmall, RGB(120, 140, 162), pad, subY, W(b).c_str(), subRight);
    if (h2Fits)
        DrawTextAt(dc, g.fontSmall,
                   g.playing ? RGB(250, 204, 21) : (g.editMode ? RGB(251, 146, 60) : RGB(110, 130, 152)),
                   v.W - pad - h2w, h2Y, h2.c_str());
}

// 播放头：白色竖线只画在“主导频率”“响度”两条时间线上（不进入选中帧频谱条）；
// 位置由 curTime 连续换算，拖动时随指针平滑移动。
static void DrawPlayhead(HDC dc, const View& v) {
    if (g.nFrames <= 0) return;
    double fd = FrameOfTimeD(g.curTime);
    int x = (int)floor(v.plotX0 + (fd - g.scrollFrame) * g.zoom + 0.5);
    if (x < v.plotX0 - 2 || x > v.plotX1 + 2) return;
    RECT r; r.left = x - 1; r.right = x + 1; r.top = v.domPlotTop; r.bottom = v.rcLoud.bottom - 1;
    FillRect(dc, &r, g.brPlayhead);
    const int tops[3] = { v.domPlotTop, v.avgPlotTop, v.loudPlotTop };
    for (int k = 0; k < 3; k++) {
        int ty = tops[k];
        if (ty - 4 < v.viewTop || ty > v.viewBottom) continue;
        RECT hd; hd.left = x - 5; hd.right = x + 5; hd.top = ty - 4; hd.bottom = ty;
        FillRect(dc, &hd, g.brPlayhead);
    }
}

static void DrawStatusButton(HDC dc, const RECT& r, const wchar_t* txt, bool on) {
    FillCol(dc, r, on ? g.brTick : g.brGrid);
    FrameRect(dc, &r, g.brBorder);
    int tw = TextW(dc, g.fontSmall, txt);
    HGDIOBJ of = SelectObject(dc, g.fontSmall);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, on ? RGB(24, 18, 4) : RGB(226, 236, 246));
    TEXTMETRICW tm; GetTextMetricsW(dc, &tm);
    int x = (r.left + r.right) / 2 - tw / 2;
    int y = (r.top + r.bottom) / 2 - tm.tmHeight / 2;
    TextOutW(dc, x, y, txt, (int)wcslen(txt));
    SelectObject(dc, of);
}

// v13：状态栏信息文字（时间 / 主导频率 / 加权频率 / 响度 / 帧号）。音频复杂时这一行很长
static std::wstring BuildStatusText() {
    if (g.nFrames <= 0) {
        if ((int)g.loadStage >= 2) return L"空音频（0 帧） · Ctrl+O 打开文件 / Ctrl+E 编辑从零制作";
        return L"正在准备…";
    }
    char b[256];
    snprintf(b, sizeof b, "%s / %s", TimeStr(g.curTime, 2).c_str(), TimeStr(g.audio.Duration(), 2).c_str());
    std::wstring s = L"时间 " + W(b) + L"    ";

    int fi = CurrentFrameIndex();
    if (fi >= 0 && fi < ReadyFrames()) {
        const FrameInfo& f = g.frames[fi];
        int ncomp = g.compOffsets[fi + 1] - g.compOffsets[fi];
        if (f.domFreq > 0.0f) {
            char b2[160]; snprintf(b2, sizeof b2, "%.1f Hz（强度 %.1f dBFS，%d 个分量）", f.domFreq, f.domDb, ncomp);
            s += L"主导频率 " + W(b2);
        } else {
            s += L"主导频率 —（无清晰分量）";
        }
        s += L"    ";
        if (f.avgFreq > 0.0f) {
            char b2b[64]; snprintf(b2b, sizeof b2b, "%.1f Hz", f.avgFreq);
            s += L"加权频率 " + W(b2b);
        } else {
            s += L"加权频率 —";
        }
        s += L"    ";
        char b3[160]; snprintf(b3, sizeof b3, "%.1f dBFS（峰值 %.1f dBFS）", f.db, f.peakDb);
        s += L"响度 " + W(b3) + L"    ";
        char b4[64]; snprintf(b4, sizeof b4, "%d / %d", fi + 1, g.nFrames);
        s += L"帧 " + W(b4);
    } else if (fi >= 0) {
        char b4[64]; snprintf(b4, sizeof b4, "%d / %d", fi + 1, g.nFrames);
        s += L"正在分析到这一帧…    帧 " + W(b4);
    } else {
        s += L"正在准备…";
    }
    return s;
}

// 状态栏信息文字的右边界：画到左下角按钮（另存… / 编辑模式）左边 12px 为止，免得压到按钮和输入框
static int StatusTextRight(int W) {
    int right = W - 12;
    #define AAR_TAKE_STATUS_RECT(rc) do { \
        if ((rc).right > (rc).left && (rc).left - 12 < right) right = (rc).left - 12; \
    } while (0)
    if (g.rcEditBtn.right > g.rcEditBtn.left) {
        AAR_TAKE_STATUS_RECT(g.rcEditBtn);
        if (g.nFrames > 0) {
            AAR_TAKE_STATUS_RECT(g.rcSaveBtn);
            AAR_TAKE_STATUS_RECT(g.rcSaveAsBtn);
        }
        if (g.editMode) {
            AAR_TAKE_STATUS_RECT(g.rcBtnComp);
            AAR_TAKE_STATUS_RECT(g.rcBtnIns);
            AAR_TAKE_STATUS_RECT(g.rcBtnLoud);
            AAR_TAKE_STATUS_RECT(g.rcBtnFmt);
        }
    }
    if (g.rcSpeedEdit.right > g.rcSpeedEdit.left) {
        int labLeft = g.rcSpeedEdit.left - 40;
        if (labLeft - 8 < right) right = labLeft - 8;
    }
    #undef AAR_TAKE_STATUS_RECT
    if (right < 12) right = 12;
    return right;
}

// v13：状态栏信息文字的横向滚动条（音频复杂、信息太长一行装不下时才出现）
struct StatusScrollInfo {
    bool visible;
    RECT track, thumb;
    int maxScroll, contentW, viewW;
};

static StatusScrollInfo GetStatusScrollInfo(HDC dc, const View& v) {
    StatusScrollInfo q;
    memset(&q, 0, sizeof(q));
    std::wstring s = BuildStatusText();
    int pad = v.pad;
    int right = StatusTextRight(v.W);
    q.viewW = right - pad;
    q.contentW = TextW(dc, g.fontSmall, s.c_str());
    q.maxScroll = q.contentW - q.viewW;
    if (q.maxScroll < 0) q.maxScroll = 0;
    if (q.viewW < 60 || q.maxScroll <= 0) { q.visible = false; return q; }
    q.visible = true;
    int scroll = g.statusScroll;
    if (scroll < 0) scroll = 0;
    if (scroll > q.maxScroll) scroll = q.maxScroll;
    q.track.left = pad; q.track.right = right;
    q.track.top = v.rcStatus.top + 22; q.track.bottom = v.rcStatus.top + 30;
    int thumbW = (int)((double)q.viewW * q.viewW / q.contentW + 0.5);
    if (thumbW < 28) thumbW = 28;
    if (thumbW > q.viewW) thumbW = q.viewW;
    int tx = q.track.left + (int)((double)(q.viewW - thumbW) * scroll / q.maxScroll + 0.5);
    q.thumb.left = tx; q.thumb.right = tx + thumbW;
    q.thumb.top = q.track.top; q.thumb.bottom = q.track.bottom;
    return q;
}

static void DrawStatus(HDC dc, const View& v) {
    FillCol(dc, v.rcStatus, g.brStatus);
    RECT l; l.left = 0; l.right = v.W; l.top = v.rcStatus.top; l.bottom = v.rcStatus.top + 1;
    FillCol(dc, l, g.brBorder);

    std::wstring s = BuildStatusText();
    int pad = v.pad;
    int clipRight = StatusTextRight(v.W);
    g.statusTextW = TextW(dc, g.fontSmall, s.c_str());

    // v13：状态文字改用 12px 小字体（原来 15px），长信息能多显示一截；
    //      还是装不下就用下面那条横向拖动条（拖滑块 / 点轨道 / 在状态栏上滚滚轮）查看
    if (clipRight > pad + 40) {
        int maxS = g.statusTextW - (clipRight - pad);
        if (maxS < 0) maxS = 0;
        if (g.statusScroll > maxS) g.statusScroll = maxS;
        if (g.statusScroll < 0) g.statusScroll = 0;
        int sv = SaveDC(dc);
        IntersectClipRect(dc, pad, v.rcStatus.top, clipRight, v.rcStatus.bottom);
        DrawTextAt(dc, g.fontSmall, RGB(210, 222, 236), pad - g.statusScroll, v.rcStatus.top + 4, s.c_str());
        RestoreDC(dc, sv);
    }
    StatusScrollInfo q = GetStatusScrollInfo(dc, v);
    if (q.visible) {
        FillCol(dc, q.track, g.brGutter);
        FillCol(dc, q.thumb, g.brStatusThumb);
    }

    // v8：状态栏里的“另存…”与“编辑模式”按钮（编辑模式开启时按钮亮黄）；空音频也能进入编辑模式从零制作，保存按钮等有帧后再显示
    if (g.rcEditBtn.right > g.rcEditBtn.left) {
        if (g.nFrames > 0) {
            DrawStatusButton(dc, g.rcSaveBtn, L"保存", false);
            DrawStatusButton(dc, g.rcSaveAsBtn, L"另存为…", false);
        }
        DrawStatusButton(dc, g.rcEditBtn, g.editMode ? L"编辑模式:开" : L"编辑模式:关", g.editMode);
        if (g.editMode && g.rcBtnLoud.right > g.rcBtnLoud.left) {
            DrawStatusButton(dc, g.rcBtnComp, L"改分量…", false);
            DrawStatusButton(dc, g.rcBtnIns,  L"插无声…", false);
            DrawStatusButton(dc, g.rcBtnLoud, L"改响度…", false);
            DrawStatusButton(dc, g.rcBtnFmt,  L"音频格式…", false);
        }
    }

    // 倍速：标签 + 自绘输入框 + 上下两个小按钮
    if (g.rcSpeedEdit.right > 0) {
        DrawTextAt(dc, g.fontSmall, RGB(120, 140, 162), g.rcSpeedEdit.left - 32, v.rcStatus.top + 9, L"倍速");
        DrawEditBox(dc, g.rcSpeedEdit, g.rcSpeedUp, g.rcSpeedDown, g.speedBox, g.speed, 2, false);
    }
}

// v7：帧选区（selA..selB）在主导频率 / 响度两条上画黄色上下边条
static void DrawFrameSelection(HDC dc, const View& v) {
    if (g.selA < 0 || g.selB < 0 || g.nFrames <= 0) return;
    int sa = g.selA < g.selB ? g.selA : g.selB;
    int sb = g.selA < g.selB ? g.selB : g.selA;
    if (sa >= g.nFrames) return;
    if (sb > g.nFrames - 1) sb = g.nFrames - 1;
    int x0 = XOfFrame(v, (double)sa);
    int x1 = XOfFrame(v, (double)(sb + 1));
    if (x1 <= v.plotX0 || x0 >= v.plotX1 || x1 <= x0) return;
    if (x0 < v.plotX0) x0 = v.plotX0;
    if (x1 > v.plotX1) x1 = v.plotX1;
    int sv = SaveDC(dc);
    IntersectClipRect(dc, v.plotX0, v.viewTop, v.plotX1, v.viewBottom);
    const int tops[3] = { v.domPlotTop, v.avgPlotTop, v.loudPlotTop };
    const int bots[3] = { v.domBaseY, v.avgBaseY, v.loudBaseY };
    for (int k = 0; k < 3; k++) {
        RECT r;
        r.left = x0; r.right = x1; r.top = tops[k]; r.bottom = tops[k] + 3; FillCol(dc, r, g.brTick);
        r.left = x0; r.right = x1; r.top = bots[k] - 3; r.bottom = bots[k]; FillCol(dc, r, g.brTick);
    }
    RestoreDC(dc, sv);
}

static void Render(HDC dc, int W, int H) {
    View v = ComputeLayout(W, H);
    RECT all; all.left = 0; all.top = 0; all.right = W; all.bottom = H;
    FillRect(dc, &all, g.brBg);
    if (W < 120 || H < 90) return;

    // 三个横条的绘制全部裁剪到可视区域（竖向滚动时只露出可视部分）
    int saved = SaveDC(dc);
    IntersectClipRect(dc, 0, v.viewTop, W, v.viewBottom);
    DrawSpecBase(dc, v);
    DrawSpecBars(dc, v);
    DrawDomBase(dc, v);
    DrawDomBars(dc, v);
    DrawAvgBase(dc, v);
    DrawAvgBars(dc, v);
    DrawLoudBase(dc, v);
    DrawLoudBars(dc, v);
    DrawFrameSelection(dc, v);
    DrawStripFrames(dc, v);
    // 空音频（启动初始状态 / 未打开文件）：在视图区中央给出引导
    if (g.nFrames <= 0 && (int)g.loadStage >= 2) {
        int cx = (v.plotX0 + v.plotX1) / 2;
        int cy = (v.viewTop + v.viewBottom) / 2;
        const wchar_t* t1 = L"空音频（0 帧）";
        int w1 = TextW(dc, g.fontTitle, t1);
        DrawTextAt(dc, g.fontTitle, RGB(150, 172, 198), cx - w1 / 2, cy - 44, t1);
        const wchar_t* t2 = L"按 Ctrl+O 打开音频文件";
        int w2 = TextW(dc, g.fontUI, t2);
        DrawTextAt(dc, g.fontUI, RGB(110, 132, 156), cx - w2 / 2, cy + 2, t2);
        const wchar_t* t3 = L"或按 Ctrl+E 进入编辑模式，用“插无声…”/ Ctrl+I 从零制作";
        int w3 = TextW(dc, g.fontSmall, t3);
        DrawTextAt(dc, g.fontSmall, RGB(110, 132, 156), cx - w3 / 2, cy + 30, t3);
    }
    RestoreDC(dc, saved);

    saved = SaveDC(dc);
    IntersectClipRect(dc, 0, v.viewTop, W, v.viewBottom);
    DrawPlayhead(dc, v);
    DrawLoadBanner(dc, v);
    RestoreDC(dc, saved);

    DrawRuler(dc, v);
    DrawHeader(dc, v);
    DrawStatus(dc, v);
}

// ---------------------------------------------------------------------------
// 8. 视图操作（缩放 / 平移 / 定位 / 播放）
// ---------------------------------------------------------------------------
static double FitZoom(const View& v) {
    double fit = (double)v.plotW / (double)(g.nFrames > 0 ? g.nFrames : 1);
    if (fit > 20.0) fit = 20.0;
    if (fit < 0.01) fit = 0.01;
    return fit;
}

static void ClampScroll() {
    View v = ComputeLayout(g.curW, g.curH);
    double visible = v.plotW / g.zoom;
    double maxScroll = (double)g.nFrames - visible;
    if (maxScroll < 0.0) maxScroll = 0.0;
    if (g.scrollFrame < 0.0) g.scrollFrame = 0.0;
    if (g.scrollFrame > maxScroll) g.scrollFrame = maxScroll;
}

static void ClampVScroll() {
    View v = ComputeLayout(g.curW, g.curH);
    int maxScroll = v.virtualH - v.viewH;
    if (maxScroll < 0) maxScroll = 0;
    if (g.vScroll < 0) g.vScroll = 0;
    if (g.vScroll > maxScroll) g.vScroll = maxScroll;
}

static void FitView() {
    View v = ComputeLayout(g.curW, g.curH);
    g.zoom = FitZoom(v);
    g.scrollFrame = 0.0;
    UpdateScrollBars();
}

static void ZoomAt(int clientX, double factor) {
    View v = ComputeLayout(g.curW, g.curH);
    g.userZoomed = true;
    double fx = clientX - v.plotX0;
    if (fx < 0) fx = 0;
    if (fx > v.plotW) fx = v.plotW;
    double frameAt = g.scrollFrame + fx / g.zoom;
    double fit = FitZoom(v);
    double minZoom = fit < 48.0 ? fit : 48.0;
    g.zoom *= factor;
    if (g.zoom < minZoom) g.zoom = minZoom;
    if (g.zoom > 48.0) g.zoom = 48.0;
    g.scrollFrame = frameAt - fx / g.zoom;
    ClampScroll();
    UpdateScrollBars();
}

// v7：所有“非空格播放”的定位 / 编辑动作都走它：停掉正在发出的声音并退出播放/暂停状态。
// 按要求：只有按空格进入播放状态时才会发声。
static void HaltPlayback() {
    if (g.playing || g.paused || g.player.active) g.player.StopBuffer();
    g.playing = false;
    g.paused = false;
}

// 帧变了就把“选中竖条”清掉（分量下标只在原帧里有意义）
static void DropStaleCompSel() {
    if (g.selComp < 0) return;
    if (g.selCompFrame != CurrentFrameIndex()) { g.selComp = -1; g.selCompFrame = -1; }
}

// 定位到某个时刻：不出声（正在播也先停掉），等下次按空格才从新位置播
static void SeekTo(double t) {
    double dur = g.audio.Duration();
    if (t < 0.0) t = 0.0;
    if (t > dur) t = dur;
    HaltPlayback();
    g.curTime = t;
    DropStaleCompSel();
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 按“帧”步进：← / → 就是前后移动 1 帧（落到该帧时间槽的中心，播放头正好在竖条中间）
static void StepFrames(int n) {
    if (g.nFrames <= 0) return;
    int fi = CurrentFrameIndex();
    if (fi < 0) fi = 0;
    int t = fi + n;
    if (t < 0) t = 0;
    if (t > g.nFrames - 1) t = g.nFrames - 1;
    SeekTo(TimeOfFrameD((double)t));
}

static void TogglePlay() {
    if (!g.playerOK || g.nFrames <= 0) return;
    double dur = g.audio.Duration();
    if (!g.playing) {
        if (g.curTime >= dur - 0.05) g.curTime = 0.0;
        g.player.PlayFrom(g.curTime, g.speed);
        g.playing = true;
        g.paused = false;
    } else if (!g.paused) {
        g.player.Pause();
        g.paused = true;
    } else {
        g.player.Resume();
        g.paused = false;
    }
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 按住左键移动播放头（v8：恢复为普通左键，按下 / 拖动都平滑跟手、不发声）：
// x → 连续的时间（不吸附到帧中心），只改 curTime、不碰音频。游标帧仍然是 floor(curTime × fps)。
// 拖动模式 dragMode（按下时决定）：
//   0 = 普通定位：同时清掉分量选中与帧选区；
//   1 = 编辑模式里 Ctrl+左键：把指针所在的那一帧选成“单帧选区”；
//   2 = 编辑模式里 Ctrl+Shift+左键：选区另一头 selB 跟着手走（锚点 selA 在按下时定好）。
static void DragSeekToClientX(int x) {
    View v = ComputeLayout(g.curW, g.curH);
    if (x < v.plotX0) x = v.plotX0;
    if (x > v.plotX1) x = v.plotX1;
    double u = g.scrollFrame + (x - v.plotX0) / g.zoom;
    double dur = g.audio.Duration();
    double fps = FramesPerSec();
    if (g.nFrames > 0 && u > (double)g.nFrames) u = (double)g.nFrames;
    if (u < 0.0) u = 0.0;
    double t = (fps > 0.0) ? u / fps : 0.0;
    if (t > dur) t = dur;
    g.curTime = t;
    DropStaleCompSel();
    int fi = CurrentFrameIndex();
    if (fi >= 0 && g.nFrames > 0) {
        if (g.dragMode == 2) g.selB = fi;
        else if (g.dragMode == 1) g.selA = g.selB = fi;
    }
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 松开鼠标：结束拖动（不自动续播——只有按空格才会重新发声）
static void EndDragPlayhead() {
    if (!g.dragging) return;
    g.dragging = false;
    g.dragMode = 0;
    ReleaseCapture();
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 前向声明：客户区尺寸同步（实现见 8.5）
static void SyncClientSize(HWND hwnd);

static void OnTimer() {
    if (!g.hwnd) return;
    SyncClientSize(g.hwnd);
    // 加载中：只要用户还没手动缩放，视图就自动铺满“当前已知的全曲”，
    // 这样新算出来的竖条会从左往右一格格长出来，而不是挤在角落里
    if (g.loadStage < 2 && !g.userZoomed && g.nFrames > 0) {
        View v0 = ComputeLayout(g.curW, g.curH);
        double fit = FitZoom(v0);
        if (fabs(fit - g.zoom) > 1e-9) {
            g.zoom = fit;
            g.scrollFrame = 0.0;
            UpdateScrollBars();
        }
    }
    double dur = g.audio.Duration();
    DropStaleCompSel();
    if (g.playing) {
        if (!g.paused && g.playerOK && !g.dragging) {
            g.player.Pump();                       // 补充已播完的缓冲（变速播放靠它源源不断供料）
            g.curTime = g.player.Position();
            // v7：播到曲尾自动退出播放状态（curTime 到结尾，或 WSOLA 已生成完且缓冲全播完）
            if (g.curTime >= dur - 0.01 || g.player.Finished()) {
                g.curTime = dur;
                g.playing = false;
                g.paused = false;
                g.player.StopBuffer();
            }
        }
        if (g.autoFollow && !g.dragging) {
            // v13：自动跟随改成和 PhiraEditer 的 EnsureFrameVisible 同一套平滑效果——
            //   播放头前进到右侧留白（可见宽度的 8%）处后，视图每帧跟着它挪“一帧的宽度”，
            //   播放头一直贴在右侧留白处连续滚动，不再像以前那样整页跳到左侧 25% 处；
            //   倒退 / 重新定位到视图左侧留白之外时，同理贴住左侧留白。
            View v = ComputeLayout(g.curW, g.curH);
            double visible = v.plotW / g.zoom;
            double margin = visible * 0.08;
            double curF = FrameOfTimeD(g.curTime);
            double sf = g.scrollFrame;
            bool moved = false;
            if (curF > sf + visible - margin)      { sf = curF - (visible - margin); moved = true; }
            else if (curF < sf + margin)           { sf = curF - margin;             moved = true; }
            if (moved) {
                g.scrollFrame = sf;
                ClampScroll();
                UpdateScrollBars();
            }
        }
    }
    InvalidateRect(g.hwnd, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// 8.5 数值控件：倍速（状态栏右下）与曲线单位 n（主导频率标题带右端）
//     输入框自绘（不走子窗口 EDIT），点击进入编辑时保留原文字、可移光标只改一位数；
//     右侧 ▲ / ▼：倍速每次 ±0.05，n 每次 ±10（默认 270）。
// ---------------------------------------------------------------------------
static const double SPEED_MIN = 0.01, SPEED_MAX = 4.0;
static const double DOMN_MIN = 1.0, DOMN_MAX = 100000.0;
static const int SPEED_DEC = 2, DOMN_DEC = 3;

static double ClampSpeed(double s) {
    if (!(s == s)) s = 1.0;                 // NaN 保护
    if (s < SPEED_MIN) s = SPEED_MIN;
    if (s > SPEED_MAX) s = SPEED_MAX;
    return RoundTo(s, SPEED_DEC);
}

static double ClampDomN(double n) {
    if (!(n == n) || n <= 0.0) n = 270.0;
    if (n < DOMN_MIN) n = DOMN_MIN;
    if (n > DOMN_MAX) n = DOMN_MAX;
    return RoundTo(n, DOMN_DEC);
}

static void SetSpeed(double s) {
    g.speed = ClampSpeed(s);
    if (g.speedBox.editing) {
        g.speedBox.buf = NumToText(g.speed, SPEED_DEC, false);
        g.speedBox.cursor = (int)g.speedBox.buf.size();
        g.speedBox.anchor = -1;
    }
    // 改倍速立刻在当前播放位置生效（播放中、暂停中都不用重新选帧）：
    // 暂停中则按新倍速重新定位到 curTime 并保持暂停，之后按空格继续就是新倍速。
    if (g.playing && g.playerOK) {
        g.player.PlayFrom(g.curTime, g.speed);
        if (g.paused) g.player.Pause();
    }
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void SetDomN(double n) {
    double v = ClampDomN(n);
    if (v == g.domN) return;
    g.domN = v;
    if (g.nBox.editing) {
        g.nBox.buf = NumToText(g.domN, DOMN_DEC, true);
        g.nBox.cursor = (int)g.nBox.buf.size();
        g.nBox.anchor = -1;
    }
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 提交 / 取消倍速输入
static void SpeedCommit(bool apply) {
    if (!g.speedBox.editing) return;
    double v = apply ? BoxParse(g.speedBox, g.speed, SPEED_MIN, SPEED_MAX, SPEED_DEC) : g.speed;
    BoxEndEdit(g.speedBox);
    if (apply) SetSpeed(v);
    else if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void NCommit(bool apply) {
    if (!g.nBox.editing) return;
    double v = apply ? BoxParse(g.nBox, g.domN, DOMN_MIN, DOMN_MAX, DOMN_DEC) : g.domN;
    BoxEndEdit(g.nBox);
    if (apply) SetDomN(v);
    else if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// n 的 ▲ / ▼：每次 ±10（默认 270）
static void NStep(int dir) {
    double n = g.domN + (dir > 0 ? 10.0 : -10.0);   // v7：每次 ▲/▼ 调 10 Hz
    SetDomN(n);
}

// ---------------------------------------------------------------------------
// 8.6 v7 音频编辑（帧级）：分量增删改（合成回该帧 PCM）/ 插无声帧 / 插另一文件的音频 /
//     复制 / 粘贴 / 删除帧。所有编辑都先 HaltPlayback（不出声），改完重建播放器。
// ---------------------------------------------------------------------------
static void CommitAllEdits();
static void CommitAllEditsExcept(EditBox* keep);
static void CancelAllEdits();

// ---- v8：撤销 / 重做历史 + * 标识 ----
// 每次真正改动音频的操作（改 / 加 / 删分量、插无声帧、插音频文件、粘贴、删帧）完成之后调用
// HistoryPush(label)：把“改完之后”的完整状态压进 history，histIdx 指向它。
// history[0] 是打开文件、分析完成时的根快照（原样），所以：
//   histIdx == 0  ⇔ 当前音频和根音频完全一样（撤销到底 / 还没编辑过）→ 不显示 *
//   histIdx != 0  ⇔ 当前音频不同于根音频 → 标题栏和页眉文件名后面打 *
// 内存上限：整段历史的所有快照合计不超过 HIST_BUDGET；超了就从最老的非根快照开始丢（根快照永远保留）。
static const size_t HIST_BUDGET = (size_t)512 * 1024 * 1024;
static const int    HIST_MAX    = 40;

// ============================================================================
// v16：PCM 内容指纹（判断“到底有没有改动”，改来改去又改回原样时 * 自动消失）
//   双 64 位加法聚合：PCM 指纹 = 种子 + 长度/声道项 + Σ 每个样本的哈希 + Σ 每对相邻样本的哈希（模 2^64）。
//   · 判断是否改动：当前指纹 == 打开时的根指纹 → O(1)（128 位，碰撞概率约 2^-128）。
//   · 每次编辑：只对“被改动/插入/删除的样本区间 + 紧邻边界的那一对样本”减旧加新 → O(k)，
//     k = 本次改动的样本数（合成一帧 = hop×声道 ≈ O(一个分析帧)，插删若干帧 = O(那些帧的样本)）。
//   · 全量计算只在打开音频时做一次 O(n)（本来就要读入整个 PCM）。
//   · 相邻样本对参与哈希：样本顺序不同（或删掉又插回不同内容）都会改变哈希，不只是比较样本总数。
// ============================================================================
struct PcmFp128 { unsigned long long a, b; PcmFp128() : a(0), b(0) {} };
static inline unsigned long long PcmFpMix(unsigned long long x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}
static inline PcmFp128 PcmSampleTerm(int16_t s) {
    unsigned long long v = (unsigned long long)(unsigned short)s;
    PcmFp128 f;
    f.a = PcmFpMix(v ^ 0x243F6A8885A308D3ULL);
    f.b = PcmFpMix(v + 0x13198A2E03707344ULL);
    return f;
}
static inline PcmFp128 PcmPairTerm(int16_t x, int16_t y) {
    unsigned long long v = ((unsigned long long)(unsigned short)x << 16) | (unsigned long long)(unsigned short)y;
    PcmFp128 f;
    f.a = PcmFpMix(v ^ 0xA4093822299F31D0ULL);
    f.b = PcmFpMix(v + 0x082EFA98EC4E6C89ULL);
    return f;
}
static inline PcmFp128 PcmLenTerm(size_t nSamples, int ch) {
    unsigned long long n = (unsigned long long)nSamples, c = (unsigned long long)(unsigned)ch;
    PcmFp128 f;
    f.a = PcmFpMix(n * 0x9E3779B97F4A7C15ULL + c + 0x452821E638D01377ULL);
    f.b = PcmFpMix(n ^ (c * 0xBF58476D1CE4E5B9ULL) ^ 0xBE5466CF34E90C6CULL);
    return f;
}
static PcmFp128 PcmFpCompute(const std::vector<int16_t>& p, int ch) {
    PcmFp128 f;
    f.a = 0x7F4A7C159E3779B9ULL; f.b = 0xC2B2AE3D27D4EB4FULL;
    PcmFp128 lt = PcmLenTerm(p.size(), ch);
    f.a += lt.a; f.b += lt.b;
    size_t n = p.size();
    for (size_t i = 0; i < n; i++) { PcmFp128 t = PcmSampleTerm(p[i]); f.a += t.a; f.b += t.b; }
    for (size_t i = 0; i + 1 < n; i++) { PcmFp128 t = PcmPairTerm(p[i], p[i + 1]); f.a += t.a; f.b += t.b; }
    return f;
}
static inline void PcmFpAdd(PcmFp128 x) { g.fpA += x.a; g.fpB += x.b; }
static inline void PcmFpSub(PcmFp128 x) { g.fpA -= x.a; g.fpB -= x.b; }
static void PcmFpSyncModified() {
    bool diff = (g.fpA != g.rootFpA || g.fpB != g.rootFpB);
    // 空音频改格式时 PCM 指纹不变，但格式本身属于工程状态，同样应显示 *
    if (!diff && !g.history.empty()) {
        const HistoryState& root = g.history[0];
        if (g.audio.sampleRate != root.sampleRate || g.audio.channels != root.channels) diff = true;
    }
    g.modified = diff;
}
// 与区间样本 [lo, hi] 有关的全部项：区间内每个样本 + 涉及这些样本的所有相邻对（含边界对 lo-1 与 hi）
static PcmFp128 PcmRangeTerms(const std::vector<int16_t>& p, long long lo, long long hi) {
    PcmFp128 s;
    long long n = (long long)p.size();
    if (lo < 0) lo = 0;
    if (hi > n - 1) hi = n - 1;
    if (lo > hi) return s;
    for (long long i = lo; i <= hi; i++) { PcmFp128 t = PcmSampleTerm(p[(size_t)i]); s.a += t.a; s.b += t.b; }
    long long j0 = lo > 0 ? lo - 1 : 0;
    long long j1 = hi < n - 1 ? hi : n - 2;
    for (long long j = j0; j <= j1; j++) { PcmFp128 t = PcmPairTerm(p[(size_t)j], p[(size_t)(j + 1)]); s.a += t.a; s.b += t.b; }
    return s;
}

static size_t HistoryStateBytes(const HistoryState& s) {
    return s.pcm.size() * sizeof(int16_t) + s.frames.size() * sizeof(FrameInfo) +
           s.comps.size() * sizeof(Comp) + s.compOffsets.size() * sizeof(int);
}

static void UpdateWindowTitle() {
    if (!g.hwnd) return;
    std::wstring t = g.fileName + (g.modified ? L" *" : L"") + L" - 音频分析器";
    SetWindowTextW(g.hwnd, t.c_str());
}

// 载入完成（分析全部做好）后调用：把当前状态记为根快照 history[0]，清空历史
static void HistoryInit() {
    g.history.clear();
    HistoryState s;
    s.pcm = g.audio.pcm;
    s.frames = g.frames;
    s.comps = g.comps;
    s.compOffsets = g.compOffsets;
    s.label = L"原始音频";
    s.sampleRate = g.audio.sampleRate;
    s.channels = g.audio.channels;
    s.frameLen = g.frameLen;
    s.hop = g.hop;
    PcmFp128 root = PcmFpCompute(g.audio.pcm, (int)g.audio.channels);
    g.fpA = root.a; g.fpB = root.b;
    g.rootFpA = root.a; g.rootFpB = root.b;
    s.fpA = root.a; s.fpB = root.b;
    g.history.push_back(s);
    g.histIdx = 0;
    PcmFpSyncModified();
    UpdateWindowTitle();
}

// 在一次编辑完成后调用：记录新状态（同时丢弃原来的“重做”分支）
static void HistoryPush(const wchar_t* label) {
    if (g.history.empty()) { HistoryInit(); return; }
    if (g.histIdx + 1 < (int)g.history.size()) g.history.resize((size_t)g.histIdx + 1);
    HistoryState s;
    s.pcm = g.audio.pcm;
    s.frames = g.frames;
    s.comps = g.comps;
    s.compOffsets = g.compOffsets;
    s.label = label ? label : L"";
    s.fpA = g.fpA; s.fpB = g.fpB;
    s.sampleRate = g.audio.sampleRate;
    s.channels = g.audio.channels;
    s.frameLen = g.frameLen;
    s.hop = g.hop;
    g.history.push_back(s);
    g.histIdx = (int)g.history.size() - 1;
    // 内存控制：从 history[1]（最老的非根快照）开始丢，但绝不丢当前状态，也绝不丢根快照
    size_t total = 0;
    for (size_t i = 0; i < g.history.size(); i++) total += HistoryStateBytes(g.history[i]);
    while ((total > HIST_BUDGET || (int)g.history.size() > HIST_MAX) && g.history.size() > 2 && g.histIdx > 1) {
        total -= HistoryStateBytes(g.history[1]);
        g.history.erase(g.history.begin() + 1);
        g.histIdx--;
    }
    PcmFpSyncModified();
    UpdateWindowTitle();
}

// 把 history[idx] 恢复成当前状态（PCM、逐帧分析结果、分量表、播放器全部换掉）
static void HistoryRestore(int idx) {
    if (idx < 0 || idx >= (int)g.history.size()) return;
    HaltPlayback();
    BoxEndEdit(g.freqBox); BoxEndEdit(g.dbBox); BoxEndEdit(g.loudBox);
    const HistoryState& s = g.history[(size_t)idx];
    g.audio.pcm = s.pcm;
    g.audio.sampleRate = s.sampleRate;
    g.audio.channels = s.channels;
    g.sr = (int)s.sampleRate;
    g.frameLen = s.frameLen;
    g.hop = s.hop;
    g.frames = s.frames;
    g.comps = s.comps;
    g.compOffsets = s.compOffsets;
    g.nFrames = (int)g.frames.size();
    g.framesReady = g.nFrames;
    if (g.nFrames > 0) {
        g.playerOK = OpenPlayer();
    } else {
        g.playerOK = false;
        g.curTime = 0.0;
    }
    g.histIdx = idx;
    g.selComp = -1; g.selCompFrame = -1; g.selA = g.selB = -1;
    if (g.nFrames > 0) {
        int fi = CurrentFrameIndex();
        if (fi < 0) fi = 0;
        if (fi > g.nFrames - 1) g.curTime = TimeOfFrameD((double)(g.nFrames - 1));
        if (g.curTime < 0.0) g.curTime = 0.0;
    }
    ClampScroll(); ClampVScroll(); UpdateScrollBars();
    g.fpA = s.fpA; g.fpB = s.fpB;
    PcmFpSyncModified();
    UpdateWindowTitle();
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 进入 / 退出编辑模式：退出时提交所有输入框并清掉所有选择
static void ToggleEditMode() {
    if ((int)g.loadStage < 2 || g.audio.channels <= 0) return;   // 空音频（0 帧）也允许进入编辑模式，从零制作音频
    CommitAllEdits();
    g.editMode = !g.editMode;
    if (g.rcBtnComp.right > g.rcBtnComp.left) memset(&g.rcBtnComp, 0, sizeof(g.rcBtnComp));
    if (g.rcBtnFmt.right > g.rcBtnFmt.left) memset(&g.rcBtnFmt, 0, sizeof(g.rcBtnFmt));
    if (g.editMode) {
        g.selComp = -1; g.selCompFrame = -1;
        g.selA = g.selB = -1;
    }
    if (g.hwnd) { SyncClientSize(g.hwnd); InvalidateRect(g.hwnd, nullptr, FALSE); }
}

// ---- v8：另存（把当前窗口内的音频导出成 WAV；永远不修改原音频和插入过的音频文件） ----
// v8：判断两个路径是否指向同一个文件。
// 首选文件系统层面的比较（卷序列号 + 文件索引）：短文件名（ADMINI~1）/ 长文件名 / 大小写 / 斜杠差异都认得；
// 打不开文件（比如目标还不存在）时退回“规范化后的长路径 + 大小写不敏感”比较。
static bool SamePathName(const std::wstring& a, const std::wstring& b) {
    HANDLE ha = CreateFileW(a.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    HANDLE hb = CreateFileW(b.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (ha != INVALID_HANDLE_VALUE && hb != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION ia, ib;
        bool same = false;
        if (GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib))
            same = (ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
                    ia.nFileIndexHigh == ib.nFileIndexHigh && ia.nFileIndexLow == ib.nFileIndexLow);
        CloseHandle(ha);
        CloseHandle(hb);
        return same;
    }
    if (ha != INVALID_HANDLE_VALUE) CloseHandle(ha);
    if (hb != INVALID_HANDLE_VALUE) CloseHandle(hb);
    wchar_t la[1024], lb[1024], fa[1024], fb[1024];
    DWORD nla = GetLongPathNameW(a.c_str(), la, 1024);
    DWORD nlb = GetLongPathNameW(b.c_str(), lb, 1024);
    const wchar_t* pa = (nla > 0 && nla < 1024) ? la : a.c_str();
    const wchar_t* pb = (nlb > 0 && nlb < 1024) ? lb : b.c_str();
    DWORD na = GetFullPathNameW(pa, 1024, fa, nullptr);
    DWORD nb = GetFullPathNameW(pb, 1024, fb, nullptr);
    if (na == 0 || na >= 1024 || nb == 0 || nb >= 1024) return _wcsicmp(a.c_str(), b.c_str()) == 0;
    return _wcsicmp(fa, fb) == 0;
}

// 写 16 位 PCM WAV（标准 44 字节 RIFF 头 + 交错 PCM 数据）
static bool WriteWavFile(const std::wstring& path, const AudioData& a, std::wstring& err) {
    if (a.sampleRate == 0 || a.channels == 0) { err = L"没有可保存的音频数据。"; return false; }
    if ((unsigned long long)a.pcm.size() * 2ULL > 0xFFFFFFD0ULL) { err = L"音频太长，超出了 WAV 文件 4GB 的上限。"; return false; }
    const DWORD sr = a.sampleRate, ch = a.channels;
    const DWORD dataBytes = (DWORD)(a.pcm.size() * 2);
    const DWORD riffSize = 36 + dataBytes;
    unsigned char h[44];
    memcpy(h + 0, "RIFF", 4);
    memcpy(h + 4, &riffSize, 4);
    memcpy(h + 8, "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    DWORD v32 = 16;                     memcpy(h + 16, &v32, 4);
    WORD  v16 = 1; /* PCM */            memcpy(h + 20, &v16, 2);
    v16 = (WORD)ch;                     memcpy(h + 22, &v16, 2);
    memcpy(h + 24, &sr, 4);
    v32 = sr * ch * 2;                  memcpy(h + 28, &v32, 4);
    v16 = (WORD)(ch * 2);               memcpy(h + 32, &v16, 2);
    v16 = 16;                           memcpy(h + 34, &v16, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &dataBytes, 4);

    HANDLE fh = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (fh == INVALID_HANDLE_VALUE) { err = L"无法创建文件（路径不可写或文件被占用）。"; return false; }
    DWORD wr = 0;
    BOOL ok = WriteFile(fh, h, 44, &wr, nullptr);
    if (ok && wr == 44 && dataBytes > 0) {
        const BYTE* p = (const BYTE*)a.pcm.data();
        DWORD left = dataBytes;
        while (left > 0 && ok) {
            DWORD chunk = left > (16u << 20) ? (16u << 20) : left;
            ok = WriteFile(fh, p, chunk, &wr, nullptr) && wr == chunk;
            p += chunk; left -= chunk;
        }
    }
    CloseHandle(fh);
    if (!ok) { err = L"写入文件时出错（磁盘已满或介质被移除）。"; DeleteFileW(path.c_str()); return false; }
    return true;
}

// ---- 保存格式：WAV / MP3（Media Foundation MP3 Encoder MFT）/ M4A（AAC，SinkWriter） ----
enum SaveFmt { SF_NONE = 0, SF_WAV, SF_MP3, SF_M4A };

static std::wstring ExtLowerOfPath(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return L"";
    std::wstring e = path.substr(dot);
    for (size_t i = 0; i < e.size(); i++) if (e[i] >= L'A' && e[i] <= L'Z') e[i] = (wchar_t)(e[i] - L'A' + L'a');
    return e;
}
static SaveFmt SaveFmtOfPath(const std::wstring& path) {
    std::wstring e = ExtLowerOfPath(path);
    if (e == L".wav") return SF_WAV;
    if (e == L".mp3") return SF_MP3;
    if (e == L".m4a") return SF_M4A;
    return SF_NONE;
}
static const wchar_t* SaveExtOfFmt(SaveFmt f) {
    if (f == SF_WAV) return L".wav";
    if (f == SF_MP3) return L".mp3";
    if (f == SF_M4A) return L".m4a";
    return L"";
}

#ifndef MF_E_TRANSFORM_NEED_MORE_INPUT
#define MF_E_TRANSFORM_NEED_MORE_INPUT ((HRESULT)0xC00D6D72L)
#endif
#ifndef MF_E_NOTACCEPTING
#define MF_E_NOTACCEPTING ((HRESULT)0xC00D36B5L)
#endif
static const GUID kCLSID_Mp3EncoderMft = { 0x11103421, 0x354c, 0x4cca, { 0xa7, 0xa3, 0x1a, 0xff, 0x9a, 0x5b, 0x67, 0x01 } };

static bool IsAacRate(UINT32 sr) {
    return sr == 8000 || sr == 11025 || sr == 12000 || sr == 16000 || sr == 22050 ||
           sr == 24000 || sr == 32000 || sr == 44100 || sr == 48000;
}

// 转成目标声道（1/2）与目标采样率的 16 位 PCM（声道多了取前两路，单声道复制到双声道；采样率用线性插值）
static void BuildEncoderPcm(const AudioData& a, UINT32 targetSr, UINT32 targetCh, std::vector<int16_t>& out) {
    out.clear();
    if (a.channels == 0 || a.pcm.empty() || targetCh == 0) return;
    size_t srcFrames = a.pcm.size() / a.channels;
    if (srcFrames == 0) return;
    std::vector<int16_t> src(srcFrames * targetCh);
    for (size_t i = 0; i < srcFrames; i++) {
        if (targetCh == 1) {
            src[i] = a.pcm[i * a.channels];
        } else if (a.channels == 1) {
            int16_t v = a.pcm[i];
            src[i * 2] = v; src[i * 2 + 1] = v;
        } else {
            src[i * 2] = a.pcm[i * a.channels];
            src[i * 2 + 1] = a.pcm[i * a.channels + 1];
        }
    }
    if (targetSr == a.sampleRate) { out.swap(src); return; }
    double ratio = (double)a.sampleRate / (double)targetSr;
    size_t outFrames = (size_t)((double)srcFrames / ratio + 0.5);
    if (outFrames < 1) outFrames = 1;
    out.resize(outFrames * targetCh);
    for (size_t i = 0; i < outFrames; i++) {
        double pos = (double)i * ratio;
        size_t i0 = (size_t)pos;
        if (i0 >= srcFrames) i0 = srcFrames - 1;
        size_t i1 = (i0 + 1 < srcFrames) ? i0 + 1 : i0;
        double fr = pos - (double)i0;
        for (UINT32 c = 0; c < targetCh; c++) {
            double v = (double)src[i0 * targetCh + c] * (1.0 - fr) + (double)src[i1 * targetCh + c] * fr;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            out[i * targetCh + c] = (int16_t)(v + (v >= 0 ? 0.5 : -0.5));
        }
    }
}

static bool WriteFileAllBytes(HANDLE fh, const void* data, DWORD n) {
    const BYTE* p = (const BYTE*)data;
    while (n > 0) {
        DWORD wr = 0;
        if (!WriteFile(fh, p, n, &wr, nullptr) || wr == 0) return false;
        p += wr; n -= wr;
    }
    return true;
}

// MP3：Windows 的 “MP3 Encoder ACM Wrapper MFT”（输出固定双声道 32k/44.1k/48k，选 192 kbps）
static bool EncodeMp3File(const std::wstring& path, const AudioData& a, std::wstring& err) {
    UINT32 sr = (a.sampleRate == 32000 || a.sampleRate == 44100 || a.sampleRate == 48000) ? a.sampleRate : 44100;
    std::vector<int16_t> pcm;
    BuildEncoderPcm(a, sr, 2, pcm);
    int totalFrames = (int)(pcm.size() / 2);
    if (totalFrames <= 0) { err = L"没有可保存的音频数据。"; return false; }
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    (void)hr;
    IMFTransform* mft = nullptr;
    hr = CoCreateInstance(kCLSID_Mp3EncoderMft, nullptr, CLSCTX_INPROC_SERVER, IID_IMFTransform, (void**)&mft);
    if (FAILED(hr) || !mft) { err = L"系统没有可用的 MP3 编码器。"; return false; }
    IMFMediaType* outType = nullptr;
    // 优先 192 kbps（bytes/s = 24000），没有就 128 kbps，再没有就任选匹配采样率/声道数的
    const UINT32 prefBytes[3] = { 24000, 16000, 0 };
    for (int pi = 0; pi < 3 && !outType; pi++) {
        for (DWORD i = 0; i < 200; i++) {
            IMFMediaType* t = nullptr;
            if (FAILED(mft->GetOutputAvailableType(0, i, &t)) || !t) break;
            UINT32 s2 = 0, ch2 = 0, br = 0;
            t->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &s2);
            t->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch2);
            t->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &br);
            bool ok = (s2 == sr && ch2 == 2 && (prefBytes[pi] == 0 || br == prefBytes[pi]));
            if (ok) { outType = t; break; }
            t->Release();
        }
    }
    if (!outType) { mft->Release(); err = L"MP3 编码器不支持当前采样率。"; return false; }
    hr = mft->SetOutputType(0, outType, 0);
    outType->Release();
    if (FAILED(hr)) { mft->Release(); err = L"无法设置 MP3 输出格式。"; return false; }
    IMFMediaType* inType = nullptr;
    for (DWORD i = 0; i < 16; i++) {
        IMFMediaType* t = nullptr;
        if (FAILED(mft->GetInputAvailableType(0, i, &t)) || !t) break;
        GUID sub; memset(&sub, 0, sizeof(sub));
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        if (IsEqualGUID(sub, MFAudioFormat_PCM)) { inType = t; break; }
        t->Release();
    }
    if (!inType) { mft->Release(); err = L"MP3 编码器不接受 PCM 输入。"; return false; }
    hr = mft->SetInputType(0, inType, 0);
    inType->Release();
    if (FAILED(hr)) { mft->Release(); err = L"无法设置 MP3 输入格式。"; return false; }
    MFT_OUTPUT_STREAM_INFO oi; memset(&oi, 0, sizeof(oi));
    mft->GetOutputStreamInfo(0, &oi);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    HANDLE fh = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (fh == INVALID_HANDLE_VALUE) { mft->Release(); err = L"无法创建 MP3 文件（路径不可写或文件被占用）。"; return false; }
    bool writeOk = true;
    auto pump = [&]() -> bool {
        for (int guard = 0; guard < 100000; guard++) {
            IMFMediaBuffer* ob = nullptr;
            MFCreateMemoryBuffer(oi.cbSize ? oi.cbSize : 65536, &ob);
            IMFSample* os = nullptr;
            MFCreateSample(&os);
            if (ob) os->AddBuffer(ob);
            MFT_OUTPUT_DATA_BUFFER od; memset(&od, 0, sizeof(od));
            od.dwStreamID = 0; od.pSample = os;
            DWORD status = 0;
            hr = mft->ProcessOutput(0, 1, &od, &status);
            if (hr == S_OK) {
                IMFSample* got = od.pSample;
                if (got) {
                    IMFMediaBuffer* cb = nullptr;
                    if (SUCCEEDED(got->ConvertToContiguousBuffer(&cb)) && cb) {
                        BYTE* p = nullptr; DWORD len = 0;
                        cb->GetCurrentLength(&len);
                        if (len && SUCCEEDED(cb->Lock(&p, nullptr, nullptr))) {
                            if (!WriteFileAllBytes(fh, p, len)) writeOk = false;
                            cb->Unlock();
                        }
                        cb->Release();
                    }
                }
                if (got && got != os) got->Release();
                if (od.pEvents) od.pEvents->Release();
                if (os) os->Release();      // got == os 时只释放一次
                if (ob) ob->Release();
                continue;
            }
            if (od.pSample && od.pSample != os) od.pSample->Release();
            if (od.pEvents) od.pEvents->Release();
            if (os) os->Release();
            if (ob) ob->Release();
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
            return false;
        }
        return false;
    };
    const int chunkFrames = 4096;
    bool encodeOk = true;
    for (int pos = 0; pos < totalFrames && encodeOk; pos += chunkFrames) {
        int n = totalFrames - pos; if (n > chunkFrames) n = chunkFrames;
        DWORD bytes = (DWORD)(n * 2 * 2);
        IMFMediaBuffer* buf = nullptr;
        MFCreateMemoryBuffer(bytes, &buf);
        BYTE* p = nullptr;
        buf->Lock(&p, nullptr, nullptr);
        memcpy(p, &pcm[(size_t)pos * 2], bytes);
        buf->Unlock();
        buf->SetCurrentLength(bytes);
        IMFSample* smp = nullptr;
        MFCreateSample(&smp);
        smp->AddBuffer(buf); buf->Release();
        smp->SetSampleTime((LONGLONG)pos * 10000000LL / (LONGLONG)sr);
        smp->SetSampleDuration((LONGLONG)n * 10000000LL / (LONGLONG)sr);
        for (int retry = 0; retry < 50; retry++) {
            hr = mft->ProcessInput(0, smp, 0);
            if (hr == MF_E_NOTACCEPTING) { if (!pump()) { encodeOk = false; break; } continue; }
            if (FAILED(hr)) encodeOk = false;
            break;
        }
        smp->Release();
    }
    if (encodeOk) {
        mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        if (!pump()) encodeOk = false;
    }
    CloseHandle(fh);
    mft->Release();
    if (!encodeOk || !writeOk) { err = L"MP3 编码失败。"; DeleteFileW(path.c_str()); return false; }
    WIN32_FILE_ATTRIBUTE_DATA fad; memset(&fad, 0, sizeof(fad));
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) && fad.nFileSizeLow == 0 && fad.nFileSizeHigh == 0) {
        err = L"MP3 编码结果为空。"; DeleteFileW(path.c_str()); return false;
    }
    return true;
}

typedef HRESULT (WINAPI *PFnMFCreateSinkWriterFromURL)(LPCWSTR, IMFByteStream*, IMFAttributes*, IMFSinkWriter**);

// M4A（AAC in MP4）：Media Foundation SinkWriter
static bool EncodeM4aFile(const std::wstring& path, const AudioData& a, std::wstring& err) {
    UINT32 ch = a.channels >= 2 ? 2 : 1;
    UINT32 sr = IsAacRate(a.sampleRate) ? a.sampleRate : 44100;
    std::vector<int16_t> pcm;
    BuildEncoderPcm(a, sr, ch, pcm);
    int totalFrames = (int)(pcm.size() / ch);
    if (totalFrames <= 0) { err = L"没有可保存的音频数据。"; return false; }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct MfGuard { bool ok; MfGuard() { ok = SUCCEEDED(MFStartup(MF_VERSION)); } ~MfGuard() { if (ok) MFShutdown(); } } mfGuard;
    if (!mfGuard.ok) { err = L"无法初始化 Media Foundation。"; return false; }
    LoadLibraryW(L"mfplat.dll");
    LoadLibraryW(L"mfreadwrite.dll");
    HMODULE mfrw = GetModuleHandleW(L"mfreadwrite.dll");
    PFnMFCreateSinkWriterFromURL createSink = mfrw ? (PFnMFCreateSinkWriterFromURL)GetProcAddress(mfrw, "MFCreateSinkWriterFromURL") : nullptr;
    if (!createSink) { err = L"系统缺少 Media Foundation 写入组件。"; return false; }
    IMFSinkWriter* writer = nullptr;
    HRESULT hr = createSink(path.c_str(), nullptr, nullptr, &writer);
    if (FAILED(hr) || !writer) { err = L"无法创建 M4A 文件。"; return false; }
    IMFMediaType* outType = nullptr;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    outType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    outType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sr);
    outType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
    const UINT32 brs[5] = { ch == 2 ? 24000u : 16000u, 16000u, 32000u, 20000u, 12000u };
    DWORD streamIdx = 0;
    bool added = false;
    for (int k = 0; k < 5 && !added; k++) {
        outType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, brs[k]);
        hr = writer->AddStream(outType, &streamIdx);
        if (SUCCEEDED(hr)) added = true;
    }
    outType->Release();
    if (!added) { writer->Release(); err = L"AAC 编码器不接受当前参数。"; return false; }
    IMFMediaType* inType = nullptr;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    inType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    inType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    inType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sr);
    inType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
    inType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, ch * 2);
    inType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sr * ch * 2);
    hr = writer->SetInputMediaType(streamIdx, inType, nullptr);
    inType->Release();
    if (FAILED(hr)) { writer->Release(); err = L"无法设置 AAC 输入格式。"; return false; }
    hr = writer->BeginWriting();
    if (FAILED(hr)) { writer->Release(); err = L"无法开始写入 M4A。"; return false; }
    const int chunkFrames = 4096;
    bool ok = true;
    for (int pos = 0; pos < totalFrames && ok; pos += chunkFrames) {
        int n = totalFrames - pos; if (n > chunkFrames) n = chunkFrames;
        DWORD bytes = (DWORD)(n * ch * 2);
        IMFMediaBuffer* buf = nullptr;
        MFCreateMemoryBuffer(bytes, &buf);
        BYTE* p = nullptr;
        buf->Lock(&p, nullptr, nullptr);
        memcpy(p, &pcm[(size_t)pos * ch], bytes);
        buf->Unlock();
        buf->SetCurrentLength(bytes);
        IMFSample* smp = nullptr;
        MFCreateSample(&smp);
        smp->AddBuffer(buf); buf->Release();
        smp->SetSampleTime((LONGLONG)pos * 10000000LL / (LONGLONG)sr);
        smp->SetSampleDuration((LONGLONG)n * 10000000LL / (LONGLONG)sr);
        hr = writer->WriteSample(streamIdx, smp);
        smp->Release();
        if (FAILED(hr)) ok = false;
    }
    if (ok) hr = writer->Finalize();
    if (FAILED(hr)) ok = false;
    writer->Release();
    if (!ok) { err = L"M4A 编码失败。"; DeleteFileW(path.c_str()); return false; }
    return true;
}

// 先编码到同目录临时文件（保留扩展名，方便 MF 识别容器），成功后原子替换目标文件
static bool SaveAudioToPath(const std::wstring& path, SaveFmt fmt, std::wstring& err) {
    if (fmt == SF_NONE) { err = L"不支持的保存格式。"; return false; }
    std::wstring ext = SaveExtOfFmt(fmt);
    std::wstring dir, name;
    size_t k = path.find_last_of(L"\\/");
    if (k != std::wstring::npos) { dir = path.substr(0, k + 1); name = path.substr(k + 1); }
    else name = path;
    size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) name = name.substr(0, dot);
    wchar_t tmpName[64];
    swprintf(tmpName, 64, L".%ls.aasave_%lu_%lu", name.c_str(), (unsigned long)GetCurrentProcessId(), (unsigned long)GetTickCount());
    std::wstring tmp = dir + tmpName + ext;
    bool ok = false;
    if (fmt == SF_WAV) ok = WriteWavFile(tmp, g.audio, err);
    else if (fmt == SF_MP3) ok = EncodeMp3File(tmp, g.audio, err);
    else if (fmt == SF_M4A) ok = EncodeM4aFile(tmp, g.audio, err);
    if (!ok) { DeleteFileW(tmp.c_str()); return false; }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err = L"无法写入目标文件（可能被其他程序占用）。";
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

// v8：另存为（弹出保存框，可保存 WAV / MP3 / M4A；不改动当前打开的文件和“已修改”状态；不弹成功提示）
static bool DoSaveAs() {
    if ((int)g.loadStage < 2 || g.nFrames <= 0 || g.audio.channels == 0) return false;
    CommitAllEdits();
    std::wstring dir;
    {
        size_t k = g.filePath.find_last_of(L"\\/");
        if (k != std::wstring::npos) dir = g.filePath.substr(0, k);
    }
    std::wstring base = g.fileName;
    {
        size_t k = base.find_last_of(L'.');
        if (k != std::wstring::npos && k > 0) base = base.substr(0, k);
    }
    SaveFmt curFmt = SaveFmtOfPath(g.filePath);
    if (curFmt == SF_NONE) curFmt = SF_WAV;
    std::wstring defName = base + L"_edited" + SaveExtOfFmt(curFmt);
    wchar_t buf[1024];
    wcsncpy(buf, defName.c_str(), 1020);
    buf[1023] = 0;

    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g.hwnd;
    ofn.lpstrFilter = L"WAV 音频 (*.wav)\0*.wav\0MP3 音频 (*.mp3)\0*.mp3\0M4A (AAC) 音频 (*.m4a)\0*.m4a\0";
    ofn.nFilterIndex = (curFmt == SF_MP3) ? 2 : (curFmt == SF_M4A ? 3 : 1);
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 1024;
    ofn.lpstrDefExt = nullptr;
    ofn.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
    ofn.lpstrTitle = L"另存为（WAV / MP3 / M4A）";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetSaveFileNameW(&ofn)) return false;

    std::wstring path = buf;
    SaveFmt fmt = SaveFmtOfPath(path);
    if (fmt == SF_NONE) {
        SaveFmt chosen = (ofn.nFilterIndex == 2) ? SF_MP3 : (ofn.nFilterIndex == 3 ? SF_M4A : SF_WAV);
        path += SaveExtOfFmt(chosen);
        fmt = chosen;
    }
    for (size_t i = 0; i < g.importedPaths.size(); i++) {
        if (SamePathName(path, g.importedPaths[i])) {
            MessageBoxW(g.hwnd, L"不能覆盖之前插入过的音频文件。\n\n请换一个文件名，或保存到别的文件夹。", L"另存为", MB_ICONWARNING);
            return false;
        }
    }
    std::wstring err;
    if (!SaveAudioToPath(path, fmt, err)) {
        MessageBoxW(g.hwnd, (L"保存失败：" + err).c_str(), L"另存为", MB_ICONERROR);
        return false;
    }
    // 空音频从零制作后第一次保存：把这个文件当作当前项目（之后 Ctrl+S 直接写回它，标题显示保存后的文件名）
    if (g.filePath.empty()) {
        g.filePath = path;
        size_t k2 = path.find_last_of(L"\\/");
        g.fileName = (k2 == std::wstring::npos) ? path : path.substr(k2 + 1);
        g.rootFpA = g.fpA; g.rootFpB = g.fpB;
        PcmFpSyncModified();
        UpdateWindowTitle();
        if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
    }
    return true;
}

// 保存当前打开的文件；若当前文件为空则弹出另存为框（并沿用另存结果）。不弹“保存成功”提示
static bool DoSave() {
    if ((int)g.loadStage < 2 || g.nFrames <= 0 || g.audio.channels == 0) return false;
    CommitAllEdits();
    if (g.filePath.empty()) return DoSaveAs();
    SaveFmt fmt = SaveFmtOfPath(g.filePath);
    if (fmt == SF_NONE) {
        MessageBoxW(g.hwnd, L"当前打开的文件格式不支持直接写回（仅支持 WAV / MP3 / M4A）。\n\n请用“另存为…”选择 WAV / MP3 / M4A。", L"保存", MB_ICONWARNING);
        return false;
    }
    std::wstring err;
    if (!SaveAudioToPath(g.filePath, fmt, err)) {
        MessageBoxW(g.hwnd, (L"保存失败：" + err).c_str(), L"保存", MB_ICONERROR);
        return false;
    }
    // 文件已与当前音频一致：把当前指纹记为新的根指纹，去掉 *
    g.rootFpA = g.fpA; g.rootFpB = g.fpB;
    PcmFpSyncModified();
    UpdateWindowTitle();
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
    return true;
}

// ---- v9：打开另一个音频文件（Ctrl+O）----
// 后台加载线程（定义在文件末尾）；参数里带一个“代号”，换文件后晚到的旧线程完成消息会被忽略
static DWORD WINAPI LoadThreadProc(LPVOID param);
struct LoadParams {
    std::wstring path;
    LONG gen;
};
static volatile LONG g_loadGen = 0;
static void InitEmptyAudioState();

// 停掉当前播放 / 旧加载线程，清空当前音频（含历史、剪贴板、* 标识），再起线程加载新文件
static void StartLoadNewFile(const std::wstring& path) {
    HaltPlayback();
    g.player.Close();
    g.playerOK = false;
    if (g.loader) {                       // 上一个加载线程（若有）先让它收工
        g_abortLoad = 1;
        WaitForSingleObject(g.loader, 8000);
        CloseHandle(g.loader);
        g.loader = nullptr;
    }
    CancelAllEdits();
    g.editMode = false;
    g.selComp = -1; g.selCompFrame = -1; g.selA = g.selB = -1;
    g.dragging = false; g.dragMode = 0; g.dragEdit = 0; g.swallowChar = 0;
    g.history.clear(); g.histIdx = 0; g.modified = false;
    g.clip = FrameClip();
    g.importedPaths.clear();
    g.audio = AudioData();
    g.frames.clear(); g.comps.clear(); g.compOffsets.clear();
    g.nFrames = 0; g.sr = 44000; g.frameLen = 1024; g.hop = 44;
    g.framesReady = 0; g.loadStage = 0; g.loadPermille = 0; g.loadOk = false; g.loadErr.clear();
    g.curTime = 0.0; g.vScroll = 0; g.zoom = 1.0; g.scrollFrame = 0.0;
    g.autoFollow = false; g.userZoomed = false;      // 自动跟随默认关
    g.filePath = path;
    g.fileName = BaseName(path);
    UpdateWindowTitle();
    g_abortLoad = 0;
    LONG gen = g_loadGen + 1;
    g_loadGen = gen;
    LoadParams* lp = new LoadParams();
    lp->path = path; lp->gen = gen;
    g.loader = CreateThread(nullptr, 0, LoadThreadProc, lp, 0, nullptr);
    if (!g.loader) {
        delete lp;
        std::wstring err;
        bool ok = DecodeAudio(path.c_str(), g.audio, err, &g.loadPermille);
        if (ok) { AnalyzeAudio(); ok = (int)g.framesReady >= g.nFrames; }
        g.loadStage = ok ? 2 : 3;
        g.loadPermille = ok ? 1000 : (int)g.loadPermille;
        g.loadOk = ok;
        if (ok) { g.playerOK = OpenPlayer(); FitView(); UpdateScrollBars(); HistoryInit(); }
        else if (g.hwnd) {
            MessageBoxW(g.hwnd, err.c_str(), L"音频分析器", MB_ICONERROR);
            InitEmptyAudioState(); FitView(); UpdateScrollBars();
        }
    }
    if (g.hwnd) {
        UpdateScrollBars();
        InvalidateRect(g.hwnd, nullptr, FALSE);
    }
}

// Ctrl+O：打开新文件；当前音频已编辑（modified）时先问要不要另存
static void DoOpenNewFile() {
    if (!g.hwnd) return;
    CommitAllEdits();
    if (g.modified) {
        int r = MessageBoxW(g.hwnd,
            L"当前音频已经被编辑过，还没有保存。\n\n打开新文件之前要先保存吗？\n\n"
            L"“是”：先保存当前文件（无法直接写回时会提示另存为 WAV/MP3/M4A），保存好了再打开新文件\n"
            L"“否”：不保存，直接打开新文件\n"
            L"“取消”：什么都不做",
            L"打开新音频", MB_YESNOCANCEL | MB_ICONQUESTION);
        if (r == IDCANCEL) return;
        if (r == IDYES) { if (!DoSave()) return; }
    }
    wchar_t buf[1024];
    buf[0] = 0;
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g.hwnd;
    ofn.lpstrFilter = L"音频文件 (*.mp3;*.wav;*.m4a;*.wma;*.aac;*.flac;*.ogg)\0*.mp3;*.wav;*.m4a;*.wma;*.aac;*.flac;*.ogg\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 1024;
    ofn.lpstrTitle = L"打开音频文件";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&ofn)) return;
    StartLoadNewFile(buf);
}

static FrameInfo SilentFrame() {
    FrameInfo f;
    memset(&f, 0, sizeof(f));
    f.rms = 0.0f; f.db = -120.0f; f.peakDb = -120.0f;
    f.domFreq = 0.0f; f.domDb = -120.0f; f.avgFreq = 0.0f; f.onset = 0;
    return f;
}

// 用编辑后的分量列表重新合成第 fi 帧的 PCM（10 ms 加法合成：Σ 10^(dB/20)·sin(2πf·j/sr)），
// 并按新 PCM 更新这一帧的 RMS / dB / 峰值 / 主导频率 / 加权近似频率。
static void ResynthSlot(int fi) {
    if (fi < 0 || fi >= g.nFrames) return;
    const int ch = (int)g.audio.channels, hop = g.hop, sr = g.sr;
    size_t base = (size_t)fi * hop * ch;
    if (base + (size_t)hop * ch > g.audio.pcm.size()) return;
    const int a = g.compOffsets[fi], b = g.compOffsets[fi + 1];
    std::vector<double> buf(hop, 0.0);
    for (int k = a; k < b; k++) {
        const Comp& c = g.comps[k];
        double A = pow(10.0, (double)c.db / 20.0);
        double w = 2.0 * PI_D * (double)c.freq / (double)sr;
        for (int j = 0; j < hop; j++) buf[j] += A * sin(w * (double)j);
    }
    double sumSq = 0, peak = 0;
    long long fpLo = (long long)base, fpHi = (long long)(base + (size_t)hop * ch - 1);
    PcmFp128 fpOld = PcmRangeTerms(g.audio.pcm, fpLo, fpHi);   // v16：改动前该帧样本 + 边界样本对的指纹
    for (int j = 0; j < hop; j++) {
        double v = buf[j];
        if (v > 1.0) v = 1.0;
        if (v < -1.0) v = -1.0;
        sumSq += v * v;
        double av = fabs(v);
        if (av > peak) peak = av;
        int16_t s = (int16_t)floor(v * 32767.0 + 0.5);
        for (int c = 0; c < ch; c++) g.audio.pcm[base + (size_t)j * ch + c] = s;
    }
    PcmFpSub(fpOld);
    PcmFpAdd(PcmRangeTerms(g.audio.pcm, fpLo, fpHi));
    PcmFpSyncModified();
    double rms = sqrt(sumSq / hop);
    FrameInfo& f = g.frames[fi];
    f.rms = (float)rms;
    f.db = (float)(rms > 1e-6 ? 20.0 * log10(rms) : -120.0);
    f.peakDb = (float)(peak > 1e-6 ? 20.0 * log10(peak) : -120.0);
    // 主导频率：强度最高者；差 ≤ 0.01 dB 视为相同，取频率较大者
    int best = -1;
    for (int k = a; k < b; k++) {
        if (best < 0) { best = k; continue; }
        double dbk = (double)g.comps[k].db, dbb = (double)g.comps[best].db;
        if (dbk > dbb + 0.01) best = k;
        else if (fabs(dbk - dbb) <= 0.01 && g.comps[k].freq > g.comps[best].freq) best = k;
    }
    if (best >= 0) { f.domFreq = g.comps[best].freq; f.domDb = g.comps[best].db; }
    else { f.domFreq = 0.0f; f.domDb = -120.0f; }
    // 加权近似频率：Σ(频率 × 强度) / Σ强度，强度 = 线性幅度 10^(dB/20)
    {
        double wSum = 0.0, wfSum = 0.0;
        for (int k = a; k < b; k++) {
            double amp = pow(10.0, (double)g.comps[k].db / 20.0);
            wSum += amp;
            wfSum += amp * (double)g.comps[k].freq;
        }
        f.avgFreq = (wSum > 0.0) ? (float)(wfSum / wSum) : 0.0f;
    }
    f.onset = 0;
}

// 修改第 fi 帧第 ci 个分量的频率 / 强度，按频率重排后重合成
static bool EditChangeComp(int fi, int ci, bool freqChanged, double newFreq, bool dbChanged, double newDb) {
    if (fi < 0 || fi >= g.nFrames) return false;
    int a = g.compOffsets[fi], b = g.compOffsets[fi + 1];
    if (ci < 0 || a + ci >= b) return false;
    HaltPlayback();
    Comp nc = g.comps[a + ci];
    if (freqChanged) { nc.freq = (float)newFreq; if (nc.freq == g.comps[a + ci].freq) freqChanged = false; }
    if (dbChanged)   { nc.db = (float)newDb;     if (nc.db == g.comps[a + ci].db) dbChanged = false; }
    if (!freqChanged && !dbChanged) return false;      // 数值没变：不产生一次“空的”撤销记录
    std::vector<Comp> list(g.comps.begin() + a, g.comps.begin() + b);
    list[ci] = nc;
    std::stable_sort(list.begin(), list.end(), [](const Comp& p, const Comp& q) { return p.freq < q.freq; });
    for (size_t k = 0; k < list.size(); k++) g.comps[a + k] = list[k];
    int newIdx = ci;
    for (size_t k = 0; k < list.size(); k++)
        if (list[k].freq == nc.freq && list[k].db == nc.db) { newIdx = (int)k; break; }
    g.selComp = newIdx; g.selCompFrame = fi;
    ResynthSlot(fi);
    HistoryPush(freqChanged && dbChanged ? L"修改分量" : (freqChanged ? L"修改频率" : L"修改强度"));
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
    return true;
}

static bool EditAddComp(int fi, double freq, double db) {
    if (fi < 0 || fi >= g.nFrames) return false;
    int a = g.compOffsets[fi], b = g.compOffsets[fi + 1];
    if (b - a >= MAX_COMPS) return false;
    HaltPlayback();
    Comp nc; nc.freq = (float)freq; nc.db = (float)db;
    std::vector<Comp> list(g.comps.begin() + a, g.comps.begin() + b);
    list.push_back(nc);
    std::stable_sort(list.begin(), list.end(), [](const Comp& p, const Comp& q) { return p.freq < q.freq; });
    int newIdx = 0;
    for (size_t k = 0; k < list.size(); k++)
        if (list[k].freq == nc.freq && list[k].db == nc.db) { newIdx = (int)k; break; }
    g.comps.erase(g.comps.begin() + a, g.comps.begin() + b);
    g.comps.insert(g.comps.begin() + a, list.begin(), list.end());
    for (int i = fi + 1; i <= g.nFrames; i++) g.compOffsets[i] += 1;
    g.selComp = newIdx; g.selCompFrame = fi;
    ResynthSlot(fi);
    HistoryPush(L"添加分量");
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
    return true;
}

static bool EditDeleteComp(int fi, int ci) {
    if (fi < 0 || fi >= g.nFrames) return false;
    int a = g.compOffsets[fi], b = g.compOffsets[fi + 1];
    if (ci < 0 || a + ci >= b) return false;
    HaltPlayback();
    g.comps.erase(g.comps.begin() + a + ci);
    for (int i = fi + 1; i <= g.nFrames; i++) g.compOffsets[i] -= 1;
    g.selComp = -1; g.selCompFrame = -1;
    ResynthSlot(fi);
    HistoryPush(L"删除分量");
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
    return true;
}

// ---- 帧级结构编辑 ----
static void RebuildAfterEdit(int selectFrame) {
    g.nFrames = (int)g.frames.size();
    if (g.nFrames < 1) g.nFrames = 1;                  // 结构编辑保证至少留 1 帧；这里只是兜底
    g.framesReady = g.nFrames;
    g.playerOK = OpenPlayer();
    if (g.nFrames <= 0) g.nFrames = 1;
    if (selectFrame < 0) selectFrame = 0;
    if (selectFrame > g.nFrames - 1) selectFrame = g.nFrames - 1;
    g.curTime = TimeOfFrameD((double)selectFrame);
    g.selComp = -1; g.selCompFrame = -1; g.selA = g.selB = -1;
    BoxEndEdit(g.freqBox); BoxEndEdit(g.dbBox);
    if (!g.userZoomed) { View v = ComputeLayout(g.curW, g.curH); g.zoom = FitZoom(v); g.scrollFrame = 0.0; }
    ClampScroll(); ClampVScroll(); UpdateScrollBars();
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 在“新帧起始下标 p”（0..nFrames，p=nFrames 表示追加到末尾）插入 cnt 帧（帧信息 + 分量 + 相对偏移 + 已备好的 PCM 切片）
static bool InsertFramesAt(int p, const std::vector<FrameInfo>& fr, const std::vector<Comp>& cp, const std::vector<int>& relOff,
                           const std::vector<int16_t>& pcmSlice) {
    int cnt = (int)fr.size();
    if (cnt <= 0) return false;
    if (p < 0) p = 0;
    if (p > g.nFrames) p = g.nFrames;
    const int ch = (int)g.audio.channels, hop = g.hop;
    if (ch <= 0) return false;
    if (pcmSlice.size() != (size_t)cnt * hop * ch) return false;
    if (g.nFrames + cnt > 2000000) return false;       // 上限保护
    if (g.compOffsets.size() < (size_t)g.nFrames + 1) g.compOffsets.assign((size_t)g.nFrames + 1, 0);
    int compsAt = g.compOffsets[p];
    int compsAdded = (int)cp.size();
    // 分量
    if (compsAdded > 0) g.comps.insert(g.comps.begin() + compsAt, cp.begin(), cp.end());
    // 帧
    g.frames.insert(g.frames.begin() + p, fr.begin(), fr.end());
    // 偏移
    {
        std::vector<int> no;
        no.reserve(g.compOffsets.size() + cnt);
        for (int i = 0; i <= p; i++) no.push_back(g.compOffsets[i]);
        for (int k = 1; k <= cnt; k++) no.push_back(compsAt + relOff[k]);
        for (size_t i = (size_t)p + 1; i < g.compOffsets.size(); i++) no.push_back(g.compOffsets[i] + compsAdded);
        g.compOffsets.swap(no);
    }
    // PCM（v16：增量更新内容指纹：减去旧插入点的边界样本对，加上新插入样本及其所有相邻对与长度项）
    {
        size_t ins = (size_t)p * hop * ch;
        size_t oldN = g.audio.pcm.size();
        size_t newN = oldN + pcmSlice.size();
        PcmFp128 oldAff;
        if (ins > 0 && ins < oldN) oldAff = PcmPairTerm(g.audio.pcm[ins - 1], g.audio.pcm[ins]);
        PcmFpSub(oldAff);
        PcmFpSub(PcmLenTerm(oldN, ch));
        g.audio.pcm.insert(g.audio.pcm.begin() + ins, pcmSlice.begin(), pcmSlice.end());
        PcmFpAdd(PcmRangeTerms(g.audio.pcm, (long long)ins, (long long)(ins + pcmSlice.size()) - 1));
        PcmFpAdd(PcmLenTerm(newN, ch));
        PcmFpSyncModified();
    }
    g.nFrames = (int)g.frames.size();
    return true;
}

static void DeleteFrames(int f, int l) {
    if (g.nFrames <= 0) return;
    if (f < 0) f = 0;
    if (l > g.nFrames - 1) l = g.nFrames - 1;
    if (f > l) return;
    int cnt = l - f + 1;
    g.nFrames -= cnt;
    if (g.nFrames < 1) { g.nFrames += cnt; return; }    // 至少保留 1 帧
    HaltPlayback();
    const int ch = (int)g.audio.channels, hop = g.hop;
    int c0 = g.compOffsets[f], c1 = g.compOffsets[l + 1];
    g.comps.erase(g.comps.begin() + c0, g.comps.begin() + c1);
    g.frames.erase(g.frames.begin() + f, g.frames.begin() + l + 1);
    g.compOffsets.erase(g.compOffsets.begin() + f + 1, g.compOffsets.begin() + l + 2);
    for (size_t i = (size_t)f + 1; i < g.compOffsets.size(); i++) g.compOffsets[i] -= (c1 - c0);
    {
        size_t ds = (size_t)f * hop * ch, de = (size_t)(l + 1) * hop * ch;   // 删除样本区间 [ds, de)
        size_t oldN = g.audio.pcm.size(), newN = oldN - (de - ds);
        PcmFpSub(PcmRangeTerms(g.audio.pcm, (long long)ds, (long long)de - 1));   // 被删样本 + 两侧边界对
        PcmFpSub(PcmLenTerm(oldN, ch));
        g.audio.pcm.erase(g.audio.pcm.begin() + ds, g.audio.pcm.begin() + de);
        PcmFp128 newAff;                                                          // 删除后新形成的边界对 (ds-1, ds)
        if (ds > 0 && ds < newN) newAff = PcmPairTerm(g.audio.pcm[ds - 1], g.audio.pcm[ds]);
        PcmFpAdd(newAff);
        PcmFpAdd(PcmLenTerm(newN, ch));
        PcmFpSyncModified();
    }
    RebuildAfterEdit(f);
    HistoryPush(L"删除帧");
}

static void CopyFrames(int f, int l) {
    if (g.nFrames <= 0) return;
    if (f < 0) f = 0;
    if (l > g.nFrames - 1) l = g.nFrames - 1;
    if (f > l) return;
    int cnt = l - f + 1;
    const int ch = (int)g.audio.channels, hop = g.hop;
    FrameClip& c = g.clip;
    c.nFrames = cnt;
    c.frames.assign(g.frames.begin() + f, g.frames.begin() + l + 1);
    int o0 = g.compOffsets[f], o1 = g.compOffsets[l + 1];
    c.comps.assign(g.comps.begin() + o0, g.comps.begin() + o1);
    c.offsets.resize(cnt + 1);
    for (int k = 0; k <= cnt; k++) c.offsets[k] = g.compOffsets[f + k] - o0;
    c.pcm.assign(g.audio.pcm.begin() + (size_t)f * hop * ch, g.audio.pcm.begin() + (size_t)(l + 1) * hop * ch);
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void PasteAfter(int fi) {
    if (g.clip.nFrames <= 0) return;
    int p;
    if (g.nFrames <= 0) {
        p = 0;
    } else {
        if (fi < 0) fi = 0;
        if (fi > g.nFrames - 1) fi = g.nFrames - 1;
        p = fi + 1;
    }
    HaltPlayback();
    if (InsertFramesAt(p, g.clip.frames, g.clip.comps, g.clip.offsets, g.clip.pcm)) {
        RebuildAfterEdit(p);
        HistoryPush(L"粘贴帧");
    }
}

static void InsertSilentAfter(int fi, int count) {
    if (count < 1 || g.audio.channels <= 0) return;
    if (count > 99999) count = 99999;
    int p;
    if (g.nFrames <= 0) {
        p = 0;                                          // 空音频：从第 1 帧开始建立
    } else {
        if (fi < 0) fi = 0;
        if (fi > g.nFrames - 1) fi = g.nFrames - 1;
        p = fi + 1;
    }
    HaltPlayback();
    const int ch = (int)g.audio.channels, hop = g.hop;
    std::vector<FrameInfo> fr((size_t)count, SilentFrame());
    std::vector<Comp> cp;
    std::vector<int> rel((size_t)count + 1, 0);
    std::vector<int16_t> pcm((size_t)count * hop * ch, 0);
    if (InsertFramesAt(p, fr, cp, rel, pcm)) {
        RebuildAfterEdit(p);
        HistoryPush(L"插入无声帧");
    }
}

// 把一段音频统一到当前采样率 / 声道数（声道：多退少补重复末声道；采样率：线性插值重采样）
static void ConformAudio(AudioData& ad, int tSr, int tCh) {
    if (ad.sampleRate == 0 || ad.channels == 0) return;
    int sr = (int)ad.sampleRate, ch = (int)ad.channels;
    int n = (int)(ad.pcm.size() / ch);
    std::vector<int16_t> chd;
    if (ch != tCh) {
        chd.resize((size_t)n * tCh);
        for (int i = 0; i < n; i++)
            for (int c = 0; c < tCh; c++) {
                int cc = (c < ch) ? c : (ch - 1);
                chd[(size_t)i * tCh + c] = ad.pcm[(size_t)i * ch + cc];
            }
    }
    const int16_t* src = (ch != tCh) ? chd.data() : ad.pcm.data();
    if (sr != tSr) {
        int n2 = (int)((long long)n * tSr / sr);
        if (n2 < 1) n2 = 1;
        std::vector<int16_t> rs((size_t)n2 * tCh);
        for (int i = 0; i < n2; i++) {
            double x = (double)i * sr / tSr;
            int i0 = (int)floor(x);
            double fr = x - i0;
            int i1 = i0 + 1;
            if (i0 >= n) i0 = n - 1;
            if (i1 >= n) i1 = n - 1;
            for (int c = 0; c < tCh; c++) {
                double a = src[(size_t)i0 * tCh + c], b = src[(size_t)i1 * tCh + c];
                rs[(size_t)i * tCh + c] = (int16_t)floor(a + (b - a) * fr + 0.5);
            }
        }
        ad.pcm.swap(rs);
    } else if (ch != tCh) {
        ad.pcm.swap(chd);
    }
    ad.sampleRate = (UINT32)tSr;
    ad.channels = (UINT32)tCh;
}

// 对已插入的 [p, p+cnt) 占位帧做分析（占位帧分量数为 0），把结果写回 g.frames / g.comps / g.compOffsets
static void FillInsertedFramesAnalysis(int p, int cnt) {
    int totalSamples = (int)(g.audio.pcm.size() / g.audio.channels);
    AcAnalyzer* an = ac_analyzer_create(&g.audio.pcm[0], totalSamples, (int)g.audio.channels, g.sr, g.frameLen, g.hop);
    if (!an) return;
    std::vector<Comp> outCp;
    std::vector<int> outRel((size_t)cnt + 1, 0);
    std::vector<FrameInfo> outFr((size_t)cnt);
    AcComp tmp[AC_MAX_COMPS];
    for (int k = 0; k < cnt; k++) {
        int i = p + k;
        FrameInfo fi;
        int nc = 0;
        ac_analyzer_frame(an, i, &fi, tmp, AC_MAX_COMPS, &nc);
        for (int j = 0; j < nc; j++) outCp.push_back(tmp[j]);
        outRel[k + 1] = (int)outCp.size();
        fi.onset = 0;
        outFr[k] = fi;
    }
    ac_analyzer_destroy(an);
    int c0 = g.compOffsets[p];
    if (!outCp.empty()) g.comps.insert(g.comps.begin() + c0, outCp.begin(), outCp.end());
    int added = (int)outCp.size();
    for (int k = 0; k < cnt; k++) g.frames[p + k] = outFr[k];
    for (int k = 1; k <= cnt; k++) g.compOffsets[p + k] = c0 + outRel[k];
    for (size_t i = (size_t)p + cnt + 1; i < g.compOffsets.size(); i++) g.compOffsets[i] += added;
}

static void InsertAudioFileAfter(int fi) {
    if (g.audio.channels <= 0) return;
    int p;
    if (g.nFrames <= 0) {
        p = 0;                                          // 空音频：直接把文件内容作为整段音频
    } else {
        if (fi < 0) fi = 0;
        if (fi > g.nFrames - 1) fi = g.nFrames - 1;
        p = fi + 1;
    }
    wchar_t buf[1024];
    buf[0] = 0;
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g.hwnd;
    ofn.lpstrFilter = L"音频文件 (*.mp3;*.wav;*.m4a;*.aac;*.flac;*.wma;*.ogg)\0*.mp3;*.wav;*.m4a;*.aac;*.flac;*.wma;*.ogg\0所有文件\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 1024;
    ofn.lpstrTitle = L"插入音频文件（全部音频插到当前帧之后）";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&ofn)) return;

    AudioData ad;
    std::wstring err;
    bool ok = DecodeAudio(buf, ad, err, nullptr);    // 解码在 audio_core.dll 里完成（内部自管 COM / MF）
    if (!ok || ad.pcm.empty() || ad.sampleRate == 0 || ad.channels == 0) {
        std::wstring msg = L"无法解码所选文件。";
        if (!err.empty()) msg += L"\n" + err;
        MessageBoxW(g.hwnd, msg.c_str(), L"插入音频", MB_ICONERROR);
        return;
    }
    g.importedPaths.push_back(buf);       // 记住它：另存时不允许覆盖这个文件
    ConformAudio(ad, g.sr, (int)g.audio.channels);
    const int ch = (int)g.audio.channels, hop = g.hop;
    int nSamp = (int)(ad.pcm.size() / ch);
    int nFr = (nSamp + hop - 1) / hop;
    if (nFr < 1) nFr = 1;
    std::vector<int16_t> slice((size_t)nFr * hop * ch, 0);
    memcpy(&slice[0], ad.pcm.data(), ad.pcm.size() * sizeof(int16_t));

    HaltPlayback();
    std::vector<FrameInfo> fr((size_t)nFr, SilentFrame());   // 占位，插完立即用真实分析覆盖
    std::vector<Comp> cp;
    std::vector<int> rel((size_t)nFr + 1, 0);
    if (!InsertFramesAt(p, fr, cp, rel, slice)) return;
    FillInsertedFramesAnalysis(p, nFr);
    RebuildAfterEdit(p);
    HistoryPush(L"插入音频文件");
}

// ---- 动作：检查/停止/提交输入框后执行（v8：全部只在编辑模式下可用；空音频也可进入编辑模式从零制作） ----
static bool EditReady() { return g.editMode && (int)g.loadStage >= 2 && g.audio.channels > 0; }

static bool UndoReady() { return (int)g.loadStage >= 2 && g.audio.channels > 0 && !g.history.empty(); }

// 撤销（Ctrl+Z）/ 重做（Ctrl+Shift+Z 或 Ctrl+Y）—— 不要求停留在编辑模式，已打开音频即可撤销历史编辑
static void DoUndo() {
    if (!UndoReady()) return;
    CommitAllEdits();
    if (g.histIdx <= 0) return;
    HistoryRestore(g.histIdx - 1);
}

static void DoRedo() {
    if (!UndoReady()) return;
    CommitAllEdits();
    if (g.histIdx + 1 >= (int)g.history.size()) return;
    HistoryRestore(g.histIdx + 1);
}

// v9：加分量的默认值固定为 1 Hz、0 dBFS（不再按已选中分量的 1.5 倍推算）
static void DoAddComp() {
    if (!EditReady()) return;
    CommitAllEditsExcept(nullptr);
    int fi = CurrentFrameIndex();
    if (fi < 0 || fi >= g.nFrames) return;
    EditAddComp(fi, 1.0, 0.0);
}

static void DoDeleteComp() {
    if (!EditReady()) return;
    CommitAllEditsExcept(nullptr);
    int fi = CurrentFrameIndex();
    int ci = -1;
    if (SelCompIdx(ci)) EditDeleteComp(fi, ci);
}

// 当前帧选区（没有选区时就是当前帧）
static void SelRange(int& a, int& b) {
    int fi = CurrentFrameIndex();
    if (fi < 0) fi = 0;
    if (g.selA < 0 || g.selB < 0 || g.selA >= g.nFrames || g.selB >= g.nFrames) { a = b = fi; return; }
    a = g.selA < g.selB ? g.selA : g.selB;
    b = g.selA < g.selB ? g.selB : g.selA;
}

static void DoCopyFrames() {
    if (!EditReady() || g.nFrames <= 0) return;
    CommitAllEdits();
    int a, b; SelRange(a, b);
    CopyFrames(a, b);
    // v9：复制成功后把“复制的内容”选上（单帧也选成单帧选区；多帧就是整段黄色边条）
    if (g.clip.nFrames > 0) {
        g.selComp = -1; g.selCompFrame = -1;
        g.selA = a; g.selB = b;
        if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
    }
}

static void DoPasteFrames() {
    if (!EditReady()) return;
    CommitAllEdits();
    if (g.clip.nFrames <= 0) return;
    PasteAfter(CurrentFrameIndex());
}

static void DoDeleteFrames() {
    if (!EditReady() || g.nFrames <= 0) return;
    CommitAllEdits();
    int a, b; SelRange(a, b);
    DeleteFrames(a, b);
}

static void DoInsertSilent() {
    if (!EditReady()) return;
    CommitAllEdits();
    int cnt = (int)floor(g.insCount + 0.5);
    if (cnt < 1) cnt = 1;
    InsertSilentAfter(CurrentFrameIndex(), cnt);
}

static void DoInsertFile() {
    if (!EditReady()) return;
    CommitAllEdits();
    InsertAudioFileAfter(CurrentFrameIndex());
}

// v8：Delete 键按“选中的东西”决定删什么——有选中分量就删分量；否则有帧选区就删这段帧；
// 什么都没选就什么也不做（防误删，想删帧必须先 Ctrl 选中）。
static void DoDeleteKey() {
    if (!EditReady() || g.nFrames <= 0) return;
    CommitAllEdits();
    int ci = -1;
    if (SelCompIdx(ci)) { DoDeleteComp(); return; }
    if (g.selA >= 0 && g.selB >= 0) DoDeleteFrames();
}

// Ctrl+←/→（不按 Shift）：把游标移一帧，并把这一帧选成“单帧选区”（黄色边条）
static void SelectFrameStep(int step) {
    if (g.nFrames <= 0) return;
    int fi = CurrentFrameIndex();
    if (fi < 0) fi = 0;
    int t = fi + step;
    if (t < 0) t = 0;
    if (t > g.nFrames - 1) t = g.nFrames - 1;
    g.selA = g.selB = t;
    SeekTo(TimeOfFrameD((double)t));
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// Ctrl+Shift+←/→：从当前帧起扩选一段（选集锚点留在第一次按 Ctrl+Shift+方向键的那一帧）
static void ExtendFrameSelection(int step) {
    if (g.nFrames <= 0) return;
    int fi = CurrentFrameIndex();
    if (fi < 0) fi = 0;
    if (g.selA < 0 || g.selA >= g.nFrames) g.selA = fi;
    int t = fi + step;
    if (t < 0) t = 0;
    if (t > g.nFrames - 1) t = g.nFrames - 1;
    g.selB = t;
    SeekTo(TimeOfFrameD((double)t));
}

// 编辑模式下 Ctrl+左键点“选中帧频谱”的竖条：选中该分量（点空白 / 没有分量 = 取消选中）；
// 同时取消帧选区（同一时刻只选一种东西）。
static void SelectCompAtClientX(const View& v, int x) {
    g.selA = g.selB = -1;
    int fi = CurrentFrameIndex();
    int n = 0;
    if (fi >= 0 && fi < g.nFrames && fi < ReadyFrames()) n = g.compOffsets[fi + 1] - g.compOffsets[fi];
    if (n <= 0) {
        g.selComp = -1; g.selCompFrame = -1;
        if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
        return;
    }
    double slot = (double)v.plotW / n;
    int i = (int)floor((x - v.plotX0) / slot);
    if (i < 0) i = 0;
    if (i >= n) i = n - 1;
    g.selComp = i;
    g.selCompFrame = fi;
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// 用键盘打开选中分量的 频率框(code=3) / 强度框(code=4)：全选当前数值（蓝底），直接打新数字就替换
static bool BeginCompBox(int code) {
    if (!EditReady()) return false;
    int fi = CurrentFrameIndex(), ci = -1;
    if (!SelCompIdx(ci)) return false;
    View v = ComputeLayout(g.curW, g.curH);
    SpecEditLayout(v);                // 确保各输入框 rect 是最新的（后面鼠标拖动选区要用）
    EditBox* eb = (code == 4) ? &g.dbBox : &g.freqBox;
    CommitAllEditsExcept(eb);
    if (!eb->editing) {
        if (code == 4) BoxBeginEdit(g.dbBox, (double)g.comps[g.compOffsets[fi] + ci].db, 1, true, -1);
        else           BoxBeginEdit(g.freqBox, (double)g.comps[g.compOffsets[fi] + ci].freq, 2, true, -1);
    }
    eb->anchor = 0;
    eb->cursor = (int)eb->buf.size();
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
    return true;
}

// ---- 频谱标题带里三个输入框的提交 ----
static void FreqCommit(bool apply) {
    if (!g.freqBox.editing) return;
    int fi = CurrentFrameIndex();
    int ci = -1;
    bool has = SelCompIdx(ci);
    double old = has ? (double)g.comps[g.compOffsets[fi] + ci].freq : 1.0;
    double v = apply ? BoxParse(g.freqBox, old, COMP_F_MIN_HZ, COMP_F_MAX_HZ, 2) : old;
    // 和“框里显示出来的数值”比：没改过数字（比如只是按 Tab 路过一下）就不算一次编辑，不产生撤销记录 / *
    bool edited = (apply && has && v != RoundTo(old, 2));
    BoxEndEdit(g.freqBox);
    if (edited) EditChangeComp(fi, ci, true, v, false, 0.0);
    else if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void DbCommit(bool apply) {
    if (!g.dbBox.editing) return;
    int fi = CurrentFrameIndex();
    int ci = -1;
    bool has = SelCompIdx(ci);
    double old = has ? (double)g.comps[g.compOffsets[fi] + ci].db : 0.0;
    double v = apply ? BoxParse(g.dbBox, old, SPEC_DB_LO, 0.0, 1) : old;
    bool edited = (apply && has && v != RoundTo(old, 1));
    BoxEndEdit(g.dbBox);
    if (edited) EditChangeComp(fi, ci, false, 0.0, true, v);
    else if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

static void InsCommit(bool apply) {
    if (!g.insBox.editing) return;
    double v = apply ? BoxParse(g.insBox, g.insCount, 1.0, 99999.0, 0) : g.insCount;
    BoxEndEdit(g.insBox);
    if (apply) g.insCount = RoundTo(v, 0);
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// ---- v19：改变响度（某帧 / 选区 / 全曲） ----
// 对帧范围 [f0,f1]（含首尾）内的 PCM 样本乘同一个增益（dB -> 线性 pow(10, db/20)），
// 再更新对应的逐帧分析数据。不削波且电平足够高的帧走 O(帧内样本) 的快速路径（rms/各 dB 同加增量，
// 频率不变）；发生削波或电平接近分析门的帧用 ac_analyzer_frame 精确重算（与加载时完全一致）。
// 复杂度：O(k)（k = 本次改动帧的样本/分量数）+ 一次播放器重建 + 一次撤销快照（历史机制同其它编辑）。
static bool ApplyLoudnessRange(int f0, int f1, double db, const std::wstring& label, std::wstring& msg) {
    if (!EditReady()) { msg = L"请先进入编辑模式并打开音频。"; return false; }
    if (g.nFrames <= 0) { msg = L"当前是空音频（0 帧），没有可调整响度的帧。"; return false; }
    if (db == 0.0) { msg = L"响度变化为 0 dB，没有改动。"; return false; }
    if (db < -60.0) db = -60.0;
    if (db > 24.0) db = 24.0;
    if (f0 < 0) f0 = 0;
    if (f1 > g.nFrames - 1) f1 = g.nFrames - 1;
    if (f0 > f1) { msg = L"帧范围为空（起始帧大于结束帧）。"; return false; }

    const int ch = (int)g.audio.channels, hop = g.hop;
    const double gain = pow(10.0, db / 20.0);
    const double deltaDb = db;
    const size_t s0 = (size_t)f0 * hop * ch;
    size_t s1 = (size_t)(f1 + 1) * hop * ch;
    if (s1 > g.audio.pcm.size()) s1 = g.audio.pcm.size();
    if (s0 >= s1) { msg = L"所选帧范围超出音频。"; return false; }

    HaltPlayback();
    PcmFp128 oldTerms = PcmRangeTerms(g.audio.pcm, (long long)s0, (long long)s1 - 1);
    bool changed = false;
    const int nSel = f1 - f0 + 1;
    std::vector<unsigned char> clipped((size_t)nSel, 0);
    for (int f = f0; f <= f1; f++) {
        size_t a = (size_t)f * hop * ch;
        size_t b = a + (size_t)hop * ch;
        if (b > s1) b = s1;
        bool clip = false;
        for (size_t s = a; s < b; s++) {
            double raw = (double)g.audio.pcm[s] * gain;
            if (raw > 32767.0 || raw < -32768.0) clip = true;
            long long nv = (long long)(raw >= 0.0 ? raw + 0.5 : raw - 0.5);
            if (nv > 32767) nv = 32767;
            if (nv < -32768) nv = -32768;
            if ((int16_t)nv != g.audio.pcm[s]) { g.audio.pcm[s] = (int16_t)nv; changed = true; }
        }
        clipped[(size_t)(f - f0)] = clip ? 1 : 0;
    }
    if (!changed) { msg = L"这些帧没有可变化的样本（例如全为静音或增益后数值不变）。"; return false; }

    PcmFpSub(oldTerms);
    PcmFpAdd(PcmRangeTerms(g.audio.pcm, (long long)s0, (long long)s1 - 1));
    PcmFpSyncModified();

    // 决定哪些帧需要精确重算
    std::vector<int> need;
    for (int f = f0; f <= f1; f++) {
        const FrameInfo& fr = g.frames[f];
        double newPeak = (fr.peakDb > -119.0f) ? (double)fr.peakDb + deltaDb : -120.0;
        bool fast = !clipped[(size_t)(f - f0)] && fr.peakDb > -30.0f && newPeak > -30.0f;
        if (fast) {
            FrameInfo& x = g.frames[f];
            if (x.rms > 0.0f) x.rms = (float)((double)x.rms * gain);
            if (x.db > -119.0f) x.db = (float)((double)x.db + deltaDb);
            if (x.peakDb > -119.0f) x.peakDb = (float)((double)x.peakDb + deltaDb);
            if (x.domDb > -119.0f) x.domDb = (float)((double)x.domDb + deltaDb);
            for (int k = g.compOffsets[f]; k < g.compOffsets[f + 1]; k++)
                if (g.comps[(size_t)k].db > -100.0f) g.comps[(size_t)k].db += (float)deltaDb;
        } else {
            need.push_back(f);
        }
    }

    if (!need.empty()) {
        int totalSamples = (int)(g.audio.pcm.size() / (size_t)ch);
        AcAnalyzer* an = ac_analyzer_create(&g.audio.pcm[0], totalSamples, ch, g.sr, g.frameLen, g.hop);
        if (an) {
            std::vector<FrameInfo> newFr(need.size());
            std::vector<std::vector<Comp> > newCp(need.size());
            AcComp tmp[AC_MAX_COMPS];
            for (size_t j = 0; j < need.size(); j++) {
                int nc = 0;
                ac_analyzer_frame(an, need[j], &newFr[j], tmp, AC_MAX_COMPS, &nc);
                newCp[j].assign(tmp, tmp + nc);
            }
            ac_analyzer_destroy(an);
            // 一次线性扫描重建分量表（O(全部分量 + 重算帧数)，不做逐帧 erase/insert 的 O(n^2)）
            std::vector<Comp> outCp;
            outCp.reserve(g.comps.size() + need.size() * 8);
            std::vector<int> outOff((size_t)g.nFrames + 1, 0);
            size_t np = 0;
            for (int f = 0; f < g.nFrames; f++) {
                if (np < need.size() && need[np] == f) {
                    const std::vector<Comp>& v = newCp[np];
                    outCp.insert(outCp.end(), v.begin(), v.end());
                    g.frames[f] = newFr[np];
                    np++;
                } else {
                    outCp.insert(outCp.end(), g.comps.begin() + g.compOffsets[f],
                                 g.comps.begin() + g.compOffsets[f + 1]);
                }
                outOff[(size_t)f + 1] = (int)outCp.size();
            }
            g.comps.swap(outCp);
            g.compOffsets.swap(outOff);
        }
    }

    g.playerOK = OpenPlayer();
    g.selComp = -1; g.selCompFrame = -1;
    PcmFpSyncModified();
    UpdateWindowTitle();
    HistoryPush(label.c_str());
    ClampScroll(); UpdateScrollBars();
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
    return true;
}

static void ApplyLoudnessFromBox(int f0, int f1) {
    if (!EditReady()) return;
    CommitAllEditsExcept(nullptr);
    double db = g.loudDb;
    if (db < -60.0) db = -60.0;
    if (db > 24.0) db = 24.0;
    if (db == 0.0) { if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE); return; }
    wchar_t lab[160];
    if (f0 == 0 && f1 == g.nFrames - 1)
        swprintf(lab, 160, L"改变响度 %+.1f dB（全曲）", db);
    else if (f0 == f1)
        swprintf(lab, 160, L"改变响度 %+.1f dB（帧 %d）", db, f0 + 1);
    else
        swprintf(lab, 160, L"改变响度 %+.1f dB（帧 %d–%d）", db, f0 + 1, f1 + 1);
    std::wstring msg;
    if (!ApplyLoudnessRange(f0, f1, db, lab, msg)) {
        if (g.hwnd) {
            MessageBoxW(g.hwnd, msg.c_str(), L"改变响度", MB_OK | MB_ICONINFORMATION);
            InvalidateRect(g.hwnd, nullptr, FALSE);
        }
    }
}

static void LoudCommit(bool apply) {
    if (!g.loudBox.editing) return;
    double old = g.loudDb;
    double v = apply ? BoxParse(g.loudBox, old, -60.0, 24.0, 1) : old;
    BoxEndEdit(g.loudBox);
    if (apply) g.loudDb = RoundTo(v, 1);
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// 8.65 专用修改界面（弹窗）：主页面上不放任何修改输入框，只提供按钮/快捷键打开这里
//   改分量（频率/强度） / 插无声帧（帧数） / 改响度（起始帧、结束帧、dB + 当前帧/选区/全曲）
// ---------------------------------------------------------------------------
static std::wstring DlgFmt(const wchar_t* fmt, ...) {
    wchar_t buf[256];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf(buf, 255, fmt, ap);
    va_end(ap);
    buf[255] = 0;
    return std::wstring(buf);
}
struct EditDlgCtx {
    int kind;   // 0 改分量，1 插无声，2 改响度，3 改音频格式（采样率 / 声道数）
    std::wstring title, hint;
    std::vector<std::wstring> labels, vals;
    std::vector<HWND> edits;
    HWND hintWnd, btnCur, btnSel, btnAll;
    int curFrame, sa, sb, nFrames;
    bool loudQuick;
    int hintH;
    double r1, r2, r3;
    int ri;
    bool ok;
    EditDlgCtx() : kind(0), hintWnd(nullptr), btnCur(nullptr), btnSel(nullptr), btnAll(nullptr),
                   curFrame(0), sa(-1), sb(-1), nFrames(0), loudQuick(false), hintH(44),
                   r1(0), r2(0), r3(0), ri(0), ok(false) {}
};
static EditDlgCtx* g_dlgCtx = nullptr;

static bool ParseDlgD(HWND hEdit, double& out) {
    wchar_t buf[128];
    GetWindowTextW(hEdit, buf, 128);
    wchar_t* p = buf; while (*p == L' ' || *p == L'\t') p++;
    wchar_t* end = nullptr;
    double v = wcstod(p, &end);
    if (end == p) return false;
    while (*end == L' ' || *end == L'\t') end++;
    if (*end != 0) return false;
    out = v;
    return true;
}
static bool ParseDlgI(HWND hEdit, int& out) {
    wchar_t buf[128];
    GetWindowTextW(hEdit, buf, 128);
    wchar_t* p = buf; while (*p == L' ' || *p == L'\t') p++;
    wchar_t* end = nullptr;
    long v = wcstol(p, &end, 10);
    if (end == p) return false;
    while (*end == L' ' || *end == L'\t') end++;
    if (*end != 0) return false;
    out = (int)v;
    return true;
}

static LRESULT CALLBACK EditDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    EditDlgCtx* c = (EditDlgCtx*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_NCCREATE: {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lp;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    case WM_CREATE: {
        if (!c) return -1;
        HFONT f = g.fontUI ? g.fontUI : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        RECT rc; GetClientRect(hwnd, &rc);
        int W = rc.right;
        c->hintWnd = CreateWindowExW(0, L"STATIC", c->hint.c_str(), WS_CHILD | WS_VISIBLE | SS_LEFT,
                                     18, 12, W - 36, c->hintH, hwnd, nullptr, nullptr, nullptr);
        SendMessageW(c->hintWnd, WM_SETFONT, (WPARAM)f, TRUE);
        int y = 12 + c->hintH + 8;
        for (size_t i = 0; i < c->labels.size(); i++) {
            HWND lb = CreateWindowExW(0, L"STATIC", c->labels[i].c_str(), WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
                                      18, y, 140, 24, hwnd, nullptr, nullptr, nullptr);
            SendMessageW(lb, WM_SETFONT, (WPARAM)f, TRUE);
            HWND ed = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", c->vals[i].c_str(),
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | ES_LEFT,
                                      164, y, W - 184, 24, hwnd, (HMENU)(INT_PTR)(100 + i), nullptr, nullptr);
            SendMessageW(ed, WM_SETFONT, (WPARAM)f, TRUE);
            c->edits.push_back(ed);
            y += 34;
        }
        if (c->loudQuick) {
            c->btnCur = CreateWindowExW(0, L"BUTTON", L"填入当前帧", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                        18, y, 98, 26, hwnd, (HMENU)2001, nullptr, nullptr);
            c->btnSel = CreateWindowExW(0, L"BUTTON", L"填入选区", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                        122, y, 86, 26, hwnd, (HMENU)2002, nullptr, nullptr);
            c->btnAll = CreateWindowExW(0, L"BUTTON", L"填入全曲", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                        214, y, 86, 26, hwnd, (HMENU)2003, nullptr, nullptr);
            SendMessageW(c->btnCur, WM_SETFONT, (WPARAM)f, TRUE);
            SendMessageW(c->btnSel, WM_SETFONT, (WPARAM)f, TRUE);
            SendMessageW(c->btnAll, WM_SETFONT, (WPARAM)f, TRUE);
            y += 38;
        }
        HWND ok = CreateWindowExW(0, L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                  W - 194, y, 78, 28, hwnd, (HMENU)IDOK, nullptr, nullptr);
        HWND ca = CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                  W - 108, y, 78, 28, hwnd, (HMENU)IDCANCEL, nullptr, nullptr);
        SendMessageW(ok, WM_SETFONT, (WPARAM)f, TRUE);
        SendMessageW(ca, WM_SETFONT, (WPARAM)f, TRUE);
        if (!c->edits.empty()) {
            SetFocus(c->edits[0]);
            SendMessageW(c->edits[0], EM_SETSEL, 0, -1);
        }
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == 2001 || id == 2002 || id == 2003) {
            int a = c->curFrame, b = c->curFrame;
            if (id == 2002) {
                if (c->sa >= 0 && c->sb >= 0 && c->sa < c->nFrames && c->sb < c->nFrames) {
                    a = c->sa < c->sb ? c->sa : c->sb;
                    b = c->sa < c->sb ? c->sb : c->sa;
                }
            } else if (id == 2003) { a = 0; b = c->nFrames - 1; }
            wchar_t t[32];
            if (c->edits.size() >= 2) {
                swprintf(t, 32, L"%d", a); SetWindowTextW(c->edits[0], t);
                swprintf(t, 32, L"%d", b); SetWindowTextW(c->edits[1], t);
            }
            return 0;
        }
        if (id == IDOK) {
            if (c->kind == 0) {
                double f = 0, db = 0;
                if (!ParseDlgD(c->edits[0], f) || f < COMP_F_MIN_HZ || f > COMP_F_MAX_HZ) {
                    MessageBoxW(hwnd, L"频率请输入合理数字（Hz）。", L"改分量", MB_OK | MB_ICONWARNING); return 0;
                }
                if (!ParseDlgD(c->edits[1], db) || db < SPEC_DB_LO || db > 0.0) {
                    MessageBoxW(hwnd, L"强度请输入 dBFS 数字（不超过 0 dB）。", L"改分量", MB_OK | MB_ICONWARNING); return 0;
                }
                c->r1 = f; c->r2 = db;
            } else if (c->kind == 1) {
                int cnt = 0;
                if (!ParseDlgI(c->edits[0], cnt) || cnt < 1 || cnt > 99999) {
                    MessageBoxW(hwnd, L"插入帧数请输入 1 ~ 99999 的整数。", L"插无声", MB_OK | MB_ICONWARNING); return 0;
                }
                c->ri = cnt;
            } else if (c->kind == 2) {
                int f0 = 0, f1 = 0; double db = 0;
                if (!ParseDlgI(c->edits[0], f0) || !ParseDlgI(c->edits[1], f1)) {
                    MessageBoxW(hwnd, L"起止帧请输入整数帧号（1 ms/帧）。", L"改响度", MB_OK | MB_ICONWARNING); return 0;
                }
                if (!ParseDlgD(c->edits[2], db) || db < -60.0 || db > 24.0 || db == 0.0) {
                    MessageBoxW(hwnd, L"响度变化请输入 -60 ~ +24 之间的非零 dB 值。", L"改响度", MB_OK | MB_ICONWARNING); return 0;
                }
                if (f0 < 0) f0 = 0;
                if (f1 >= c->nFrames) f1 = c->nFrames - 1;
                if (f0 > f1) { MessageBoxW(hwnd, L"起始帧不能大于结束帧。", L"改响度", MB_OK | MB_ICONWARNING); return 0; }
                c->ri = f0 * 1000000 + f1;   // 用 r1/r2/r3 更直观
                c->r1 = f0; c->r2 = f1; c->r3 = db;
            } else {
                int sr = 0, ch = 0;
                if (!ParseDlgI(c->edits[0], sr) || sr < 8000 || sr > 192000 || sr % 1000 != 0) {
                    MessageBoxW(hwnd, L"采样率请输入 8000 ~ 192000 之间、且为 1000 整数倍的整数（如 44000 / 48000 / 96000）。\n本程序 1 帧严格等于 1 ms，所以采样率必须是 1000 的整数倍。", L"音频格式", MB_OK | MB_ICONWARNING); return 0;
                }
                if (!ParseDlgI(c->edits[1], ch) || ch < 1 || ch > 8) {
                    MessageBoxW(hwnd, L"声道数请输入 1 ~ 8 的整数（1 = 单声道，2 = 立体声）。", L"音频格式", MB_OK | MB_ICONWARNING); return 0;
                }
                c->ri = sr; c->r2 = ch;
            }
            c->ok = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDCANCEL) { c->ok = false; DestroyWindow(hwnd); return 0; }
        break;
    }
    case WM_CLOSE: if (c) c->ok = false; DestroyWindow(hwnd); return 0;
    case WM_DESTROY: return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static bool RunEditDialog(HWND owner, EditDlgCtx& ctx) {
    static bool reg = false;
    HINSTANCE hi = GetModuleHandleW(nullptr);
    if (!reg) {
        WNDCLASSEXW wc; memset(&wc, 0, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = EditDlgProc;
        wc.hInstance = hi;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"AArEditDlg";
        RegisterClassExW(&wc);
        reg = true;
    }
    int Wd = 440, Ht = 12 + (int)ctx.hintH + 8 + (int)ctx.labels.size() * 34 + (ctx.loudQuick ? 38 : 0) + 78;
    RECT wr = { 0, 0, Wd, Ht };
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRectEx(&wr, style, FALSE, WS_EX_DLGMODALFRAME);
    ctx.ok = false;
    ctx.edits.clear();
    g_dlgCtx = &ctx;
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    int wx = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2;
    int wy = (GetSystemMetrics(SM_CYSCREEN) - wh) / 2;
    RECT orc;
    if (owner && GetWindowRect(owner, &orc)) {
        wx = (orc.left + orc.right - ww) / 2;
        wy = (orc.top + orc.bottom - wh) / 2;
    }
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"AArEditDlg", ctx.title.c_str(), style,
                               wx, wy, ww, wh, owner, nullptr, hi, &ctx);
    if (!dlg) { g_dlgCtx = nullptr; return false; }
    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW); UpdateWindow(dlg);
    MSG m;
    // 用 PeekMessage + WaitMessage 跑模态循环：弹窗销毁时直接退出，不往主消息队列塞 WM_QUIT
    while (IsWindow(dlg)) {
        while (IsWindow(dlg) && PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) { PostQuitMessage((int)m.wParam); break; }
            if (!IsDialogMessageW(dlg, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
        }
        if (IsWindow(dlg)) WaitMessage();
    }
    if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
    g_dlgCtx = nullptr;
    return ctx.ok;
}

static void OpenCompEditDialog(bool focusDb) {
    if (!EditReady()) return;
    CommitAllEdits();
    if (g.nFrames <= 0) {
        MessageBoxW(g.hwnd, L"当前是空音频（0 帧）：请先点 [插无声…]（Shift+Insert）建立无声帧，或用 Ctrl+I 插入音频文件；建立帧后按 Insert 给当前帧加频率分量。", L"改分量", MB_OK | MB_ICONINFORMATION);
        return;
    }
    int fi = CurrentFrameIndex(), ci = -1;
    if (!SelCompIdx(ci) || fi < 0 || fi >= g.nFrames) {
        MessageBoxW(g.hwnd, L"请先在当前帧的频谱条上按住 Ctrl 用左键点选一个频率分量，再打开“改分量”。", L"改分量", MB_OK | MB_ICONINFORMATION);
        return;
    }
    double of = (double)g.comps[g.compOffsets[fi] + ci].freq;
    double od = (double)g.comps[g.compOffsets[fi] + ci].db;
    EditDlgCtx ctx;
    ctx.kind = 0;
    ctx.title = L"修改频率分量（弹窗）";
    ctx.hint = L"修改当前选中分量的频率与强度；确定后重新合成这一帧 PCM。";
    ctx.labels.push_back(L"频率（Hz）"); ctx.vals.push_back(DlgFmt(L"%.2f", of));
    ctx.labels.push_back(L"强度（dBFS）"); ctx.vals.push_back(DlgFmt(L"%.1f", od));
    if (!RunEditDialog(g.hwnd, ctx)) return;
    if (focusDb) { /* 仅影响初始焦点，本弹窗默认先填频率 */ }
    double nf = RoundTo(ctx.r1, 2), nd = RoundTo(ctx.r2, 1);
    bool cf = nf != RoundTo(of, 2), cd = nd != RoundTo(od, 1);
    if (cf || cd) {
        EditChangeComp(fi, ci, cf, nf, cd, nd);
        if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
    }
}

static void OpenInsertSilentDialog() {
    if (!EditReady()) return;
    CommitAllEdits();
    EditDlgCtx ctx;
    ctx.kind = 1;
    ctx.title = L"插入无声帧（弹窗）";
    ctx.hint = (g.nFrames > 0)
        ? L"在当前帧后面插入指定数量的无声帧（1 帧 = 1 ms）。"
        : L"当前为空音频：确定后从第 1 帧开始插入指定数量的无声帧（1 帧 = 1 ms）。";
    ctx.labels.push_back(L"插入帧数"); ctx.vals.push_back(DlgFmt(L"%d", (int)floor(g.insCount + 0.5)));
    if (!RunEditDialog(g.hwnd, ctx)) return;
    g.insCount = (double)ctx.ri;
    InsertSilentAfter(CurrentFrameIndex(), ctx.ri);
}

static void OpenLoudEditDialog() {
    if (!EditReady()) return;
    CommitAllEdits();
    if (g.nFrames <= 0) {
        MessageBoxW(g.hwnd, L"当前是空音频（0 帧）：请先插入无声帧或用 Ctrl+I 插入音频文件，再调整响度。", L"改响度", MB_OK | MB_ICONINFORMATION);
        return;
    }
    int fi = CurrentFrameIndex();
    if (fi < 0) fi = 0;
    int a = fi, b = fi;
    if (g.selA >= 0 && g.selB >= 0 && g.selA < g.nFrames && g.selB < g.nFrames) {
        a = g.selA < g.selB ? g.selA : g.selB;
        b = g.selA < g.selB ? g.selB : g.selA;
    }
    EditDlgCtx ctx;
    ctx.kind = 2;
    ctx.title = L"改变响度（弹窗）";
    ctx.hint = L"给帧范围内 PCM 乘 dB 增益：+ 更响 / - 更轻；起止帧都包含（1 帧 = 1 ms）。";
    ctx.labels.push_back(L"起始帧（含）"); ctx.vals.push_back(DlgFmt(L"%d", a));
    ctx.labels.push_back(L"结束帧（含）"); ctx.vals.push_back(DlgFmt(L"%d", b));
    ctx.labels.push_back(L"响度变化（dB）"); ctx.vals.push_back(DlgFmt(L"%.1f", g.loudDb));
    ctx.loudQuick = true;
    ctx.curFrame = fi; ctx.sa = g.selA; ctx.sb = g.selB; ctx.nFrames = g.nFrames;
    if (!RunEditDialog(g.hwnd, ctx)) return;
    int f0 = (int)ctx.r1, f1 = (int)ctx.r2; double db = RoundTo(ctx.r3, 1);
    g.loudDb = db;
    wchar_t lab[160];
    if (f0 == 0 && f1 == g.nFrames - 1) swprintf(lab, 160, L"改变响度 %+.1f dB（全曲）", db);
    else if (f0 == f1) swprintf(lab, 160, L"改变响度 %+.1f dB（帧 %d）", db, f0 + 1);
    else swprintf(lab, 160, L"改变响度 %+.1f dB（帧 %d–%d）", db, f0 + 1, f1 + 1);
    std::wstring msg;
    if (!ApplyLoudnessRange(f0, f1, db, lab, msg)) {
        if (g.hwnd) MessageBoxW(g.hwnd, msg.c_str(), L"改变响度", MB_OK | MB_ICONINFORMATION);
    }
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// 8.66 修改音频格式（采样率 / 声道数）
//   - 采样率必须是 1000 的整数倍（ac_frame_params 用 hop = sr/1000，严格保持 1 帧 = 1 ms）
//   - 重采样按帧数换算：原 n 帧 → 新 n 帧，时长不变；使用 Catmull-Rom 三次插值（与导入时一致）
//   - 声道转换：多声道→单声道取全声道平均；多声道→立体声时偶声道混左、奇声道混右；
//              单声道→多声道复制到所有声道；立体声→更多声道按 L/R 交替填充
//   - 格式属于工程状态，进入撤销历史（Ctrl+Z 可还原 PCM、采样率、声道、分析结果和播放器）
// ---------------------------------------------------------------------------
static void CommitAllEdits();
static int16_t PcmClampRound(double v) {
    if (v > 32767.0) v = 32767.0;
    if (v < -32768.0) v = -32768.0;
    return (int16_t)floor(v + 0.5);
}

static std::vector<int16_t> ConvertPcmChannels(const std::vector<int16_t>& src, size_t nFrames, int oldCh, int newCh) {
    if (oldCh == newCh) return src;
    std::vector<int16_t> out(nFrames * (size_t)newCh);
    for (size_t i = 0; i < nFrames; i++) {
        const int16_t* s = &src[i * (size_t)oldCh];
        int16_t* d = &out[i * (size_t)newCh];
        if (newCh == 1) {
            long long sum = 0;
            for (int c = 0; c < oldCh; c++) sum += s[c];
            d[0] = PcmClampRound((double)sum / oldCh);
        } else if (newCh == 2 && oldCh > 2) {
            long long sl = 0, sr = 0; int nl = 0, nr = 0;
            for (int c = 0; c < oldCh; c++) {
                if (c % 2 == 0) { sl += s[c]; nl++; } else { sr += s[c]; nr++; }
            }
            d[0] = PcmClampRound(nl ? (double)sl / nl : 0.0);
            d[1] = PcmClampRound(nr ? (double)sr / nr : 0.0);
        } else if (oldCh == 1) {
            for (int c = 0; c < newCh; c++) d[c] = s[0];
        } else if (oldCh == 2) {
            for (int c = 0; c < newCh; c++) d[c] = s[c % 2];
        } else {
            for (int c = 0; c < newCh; c++) d[c] = s[c % oldCh];
        }
    }
    return out;
}

static std::vector<int16_t> ResamplePcmFrames(const std::vector<int16_t>& src, size_t srcFrames, int ch,
                                               int oldSr, int newSr, size_t outFrames) {
    std::vector<int16_t> out(outFrames * (size_t)ch);
    if (srcFrames == 0) return out;
    if (srcFrames == 1) {
        for (size_t j = 0; j < outFrames; j++)
            for (int c = 0; c < ch; c++) out[j * (size_t)ch + c] = src[c];
        return out;
    }
    double ratio = (double)oldSr / (double)newSr;
    for (size_t j = 0; j < outFrames; j++) {
        double pos = (double)j * ratio;
        size_t i1 = (size_t)floor(pos);
        if (i1 >= srcFrames) i1 = srcFrames - 1;
        double f = pos - (double)i1;
        size_t im1 = i1 > 0 ? i1 - 1 : 0;
        size_t ip1 = i1 + 1 < srcFrames ? i1 + 1 : srcFrames - 1;
        size_t ip2 = i1 + 2 < srcFrames ? i1 + 2 : srcFrames - 1;
        for (int c = 0; c < ch; c++) {
            double p0 = src[im1 * (size_t)ch + c], p1 = src[i1 * (size_t)ch + c];
            double p2 = src[ip1 * (size_t)ch + c], p3 = src[ip2 * (size_t)ch + c];
            double v = 0.5 * ((2.0 * p1) + (-p0 + p2) * f +
                              (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * f * f +
                              (-p0 + 3.0 * p1 - 3.0 * p2 + p3) * f * f * f);
            out[j * (size_t)ch + c] = PcmClampRound(v);
        }
    }
    return out;
}

static bool ChangeAudioFormat(int newSr, int newCh, std::wstring& msg) {
    if (newSr < 8000 || newSr > 192000 || newSr % 1000 != 0) {
        msg = L"采样率必须是 8000 ~ 192000 之间、且为 1000 整数倍（1 帧 = 1 ms）。"; return false;
    }
    if (newCh < 1 || newCh > 8) { msg = L"声道数必须是 1 ~ 8。"; return false; }
    int oldSr = (int)g.audio.sampleRate, oldCh = (int)g.audio.channels;
    if (oldSr == newSr && oldCh == newCh) { msg = L"采样率和声道数都没有变化。"; return false; }

    HaltPlayback();
    CommitAllEdits();
    int newN = 1024, newHop = newSr / 1000;
    ac_frame_params(newSr, &newN, &newHop);

    if (g.nFrames <= 0 || g.audio.pcm.empty()) {
        // 空音频：只改默认格式，不产生任何帧
        g.audio.sampleRate = (UINT32)newSr;
        g.audio.channels = (UINT32)newCh;
        g.audio.pcm.clear();
        g.sr = newSr; g.frameLen = newN; g.hop = newHop;
        g.frames.clear(); g.comps.clear(); g.compOffsets.assign(1, 0);
        g.nFrames = 0; g.framesReady = 0;
        g.playerOK = false; g.curTime = 0.0;
        PcmFp128 h = PcmFpCompute(g.audio.pcm, newCh);
        g.fpA = h.a; g.fpB = h.b;
        g.selComp = -1; g.selCompFrame = -1; g.selA = g.selB = -1;
        HistoryPush(L"修改音频格式");
        ClampScroll(); ClampVScroll(); UpdateScrollBars();
        if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
        return true;
    }

    long long outSamples = (long long)g.nFrames * (long long)newHop * (long long)newCh;
    if (outSamples > 120000000LL) {
        msg = L"目标格式需要的 PCM 内存超过约 240 MB，已取消（请降低采样率 / 声道数或缩短音频）。"; return false;
    }
    size_t srcFrames = (size_t)g.nFrames * (size_t)g.hop;
    if (srcFrames > g.audio.pcm.size() / (size_t)oldCh) srcFrames = g.audio.pcm.size() / (size_t)oldCh;
    size_t outFrames = (size_t)g.nFrames * (size_t)newHop;

    std::vector<int16_t> chd;
    const std::vector<int16_t>* src = &g.audio.pcm;
    if (oldCh != newCh) {
        chd = ConvertPcmChannels(g.audio.pcm, srcFrames, oldCh, newCh);
        src = &chd;
    }
    std::vector<int16_t> out;
    if (oldSr != newSr) out = ResamplePcmFrames(*src, srcFrames, newCh, oldSr, newSr, outFrames);
    else out = *src;   // 仅改声道（chd 已按新声道排好）

    g.audio.pcm.swap(out);
    g.audio.sampleRate = (UINT32)newSr;
    g.audio.channels = (UINT32)newCh;
    AnalyzeAudio();       // 按新采样率 / 声道重新分析逐帧频谱与分量
    g.playerOK = OpenPlayer();
    g.selComp = -1; g.selCompFrame = -1; g.selA = g.selB = -1;
    if (g.nFrames > 0) {
        double dur = g.audio.Duration();
        if (g.curTime > dur) g.curTime = dur;
        if (g.curTime < 0.0) g.curTime = 0.0;
    } else g.curTime = 0.0;
    PcmFp128 h = PcmFpCompute(g.audio.pcm, newCh);
    g.fpA = h.a; g.fpB = h.b;
    HistoryPush(L"修改音频格式");
    ClampScroll(); ClampVScroll(); UpdateScrollBars();
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
    return true;
}

static void OpenAudioFormatDialog() {
    if (!EditReady()) return;
    CommitAllEdits();
    EditDlgCtx ctx;
    ctx.kind = 3;
    ctx.hintH = 96;
    ctx.title = L"音频格式（采样率 / 声道数）";
    ctx.hint = L"整段重采样 / 改声道，时长不变，可 Ctrl+Z 撤销。\n采样率 8000~192000 且为 1000 整数倍（1 帧 = 1 ms）；声道 1~8。\nWAV 保留当前格式；MP3 按 32/44.1/48 kHz 双声道。\nM4A 按 AAC 支持的采样率与 1 / 2 声道输出。";
    ctx.labels.push_back(L"采样率（Hz）"); ctx.vals.push_back(DlgFmt(L"%u", (unsigned)g.audio.sampleRate));
    ctx.labels.push_back(L"声道数（1~8）"); ctx.vals.push_back(DlgFmt(L"%u", (unsigned)g.audio.channels));
    if (!RunEditDialog(g.hwnd, ctx)) return;
    int nsr = ctx.ri, nch = (int)ctx.r2;
    std::wstring msg;
    if (!ChangeAudioFormat(nsr, nch, msg)) {
        if (g.hwnd) MessageBoxW(g.hwnd, msg.c_str(), L"音频格式", MB_OK | MB_ICONINFORMATION);
    }
}

// ---------------------------------------------------------------------------
// 8.7 统一管理所有同款自绘输入框：倍速(1) / n(2)
// ---------------------------------------------------------------------------
static EditBox* EditingBox(int* code = nullptr) {
    // 主页面只保留视图/播放相关的两个输入框（倍速、n）；修改类输入框全部移入弹窗
    if (g.speedBox.editing) { if (code) *code = 1; return &g.speedBox; }
    if (g.nBox.editing)     { if (code) *code = 2; return &g.nBox; }
    if (code) *code = 0;
    return nullptr;
}

static EditBox* BoxByCode(int code) {
    switch (code) {
    case 1: return &g.speedBox;
    case 2: return &g.nBox;
    case 3: return &g.freqBox;
    case 4: return &g.dbBox;
    case 5: return &g.insBox;
    case 6: return &g.loudBox;
    }
    return nullptr;
}

static RECT* BoxRectByCode(int code) {
    switch (code) {
    case 1: return &g.rcSpeedEdit;
    case 2: return &g.rcNEdit;
    case 3: return &g.rcFreqEdit;
    case 4: return &g.rcDbEdit;
    case 5: return &g.rcInsEdit;
    case 6: return &g.rcLoudEdit;
    }
    return nullptr;
}

static void CommitBoxByCode(int code, bool apply) {
    switch (code) {
    case 1: SpeedCommit(apply); break;
    case 2: NCommit(apply); break;
    case 3: FreqCommit(apply); break;
    case 4: DbCommit(apply); break;
    case 5: InsCommit(apply); break;
    case 6: LoudCommit(apply); break;
    }
}

// 任意“点到别处”的点击：先把所有输入框里的内容都提交（keep 指定的那个不提交）
static void CommitAllEditsExcept(EditBox* keep) {
    for (int code = 1; code <= 6; code++) {
        EditBox* eb = BoxByCode(code);
        if (eb && eb != keep && eb->editing) CommitBoxByCode(code, true);
    }
}

static void CommitAllEdits() { CommitAllEditsExcept(nullptr); }

static void CancelAllEdits() {
    for (int code = 1; code <= 6; code++) {
        EditBox* eb = BoxByCode(code);
        if (eb && eb->editing) CommitBoxByCode(code, false);
    }
}

// 客户区尺寸以 GetClientRect 为准：WM_SIZE 里带的尺寸可能是“还没有滚动条”时的尺寸
// （本程序会在 WM_SIZE 里 UpdateScrollBars 加上滚动条，客户区随后会小 17 像素）
static void SyncClientSize(HWND hwnd) {
    RECT cr;
    if (!hwnd || !GetClientRect(hwnd, &cr)) return;
    int w = cr.right - cr.left, h = cr.bottom - cr.top;
    if (w <= 0 || h <= 0) return;
    g.curW = w;
    g.curH = h;
    SpeedBoxLayout(w, h, g.rcSpeedEdit, g.rcSpeedUp, g.rcSpeedDown);
    // v8：状态栏里的“编辑模式”和“另存…”按钮（排在倍速控件左边）
    {
        int top = g.rcSpeedEdit.top, bot = g.rcSpeedEdit.bottom;
        g.rcEditBtn.right = g.rcSpeedEdit.left - 40;     // 给“倍速”标签留出位置
        g.rcEditBtn.left = g.rcEditBtn.right - 96;
        g.rcEditBtn.top = top; g.rcEditBtn.bottom = bot;
        g.rcSaveAsBtn.right = g.rcEditBtn.left - 6;
        g.rcSaveAsBtn.left = g.rcSaveAsBtn.right - 60;
        g.rcSaveAsBtn.top = top; g.rcSaveAsBtn.bottom = bot;
        g.rcSaveBtn.right = g.rcSaveAsBtn.left - 4;
        g.rcSaveBtn.left = g.rcSaveBtn.right - 44;
        g.rcSaveBtn.top = top; g.rcSaveBtn.bottom = bot;
        // 编辑模式的三个按钮排在“保存”左边：点它们打开对应的修改界面（弹窗）
        if (g.editMode) {
            int x = g.rcSaveBtn.left - 6;
            g.rcBtnLoud.right = x; g.rcBtnLoud.left = x - 64;
            g.rcBtnLoud.top = top; g.rcBtnLoud.bottom = bot;
            x = g.rcBtnLoud.left - 4;
            g.rcBtnIns.right = x; g.rcBtnIns.left = x - 64;
            g.rcBtnIns.top = top; g.rcBtnIns.bottom = bot;
            x = g.rcBtnIns.left - 4;
            g.rcBtnComp.right = x; g.rcBtnComp.left = x - 64;
            g.rcBtnComp.top = top; g.rcBtnComp.bottom = bot;
            x = g.rcBtnComp.left - 4;
            g.rcBtnFmt.right = x; g.rcBtnFmt.left = x - 76;
            g.rcBtnFmt.top = top; g.rcBtnFmt.bottom = bot;
        } else {
            memset(&g.rcBtnComp, 0, sizeof(g.rcBtnComp));
            memset(&g.rcBtnIns, 0, sizeof(g.rcBtnIns));
            memset(&g.rcBtnLoud, 0, sizeof(g.rcBtnLoud));
            memset(&g.rcBtnFmt, 0, sizeof(g.rcBtnFmt));
        }
    }
}

// ---------------------------------------------------------------------------
// 9. 帮助窗口（Ctrl+H）
// ---------------------------------------------------------------------------
struct HelpLine { int indent; COLORREF color; const wchar_t* text; };

static const HelpLine kHelpLines[] = {
    { 0, RGB(125, 211, 252), L"【播放控制与发声规则】" },
    { 1, RGB(212, 224, 238), L"空格 — 播放 / 暂停；暂停后再按一次继续播放。只有按空格进入“播放”状态时才会发声：其它任何操作（移动帧、定位、拖动播放头、编辑、改倍速时若本来没在播放……）都不会发出声音；正在播放时做左右键 / 定位等动作会先把声音停掉（退出播放状态），要听新位置就再按一次空格。播放到曲尾会自动停止播放状态" },
    { 1, RGB(212, 224, 238), L"← / → — 光标帧后退 / 前进 1 帧（1 帧 = 1 ms 固定帧，1000 帧/秒），不发声，同时取消现有选择。↑ / ↓ — 光标帧前进 / 后退 5 秒；Home / End — 跳到曲首 / 曲尾（也都不发声）。编辑模式下：Ctrl + ← / → — 把相邻的一帧选为“单帧选区”；Ctrl + Shift + ← / → — 从当前帧起扩选 / 收缩一段帧（黄色上下边条表示选区）" },
    { 1, RGB(212, 224, 238), L"鼠标左键（按住可拖动）— 在主导频率 / 加权近似频率 / 响度横条上按下即把播放头（白线）移到指针处：按下瞬间立即停声（丢弃已排队的声音数据），拖动期间播放头连续、平滑地跟手移动、不开声音；松手后也不自动续播，要听就从新位置按空格。普通左键同时取消所有选择。“选中帧”（频谱条显示的那一帧）始终是播放头所在的那一帧。编辑模式下按住 Ctrl 再按左键才是“选择”（见下面【编辑模式】）；频谱条里的普通左键不动作" },
    { 1, RGB(212, 224, 238), L"倍速 — 状态栏右下角的输入框（0.01 ~ 4.00，默认 1.00，最慢 0.01 倍）。点一下进入编辑：框里保留当前数值，文字右对齐停在原位不会跳动；← / → 移动光标（按住 Shift 扩选）、Home / End 到两端、Backspace / Delete 删除、Ctrl+A 全选；也可以按住鼠标在框里拖过几个字符来选中（选中部分为蓝底白字），输入时把选中的文字替换掉、输入光标停在被替换的第一个字符处；在框内点一下或按方向键即取消选中，也可直接点数字中间定位光标。回车（或点别处、或按空格开始播放）即生效，右侧 ▲ / ▼ 每次 ±0.05。改完倍速立刻在当前播放位置生效（播放中直接换速不中断；暂停中按空格继续也用新倍速），不需要重新选帧。每次按空格播放都按框里的倍速" },
    { 1, RGB(212, 224, 238), L"倍速不会变调：用 WSOLA（波形相似叠加）时间伸缩重排采样点，只改快慢不改音高。输出侧每跳固定 11.6 ms，源侧的“理想起点”每跳精确推进 11.6 ms × 倍速，再在理想起点 ±Δ（Δ = 0.45 × |1 − 倍速| × 11.6 ms）内挑一段与上一窗自然延续最相似（归一化互相关最大）的波形来拼接；Δ 永远小于两者差的一半，所以既不会锁死在 1 倍速，也不会原地打转。倍速 = 1 时逐样本无损" },
    { 1, RGB(212, 224, 238), L"输入框通用 — 主页面的倍速框、曲线单位 n 框，以及弹窗里的频率 / 强度 / 插帧数 / 响度 dB 输入框都是同一款自绘输入框（行为完全一样，见上面倍速那段的说明）。输入框编辑中会屏蔽所有页面级快捷键（Ctrl+C/V/S/Z、Shift+=、M/N/F 等不会误触发），字符可正常输入。本程序窗口禁用输入法（相当于自动切成英文键盘）：直接打数字、小数点即可；频率 / 强度 / 响度框里还可以打负号" },
    { 0, RGB(0, 0, 0), L"" },
{ 0, RGB(125, 211, 252), L"【编辑模式（Ctrl + E，或点状态栏“编辑模式”按钮）】" },
    { 1, RGB(212, 224, 238), L"进入编辑 — 所有音频编辑只在编辑模式下有效。进入后状态栏“编辑模式”按钮变黄、页眉换成编辑快捷键提示，状态栏出现 [改分量…] [插无声…] [改响度…] [音频格式…] 四个按钮；所有修改都在独立弹窗里进行，主页面不放修改输入框。再按 Ctrl + E 或点按钮退出（取消所有选择）。非编辑模式下编辑快捷键全部不响应" },
    { 1, RGB(212, 224, 238), L"从零制作音频 — 未打开文件时的空音频（0 帧）也可以按 Ctrl + E 进入编辑模式：可先用 [音频格式…] 修改默认采样率 / 声道数（初始 44000 Hz 单声道），再用 [插无声…] / Shift + Insert 从第 1 帧开始插入无声帧，再用 Insert 给某一帧加频率分量、Enter 改数值、Ctrl + L 改响度；或按 Ctrl + I 直接插入一个音频文件作为起点。建立帧后 [保存] / [另存为…] 自动出现" },
    { 1, RGB(212, 224, 238), L"音频格式（采样率 / 声道数）— 编辑模式下点状态栏 [音频格式…] 按钮，在弹窗里填采样率（8000 ~ 192000，且必须是 1000 的整数倍，因为本程序固定 1 帧 = 1 ms、hop = 采样率 / 1000）和声道数（1 ~ 8，1 = 单声道、2 = 立体声）。确定后整段音频按原帧数重采样（Catmull-Rom 三次插值，时长不变）并转换声道（多声道→单声道取平均，多声道→立体声按奇偶声道混成左右，单声道→多声道复制到各声道），随后自动重新分析所有帧的频谱与分量、重建播放器；空音频只改默认格式，不产生帧。整个操作是一步撤销（Ctrl+Z 同时还原 PCM、采样率、声道数、分析与播放器），* 会随格式变化出现 / 消失。保存时 WAV 原样保留当前采样率与声道；MP3 编码器按 32 / 44.1 / 48 kHz 双声道输出，M4A 按 AAC 支持的采样率与 1 / 2 声道输出（不支持的格式会在导出时自动转换）" },
    { 1, RGB(212, 224, 238), L"选择原则 — 选什么都按住 Ctrl，且只在编辑模式里有效。同一时刻只选一种东西：一个频率分量，或者一段帧" },
    { 1, RGB(212, 224, 238), L"选分量 — Ctrl + 左键点“选中帧频谱”里的某根竖条：选中这个频率分量（黄色描边）；点空白处取消选中" },
    { 1, RGB(212, 224, 238), L"选一帧 — Ctrl + 左键点主导频率 / 加权近似频率 / 响度条：选中指针所在的那一帧（按住拖动可换帧）" },
    { 1, RGB(212, 224, 238), L"划选一段 — Ctrl + Shift + 左键按住拖动：从鼠标按下的那一帧开始，拖动时鼠标划过的帧全部选上（黄色上下边条）；Ctrl + ← / → 选相邻一帧；Ctrl + Shift + ← / → 逐帧扩缩；Ctrl + A 全选所有帧；Esc 取消全部选择" },
    { 1, RGB(212, 224, 238), L"改分量 — 选中分量后按 Enter（或点状态栏 [改分量…] 按钮 / Shift + Enter 预定位到强度）：打开“修改频率分量”弹窗，里面是当前选中分量的频率与强度输入框；回车确定后重新合成这一帧。范围：频率 1 ~ 10000 Hz，强度 -66 ~ 0 dBFS" },
    { 1, RGB(212, 224, 238), L"加分量 — Insert：给当前帧加一个频率分量，默认 1 Hz、0 dBFS（每帧最多 48 个）；加完自动选中它，可接着按 Enter / Shift + Enter 改数值" },
    { 1, RGB(212, 224, 238), L"删分量 — 选中分量后按 Delete 删掉它（没选分量时 Delete 才去删已选中的帧段；什么都没选就不动作，防误删）" },
    { 1, RGB(212, 224, 238), L"复制帧 — Ctrl + C：复制选中的一段帧（没选区就是当前帧）；复制成功后自动把刚复制的这段内容选中（黄色边条标出）" },
    { 1, RGB(212, 224, 238), L"粘贴帧 — Ctrl + V：把上次复制的帧插到当前帧之后（可重复粘贴）" },
    { 1, RGB(212, 224, 238), L"删除帧 — Ctrl + Delete：删除选中的一段帧（没选区就删当前帧），至少保留 1 帧" },
    { 1, RGB(212, 224, 238), L"插无声帧 — Shift + Insert（或点 [插无声…] 按钮）：打开“插入无声帧”弹窗，填帧数确定后在当前帧后插入这么多无声帧（空音频则从第 1 帧开始；1 帧 = 1 ms，无频率分量、响度最低），插完光标停在新插入的第一帧" },
    { 1, RGB(212, 224, 238), L"插音频文件 — Ctrl + I：选一个音频文件（mp3 / wav / m4a / flac 等），把它的全部音频插到当前帧之后（空音频则作为整段音频从第 1 帧开始）；自动转成当前曲子的采样率和声道数（声道多了取前几路、少了重复末声道，采样率不同用线性插值重采样），按 1 ms 对齐并做好 FFT 分析" },
    { 1, RGB(212, 224, 238), L"改变响度 — 编辑模式下按 Ctrl + L 或点状态栏 [改响度…] 按钮，打开“改变响度”弹窗：填起始帧、结束帧（都包含，1 帧 = 1 ms）和 dB 变化量（+ 更响 / − 更轻，范围 −60 ~ +24），弹窗里有 [填入当前帧] [填入选区] [填入全曲] 三个快捷按钮；确定后立即作用于播放，逐帧响度 / 峰值 / 主导与加权频率实时更新；削波或接近静音的帧会按新 PCM 精确重算。每次操作是一步撤销（Ctrl+Z 回到原样），* 标识按 PCM 指纹判断（改回原样自动消失）；保存后文件自然包含改动" },
    { 1, RGB(212, 224, 238), L"改完的效果 — 改分量后这一帧的 PCM 会用新分量重新合成（每个分量按 10^(dB/20)·sin(2πf·j/sr) 叠加，长度 1 帧 = 1 ms），再更新响度、主导频率（最强，平局取较大频率）和加权近似频率，播放听到的就是改后的这一帧；插 / 删 / 粘贴后播放器按新 PCM 重建，光标移到受影响的第一帧，没手动缩放过时视图自动适应新长度" },
    { 0, RGB(0, 0, 0), L"" },
    { 0, RGB(125, 211, 252), L"【文件 · 撤销 / 重做 · 另存 · * 标识】" },
    { 1, RGB(212, 224, 238), L"撤销 / 重做 — Ctrl + Z 撤销上一次编辑（改 / 加 / 删分量、改变响度、插无声帧、插音频文件、粘贴、删帧 各算一步）；Ctrl + Shift + Z（或 Ctrl + Y）重做；连续撤销可退回刚打开文件时的原始状态。历史合计超过 512 MB 时丢弃最老的非根快照（原始状态永远保留），最多 40 步。编辑完成后即使退出编辑模式，Ctrl+Z / Ctrl+Y 仍可使用" },
    { 1, RGB(212, 224, 238), L"打开新文件 — 启动时默认是一个空音频（0 帧），不会强制弹文件选择框；按 Ctrl + O 选择一个音频文件。当前音频已被编辑过（页眉有 *）时会先问：是 = 先保存当前文件（无法直接写回时会提示另存为）再打开；否 = 不保存直接打开；取消 = 什么都不做。新文件加载完成后视图回到全曲、不保留旧文件的撤销历史；打开失败也会回到空音频，可重新选择" },
    { 1, RGB(212, 224, 238), L"保存 / 另存为 — 状态栏有 [保存]（Ctrl+S）和 [另存为…] 两个按钮。Ctrl+S / [保存]：当前打开的是 WAV / MP3 / M4A 时原地保存回这个文件（未创建文件时弹出另存为创建并保存），保存成功后 * 消失；无法直接写回的格式会提示另存为。另存为只有按钮、没有快捷键（WAV / MP3 / M4A）：把当前项目另存到另一个文件，另存完成后仍保持原打开文件与修改状态，不切换文件，也不弹“另存成功”提示" },
    { 1, RGB(212, 224, 238), L"* 标识 — 页眉文件名后面和窗口标题里的 * 表示当前音频已经不同于“根音频”（最初打开的那个文件）：做过任何编辑就会出现，全部撤销回原始状态后自动消失" },
    { 1, RGB(212, 224, 238), L"关闭窗口 — 点右上角 × 或按 Alt + F4 时和 Ctrl + O 一样先检查：当前音频已编辑（有 *）且未保存时弹出提示：是 = 先保存当前文件，存好后关闭；否 = 不保存直接关闭；取消 = 不关闭。没有编辑过（无 *）则直接关闭，不再多问" },
    { 1, RGB(212, 224, 238), L"页眉右上角的提示 — 每条快捷键单独用一个浅白色小框框起，一行放不下时从最右边开始省略；文件名太长会在提示框左侧用“…”截断，两者不会重叠" },
    { 0, RGB(0, 0, 0), L"" },
    { 0, RGB(125, 211, 252), L"【视图与缩放】" },
    { 1, RGB(212, 224, 238), L"鼠标滚轮 — 上下滚动页面（看另外几条横条）；Ctrl + 鼠标滚轮 — 以鼠标所在位置为中心放大 / 缩小时间轴" },
    { 1, RGB(212, 224, 238), L"+ / - — 以时间轴中间为中心放大 / 缩小；F — 适应全曲（Fit）；A — 开关“自动跟随”（默认关；打开后播放时视图跟着播放头平滑滚动，与 PhiraEditor 的跟随效果一致：播放头到右侧留白（可见宽度 8%）处后视图跟着它连续挪动，不整页跳；再按 A 关掉）" },
    { 1, RGB(212, 224, 238), L"M — 切换主导频率条的纵轴模式（默认曲线；线性 ↔ 曲线，曲线公式见下方【四个横条的含义】）；N — 切换加权近似频率条的纵轴模式（默认也是曲线）" },
    { 1, RGB(212, 224, 238), L"窗口缩放 — 拖动窗口边框改变大小时，页眉、四个横条、标尺、状态栏和所有输入框都会按新的客户区尺寸重新排版；放不下的提示文字自动省略，不会越界或互相重叠。最小窗口 800×560" },
    { 0, RGB(0, 0, 0), L"" },
    { 0, RGB(125, 211, 252), L"【滑动条】" },
    { 1, RGB(212, 224, 238), L"右侧竖滑动条 — 四个横条的总高固定为可视区高度的 1.5 倍（窗口大小不变，所以要看全需要上下滚动）；PageUp / PageDown 翻页，也可拖动滑块或用滚轮" },
    { 1, RGB(212, 224, 238), L"底部横滑动条 — 时间轴放大后左右平移，查看曲子的其他位置" },
    { 0, RGB(0, 0, 0), L"" },
    { 0, RGB(125, 211, 252), L"【四个横条的含义】" },
    { 1, RGB(212, 224, 238), L"① 选中帧频谱：横轴是“选中帧”检测到的每一个频率，按从小到大排列，没出现的频率不显示；纵轴 = 该频率的强度（dBFS，-66 ~ 0）。竖条颜色由频率决定（蓝 = 低频，紫 = 高频）；竖条上写的是强度（不带单位），竖条下面一行写频率（Hz）" },
    { 1, RGB(212, 224, 238), L"② 主导频率时间线：横轴是时间，每帧一根竖条，竖条高度 = 该帧强度最高分量的频率大小（Hz）；若几个分量强度相同，取频率较大的那个；灰色短柱 = 该帧没有清晰分量（静音 / 纯噪声）。纵轴默认曲线（按 M 切到线性 / 切回曲线）" },
    { 1, RGB(212, 224, 238), L"　· 线性纵轴：高度比例 = 频率 ÷ 2000 Hz，刻度 0、500、1000、1500、2000 Hz 等间隔" },
    { 1, RGB(212, 224, 238), L"　· 曲线纵轴：先把频率换算成以 n·Hz 为单位的 f，即 f = 频率 ÷ n（n 在主导频率横条标题右侧的输入框里调，默认 270；用法和倍速框一样：点进去改数字，▲ / ▼ 每次 ±10，范围 1 ~ 100000）。高度比例 h(f) = (1/f)^(1/(f−1))；特判 f = 1（即频率正好是 n Hz）时取极限值 1/e ≈ 0.368。f→0 时 h→0，f→∞ 时 h→1，在 (0, +∞) 上单调递增，所以反解唯一" },
    { 1, RGB(212, 224, 238), L"　· 曲线纵轴的刻度在高度上均匀分布（每 10% 一条网格线），刻度旁的频率由 h(f) 反解得到，所以上下相邻刻度代表的频率差并不相等。举例（n = 270）：40 Hz → f ≈ 0.148 → h ≈ 0.106；270 Hz → f = 1 → 1/e ≈ 0.368；1 kHz → f ≈ 3.70 → ≈ 0.616；10 kHz → f ≈ 37.0 → ≈ 0.905" },
    { 1, RGB(212, 224, 238), L"③ 加权近似频率时间线（在主导频率下面）：横轴是时间，每帧一根竖条，竖条高度 = 该帧“近似频率” f = Σ(fᵢ × Aᵢ) ÷ ΣAᵢ —— 把这一帧每个分量的频率 fᵢ 按它的强度权重 Aᵢ = 10^(dBᵢ/20)（线性幅度）累加后再除以权重之和（强度加权平均）；灰色短柱 = 该帧没有分量。纵轴默认曲线（公式同上，曲线单位 n 与主导频率条共用，按 N 切换线性 0–2000 Hz / 曲线）" },
    { 1, RGB(212, 224, 238), L"④ 响度时间线：横轴是时间，每帧一根竖条，竖条高度 = 该帧 RMS 响度（dBFS，-48 ~ 0），颜色从绿到红表示由轻到响" },
    { 1, RGB(212, 224, 238), L"竖条与间距 — 主导频率、加权近似频率、响度三条里，每帧一根竖条占满自己的时间槽（槽的左右边界就是帧边界）。只有放大到竖条开始显示具体数值的程度（每帧 ≥ 12 像素）时，才把每根竖条所在槽的最右 1 像素留成白色分隔，所以此时相邻竖条之间至少隔 1 像素白缝，白缝也正好落在帧的分界上；没放大到这个程度时竖条是连续的、没有白缝。频谱条的竖条始终没有白缝" },
    { 1, RGB(212, 224, 238), L"数值 — 主导频率 / 加权近似频率 / 响度竖条足够宽（每帧 ≥ 12 像素）时在竖条上方写出具体数值（频率或 dB，不带单位），上方没空间就写在竖条内部顶端；频谱条竖条较多，横排放不下时把强度数字顺时针旋转 90° 竖着写在竖条内、左右居中" },
    { 1, RGB(212, 224, 238), L"白色竖线 = 播放头，只画在主导频率、加权近似频率、响度三条时间线上，不会进入选中帧频谱条里" },
    { 1, RGB(212, 224, 238), L"放大后每帧占一根竖条，竖条的左右边界就是这一帧的时间范围（相邻竖条的分界正好是两帧的分界）；缩小时每个像素列取该列内最响的一帧" },
    { 0, RGB(0, 0, 0), L"" },
    { 0, RGB(125, 211, 252), L"【加载过程】" },
    { 1, RGB(212, 224, 238), L"打开文件后窗口先出来，横条上方出现进度条：先解码（0–30%），再逐帧分析（30–100%）；分析时图形边算边长出来，期间可以照常滚动、缩放、定位" },
    { 0, RGB(0, 0, 0), L"" },
    { 0, RGB(125, 211, 252), L"【状态栏与颜色】" },
    { 1, RGB(212, 224, 238), L"状态栏依次显示：时间 / 总时长 · 当前帧主导频率（Hz）及其强度、该帧分量个数 · 加权近似频率（Hz） · 当前帧 RMS 响度与峰值响度 · 帧号。所有频率、音调都用 Hz 表示。状态文字用小号字体（12px）显示；音频很复杂、这一行窗口里装不下时，文字下面会出现一条横向拖动条：按住滑块左右拖动、点轨道空白翻页、或在状态栏上滚滚轮都能查看被挡住的部分" },
    { 0, RGB(0, 0, 0), L"" },
    { 0, RGB(125, 211, 252), L"【本帮助窗口】" },
    { 1, RGB(212, 224, 238), L"Ctrl+H — 打开 / 关闭本帮助；Esc 或 Enter — 关闭；鼠标滚轮或 PageUp / PageDown — 滚动帮助内容" },
};

// 按给定宽度排版帮助内容并返回总高度；draw=true 时同时绘制（y 坐标减去 scroll）
static int HelpLayout(HDC dc, int W, bool draw, int scroll, HBRUSH bgBrush) {
    (void)bgBrush;
    const int x0 = 24, x1 = W - 24, maxW = x1 - x0;
    int y = 16 - (draw ? scroll : 0);
    if (draw) {
        HGDIOBJ old = SelectObject(dc, g.fontTitle);
        SetTextColor(dc, RGB(230, 240, 250));
        SetBkMode(dc, TRANSPARENT);
        TextOutW(dc, x0, y, L"快捷键与界面说明", 8);
        SelectObject(dc, old);
    }
    y += 42;
    const int n = (int)(sizeof(kHelpLines) / sizeof(kHelpLines[0]));
    HGDIOBJ old = SelectObject(dc, g.fontUI);
    SetBkMode(dc, TRANSPARENT);
    for (int i = 0; i < n; i++) {
        const HelpLine& hl = kHelpLines[i];
        if (hl.text[0] == 0) { y += 10; continue; }
        int ix = x0 + hl.indent * 22;
        int w = maxW - hl.indent * 22;
        RECT mr; mr.left = 0; mr.top = 0; mr.right = w; mr.bottom = 0;
        DrawTextW(dc, hl.text, -1, &mr, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        int h = mr.bottom - mr.top;
        if (draw) {
            RECT tr; tr.left = ix; tr.top = y; tr.right = ix + w; tr.bottom = y + h + 2;
            SetTextColor(dc, hl.color);
            DrawTextW(dc, hl.text, -1, &tr, DT_WORDBREAK | DT_NOPREFIX | DT_NOCLIP);
        }
        y += h + 8;
    }
    if (draw) {
        HGDIOBJ old2 = SelectObject(dc, g.fontSmall);
        SetTextColor(dc, RGB(110, 130, 152));
        SetBkMode(dc, TRANSPARENT);
        const wchar_t* closeHint = L"按 Esc / Enter / Ctrl+H 关闭本窗口";
        TextOutW(dc, x0, y + 6, closeHint, (int)wcslen(closeHint));
        SelectObject(dc, old2);
    }
    SelectObject(dc, old);
    y += 8 + 24;
    return y + (draw ? scroll : 0);
}

static void RenderHelp(HDC dc, int W, int H) {
    RECT all; all.left = 0; all.top = 0; all.right = W; all.bottom = H;
    FillRect(dc, &all, g.brBg);
    HelpLayout(dc, W, true, g.helpScroll, g.brBg);
}

static void UpdateHelpScrollBar(HWND hwnd) {
    SCROLLINFO si;
    memset(&si, 0, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = g.helpContentH - 1;
    if (si.nMax < 0) si.nMax = 0;
    si.nPage = g.helpPageH;
    si.nPos = g.helpScroll;
    SetScrollInfo(hwnd, SB_VERT, &si, TRUE);
}

static void ClampHelpScroll() {
    int maxScroll = g.helpContentH - g.helpPageH;
    if (maxScroll < 0) maxScroll = 0;
    if (g.helpScroll < 0) g.helpScroll = 0;
    if (g.helpScroll > maxScroll) g.helpScroll = maxScroll;
}

static LRESULT CALLBACK HelpWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    (void)lp;
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE: {
        RECT cr; GetClientRect(hwnd, &cr);
        g.helpPageH = cr.bottom - cr.top;
        ClampHelpScroll();
        UpdateHelpScrollBar(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT cr; GetClientRect(hwnd, &cr);
        int W = cr.right > 0 ? cr.right : 1, H = cr.bottom > 0 ? cr.bottom : 1;
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, W, H);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);
        RenderHelp(mem, W, H);
        BitBlt(hdc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_VSCROLL: {
        SCROLLINFO si; memset(&si, 0, sizeof(si)); si.cbSize = sizeof(si); si.fMask = SIF_ALL;
        GetScrollInfo(hwnd, SB_VERT, &si);
        int pos = si.nPos;
        switch (LOWORD(wp)) {
        case SB_LINEUP:   pos -= 36; break;
        case SB_LINEDOWN: pos += 36; break;
        case SB_PAGEUP:   pos -= (int)(g.helpPageH * 0.9); break;
        case SB_PAGEDOWN: pos += (int)(g.helpPageH * 0.9); break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        case SB_TOP:      pos = 0; break;
        case SB_BOTTOM:   pos = g.helpContentH; break;
        }
        g.helpScroll = pos;
        ClampHelpScroll();
        UpdateHelpScrollBar(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        g.helpScroll -= (delta / 120) * 72;
        ClampHelpScroll();
        UpdateHelpScrollBar(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN: {
        bool ctrl = ((GetKeyState(VK_CONTROL) | GetAsyncKeyState(VK_CONTROL)) & 0x8000) != 0;
        if (wp == VK_ESCAPE || wp == VK_RETURN || (ctrl && wp == 'H')) { DestroyWindow(hwnd); return 0; }
        if (wp == VK_PRIOR) { g.helpScroll -= (int)(g.helpPageH * 0.9); ClampHelpScroll(); UpdateHelpScrollBar(hwnd); InvalidateRect(hwnd, nullptr, FALSE); }
        if (wp == VK_NEXT)  { g.helpScroll += (int)(g.helpPageH * 0.9); ClampHelpScroll(); UpdateHelpScrollBar(hwnd); InvalidateRect(hwnd, nullptr, FALSE); }
        if (wp == VK_UP)    { g.helpScroll -= 36; ClampHelpScroll(); UpdateHelpScrollBar(hwnd); InvalidateRect(hwnd, nullptr, FALSE); }
        if (wp == VK_DOWN)  { g.helpScroll += 36; ClampHelpScroll(); UpdateHelpScrollBar(hwnd); InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        g.helpWnd = nullptr;
        if (g.hwnd) SetFocus(g.hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void OpenHelp() {
    if (g.helpWnd) { SetForegroundWindow(g.helpWnd); return; }
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = HelpWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)(ULONG_PTR)IDC_ARROW);
        wc.lpszClassName = L"audio_analyzer_help_wnd";
        RegisterClassExW(&wc);
        registered = true;
    }
    int clientW = 900, clientH;
    // 量出内容总高度（用屏幕 DC + 当前字体）
    HDC sdc = GetDC(nullptr);
    int contentH = HelpLayout(sdc, clientW, false, 0, g.brBg);
    ReleaseDC(nullptr, sdc);
    g.helpContentH = contentH;
    int screenH = GetSystemMetrics(SM_CYSCREEN);
    int maxClientH = screenH - 140;
    if (maxClientH < 300) maxClientH = 300;
    clientH = contentH;
    if (clientH > maxClientH) clientH = maxClientH;
    g.helpScroll = 0;

    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    RECT wr; wr.left = 0; wr.top = 0; wr.right = clientW; wr.bottom = clientH;
    AdjustWindowRectEx(&wr, style, FALSE, 0);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    int wx = 0, wy = 0;
    HWND owner = g.hwnd ? g.hwnd : nullptr;
    if (g.hwnd) {
        RECT mr; GetWindowRect(g.hwnd, &mr);
        wx = mr.left + ((mr.right - mr.left) - ww) / 2;
        wy = mr.top + ((mr.bottom - mr.top) - wh) / 2;
    }
    if (wx < 0) wx = 0;
    if (wy < 0) wy = 0;
    g.helpPageH = clientH;
    g.helpWnd = CreateWindowExW(0, L"audio_analyzer_help_wnd", L"帮助 — 快捷键与界面说明", style,
                                wx, wy, ww, wh, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g.helpWnd) return;
    UpdateHelpScrollBar(g.helpWnd);
    ShowWindow(g.helpWnd, SW_SHOW);
    UpdateWindow(g.helpWnd);
    SetForegroundWindow(g.helpWnd);
    SetFocus(g.helpWnd);
}

// 启动默认 / 加载失败时回到“空音频”：一帧都没有，不弹文件选择框，用户随时可按 Ctrl+O 打开
static void InitEmptyAudioState() {
    HaltPlayback();
    g.player.Close();
    g.playerOK = false;
    g.playing = false; g.paused = false; g.dragging = false; g.dragMode = 0;
    g.speedBox.editing = false; g.nBox.editing = false;
    g.freqBox.editing = false; g.dbBox.editing = false; g.insBox.editing = false; g.loudBox.editing = false;
    g.audio = AudioData();
    g.frames.clear();
    g.comps.clear();
    g.compOffsets.clear();
    g.nFrames = 0;
    g.framesReady = 0;
    g.loadStage = 2;
    g.loadPermille = 1000;
    g.loadOk = true;
    g.loadErr.clear();
    // 空音频也有确定的默认格式（44000 Hz 单声道，1000 的整数倍 → 严格 1000 帧/秒），
    // 这样从零插入无声帧 / 音频文件时无需先打开文件；用户可在“音频格式…”中修改
    int nN = 1024, nHop = 44;
    ac_frame_params(44000, &nN, &nHop);
    g.sr = 44000; g.frameLen = nN; g.hop = nHop;
    g.audio.sampleRate = 44000;
    g.audio.channels = 1;
    g.audio.pcm.clear();
    g.compOffsets.assign(1, 0);
    g.curTime = 0.0;
    g.zoom = 1.0; g.scrollFrame = 0.0; g.vScroll = 0;
    g.autoFollow = false; g.userZoomed = false;
    g.selComp = -1; g.selCompFrame = -1; g.selA = g.selB = -1;
    g.clip = FrameClip();
    g.editMode = false;
    g.importedPaths.clear();
    g.modified = false;
    g.filePath.clear();
    g.fileName = L"空音频";
    g.statusScroll = 0;
    g.histIdx = 0;
    g.history.clear();
    HistoryInit();
    UpdateWindowTitle();
}

// ---------------------------------------------------------------------------
// 10. 主窗口过程
// ---------------------------------------------------------------------------
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g.hwnd = hwnd;
        InitResources();
        DisableImeForWindow(hwnd);     // v7：本窗口禁用输入法（相当于强制英文键盘，输入法候选条不会出现）
        g.speed = 1.0;
        g.domN = 270.0;
        g.insCount = 1.0;
        BoxEndEdit(g.speedBox);
        BoxEndEdit(g.nBox);
        BoxEndEdit(g.freqBox);
        BoxEndEdit(g.dbBox);
        BoxEndEdit(g.insBox);
        SyncClientSize(hwnd);
        SetTimer(hwnd, 1, 33, nullptr);
        return 0;

    case WM_SETFOCUS:
        DisableImeForWindow(hwnd);     // 重新拿回焦点时再确认一次（输入法可能被系统重新挂上）
        return 0;

    case WM_GETMINMAXINFO: {         // 最小窗口：保证 800×560 以上时布局永远完整
        MINMAXINFO* mmi = (MINMAXINFO*)lp;
        mmi->ptMinTrackSize.x = 800;
        mmi->ptMinTrackSize.y = 560;
        return 0;
    }

    case WM_SIZE:
        CommitAllEdits();              // 窗口尺寸变了：先把输入框里的内容提交，免得编辑态留在看不见的控件里
        SyncClientSize(hwnd);          // 以 GetClientRect 为准
        ClampScroll();
        ClampVScroll();
        UpdateScrollBars();            // 滚动条出现 / 消失会改客户区尺寸
        SyncClientSize(hwnd);
        ClampScroll();
        ClampVScroll();
        UpdateScrollBars();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_TIMER:
        OnTimer();
        return 0;

    case WM_APP_LOAD_DONE: {
        if ((LONG)lp != g_loadGen) return 0;      // v9：换文件后晚到的旧线程消息，忽略
        if (wp) {
            g.playerOK = OpenPlayer();   // 解码完成，此时才谈得上播放
            g.curTime = 0.0;
            g.vScroll = 0;
            g.zoom = 1.0; g.scrollFrame = 0.0;
            g.statusScroll = 0;                    // v13：换文件后状态栏文字滚回最左
            g.selComp = -1; g.selCompFrame = -1; g.selA = g.selB = -1;
            g.importedPaths.clear();
            g.clip = FrameClip();
            g.autoFollow = false;                  // v9：自动跟随默认关
            FitView();
            UpdateScrollBars();
            HistoryInit();                         // v8：把刚分析完的原音频记为根快照，清空撤销历史、去掉 *
            InvalidateRect(hwnd, nullptr, FALSE);
        } else {
            std::wstring msg = g.loadErr.empty() ? std::wstring(L"加载失败。") : g.loadErr;
            MessageBoxW(hwnd, msg.c_str(), L"音频分析器", MB_ICONERROR);
            InitEmptyAudioState();             // 打开失败不退出，回到空音频，可继续重新选择文件
            FitView(); UpdateScrollBars();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_VSCROLL: {
        View v = ComputeLayout(g.curW, g.curH);
        int maxV = v.virtualH - v.viewH;
        if (maxV < 0) maxV = 0;
        SCROLLINFO si; memset(&si, 0, sizeof(si)); si.cbSize = sizeof(si); si.fMask = SIF_ALL;
        GetScrollInfo(hwnd, SB_VERT, &si);
        int pos = si.nPos;
        switch (LOWORD(wp)) {
        case SB_LINEUP:   pos -= 44; break;
        case SB_LINEDOWN: pos += 44; break;
        case SB_PAGEUP:   pos -= (int)(si.nPage * 0.9); break;
        case SB_PAGEDOWN: pos += (int)(si.nPage * 0.9); break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        case SB_TOP:      pos = 0; break;
        case SB_BOTTOM:   pos = maxV; break;
        }
        if (pos < 0) pos = 0;
        if (pos > maxV) pos = maxV;
        g.vScroll = pos;
        UpdateScrollBars();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_HSCROLL: {
        View v = ComputeLayout(g.curW, g.curH);
        SCROLLINFO si; memset(&si, 0, sizeof(si)); si.cbSize = sizeof(si); si.fMask = SIF_ALL;
        GetScrollInfo(hwnd, SB_HORZ, &si);
        int pos = si.nPos;
        switch (LOWORD(wp)) {
        case SB_LINELEFT:  pos -= 44; break;
        case SB_LINERIGHT: pos += 44; break;
        case SB_PAGELEFT:  pos -= (int)v.plotW; break;
        case SB_PAGERIGHT: pos += (int)v.plotW; break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        case SB_LEFT:      pos = 0; break;
        case SB_RIGHT:     pos = si.nMax; break;
        }
        g.scrollFrame = pos / g.zoom;
        ClampScroll();
        UpdateScrollBars();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_PAINT: {
        SyncClientSize(hwnd);
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        int W = g.curW > 0 ? g.curW : 1, H = g.curH > 0 ? g.curH : 1;
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, W, H);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);
        Render(mem, W, H);
        BitBlt(hdc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_KEYDOWN: {
        bool ctrl = ((GetKeyState(VK_CONTROL) | GetAsyncKeyState(VK_CONTROL)) & 0x8000) != 0;
        bool shift = ((GetKeyState(VK_SHIFT) | GetAsyncKeyState(VK_SHIFT)) & 0x8000) != 0;
        // 输入框编辑中：回车 / Esc / Tab / 空格先走提交 / 取消 / 切换逻辑；方向键等交给正在编辑的那个框
        {
            int code = 0;
            EditBox* eb = EditingBox(&code);
            if (eb) {
                if (wp == VK_RETURN) { CommitAllEdits(); return 0; }
                if (wp == VK_ESCAPE) { CancelAllEdits(); return 0; }
                if (wp == VK_SPACE)  { CommitAllEdits(); TogglePlay(); return 0; }   // 空格：先应用再播放
                if (wp == VK_TAB) {            // Tab：提交当前输入框
                    g.swallowChar = 9;
                    CommitAllEdits();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                BoxKeyDown(*eb, wp, ctrl, shift);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;   // 输入框编辑中：屏蔽所有页面级快捷键（Ctrl+C/V/S、Shift+= 等不再干扰输入）
            }
        }
        if (ctrl && wp == 'H') { OpenHelp(); return 0; }
        if (ctrl && wp == 'E') { ToggleEditMode(); return 0; }        // v8：编辑模式 开 / 关
        if (ctrl && wp == 'S') { DoSave(); return 0; }                 // Ctrl+S：保存当前文件（未创建则创建并保存）
        if (ctrl && wp == 'O') { DoOpenNewFile(); return 0; }         // v9：打开新音频文件
        if (ctrl && wp == 'Z') { if (shift) DoRedo(); else DoUndo(); return 0; }   // 撤销 / 重做
        if (ctrl && wp == 'Y') { DoRedo(); return 0; }                            // 重做的别名（非编辑模式也可用）
        if (g.editMode) {
            // ---- v8：编辑模式下的编辑快捷键（都先停声、提交输入框） ----
            if (ctrl && wp == 'A')       {                                      // 全选所有帧
                g.selComp = -1; g.selCompFrame = -1;
                if (g.nFrames > 0) { g.selA = 0; g.selB = g.nFrames - 1; }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (ctrl && wp == 'C')       { DoCopyFrames(); return 0; }        // 复制选区帧（无选区 = 当前帧）
            if (ctrl && wp == 'V')       { DoPasteFrames(); return 0; }       // 粘贴到当前帧之后
            if (ctrl && wp == 'I')       { DoInsertFile(); return 0; }        // Ctrl+I：插入另一文件的全部音频
            if (ctrl && wp == 'L')       { OpenLoudEditDialog(); return 0; }   // Ctrl+L：打开“改变响度”弹窗
            if (ctrl && wp == VK_DELETE) { DoDeleteFrames(); return 0; }      // 删除选区帧（无选区 = 当前帧）
            if (shift && wp == VK_INSERT){ OpenInsertSilentDialog(); return 0; }  // Shift+Insert：打开“插无声帧”弹窗
            if (wp == VK_RETURN) {                                            // Enter / Shift+Enter：打开“改分量”弹窗
                g.swallowChar = 13;
                OpenCompEditDialog(shift);
                return 0;
            }
            if (wp == VK_INSERT) { DoAddComp(); return 0; }                   // 给当前帧加一个频率分量
            if (wp == VK_DELETE) { DoDeleteKey(); return 0; }                 // 删选中分量；没选分量就删选中的帧段
        }
        if (wp == VK_ESCAPE) {                                    // Esc：取消竖条选中 / 取消帧选区
            g.selComp = -1; g.selCompFrame = -1; g.selA = g.selB = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        switch (wp) {
        case VK_SPACE:  TogglePlay(); break;            // 唯一会开始发声的入口
        case VK_LEFT:
            if (g.editMode && ctrl) {                   // v8：Ctrl+← 选上一帧；Ctrl+Shift+← 扩选
                if (shift) ExtendFrameSelection(-1); else SelectFrameStep(-1);
                break;
            }
            g.selA = g.selB = -1;
            StepFrames(-1); break;
        case VK_RIGHT:
            if (g.editMode && ctrl) {
                if (shift) ExtendFrameSelection(+1); else SelectFrameStep(+1);
                break;
            }
            g.selA = g.selB = -1;
            StepFrames(+1); break;
        case VK_UP:     g.selA = g.selB = -1; SeekTo(g.curTime + 5.0); break;
        case VK_DOWN:   g.selA = g.selB = -1; SeekTo(g.curTime - 5.0); break;
        case VK_HOME:   g.selA = g.selB = -1; SeekTo(0.0); break;
        case VK_END:    g.selA = g.selB = -1; SeekTo(g.audio.Duration() - 0.05); break;
        case 'F':       FitView(); break;
        case 'A':       g.autoFollow = !g.autoFollow; break;
        case 'M':       NCommit(true); g.domMode = (g.domMode + 1) % 2; break;   // 主导频率纵轴：线性 ↔ 曲线（n·Hz）
        case 'N':       g.avgMode = (g.avgMode + 1) % 2; break;                 // 加权近似频率纵轴：线性 ↔ 曲线
        case VK_OEM_PLUS: case VK_ADD: {
            View v = ComputeLayout(g.curW, g.curH);
            ZoomAt(v.plotX0 + v.plotW / 2, 1.25);
            break;
        }
        case VK_OEM_MINUS: case VK_SUBTRACT: {
            View v = ComputeLayout(g.curW, g.curH);
            ZoomAt(v.plotX0 + v.plotW / 2, 0.8);
            break;
        }
        case VK_PRIOR: {   // PageUp：竖滑动条上翻一页
            View v = ComputeLayout(g.curW, g.curH);
            g.vScroll -= (int)(v.viewH * 0.9);
            ClampVScroll();
            UpdateScrollBars();
            break;
        }
        case VK_NEXT: {    // PageDown：竖滑动条下翻一页
            View v = ComputeLayout(g.curW, g.curH);
            g.vScroll += (int)(v.viewH * 0.9);
            ClampVScroll();
            UpdateScrollBars();
            break;
        }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lp);
        int y = GET_Y_LPARAM(lp);
        POINT pt; pt.x = x; pt.y = y;
        bool ctrl = ((GetKeyState(VK_CONTROL) | GetAsyncKeyState(VK_CONTROL)) & 0x8000) != 0;
        bool shift = ((GetKeyState(VK_SHIFT) | GetAsyncKeyState(VK_SHIFT)) & 0x8000) != 0;
        SyncClientSize(hwnd);
        View v = ComputeLayout(g.curW, g.curH);
        HDC dc = GetDC(hwnd);
        // 1) 倍速控件（状态栏右下）
        if (PtInRect(&g.rcSpeedUp, pt))   { SetSpeed(g.speed + 0.05); ReleaseDC(hwnd, dc); return 0; }
        if (PtInRect(&g.rcSpeedDown, pt)) { SetSpeed(g.speed - 0.05); ReleaseDC(hwnd, dc); return 0; }
        if (PtInRect(&g.rcSpeedEdit, pt)) {
            CommitAllEditsExcept(&g.speedBox);                         // 其它框互斥
            if (!g.speedBox.editing) BoxBeginEdit(g.speedBox, g.speed, SPEED_DEC, false, -1);   // 保留原文字
            int c = BoxCursorFromX(dc, g.speedBox, g.rcSpeedEdit, x);
            g.speedBox.cursor = c;
            g.speedBox.anchor = c;             // 按下 = 选区锚点；拖过字符形成蓝底选区，单击则无选区
            g.dragEdit = 1;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            ReleaseDC(hwnd, dc);
            return 0;
        }
        // 1.5) v13：状态栏信息文字的横向拖动条（滑块 / 轨道）
        {
            StatusScrollInfo q = GetStatusScrollInfo(dc, v);
            if (q.visible) {
                RECT hit = q.track;
                hit.left -= 4; hit.right += 4; hit.top -= 2; hit.bottom += 4;
                if (PtInRect(&hit, pt)) {
                    CommitAllEdits();
                    if (PtInRect(&q.thumb, pt)) {                 // 按住滑块：拖动查看
                        g.dragStatus = true;
                        g.dragStatusGrab = x - q.thumb.left;
                        g.dragStatusL = q.track.left;
                        g.dragStatusTravel = q.viewW - (q.thumb.right - q.thumb.left);
                        g.dragStatusMax = q.maxScroll;
                        SetCapture(hwnd);
                    } else {                                       // 点轨道空白：向该方向翻一页
                        int page = (int)(q.viewW * 0.8);
                        if (page < 40) page = 40;
                        g.statusScroll += (x < q.thumb.left) ? -page : page;
                        if (g.statusScroll < 0) g.statusScroll = 0;
                        if (g.statusScroll > q.maxScroll) g.statusScroll = q.maxScroll;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    ReleaseDC(hwnd, dc);
                    return 0;
                }
            }
        }
        // 2) 曲线单位 n 控件（主导频率标题带右端，仅曲线模式显示）
        RECT ne, nu, nd;
        if (DomNLayout(v, &ne, &nu, &nd)) {
            if (PtInRect(&nu, pt)) { NStep(+1); ReleaseDC(hwnd, dc); return 0; }
            if (PtInRect(&nd, pt)) { NStep(-1); ReleaseDC(hwnd, dc); return 0; }
            if (PtInRect(&ne, pt)) {
                CommitAllEditsExcept(&g.nBox);
                if (!g.nBox.editing) BoxBeginEdit(g.nBox, g.domN, DOMN_DEC, true, -1);
                int c = BoxCursorFromX(dc, g.nBox, ne, x);
                g.nBox.cursor = c;
                g.nBox.anchor = c;
                g.dragEdit = 2;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                ReleaseDC(hwnd, dc);
                return 0;
            }
        }
        // 2.5) v8：状态栏里的“编辑模式”“另存…”按钮
        if (PtInRect(&g.rcEditBtn, pt)) { ReleaseDC(hwnd, dc); ToggleEditMode(); return 0; }
        if (PtInRect(&g.rcSaveBtn, pt)) { ReleaseDC(hwnd, dc); DoSave(); return 0; }
        if (PtInRect(&g.rcSaveAsBtn, pt)) { ReleaseDC(hwnd, dc); DoSaveAs(); return 0; }
        if (g.editMode) {
            if (PtInRect(&g.rcBtnComp, pt)) { ReleaseDC(hwnd, dc); OpenCompEditDialog(false); return 0; }
            if (PtInRect(&g.rcBtnIns, pt))  { ReleaseDC(hwnd, dc); OpenInsertSilentDialog(); return 0; }
            if (PtInRect(&g.rcBtnLoud, pt)) { ReleaseDC(hwnd, dc); OpenLoudEditDialog(); return 0; }
            if (PtInRect(&g.rcBtnFmt, pt))  { ReleaseDC(hwnd, dc); OpenAudioFormatDialog(); return 0; }
        }
        // 2.6) 编辑模式：选中帧频谱标题带右侧的三个输入框（频率 / 强度 / 插帧数）
        SpecEditLayout(v);
        if (g.rcFreqEdit.right > g.rcFreqEdit.left) {
            int fi = CurrentFrameIndex();
            int ci = -1;
            bool hasSel = SelCompIdx(ci);
            bool inFreq = PtInRect(&g.rcFreqEdit, pt) != 0;
            if (inFreq || PtInRect(&g.rcDbEdit, pt)) {
                if (hasSel) {
                    EditBox* eb = inFreq ? &g.freqBox : &g.dbBox;
                    RECT* rc = inFreq ? &g.rcFreqEdit : &g.rcDbEdit;
                    CommitAllEditsExcept(eb);
                    if (!eb->editing) {
                        if (inFreq) BoxBeginEdit(g.freqBox, (double)g.comps[g.compOffsets[fi] + ci].freq, 2, true, -1);
                        else        BoxBeginEdit(g.dbBox, (double)g.comps[g.compOffsets[fi] + ci].db, 1, true, -1);
                    }
                    int c = BoxCursorFromX(dc, *eb, *rc, x);
                    eb->cursor = c;
                    eb->anchor = c;
                    g.dragEdit = inFreq ? 3 : 4;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                ReleaseDC(hwnd, dc);
                CommitAllEditsExcept(inFreq ? &g.freqBox : &g.dbBox);
                return 0;
            }
            if (PtInRect(&g.rcInsEdit, pt)) {
                CommitAllEditsExcept(&g.insBox);
                if (!g.insBox.editing) BoxBeginEdit(g.insBox, g.insCount, 0, false, -1);
                int c = BoxCursorFromX(dc, g.insBox, g.rcInsEdit, x);
                g.insBox.cursor = c;
                g.insBox.anchor = c;
                g.dragEdit = 5;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                ReleaseDC(hwnd, dc);
                return 0;
            }
        }
        // 2.7) v19：响度条标题带右侧的响度控件：增益框 / [本帧] / [选区] / [全曲]
        LoudEditLayout(v);
        if (g.rcLoudEdit.right > g.rcLoudEdit.left) {
            if (PtInRect(&g.rcLoudEdit, pt)) {
                CommitAllEditsExcept(&g.loudBox);
                if (!g.loudBox.editing) BoxBeginEdit(g.loudBox, g.loudDb, 1, true, -1);
                int c = BoxCursorFromX(dc, g.loudBox, g.rcLoudEdit, x);
                g.loudBox.cursor = c;
                g.loudBox.anchor = c;
                g.dragEdit = 6;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                ReleaseDC(hwnd, dc);
                return 0;
            }
            if (PtInRect(&g.rcLoudBtnFrame, pt)) {
                ReleaseDC(hwnd, dc);
                int fi = CurrentFrameIndex();
                if (fi >= 0 && fi < g.nFrames) ApplyLoudnessFromBox(fi, fi);
                return 0;
            }
            if (PtInRect(&g.rcLoudBtnSel, pt)) {
                ReleaseDC(hwnd, dc);
                if (g.selA >= 0 && g.selB >= 0) {
                    int sa = g.selA < g.selB ? g.selA : g.selB;
                    int sb = g.selA < g.selB ? g.selB : g.selA;
                    ApplyLoudnessFromBox(sa, sb);
                } else {
                    MessageBoxW(hwnd, L"还没有选区：在主导频率 / 响度条上按住 Ctrl+左键拖选（Ctrl+Shift+左键按帧锚点选段），再点“选区”。", L"改变响度", MB_OK | MB_ICONINFORMATION);
                }
                return 0;
            }
            if (PtInRect(&g.rcLoudBtnAll, pt)) {
                ReleaseDC(hwnd, dc);
                ApplyLoudnessFromBox(0, g.nFrames - 1);
                return 0;
            }
        }
        ReleaseDC(hwnd, dc);
        CommitAllEdits();                  // 点到别处：先把输入框里的内容用上
        // 3) 横条区域
        //    v8：普通左键（按住可拖）= 定位播放头（平滑跟手、不发声，同时取消选择）；
        //        编辑模式下 Ctrl + 左键 = 选择：频谱条上选竖条（频率分量），主导 / 响度条上选该帧；
        //        编辑模式下 Ctrl + Shift + 左键 = 从当前帧起选一段（拖到哪选到哪）；
        //        “选择什么都要加 Ctrl”。都不发声。
        bool inStrips = (y >= v.viewTop && y <= v.viewBottom);
        if (inStrips && x >= v.plotX0 - 2 && x <= v.plotX1 + 2) {
            SetFocus(hwnd);                // 点横条就把焦点收回主窗口，方向键才管用
            bool inSpec = (y >= v.rcSpec.top && y <= v.rcSpec.bottom);
            bool inSpecPlot = inSpec && y >= v.specPlotTop && y <= v.specBaseY + 2;
            bool inTimeline = (!inSpec && y >= v.rcDom.top && y <= v.rcLoud.bottom);
            if (g.editMode && ctrl && inSpecPlot) {
                SelectCompAtClientX(v, x);     // 选分量（点空白 / 没分量 = 取消选中）
                return 0;
            }
            if (inTimeline) {
                HaltPlayback();            // 立即静音：丢弃已排队的数据，并且不再自动续播
                g.dragging = true;
                SetCapture(hwnd);
                if (g.editMode && ctrl) {
                    g.selComp = -1; g.selCompFrame = -1;
                    if (shift) {           // Ctrl+Shift+左键：v9 以“鼠标按下的那一帧”为锚点，划过的帧都选上
                        double u = g.scrollFrame + (x - v.plotX0) / g.zoom;
                        int pressF = (int)floor(u);
                        if (pressF < 0) pressF = 0;
                        if (pressF > g.nFrames - 1) pressF = g.nFrames - 1;
                        g.selA = pressF; g.selB = pressF;
                        g.dragMode = 2;
                    } else {               // Ctrl+左键：选单帧（按住拖动换到别的帧）
                        g.dragMode = 1;
                    }
                } else {                   // 普通左键：定位播放头
                    g.selA = g.selB = -1;
                    g.selComp = -1; g.selCompFrame = -1;
                    g.dragMode = 0;
                }
                DragSeekToClientX(x);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            // 频谱条里的普通左键 / 非编辑模式下的 Ctrl+左键：不动作
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        int mx = GET_X_LPARAM(lp);
        if (g.dragStatus) {                 // v13：拖状态栏横向滚动条的滑块
            int off = mx - g.dragStatusGrab - g.dragStatusL;
            int maxS = g.dragStatusMax, travel = g.dragStatusTravel;
            int sc = 0;
            if (travel > 0 && maxS > 0) sc = (int)floor((double)off * maxS / travel + 0.5);
            if (sc < 0) sc = 0;
            if (sc > maxS) sc = maxS;
            if (sc != g.statusScroll) { g.statusScroll = sc; InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        }
        // 在输入框里按住拖动：扩展 / 收缩选区（蓝底）—— 所有同款输入框通用
        if (g.dragEdit) {
            EditBox* eb = BoxByCode(g.dragEdit);
            RECT* rc = BoxRectByCode(g.dragEdit);
            if (g.dragEdit == 2) {        // n 框位置随布局变，重新算一下
                View v = ComputeLayout(g.curW, g.curH);
                RECT nu, nd;
                DomNLayout(v, &g.rcNEdit, &nu, &nd);
            }
            if (eb && eb->editing && rc && rc->right > rc->left) {
                HDC dc = GetDC(hwnd);
                eb->cursor = BoxCursorFromX(dc, *eb, *rc, mx);
                ReleaseDC(hwnd, dc);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        if (g.dragging) DragSeekToClientX(mx);
        return 0;
    }

    case WM_CHAR: {                       // 所有同款自绘输入框的字符输入（数字、小数点、负号、退格）
        wchar_t ch = (wchar_t)wp;
        if (g.swallowChar) {              // v8：键盘打开输入框的那一次回车 / Tab，不要立刻又被当成输入框里的回车 / Tab
            int sc = g.swallowChar;
            g.swallowChar = 0;
            if ((int)ch == sc) return 0;
        }
        int code = 0;
        EditBox* eb = EditingBox(&code);
        if (!eb) return 0;
        if (ch == 13) { CommitAllEdits();  return 0; }
        if (ch == 27) { CancelAllEdits();  return 0; }
        int maxLen = 6;
        bool allowDot = true, allowMinus = false;
        switch (code) {
        case 1: maxLen = 7;  allowDot = true;  break;   // 倍速（如 1.25）
        case 2: maxLen = 10; allowDot = true;  break;   // n（如 100000）
        case 3: maxLen = 8;  allowDot = true;  break;   // 频率（如 10000.00）
        case 4: maxLen = 7;  allowDot = true; allowMinus = true; break;   // 强度（如 -12.5）
        case 5: maxLen = 5;  allowDot = false; break;   // 插帧数（整数 1..99999）
        case 6: maxLen = 7;  allowDot = true; allowMinus = true; break;   // 响度增益 dB（如 +3.0 / -6.0）
        }
        if (BoxChar(*eb, ch, maxLen, allowDot, allowMinus) && g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_LBUTTONUP:
        if (g.dragEdit) {
            EditBox* eb = BoxByCode(g.dragEdit);
            if (eb && eb->anchor == eb->cursor) eb->anchor = -1;      // 只是单击：不算选区
            g.dragEdit = 0;
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (g.dragStatus) {                // v13：松开状态栏横向滚动条的滑块
            g.dragStatus = false;
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        EndDragPlayhead();                 // 结束拖动（v7：松手后不自动发声）
        return 0;

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        POINT pt; pt.x = GET_X_LPARAM(lp); pt.y = GET_Y_LPARAM(lp);
        ScreenToClient(hwnd, &pt);
        bool ctrl = ((GetKeyState(VK_CONTROL) | GetAsyncKeyState(VK_CONTROL)) & 0x8000) != 0;
        CommitAllEdits();
        View v = ComputeLayout(g.curW, g.curH);
        // v13：指针在底部状态栏上滚滚轮 = 横向滚动状态信息文字（长信息查看用）
        if (pt.y >= v.rcStatus.top) {
            int pad = v.pad;
            int viewW = StatusTextRight(v.W) - pad;
            int maxS = g.statusTextW - viewW;
            if (maxS > 0) {
                int step = (int)(delta / 120.0 * 64.0);
                if (step == 0) step = delta > 0 ? 64 : -64;
                g.statusScroll -= step;
                if (g.statusScroll < 0) g.statusScroll = 0;
                if (g.statusScroll > maxS) g.statusScroll = maxS;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        if (ctrl) {
            ZoomAt(pt.x, delta > 0 ? 1.25 : 0.8);       // Ctrl+滚轮 = 缩放
        } else {
            int maxScroll = v.virtualH - v.viewH;
            if (maxScroll < 0) maxScroll = 0;
            int stepPx = (int)(delta / 120.0 * 64.0);   // 一格滚轮 = 64 像素
            int pos = g.vScroll - stepPx;
            if (pos < 0) pos = 0;
            if (pos > maxScroll) pos = maxScroll;
            g.vScroll = pos;
            UpdateScrollBars();
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_CLOSE: {
        // v10：直接关窗口（右上角 × / Alt+F4 / 任务栏关闭）前，和 Ctrl+O 一样先检查音频是否被编辑过
        CommitAllEdits();                    // 输入框里刚改完还没回车的内容先落账
        if (g.modified) {
            int r = MessageBoxW(hwnd,
                L"当前音频已经被编辑过（标题带 *），还没有保存。\n\n关闭窗口前要先保存吗？\n\n"
                L"“是”：先保存当前文件（无法直接写回时会提示另存为 WAV/MP3/M4A），保存好了再关闭\n"
                L"“否”：不保存直接关闭（编辑的内容会丢失）\n"
                L"“取消”：不关闭，回去继续编辑",
                L"关闭窗口", MB_YESNOCANCEL | MB_ICONQUESTION);
            if (r == IDCANCEL) return 0;
            if (r == IDYES && !DoSave()) return 0;   // 保存 / 另存对话框里点了取消：不关
        }
        DestroyWindow(hwnd);
        return 0;
    }

    case WM_DESTROY:
        KillTimer(hwnd, 1);
        if (g.helpWnd) { DestroyWindow(g.helpWnd); g.helpWnd = nullptr; }
        if (g.loader) {                       // 让后台线程收工，别在它还在写 g.frames 时清资源
            g_abortLoad = 1;
            WaitForSingleObject(g.loader, 8000);
            CloseHandle(g.loader);
            g.loader = nullptr;
        }
        g.hwnd = nullptr;
        g.player.Close();
        DestroyResources();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// 11. CSV 导出（--dump）
// ---------------------------------------------------------------------------
static void ConsolePrint(const std::string& s) {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
        if (h && h != INVALID_HANDLE_VALUE) { DWORD w = 0; WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr); }
        FreeConsole();
    }
}

static bool WriteCsv(const std::wstring& path) {
    std::string out;
    out.reserve((size_t)g.nFrames * 64 + 512);
    char line[256];
    snprintf(line, sizeof line, "# sample_rate=%d channels=%u hop=%d frame_len=%d frames=%d\n",
             g.sr, g.audio.channels, g.hop, g.frameLen, g.nFrames);
    out += line;
    out += "time_s,dominant_hz,dominant_dbfs,rms_dbfs,peak_dbfs,avg_hz\n";
    for (int i = 0; i < g.nFrames; i++) {
        const FrameInfo& fi = g.frames[i];
        double t = TimeOfFrameD((double)i);
        snprintf(line, sizeof line, "%.3f,%.2f,%.2f,%.2f,%.2f,%.2f\n",
                 t, fi.domFreq, fi.domFreq > 0.0f ? fi.domDb : -120.0f, fi.db, fi.peakDb, fi.avgFreq);
        out += line;
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, out.data(), (DWORD)out.size(), &written, nullptr);
    CloseHandle(h);
    return ok && written == (DWORD)out.size();
}

// ---------------------------------------------------------------------------
// 13. 后台加载线程：先解码（0–30%），再逐帧分析（30–100%），全程汇报进度
// ---------------------------------------------------------------------------
static DWORD WINAPI LoadThreadProc(LPVOID param) {
    LoadParams* lpar = (LoadParams*)param;
    std::wstring path = lpar->path;
    LONG gen = lpar->gen;
    delete lpar;

    g.loadStage = 0;
    g.loadPermille = 0;
    g.framesReady = 0;
    g.loadOk = false;
    g.loadErr.clear();

    bool ok = true;
    {
        std::wstring err;
        if (!DecodeAudio(path.c_str(), g.audio, err, &g.loadPermille)) {
            g.loadErr = err;
            ok = false;
        }
    }
    if (ok) {
        g.loadStage = 1;
        g.loadPermille = 300;
        if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
        AnalyzeAudio();
        ok = (int)g.framesReady >= g.nFrames;
    }

    g.loadOk = ok;
    g.loadStage = ok ? 2 : 3;
    g.loadPermille = ok ? 1000 : (int)g.loadPermille;
    if (g.hwnd) PostMessageW(g.hwnd, WM_APP_LOAD_DONE, ok ? 1 : 0, (LPARAM)gen);
    return 0;
}

// ---------------------------------------------------------------------------
// 14. 入口
// ---------------------------------------------------------------------------
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR lpCmd, int nShow) {
    (void)hPrev; (void)lpCmd;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring inPath, dumpPath;
    bool dump = false;
    if (argv) {
        for (int i = 1; i < argc; i++) {
            if (wcscmp(argv[i], L"--dump") == 0 && i + 1 < argc) { dump = true; dumpPath = argv[++i]; }
            else if (inPath.empty()) inPath = argv[i];
        }
        LocalFree(argv);
    }

    if (dump && inPath.empty()) {
        ConsolePrint("missing input\n");
        return 1;
    }

    if (dump) {
        // ---- 导出模式：不需要界面，同步做完就走 ----
        std::wstring err;
        DWORD t0 = GetTickCount();
        if (!DecodeAudio(inPath.c_str(), g.audio, err)) {
            ConsolePrint("decode failed\n");
            return 1;
        }
        DWORD t1 = GetTickCount();
        AnalyzeAudio();
        DWORD t2 = GetTickCount();
        bool ok = WriteCsv(dumpPath);
        char msg[512];
        snprintf(msg, sizeof msg,
            "file: %s\nsample_rate: %u, channels: %u, duration: %.2f s, frames: %d (hop %.1f ms, window %.1f ms)\ndecode: %.0f ms, analyze: %.0f ms\ncsv: %s\n",
            ok ? "ok" : "fail", g.audio.sampleRate, g.audio.channels, g.audio.Duration(), g.nFrames,
            1000.0 * g.hop / g.sr, 1000.0 * g.frameLen / g.sr,
            (double)(t1 - t0), (double)(t2 - t1), ok ? "written" : "write error");
        ConsolePrint(msg);
        return ok ? 0 : 2;
    }

    // ---- 界面模式：无参数启动时显示空音频（不强制选文件），之后可随时 Ctrl+O 打开；有参数则直接加载 ----
    if (inPath.empty()) {
        InitEmptyAudioState();
    } else {
        g.filePath = inPath;
        g.fileName = BaseName(inPath);
    }

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)(ULONG_PTR)IDC_ARROW);
    wc.lpszClassName = L"audio_analyzer_wnd";
    if (!RegisterClassExW(&wc)) return 1;

    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    int cw = 1360; if (cw > sw - 60) cw = sw - 60;
    int chh = 820; if (chh > sh - 90) chh = sh - 90;
    if (cw < 640) cw = 640;
    if (chh < 420) chh = 420;
    RECT wr; wr.left = 0; wr.top = 0; wr.right = cw; wr.bottom = chh;
    DWORD style = WS_OVERLAPPEDWINDOW | WS_VSCROLL | WS_HSCROLL | WS_CLIPCHILDREN;
    AdjustWindowRectEx(&wr, style, FALSE, 0);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    int wx = (sw - ww) / 2, wy = (sh - wh) / 2;
    if (wy < 0) wy = 0;

    std::wstring title = g.fileName + L" - 音频分析器";
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, title.c_str(), style, wx, wy, ww, wh,
                                nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return 1;

    RECT cr; GetClientRect(hwnd, &cr);
    g.curW = cr.right - cr.left;
    g.curH = cr.bottom - cr.top;
    g.vScroll = 0;
    FitView();
    if (g.nFrames <= 0) { g.zoom = 1.0; g.scrollFrame = 0.0; }
    UpdateScrollBars();

    ShowWindow(hwnd, nShow ? nShow : SW_SHOW);
    UpdateWindow(hwnd);

    // 窗口已经显示出来了，这时才开线程干活（空音频不启动加载线程）
    g_loadGen = 0;
    if (!inPath.empty()) {
        LoadParams* lp = new LoadParams();
        lp->path = inPath; lp->gen = 0;
        g.loader = CreateThread(nullptr, 0, LoadThreadProc, lp, 0, nullptr);
        if (!g.loader) {
            delete lp;
            std::wstring err;
            if (!DecodeAudio(inPath.c_str(), g.audio, err)) {
                MessageBoxW(hwnd, err.c_str(), L"音频分析器", MB_ICONERROR);
                InitEmptyAudioState();
                FitView(); UpdateScrollBars();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else {
                AnalyzeAudio();
                g.playerOK = OpenPlayer();
                FitView();
                UpdateScrollBars();
                HistoryInit();
            }
        }
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}