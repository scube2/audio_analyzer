// ============================================================================
//  audio_core.cpp — 音频分析核心 DLL 的实现（纯 Win32 + 运行时加载 Media Foundation）
//
//  编译为 audio_core.dll：
//    g++ -O2 -std=c++11 -Wall -Wextra -shared audio_core.cpp -o audio_core.dll
//        -static-libgcc -static-libstdc++ -Wl,--out-implib,libaudio_core.a
// ============================================================================
#ifndef AUDIO_CORE_BUILD
#define AUDIO_CORE_BUILD
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define INITGUID
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include <algorithm>

#include "audio_core.h"

static const double PI_D = 3.14159265358979323846;

// ---------------------------------------------------------------------------
// 1. Media Foundation 动态加载（不依赖导入库，Vista 及以上系统自带的 mfplat / mfreadwrite）
// ---------------------------------------------------------------------------
typedef HRESULT (STDMETHODCALLTYPE *PFN_MFStartup)(ULONG, DWORD);
typedef HRESULT (STDMETHODCALLTYPE *PFN_MFShutdown)(void);
typedef HRESULT (STDMETHODCALLTYPE *PFN_MFCreateMediaType)(IMFMediaType**);
typedef HRESULT (STDMETHODCALLTYPE *PFN_MFCreateSourceReaderFromURL)(LPCWSTR, IMFAttributes*, IMFSourceReader**);

static HMODULE g_hMFPlat = nullptr, g_hMFRw = nullptr;
static PFN_MFStartup                  g_pMFStartup = nullptr;
static PFN_MFShutdown                 g_pMFShutdown = nullptr;
static PFN_MFCreateMediaType          g_pMFCreateMediaType = nullptr;
static PFN_MFCreateSourceReaderFromURL g_pMFCreateSourceReaderFromURL = nullptr;

static bool InitMediaFoundation() {
    if (!g_hMFPlat) g_hMFPlat = LoadLibraryW(L"mfplat.dll");
    if (!g_hMFRw)   g_hMFRw   = LoadLibraryW(L"mfreadwrite.dll");
    if (!g_hMFPlat || !g_hMFRw) return false;
    g_pMFStartup = (PFN_MFStartup)(void*)GetProcAddress(g_hMFPlat, "MFStartup");
    g_pMFShutdown = (PFN_MFShutdown)(void*)GetProcAddress(g_hMFPlat, "MFShutdown");
    g_pMFCreateMediaType = (PFN_MFCreateMediaType)(void*)GetProcAddress(g_hMFPlat, "MFCreateMediaType");
    g_pMFCreateSourceReaderFromURL = (PFN_MFCreateSourceReaderFromURL)(void*)GetProcAddress(g_hMFRw, "MFCreateSourceReaderFromURL");
    if (!g_pMFStartup || !g_pMFShutdown || !g_pMFCreateMediaType || !g_pMFCreateSourceReaderFromURL) return false;
    return SUCCEEDED(g_pMFStartup(MF_VERSION, MFSTARTUP_FULL));
}

static void ShutdownMediaFoundation() {
    if (g_pMFShutdown) g_pMFShutdown();
    if (g_hMFRw)   { FreeLibrary(g_hMFRw);   g_hMFRw = nullptr; }
    if (g_hMFPlat) { FreeLibrary(g_hMFPlat); g_hMFPlat = nullptr; }
}

static void SetErr(wchar_t* err, int cap, const wchar_t* s) {
    if (!err || cap <= 0) return;
    int n = 0;
    if (s) { for (; s[n] && n < cap - 1; n++) err[n] = s[n]; }
    err[n] = 0;
}

