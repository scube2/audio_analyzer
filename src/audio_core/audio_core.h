// ============================================================================
//  audio_core.h — 音频分析核心（audio_core.dll）的 C 语言 API
//
//  把“解码 + 逐帧 FFT 分析”从界面里拆出来，编译成独立的 DLL：
//    · ac_decode()             MP3 / WAV / M4A … → 16 位交错 PCM（Media Foundation）
//    · ac_analyzer_*()         对 PCM 做逐帧分析（响度 dBFS + 谱峰分量 + 主导频率）
//  其他程序（包括非 C++ 程序）也可以直接调用这个 DLL 的这几个函数。
//
//  约定：字符串一律 UTF-16（wchar_t，Windows 上是 2 字节）。
// ============================================================================
#ifndef AUDIO_CORE_H
#define AUDIO_CORE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(AUDIO_CORE_BUILD)
#  define AC_API __declspec(dllexport)
#else
#  define AC_API __declspec(dllimport)
#endif

#define AC_MAX_COMPS 48      // 每帧最多保留的分量数
#define AC_F_MIN_HZ  40.0    // 谱峰检测频率下限（Hz）
#define AC_F_MAX_HZ  10000.0 // 谱峰检测频率上限（Hz）
#define AC_ERR_CAP   512     // 错误信息缓冲区建议长度（wchar_t 个数）

// 解码结果：pcm 由本 DLL 分配，用完调用 ac_free_audio() 释放
typedef struct AcAudio {
    int16_t* pcm;        // 交错多声道 16 位 PCM
    int frameCount;      // 每个声道的采样数（帧数）
    int sampleRate;
    int channels;
} AcAudio;

// 一个谱峰分量
typedef struct AcComp {
    float freq;          // Hz
    float db;            // 强度 dBFS（正弦峰值幅度相对满幅）
} AcComp;

// 一帧的分析结果
typedef struct AcFrame {
    float rms;           // 线性 RMS（已归一化到 0..1）
    float db;            // RMS dBFS（静音为 -120）
    float peakDb;        // 峰值 dBFS
    float domFreq;       // 主导频率 Hz（0 = 无清晰分量）
    float domDb;         // 主导分量强度 dBFS
    float avgFreq;       // 强度加权近似频率 Hz：Σ(freq·10^(dB/20)) / Σ10^(dB/20)（0 = 无分量）
    uint8_t onset;       // 保留字段（不再做拍点检测，恒为 0）
} AcFrame;

// 解码进度回调：permille ∈ [0, 1000]（千分比；读取阶段最高 990，完成时 1000），可为 NULL
typedef void (*AcProgressFn)(void* user, int permille);

// 解码音频文件为 16 位 PCM。返回 1 成功 / 0 失败（失败原因写入 err）。
// 内部会自己初始化（必要时）和反初始化 COM / Media Foundation，可在任意线程调用。
AC_API int  ac_decode(const wchar_t* path, AcAudio* out, wchar_t* err, int errCap,
                      AcProgressFn progress, void* user);

// 释放 ac_decode 填好的 pcm，并把结构体清零
AC_API void ac_free_audio(AcAudio* a);

// 根据采样率给出推荐的分析参数：窗长 N（≥40ms 的 2 的幂）与步长 hop（1ms）
AC_API void ac_frame_params(int sampleRate, int* frameLen, int* hop);

// 帧分析器：由一段 16 位交错 PCM 构造，之后可逐帧（任意顺序）取结果。
typedef struct AcAnalyzer AcAnalyzer;

AC_API AcAnalyzer* ac_analyzer_create(const int16_t* pcm, int frameCount, int channels,
                                      int sampleRate, int frameLen, int hop);

// 分析第 frameIndex 帧（窗起点 = frameIndex × hop，越界补零）。
//   outFrame   必填
//   outComps   输出该帧分量（按频率升序，最多 min(maxComps, AC_MAX_COMPS) 个）
//   outNComps  输出实际分量个数
// 不填 onset（由调用方按上一帧的 db 决定）。
AC_API void ac_analyzer_frame(AcAnalyzer* a, int frameIndex, AcFrame* outFrame,
                              AcComp* outComps, int maxComps, int* outNComps);

AC_API void ac_analyzer_destroy(AcAnalyzer* a);

#ifdef __cplusplus
}
#endif

#endif // AUDIO_CORE_H