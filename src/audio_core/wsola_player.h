// ============================================================================
//  wsola_player.h — 流式播放器 + WSOLA 变速（保音高）
//
//  把“播放”从界面里拆出来：waveOut 6 缓冲流式输出，倍速 0.01 ~ 4.00，
//  变速时用 WSOLA（波形相似叠加）重排采样，只改快慢不改音高。
// ============================================================================
#ifndef WSOLA_PLAYER_H
#define WSOLA_PLAYER_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>

#include <vector>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <algorithm>

struct Player {
    static const int NBUF = 6;              // 6 块 × 150 ms ≈ 0.9 s 预读

    HWAVEOUT hwo;
    WAVEHDR hdrs[NBUF];
    bool queued[NBUF];
    std::vector<int16_t> bufs[NBUF];

    std::vector<int16_t> pcmOwn;            // 多声道时下混后的副本（也用来保存无声源的空数据）
    bool ownPcm;
    int16_t* pcm;                           // 实际使用的交错 PCM
    size_t pcmCount;                        // pcm 里的 int16 总数
    int sr, ch, nSamp;
    bool active, paused;

    double speed;
    double srcStart;                        // 本次播放的起点（源秒）
    double lastPos;

    // WSOLA 状态
    int Hs, W, D;
    std::vector<float> win;
    std::vector<float> acc[2];
    double prevA;                           // 上一跳选中的分析起点
    double idealPos;                        // 源侧的理想起点（每跳精确 +Hs×倍速，不随对齐偏移漂移）
    bool havePrev;
    std::vector<int16_t> pending;           // 已合成、还没写进缓冲的样本（交错）
    size_t pendingPos;
    bool genDone;
    int bufSamples;

    Player() : hwo(nullptr), ownPcm(false), pcm(nullptr), pcmCount(0), sr(0), ch(0), nSamp(0),
               active(false), paused(false), speed(1.0), srcStart(0.0), lastPos(0.0),
               Hs(0), W(0), D(0), prevA(0.0), idealPos(0.0), havePrev(false), pendingPos(0), genDone(false), bufSamples(0) {
        memset(hdrs, 0, sizeof(hdrs));
        memset(queued, 0, sizeof(queued));
    }
    ~Player() { Close(); }