// ---------------------------------------------------------------------------
// 2. 解码：音频文件 → 16 位交错 PCM
// ---------------------------------------------------------------------------
extern "C" int ac_decode(const wchar_t* path, AcAudio* out, wchar_t* err, int errCap,
                         AcProgressFn progress, void* user) {
    if (out) memset(out, 0, sizeof(*out));
    if (err && errCap > 0) err[0] = 0;
    if (!out || !path) return 0;

    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool comOwned = (hrCo == S_OK || hrCo == S_FALSE);
    if (!InitMediaFoundation()) {
        SetErr(err, errCap, L"无法初始化 Media Foundation（需要 Windows Vista 及以上）。");
        if (comOwned) CoUninitialize();
        return 0;
    }

    std::vector<int16_t> pcm;
    UINT32 outCh = 0, outSr = 0;
    bool ok = false;
    IMFSourceReader* reader = nullptr;
    HRESULT hr = g_pMFCreateSourceReaderFromURL(path, nullptr, &reader);
    if (FAILED(hr) || !reader) {
        SetErr(err, errCap, L"无法打开该文件（Media Foundation 读取失败，可能不是音频文件）。");
    } else {
        for (;;) {
            IMFMediaType* mt = nullptr;
            if (FAILED(g_pMFCreateMediaType(&mt)) || !mt) { SetErr(err, errCap, L"创建媒体类型失败。"); break; }
            mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            mt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            mt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, mt);
            mt->Release();
            if (FAILED(hr)) { SetErr(err, errCap, L"系统解码器无法把该文件转换为 PCM（格式不受支持）。"); break; }

            IMFMediaType* cur = nullptr;
            hr = reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur);
            if (FAILED(hr) || !cur) { SetErr(err, errCap, L"读取解码输出格式失败。"); break; }
            UINT32 ch = 0, sr = 0, bits = 0;
            cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
            cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
            cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
            cur->Release();
            if (ch == 0 || sr == 0 || bits != 16) { SetErr(err, errCap, L"解码输出不是 16 位 PCM，暂不支持。"); break; }
            outCh = ch;
            outSr = sr;

            // 总时长（100ns 单位）→ 估算解码进度
            double durSec = 0.0;
            {
                PROPVARIANT pv;
                memset(&pv, 0, sizeof(pv));
                HRESULT hd = reader->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv);
                if (SUCCEEDED(hd) && pv.vt == VT_UI8) durSec = (double)pv.uhVal.QuadPart / 1.0e7;
            }
            const size_t expectedBytes = (size_t)(durSec * (double)sr * (double)ch * 2.0);

            bool readOk = false;
            for (;;) {
                DWORD flags = 0;
                IMFSample* sample = nullptr;
                hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, nullptr, &sample);
                if (FAILED(hr)) { SetErr(err, errCap, L"读取音频样本时出错。"); break; }
                if (sample) {
                    IMFMediaBuffer* buf = nullptr;
                    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                        BYTE* p = nullptr; DWORD len = 0;
                        if (SUCCEEDED(buf->Lock(&p, nullptr, &len)) && p && len > 0) {
                            size_t old = pcm.size();
                            size_t add = len / 2;
                            pcm.resize(old + add);
                            memcpy(&pcm[old], p, add * 2);
                            buf->Unlock();
                        }
                        buf->Release();
                    }
                    sample->Release();
                    if (progress && expectedBytes > 0) {
                        // v19：解码进度统一汇报 0..1000（千分比）；没读到结尾前最高只报 990，避免提前到 100% 后卡住再跳
                        int pm = (int)((double)(pcm.size() * 2) / (double)expectedBytes * 1000.0);
                        if (pm > 990) pm = 990;
                        if (pm < 0) pm = 0;
                        progress(user, pm);
                    }
                }
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { readOk = true; break; }
            }
            if (readOk && pcm.empty()) SetErr(err, errCap, L"文件里没有解出音频数据。");
            ok = readOk && !pcm.empty();
            break;
        }
        reader->Release();
    }

    ShutdownMediaFoundation();
    if (comOwned) CoUninitialize();

    if (ok) {
        size_t bytes = pcm.size() * sizeof(int16_t);
        int16_t* buf = (int16_t*)malloc(bytes);
        if (!buf) { SetErr(err, errCap, L"内存不足。"); return 0; }
        memcpy(buf, &pcm[0], bytes);
        out->pcm = buf;
        out->channels = (int)outCh;
        out->sampleRate = (int)outSr;
        out->frameCount = (int)(pcm.size() / outCh);
        if (progress) progress(user, 1000);
        return 1;
    }
    return 0;
}

extern "C" void ac_free_audio(AcAudio* a) {
    if (!a) return;
    if (a->pcm) free(a->pcm);
    memset(a, 0, sizeof(*a));
}

// ---------------------------------------------------------------------------
// 3. 帧分析器
// ---------------------------------------------------------------------------
// 说明：原全局 FFT 已并入 AcAnalyzer::FFT（长度固定为 N、表预计算，每帧不再重复 cos/sin）。
// 归一化 Hann 窗的连续幅度谱：h(d) = sin(pi d) / (2 pi d (1 - d^2))，h(0) = 0.5，在 |d|<1 内恒正
static double HannKernel(double d) {
    double ad = fabs(d);
    if (ad < 1e-7) return 0.5;
    if (fabs(ad - 1.0) < 1e-6) return 0.25;
    return sin(PI_D * d) / (2.0 * PI_D * d * (1.0 - d * d));
}


