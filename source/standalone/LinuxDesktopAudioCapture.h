// ==========================================================
// LinuxDesktopAudioCapture.h
//   使用 PipeWire 采集 Linux 系统的混音输出（Monitor / Loopback）。
//
//   背景：
//     Linux 音频栈主流已经从 ALSA → PulseAudio → PipeWire 演进。
//     PipeWire 从 0.3 起提供完整的 PulseAudio 兼容 API，同时也暴露
//     原生 pw_stream API。这里采用 PipeWire 原生 API 直接建立一个
//     Capture 流，并把 stream target 对准"系统混音器的 Monitor Source"，
//     从而拿到和 WASAPI Loopback / SCK 语义等价的信号：
//       「当前播放给扬声器/耳机的那股声音」
//
//     若系统上没有 PipeWire（纯 PulseAudio 或纯 ALSA 机器），
//     start() 会返回 false，上层 Y2KStandaloneApp 自动回退到
//     虚拟回环输入设备（BlackHole/VB-Cable 等）。
//
//   API 关键点：
//     - pw_init / pw_main_loop_new / pw_context_new
//     - pw_stream_new_simple + PW_STREAM_FLAG_AUTOCONNECT
//     - props: media.role=Capture, stream.capture.sink=true
//       → PipeWire 自动把流接到默认 Sink 的 Monitor Source
//     - on_process 回调：取 pw_buffer → deinterleave → onAudio
//
//   用法：
//       LinuxDesktopAudioCapture cap;
//       cap.onAudio = [](const float* L, const float* R, int n, double sr){ ... };
//       if (cap.start()) { ... cap.stop(); }
//
//   注意：
//     · 仅在 JUCE_LINUX 下编译；其他平台 start() 直接返回 false
//     · 运行时需要 libpipewire-0.3（动态链接，可选；若找不到则优雅降级）
//     · 输出为立体声 float32（单声道设备 L=R；多声道只取前两路）
//     · sampleRate 由 PipeWire 协商后的 spa_audio_info_raw 提供
// ==========================================================

#pragma once

#include <juce_core/juce_core.h>
#include <functional>
#include <atomic>
#include <memory>

namespace y2k
{

class LinuxDesktopAudioCapture
{
public:
    LinuxDesktopAudioCapture();
    ~LinuxDesktopAudioCapture();

    // 音频数据回调（在 PipeWire 分发线程里执行）
    //   left / right   : 平面 float32，长度均为 numSamples
    //   numSamples     : 本次 buffer 的采样帧数
    //   sampleRate     : PipeWire 协商后的采样率
    using AudioCallback = std::function<void (const float* left,
                                              const float* right,
                                              int         numSamples,
                                              double      sampleRate)>;
    AudioCallback onAudio;

    // 启动采集。
    //   · 若 PipeWire 库不存在、或 daemon 未运行、或初始化失败 → 返回 false
    //   · 成功则异步进入 PipeWire 主循环，直到 stop() 被调用
    bool start();

    // 停止采集并回收资源（同步，线程安全，多次调用无害）
    void stop();

    bool isRunning() const noexcept { return running.load (std::memory_order_acquire); }

    // 最近一次 start() 失败时的人类可读错误描述
    const juce::String& getLastError() const noexcept { return lastError; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl;

    std::atomic<bool> running  { false };
    juce::String      lastError;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (LinuxDesktopAudioCapture)
};

} // namespace y2k