    // pcm：交错多声道 16 位 PCM，共 count 个 int16；sr 采样率；ch 声道数
    bool Open(const int16_t* src, size_t count, int sampleRate, int channels) {
        Close();
        sr = sampleRate;
        ch = channels;
        if (sr <= 0 || ch <= 0 || !src || count == 0) return false;
        ownPcm = false;
        pcmOwn.clear();
        if (ch > 2) {                       // 只处理单/双声道；更多声道就下混成两声道
            size_t n = count / ch;
            pcmOwn.resize(n * 2);
            for (size_t i = 0; i < n; i++) {
                int l = 0, r = 0, cl = 0, cr = 0;
                for (int c = 0; c < ch; c++) {
                    if (c % 2 == 0) { l += src[i * ch + c]; cl++; }
                    else            { r += src[i * ch + c]; cr++; }
                }
                pcmOwn[i * 2]     = (int16_t)(cr ? l / cl : 0);
                pcmOwn[i * 2 + 1] = (int16_t)(cr ? r / cr : 0);
            }
            ch = 2; ownPcm = true;
        }
        pcm = ownPcm ? &pcmOwn[0] : const_cast<int16_t*>(src);
        pcmCount = ownPcm ? pcmOwn.size() : count;
        nSamp = (int)(pcmCount / ch);

        // WSOLA 参数（44.1 kHz 时 Hs = 512 ≈ 11.6 ms，窗 23 ms）
        Hs = (int)(sr * 0.0116 + 0.5);
        if (Hs < 64) Hs = 64;
        W = Hs * 2;
        D = Hs / 2;
        win.resize(W);
        for (int n = 0; n < W; n++) win[n] = (float)(0.5 - 0.5 * cos(2.0 * 3.14159265358979323846 * n / W));   // 周期 Hann：w+w(Hs)=1
        for (int c = 0; c < 2; c++) acc[c].assign(W, 0.0f);
        pending.clear(); pendingPos = 0; genDone = false;

        WAVEFORMATEX wf;
        memset(&wf, 0, sizeof(wf));
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = (WORD)ch;
        wf.nSamplesPerSec = sr;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = (WORD)(wf.nChannels * 2);
        wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
        if (waveOutOpen(&hwo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            hwo = nullptr; return false;
        }

        bufSamples = (int)(sr * 0.15);
        if (bufSamples < 512) bufSamples = 512;
        for (int i = 0; i < NBUF; i++) {
            bufs[i].assign((size_t)bufSamples * ch, 0);
            memset(&hdrs[i], 0, sizeof(WAVEHDR));
            hdrs[i].lpData = (LPSTR)bufs[i].data();
            hdrs[i].dwBufferLength = (DWORD)(bufSamples * ch * 2);
            queued[i] = false;
        }
        return true;
    }

    inline float Src(int c, long long i) const {
        if (i < 0 || i >= nSamp) return 0.0f;
        return pcm[i * ch + c] * (1.0f / 32768.0f);
    }

    // 合成一跳：往 pending 末尾追加 Hs 个“帧”（交错样本）。
    // 关键点（v5 修正）：搜索范围围绕“理想起点” prevA + Hs×speed 对称、且严格小于
    // |Hs − Ha| 的一半。否则：(1) 上一窗的自然延续 prevA+Hs 会落进搜索范围，它和上一窗的相关性
    // 恒为最大值 1，算法会一直选它 —— 倍速 ≤ 1.5 时实际一直按 1 倍速播放；(2) 倍速 < 0.5 时
    // 搜索范围里没有对齐点，起点原地不动、把同一小段波形反复循环 —— 听上去就是“纯噪音”。
    void GenHop() {
        double a;
        double Ha = Hs * speed;
        double nextIdeal = idealPos + Ha;               // 这一跳的“理想起点”（独立累加，保证长期速度精确）
        if (!havePrev) {
            a = prevA;                                  // 第一跳：直接落在起点
        } else if (fabs(speed - 1.0) < 1e-9) {
            a = prevA + Hs;                             // 倍速 1：逐样本无损重建
        } else {
            double d0 = fabs(Hs - Ha);
            int delta = (int)(d0 * 0.45);
            if (delta > Hs) delta = Hs;
            long long tBase = (long long)floor(prevA + Hs + 0.5);   // 上一窗在源里的自然延续
            long long base = (long long)floor(nextIdeal + 0.5);
            long long maxStart = (long long)nSamp - W;
            if (maxStart < 0) maxStart = 0;
            if (base > maxStart) base = maxStart;
            if (base < 0) base = 0;
            double bestScore = -1e300, bestA = (double)base;
            // 归一化互相关：score(e) = Σ P(n)·Q(n) / sqrt(Σ Q(n)²)，P 是自然延续，Q 是候选新窗。
            // e 按 0, +1, -1, +2, -2 … 的顺序试，平局时留在最靠近理想位置的地方。
            for (int k = 0; k <= delta; k++) {
                int tries = (k == 0) ? 1 : 2;
                for (int sgn = 0; sgn < tries; sgn++) {
                    long long c0 = base + ((sgn == 0) ? k : -k);
                    if (c0 < 0 || c0 > maxStart) continue;
                    double num = 0.0, den = 0.0;
                    for (int n = 0; n < Hs; n++) {
                        float p = Src(0, tBase + n);
                        float q = Src(0, c0 + n);
                        num += (double)p * q;
                        den += (double)q * q;
                    }
                    double sc = num / sqrt(den + 1e-9);
                    if (sc > bestScore) { bestScore = sc; bestA = (double)c0; }
                }
            }
            a = bestA;
        }
        idealPos = nextIdeal;
        long long ai = (long long)floor(a + 0.5);
        for (int c = 0; c < ch && c < 2; c++) {
            float* ac = acc[c].data();
            for (int n = 0; n < W; n++) ac[n] += win[n] * Src(c, ai + n);
        }
        // 输出侧步长固定 Hs：acc 的前 Hs 个样本（上一跳的后半 + 这一跳的前半）= 1
        for (int n = 0; n < Hs; n++) {
            for (int c = 0; c < ch; c++) {
                float v = (c < 2) ? acc[c][n] : 0.0f;
                if (v > 1.0f) v = 1.0f;
                if (v < -1.0f) v = -1.0f;
                pending.push_back((int16_t)(v * 32767.0f));
            }
        }
        for (int c = 0; c < ch && c < 2; c++) {
            float* ac = acc[c].data();
            memmove(ac, ac + Hs, sizeof(float) * Hs);
            memset(ac + Hs, 0, sizeof(float) * Hs);
        }
        prevA = a;
        havePrev = true;
    }

    void FillBuffers() {
        if (!hwo) return;
        for (int round = 0; round < NBUF * 2; round++) {
            int i = -1;
            for (int k = 0; k < NBUF; k++) {
                if (queued[k] && (hdrs[k].dwFlags & WHDR_DONE)) {
                    waveOutUnprepareHeader(hwo, &hdrs[k], sizeof(WAVEHDR));
                    queued[k] = false;
                }
                if (!queued[k] && i < 0) i = k;
            }
            if (i < 0) return;                                   // 缓冲全在排队，等播完
            int need = bufSamples * ch;
            while ((int)(pending.size() - pendingPos) < need && !genDone) {
                if ((long long)floor(idealPos + Hs * speed + 0.5) + W > nSamp) { genDone = true; break; }
                GenHop();
            }
            int have = (int)(pending.size() - pendingPos);
            if (have <= 0) return;                               // 源放完了
            int take = have < need ? have : need;
            memcpy(bufs[i].data(), &pending[pendingPos], sizeof(int16_t) * take);
            pendingPos += take;
            if (pendingPos >= 65536) {
                pending.erase(pending.begin(), pending.begin() + pendingPos);
                pendingPos = 0;
            }
            memset(&hdrs[i], 0, sizeof(WAVEHDR));
            hdrs[i].lpData = (LPSTR)bufs[i].data();
            hdrs[i].dwBufferLength = (DWORD)(take * 2);
            waveOutPrepareHeader(hwo, &hdrs[i], sizeof(WAVEHDR));
            waveOutWrite(hwo, &hdrs[i], sizeof(WAVEHDR));
            queued[i] = true;
            if (take < need) return;                             // 尾巴不够一整块，收工
        }
    }

    void StopBuffer() {
        if (!hwo) return;
        waveOutReset(hwo);
        for (int i = 0; i < NBUF; i++) {
            if (queued[i]) { waveOutUnprepareHeader(hwo, &hdrs[i], sizeof(WAVEHDR)); queued[i] = false; }
            memset(&hdrs[i], 0, sizeof(WAVEHDR));
            hdrs[i].lpData = (LPSTR)bufs[i].data();
            hdrs[i].dwBufferLength = (DWORD)(bufSamples * ch * 2);
        }
        active = false;
        paused = false;
    }

    bool PlayFrom(double sec, double sp) {
        if (!hwo || !pcm || nSamp <= 0) return false;
        StopBuffer();
        speed = sp < 0.01 ? 0.01 : (sp > 4.0 ? 4.0 : sp);
        double f = sec * sr;
        if (f < 0) f = 0;
        if (f > nSamp - 1) f = (nSamp > 0) ? (double)(nSamp - 1) : 0.0;

        for (int c = 0; c < 2; c++) std::fill(acc[c].begin(), acc[c].end(), 0.0f);
        pending.clear(); pendingPos = 0; genDone = false;
        srcStart = f / sr;
        lastPos = srcStart;

        // 起点先“预卷”一个窗，这样第一块输出的就是完整波形（没有开头的淡入）
        if (f >= Hs) {
            for (int c = 0; c < ch && c < 2; c++)
                for (int n = 0; n < W; n++) acc[c][n] += win[n] * Src(c, (long long)f - Hs + n);
            prevA = f - Hs;
            havePrev = true;
        } else {
            prevA = f;
            havePrev = false;
        }
        idealPos = prevA;
        active = true;
        paused = false;
        FillBuffers();
        return true;
    }

    void Pause()  { if (hwo && active && !paused) { waveOutPause(hwo); paused = true; } }
    void Resume() { if (hwo && active && paused)  { waveOutRestart(hwo); paused = false; } }
    void Pump()   { if (hwo && active && !paused) FillBuffers(); }

    double Position() {
        if (!hwo || !active) return lastPos;
        MMTIME t;
        memset(&t, 0, sizeof(t));
        t.wType = TIME_BYTES;
        if (waveOutGetPosition(hwo, &t, sizeof(t)) == MMSYSERR_NOERROR && t.wType == TIME_BYTES) {
            double outSec = (double)t.u.cb / (double)(ch * 2) / (double)sr;   // 已播出的“输出”时长
            lastPos = srcStart + outSec * speed;                             // 折算回源里的位置
        }
        double dur = (double)nSamp / (double)sr;
        if (lastPos > dur) lastPos = dur;
        return lastPos;
    }

    // 整首曲子是否已经播完（WSOLA 生成端已到结尾，并且排队缓冲全部播完）
    bool Finished() const {
        if (!hwo || !active) return false;
        if (!genDone) return false;
        for (int k = 0; k < NBUF; k++)
            if (queued[k] && !(hdrs[k].dwFlags & WHDR_DONE)) return false;
        return true;
    }

    void Close() {
        if (hwo) { StopBuffer(); waveOutClose(hwo); hwo = nullptr; }
        active = false;
    }
};

#endif // WSOLA_PLAYER_H