extern "C" void ac_frame_params(int sampleRate, int* frameLen, int* hop) {
    int sr = sampleRate > 0 ? sampleRate : 44100;
    int N = 1024;
    while (N < sr * 0.04) N <<= 1;            // 窗长约 40~46 ms，且为 2 的幂
    int h = sr / 1000; if (h < 1) h = 1;      // 步长 1 ms（每秒 1000 帧，高精度分析帧）
    if (frameLen) *frameLen = N;
    if (hop) *hop = h;
}

struct AcAnalyzer {
    int sr, N, hop, kMin, kMax, totalSamples;
    double binHz, sumWin;
    std::vector<float> win, x, re, im, mag, mono;
    // 性能优化：预先算好的位反转表与旋转因子表（避免每帧每级重复 cos/sin 与递推）
    std::vector<int> bitrev;
    std::vector<float> wTabRe, wTabIm;    // wTab[k] = e^{-i·2πk/N}, k = 0 .. N/2-1（float，SSE 并行）
    std::vector<AcComp> compBuf;          // 复用的分量暂存区（避免每帧 new/delete）

    AcAnalyzer() : sr(0), N(0), hop(0), kMin(0), kMax(0), totalSamples(0), binHz(0), sumWin(0) {}

    // 原地基 2 FFT（长度 = N，位反转 + 预计算旋转因子）
    void FFT(float* re, float* im, bool inverse) {
        const int n = N;
        for (int i = 0; i < n; i++) {
            int j = bitrev[i];
            if (i < j) {
                float t = re[i]; re[i] = re[j]; re[j] = t;
                t = im[i]; im[i] = im[j]; im[j] = t;
            }
        }
        const float sign = inverse ? 1.0f : -1.0f;
        for (int len = 2; len <= n; len <<= 1) {
            const int half = len >> 1;
            const int step = n / len;
            for (int i = 0; i < n; i += len) {
                for (int j = 0, idx = 0; j < half; j++, idx += step) {
                    const float wr = wTabRe[idx];
                    const float wi = sign * wTabIm[idx];
                    const int a = i + j, b = a + half;
                    const float ur = re[a], ui = im[a];
                    const float vr = re[b] * wr - im[b] * wi;
                    const float vi = re[b] * wi + im[b] * wr;
                    re[a] = ur + vr; im[a] = ui + vi;
                    re[b] = ur - vr; im[b] = ui - vi;
                }
            }
        }
        if (inverse) {
            float inv = 1.0f / n;
            for (int i = 0; i < n; i++) { re[i] *= inv; im[i] *= inv; }
        }
    }

    void Init(const int16_t* pcm, int frameCount, int channels, int sr_, int N_, int hop_) {
        sr = sr_; N = N_; hop = hop_;
        int ch = channels > 0 ? channels : 1;
        totalSamples = frameCount;
        mono.resize((size_t)(totalSamples > 0 ? totalSamples : 0));
        for (int i = 0; i < totalSamples; i++) {
            float s = 0;
            for (int c = 0; c < ch; c++) s += pcm[(size_t)i * ch + c];
            mono[i] = s / (ch * 32768.0f);
        }
        binHz = (double)sr / N;
        kMin = (int)ceil(AC_F_MIN_HZ / binHz);  if (kMin < 1) kMin = 1;
        kMax = (int)floor(AC_F_MAX_HZ / binHz); if (kMax > N / 2 - 1) kMax = N / 2 - 1;
        win.resize(N); sumWin = 0.0;
        for (int j = 0; j < N; j++) {
            win[j] = (float)(0.5 - 0.5 * cos(2.0 * PI_D * j / (N - 1)));
            sumWin += win[j];
        }
        x.resize(N); re.resize(N); im.resize(N); mag.resize(N / 2 + 1);
        // ---- 预计算位反转表与旋转因子表（只做一次，之后每帧 FFT 直接查表）----
        bitrev.resize(N);
        int bits = 0; while ((1 << bits) < N) bits++;
        for (int i = 0; i < N; i++) {
            int r = 0;
            for (int b = 0; b < bits; b++) if (i & (1 << b)) r |= 1 << (bits - 1 - b);
            bitrev[i] = r;
        }
        wTabRe.resize(N / 2); wTabIm.resize(N / 2);
        for (int k = 0; k < N / 2; k++) {
            double ang = -2.0 * PI_D * k / N;
            wTabRe[k] = (float)cos(ang);
            wTabIm[k] = (float)sin(ang);
        }
        compBuf.reserve(AC_MAX_COMPS + 8);
    }

    // 分析第 i 帧（窗起点 i*hop）：填 fi；tmp 输出分量（按频率升序，最多 AC_MAX_COMPS 个）
    void Frame(int i, AcFrame& fi, std::vector<AcComp>& tmp) {
        tmp.clear();
        const long long s0 = (long long)i * hop;
        double sumSq = 0, peak = 0;
        for (int j = 0; j < N; j++) {
            float v = (s0 + j < totalSamples) ? mono[(size_t)(s0 + j)] : 0.0f;
            x[j] = v;
            sumSq += (double)v * v;
            double av = fabs((double)v);
            if (av > peak) peak = av;
        }
        double rms = sqrt(sumSq / N);
        memset(&fi, 0, sizeof(fi));
        fi.rms = (float)rms;
        fi.db = (float)(rms > 1e-6 ? 20.0 * log10(rms) : -120.0);
        fi.peakDb = (float)(peak > 1e-6 ? 20.0 * log10(peak) : -120.0);
        fi.domFreq = 0.0f;
        fi.domDb = -120.0f;
        fi.avgFreq = 0.0f;
        fi.onset = 0;

        if (fi.db < -70.0f) return;      // 近乎静音：没有分量，跳过 FFT

        // ---- 加窗 + FFT + 单边幅度谱（正弦峰值幅度，满幅 1.0 → 0 dBFS）----
        for (int j = 0; j < N; j++) { re[j] = x[j] * win[j]; im[j] = 0.0f; }
        FFT(&re[0], &im[0], false);
        double frameMaxM = 0.0;
        for (int k = kMin - 1; k <= kMax + 1; k++) {
            double m = sqrt((double)re[k] * re[k] + (double)im[k] * im[k]) * 2.0 / sumWin;
            mag[k] = (float)m;
            if (k >= kMin && k <= kMax && m > frameMaxM) frameMaxM = m;   // 先找最大幅度，最后只算一次 log
        }
        double frameMaxDb = 20.0 * log10(frameMaxM > 1e-9 ? frameMaxM : 1e-9);

        // ---- 找谱峰：局部最大 + 不低于帧最大 30 dB（Hann 第一旁瓣 -31.5 dB 会被自然排除）----
        double floorDb = frameMaxDb - 30.0;
        if (floorDb < -66.0) floorDb = -66.0;
        for (int k = kMin; k <= kMax; k++) {
            // 右边界用 >=：平顶时取较大的 k（频率大者），和“同强度取较大频率”一致
            if (!(mag[k] > mag[k - 1] && mag[k] >= mag[k + 1])) continue;
            double a = mag[k - 1], b = mag[k], c = mag[k + 1];
            // Hann 窗精确插值：真实频率在 (k + delta)，|X[k+m]| ∝ |h(delta - m)|；
            // 用 ln(c/a) = ln|h(delta-1)| - ln|h(delta+1)| 牛顿迭代解 delta
            double delta = 0.0;
            {
                bool okSolve = (a > 1e-12 && c > 1e-12);
                double lnRatio = okSolve ? log(c / a) : 0.0;
                // 性能优化：|h(δ−1)| / |h(δ+1)| 的 sin 项相消，化简为有理式
                //   h(δ−1)/h(δ+1) = (δ+1)(δ+2) / ((1−δ)(2−δ))
                // 所以牛顿迭代 F(δ) = ln(该比值) − ln(c/a)，F'(δ) = 1/(δ+1)+1/(δ+2)+1/(1−δ)+1/(2−δ)，
                // 每次迭代只要 1 次 log + 5 次除法（原来要 4 次 sin + 4 次 log），精度相同。
                for (int it = 0; it < 16 && okSolve; it++) {
                    double num = (delta + 1.0) * (delta + 2.0);
                    double den = (1.0 - delta) * (2.0 - delta);
                    if (!(num > 1e-12) || !(den > 1e-12)) { okSolve = false; break; }
                    double F = log(num / den) - lnRatio;
                    double dF = 1.0 / (delta + 1.0) + 1.0 / (delta + 2.0) + 1.0 / (1.0 - delta) + 1.0 / (2.0 - delta);
                    if (fabs(dF) < 1e-12) break;
                    double step = F / dF;
                    if (step > 0.25) step = 0.25;
                    if (step < -0.25) step = -0.25;
                    delta -= step;
                    if (delta > 0.75) delta = 0.75;
                    if (delta < -0.75) delta = -0.75;
                    if (fabs(step) < 1e-9) break;
                }
                if (!okSolve) {
                    // 退化情况（相邻 bin 几乎为 0）：回到对数抛物线插值
                    double la = log(a > 1e-12 ? a : 1e-12), lb = log(b), lc = log(c > 1e-12 ? c : 1e-12);
                    double den = la - 2.0 * lb + lc;
                    delta = (fabs(den) > 1e-12) ? 0.5 * (la - lc) / den : 0.0;
                    if (delta > 0.5) delta = 0.5;
                    if (delta < -0.5) delta = -0.5;
                }
            }
            if (!(delta == delta)) delta = 0.0;   // 防 NaN
            if (delta > 0.5) delta = 0.5;
            if (delta < -0.5) delta = -0.5;
            double freq = (k + delta) * binHz;
            if (freq < AC_F_MIN_HZ || freq > AC_F_MAX_HZ) continue;
            // 峰值幅度：mag[k] = 2 A h(delta) → A = mag[k] / (2 h(delta))
            double hd = HannKernel(delta);
            double amp = (hd > 1e-12) ? b / (2.0 * hd) : 0.0;
            double dbPeak = 20.0 * log10(amp > 1e-9 ? amp : 1e-9);
            if (dbPeak < floorDb) continue;
            AcComp c2;
            c2.freq = (float)freq;
            c2.db = (float)dbPeak;
            tmp.push_back(c2);
        }
        // 分量过多时只保留最强的 AC_MAX_COMPS 个，再按频率从小到大排列
        if ((int)tmp.size() > AC_MAX_COMPS) {
            std::sort(tmp.begin(), tmp.end(), [](const AcComp& p, const AcComp& q) { return p.db > q.db; });
            tmp.resize(AC_MAX_COMPS);
            std::sort(tmp.begin(), tmp.end(), [](const AcComp& p, const AcComp& q) { return p.freq < q.freq; });
        }

        // ---- 主导频率：强度最高的分量；强度相同取频率较大者 ----
        const double TIE_EPS = 0.01;
        int best = -1;
        for (size_t k = 0; k < tmp.size(); k++) {
            if (best < 0) { best = (int)k; continue; }
            if ((double)tmp[k].db > (double)tmp[best].db + TIE_EPS) best = (int)k;
            else if (fabs((double)tmp[k].db - (double)tmp[best].db) <= TIE_EPS && tmp[k].freq > tmp[best].freq) best = (int)k;
        }
        if (best >= 0) {
            fi.domFreq = tmp[best].freq;
            fi.domDb = tmp[best].db;
        }
        // ---- 加权近似频率：把本帧各分量的频率按强度权重（线性幅度 10^(dB/20)）累加平均 ----
        double wSum = 0.0, wfSum = 0.0;
        for (size_t k = 0; k < tmp.size(); k++) {
            double amp = pow(10.0, (double)tmp[k].db / 20.0);
            wSum += amp;
            wfSum += amp * (double)tmp[k].freq;
        }
        fi.avgFreq = (wSum > 0.0) ? (float)(wfSum / wSum) : 0.0f;
    }
};

static const int16_t AcAnalyzerDummy = 0;

extern "C" AcAnalyzer* ac_analyzer_create(const int16_t* pcm, int frameCount, int channels,
                                          int sampleRate, int frameLen, int hop) {
    if (sampleRate <= 0 || frameLen <= 0 || hop <= 0) return nullptr;
    AcAnalyzer* a = new AcAnalyzer();
    if (pcm) a->Init(pcm, frameCount, channels, sampleRate, frameLen, hop);
    else     a->Init(&AcAnalyzerDummy, 0, channels, sampleRate, frameLen, hop);
    return a;
}

extern "C" void ac_analyzer_frame(AcAnalyzer* a, int frameIndex, AcFrame* outFrame,
                                  AcComp* outComps, int maxComps, int* outNComps) {
    if (outNComps) *outNComps = 0;
    if (!a || !outFrame) return;
    std::vector<AcComp>& tmp = a->compBuf;
    a->Frame(frameIndex, *outFrame, tmp);
    int n = (int)tmp.size();
    int cap = maxComps < AC_MAX_COMPS ? maxComps : AC_MAX_COMPS;
    if (cap < 0) cap = 0;
    if (n > cap) n = cap;
    if (outComps && n > 0) memcpy(outComps, &tmp[0], sizeof(AcComp) * (size_t)n);
    if (outNComps) *outNComps = n;
}

extern "C" void ac_analyzer_destroy(AcAnalyzer* a) {
    delete a;
}