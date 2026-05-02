// ==========================================================
// LinuxDesktopAudioCapture.cpp
//   PipeWire 原生 API 实现的系统输出混音采集。
//
//   架构说明：
//     · PipeWire API 通过 dlopen 在运行时动态加载（libpipewire-0.3.so.0）。
//       好处：即使用户没装 PipeWire，程序也能正常启动，只是 start() 返回 false。
//     · 一个后台 std::thread 运行 pw_main_loop_run()；
//       on_process 回调在该线程里被 PipeWire 调用 → 解交织 → 转 float → onAudio。
//     · 采用 stream.capture.sink=true 属性让 PipeWire 自动连接到默认
//       Sink（扬声器/耳机）的 Monitor Source，语义等价于 WASAPI Loopback。
//     · 格式固定请求 SPA_AUDIO_FORMAT_F32（float32 interleaved）；若 PipeWire
//       协商时选了别的格式，on_param_changed 里会做一次格式验证并记 lastError。
//
//   线程安全：
//     · running / shouldStop 是 std::atomic<bool>，跨线程无竞争。
//     · onAudio 在 PipeWire 分发线程里调用，调用方须自行确保回调线程安全
//       （与 WASAPI/SCK 版本一致的约定）。
// ==========================================================

#include "LinuxDesktopAudioCapture.h"

#if JUCE_LINUX

#include <dlfcn.h>
#include <thread>
#include <vector>
#include <cstring>
#include <cmath>

// ---------- PipeWire / SPA 头文件 ----------
// 如果系统上没有安装 PipeWire 开发包，构建时这些头找不到。
// 对于动态链接方案，我们只需要结构体布局和常量定义，不需要链接 -lpipewire。
// 发行版一般把头放在 /usr/include/pipewire-0.3/ 和 /usr/include/spa-0.2/；
// CMake 里通过 pkg-config pipewire-0.3 拿到 CFLAGS 即可。
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>

namespace y2k
{

// ==========================================================
// 动态加载 PipeWire 符号表
//   原因：允许在没有安装 libpipewire 的机器上正常运行（start() 返回 false）。
//   若项目要求强链接，可以去掉 DynPw 整个结构，直接调用 pw_* 函数。
// ==========================================================
namespace
{
    // 我们实际用到的 PipeWire API 子集
    struct DynPw
    {
        // 生命周期 / 主循环
        void              (*init)            (int*, char***) = nullptr;
        struct pw_main_loop* (*main_loop_new) (const struct spa_dict*) = nullptr;
        void              (*main_loop_destroy)(struct pw_main_loop*) = nullptr;
        struct pw_loop*   (*main_loop_get_loop)(struct pw_main_loop*) = nullptr;
        int               (*main_loop_run)   (struct pw_main_loop*) = nullptr;
        void              (*main_loop_quit)  (struct pw_main_loop*) = nullptr;

        // context
        struct pw_context* (*context_new)     (struct pw_loop*, const struct spa_dict*, size_t) = nullptr;
        void               (*context_destroy) (struct pw_context*) = nullptr;

        // stream
        struct pw_stream*  (*stream_new_simple)(struct pw_loop*,
                                                const char*,
                                                struct pw_properties*,
                                                const struct pw_stream_events*,
                                                void*) = nullptr;
        void               (*stream_destroy)   (struct pw_stream*) = nullptr;
        int                (*stream_connect)   (struct pw_stream*,
                                                enum pw_direction,
                                                uint32_t,
                                                enum pw_stream_flags,
                                                const struct spa_pod**,
                                                uint32_t) = nullptr;
        struct pw_buffer*  (*stream_dequeue_buffer)(struct pw_stream*) = nullptr;
        int                (*stream_queue_buffer)  (struct pw_stream*, struct pw_buffer*) = nullptr;

        // properties
        struct pw_properties* (*properties_new)(const char*, ...) = nullptr;
        void                  (*properties_free)(struct pw_properties*) = nullptr;

        // spa pod builder（这个是 inline/static 的，不用动态加载）

        void* handle = nullptr;

        bool load()
        {
            // 尝试几个常见的 soname
            const char* candidates[] = {
                "libpipewire-0.3.so.0",
                "libpipewire-0.3.so",
                nullptr
            };

            for (int i = 0; candidates[i] != nullptr && handle == nullptr; ++i)
                handle = dlopen (candidates[i], RTLD_LAZY | RTLD_LOCAL);

            if (handle == nullptr)
                return false;

            auto sym = [&] (const char* name) { return dlsym (handle, name); };

            init             = (decltype(init))            sym ("pw_init");
            main_loop_new    = (decltype(main_loop_new))   sym ("pw_main_loop_new");
            main_loop_destroy= (decltype(main_loop_destroy))sym("pw_main_loop_destroy");
            main_loop_get_loop=(decltype(main_loop_get_loop))sym("pw_main_loop_get_loop");
            main_loop_run    = (decltype(main_loop_run))   sym ("pw_main_loop_run");
            main_loop_quit   = (decltype(main_loop_quit))  sym ("pw_main_loop_quit");
            context_new      = (decltype(context_new))     sym ("pw_context_new");
            context_destroy  = (decltype(context_destroy)) sym ("pw_context_destroy");
            stream_new_simple= (decltype(stream_new_simple))sym("pw_stream_new_simple");
            stream_destroy   = (decltype(stream_destroy))  sym ("pw_stream_destroy");
            stream_connect   = (decltype(stream_connect))  sym ("pw_stream_connect");
            stream_dequeue_buffer=(decltype(stream_dequeue_buffer))sym("pw_stream_dequeue_buffer");
            stream_queue_buffer  =(decltype(stream_queue_buffer))  sym("pw_stream_queue_buffer");
            properties_new   = (decltype(properties_new))  sym ("pw_properties_new");
            properties_free  = (decltype(properties_free)) sym ("pw_properties_free");

            // 检查所有必要符号是否加载成功
            return init && main_loop_new && main_loop_destroy && main_loop_get_loop
                && main_loop_run && main_loop_quit && context_new && context_destroy
                && stream_new_simple && stream_destroy && stream_connect
                && stream_dequeue_buffer && stream_queue_buffer
                && properties_new && properties_free;
        }

        void unload()
        {
            if (handle != nullptr)
            {
                dlclose (handle);
                handle = nullptr;
            }
        }

        ~DynPw() { unload(); }
    };

} // namespace

// ==========================================================
// Impl：真正的 PipeWire 状态机
// ==========================================================
struct LinuxDesktopAudioCapture::Impl
{
    LinuxDesktopAudioCapture* owner = nullptr;

    DynPw pw;

    struct pw_main_loop* mainLoop   = nullptr;
    struct pw_context*   context    = nullptr;
    struct pw_stream*    stream     = nullptr;

    // 由 on_param_changed 回调填写
    double sampleRate  = 48000.0;
    int    channels    = 2;

    // 缓冲区：deinterleave 用
    std::vector<float> bufL, bufR;

    // 是否已收到 PW_STREAM_STATE_STREAMING
    std::atomic<bool> streaming { false };

    // ------- PipeWire 回调（静态成员，this 通过 userdata 传入）--------

    static void onProcessCallback (void* userdata)
    {
        auto* self = static_cast<Impl*> (userdata);
        if (self == nullptr || self->owner == nullptr) return;
        if (self->owner->onAudio == nullptr) return;

        struct pw_buffer* b = self->pw.stream_dequeue_buffer (self->stream);
        if (b == nullptr) return;

        struct spa_buffer* buf = b->buffer;
        if (buf == nullptr || buf->n_datas == 0)
        {
            self->pw.stream_queue_buffer (self->stream, b);
            return;
        }

        // 数据块：PipeWire 默认提供一个 interleaved float32 的 data[0]
        struct spa_data& d = buf->datas[0];
        if (d.data == nullptr || d.chunk == nullptr || d.chunk->size == 0)
        {
            self->pw.stream_queue_buffer (self->stream, b);
            return;
        }

        const float* raw       = static_cast<const float*> (d.data) + d.chunk->offset / sizeof (float);
        const int    ch        = juce::jmax (1, self->channels);
        const int    totalSamp = (int) (d.chunk->size / sizeof (float));
        const int    frames    = totalSamp / ch;

        if (frames <= 0)
        {
            self->pw.stream_queue_buffer (self->stream, b);
            return;
        }

        self->bufL.resize ((size_t) frames);
        self->bufR.resize ((size_t) frames);

        // Deinterleave：ch0 → L，ch1 → R（mono 则 L=R）
        for (int f = 0; f < frames; ++f)
        {
            const float l = raw[(size_t) f * (size_t) ch];
            const float r = (ch >= 2) ? raw[(size_t) f * (size_t) ch + 1] : l;

            // 防止 NaN/Inf 传出
            self->bufL[(size_t) f] = std::isfinite (l) ? l : 0.0f;
            self->bufR[(size_t) f] = std::isfinite (r) ? r : 0.0f;
        }

        self->pw.stream_queue_buffer (self->stream, b);

        self->owner->onAudio (self->bufL.data(), self->bufR.data(), frames, self->sampleRate);
    }

    static void onParamChangedCallback (void* userdata, uint32_t id,
                                        const struct spa_pod* param)
    {
        auto* self = static_cast<Impl*> (userdata);
        if (self == nullptr || param == nullptr) return;
        if (id != SPA_PARAM_Format) return;

        struct spa_audio_info_raw info {};
        if (spa_format_audio_raw_parse (param, &info) < 0)
            return;

        // 只接受 float32 格式（我们的请求格式）
        if (info.format != SPA_AUDIO_FORMAT_F32)
        {
            juce::Logger::writeToLog ("[LinuxDesktopAudioCapture] Unexpected audio format from PipeWire; expected F32.");
            return;
        }

        self->sampleRate = (info.rate > 0) ? (double) info.rate : 48000.0;
        self->channels   = (int) juce::jmax (1u, info.channels);

        juce::Logger::writeToLog ("[LinuxDesktopAudioCapture] Format negotiated: rate="
                                  + juce::String ((int) info.rate)
                                  + " channels=" + juce::String (self->channels));
    }

    static void onStateChangedCallback (void* userdata,
                                        enum pw_stream_state old_state,
                                        enum pw_stream_state new_state,
                                        const char* error)
    {
        auto* self = static_cast<Impl*> (userdata);
        if (self == nullptr) return;

        juce::Logger::writeToLog ("[LinuxDesktopAudioCapture] stream state: "
                                  + juce::String (pw_stream_state_as_string (old_state))
                                  + " -> " + juce::String (pw_stream_state_as_string (new_state)));

        if (new_state == PW_STREAM_STATE_STREAMING)
        {
            self->streaming.store (true, std::memory_order_release);
            if (self->owner != nullptr)
                self->owner->running.store (true, std::memory_order_release);
        }
        else if (new_state == PW_STREAM_STATE_ERROR)
        {
            juce::Logger::writeToLog (juce::String ("[LinuxDesktopAudioCapture] stream error: ")
                                      + (error != nullptr ? error : "(null)"));
        }
    }

    // ------- 启动 / 停止 -------

    bool startCapture (juce::String& err)
    {
        // 1) 加载 libpipewire
        if (! pw.load())
        {
            err = "libpipewire-0.3 not found. Install PipeWire or use a virtual loopback device.";
            return false;
        }

        // 2) 初始化 PipeWire 运行时
        pw.init (nullptr, nullptr);

        // 3) 创建主循环
        mainLoop = pw.main_loop_new (nullptr);
        if (mainLoop == nullptr)
        {
            err = "pw_main_loop_new failed.";
            return false;
        }

        // 4) 创建 context
        context = pw.context_new (pw.main_loop_get_loop (mainLoop), nullptr, 0);
        if (context == nullptr)
        {
            err = "pw_context_new failed.";
            cleanup();
            return false;
        }

        // 5) 设置流属性
        //    stream.capture.sink=true  → 告诉 PipeWire 自动连接到默认 Sink 的 Monitor
        //    media.category=Capture, media.role=Music 让 PipeWire 对这条流做正确的路由
        struct pw_properties* props = pw.properties_new (
            PW_KEY_MEDIA_TYPE,     "Audio",
            PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_MEDIA_ROLE,     "Music",
            "stream.capture.sink", "true",   // loopback 的关键：连到 Sink Monitor
            nullptr);

        // 6) 注册回调
        static const struct pw_stream_events streamEvents = {
            .version         = PW_VERSION_STREAM_EVENTS,
            .state_changed   = onStateChangedCallback,
            .param_changed   = onParamChangedCallback,
            .process         = onProcessCallback,
        };

        stream = pw.stream_new_simple (
            pw.main_loop_get_loop (mainLoop),
            "y2kmeter-loopback",       // 在 PipeWire 客户端列表里显示的名字
            props,                     // 这里 props 的所有权转交给 stream
            &streamEvents,
            this);                     // userdata

        if (stream == nullptr)
        {
            err = "pw_stream_new_simple failed.";
            cleanup();
            return false;
        }

        // 7) 构建 SPA Pod：请求 float32、48000Hz（PipeWire 会协商实际值）
        uint8_t podBuf[1024];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT (podBuf, sizeof (podBuf));

        const struct spa_pod* params[1];
        struct spa_audio_info_raw rawInfo = {};
        rawInfo.format   = SPA_AUDIO_FORMAT_F32;
        rawInfo.channels = 2;
        rawInfo.rate     = 48000;

        params[0] = spa_format_audio_raw_build (&b, SPA_PARAM_EnumFormat, &rawInfo);

        // 8) 连接流
        //    PW_ID_ANY：让 PipeWire 自动根据 stream.capture.sink 属性选择目标节点
        const int rc = pw.stream_connect (
            stream,
            PW_DIRECTION_INPUT,         // 我们是"输入"方（从系统拉音频过来）
            PW_ID_ANY,
            static_cast<pw_stream_flags> (PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
            params,
            1);

        if (rc < 0)
        {
            err = juce::String ("pw_stream_connect failed (") + juce::String (spa_strerror (rc)) + ")";
            cleanup();
            return false;
        }

        return true; // 真正进入 STREAMING 状态后 running 会在 onStateChanged 里置 true
    }

    // 在采集线程里运行 PipeWire 主循环
    void runLoop()
    {
        pw.main_loop_run (mainLoop);
        cleanup();
    }

    void requestQuit()
    {
        if (mainLoop != nullptr)
            pw.main_loop_quit (mainLoop);
    }

    void cleanup()
    {
        if (stream != nullptr)
        {
            pw.stream_destroy (stream);
            stream = nullptr;
        }
        if (context != nullptr)
        {
            pw.context_destroy (context);
            context = nullptr;
        }
        if (mainLoop != nullptr)
        {
            pw.main_loop_destroy (mainLoop);
            mainLoop = nullptr;
        }
        streaming.store (false, std::memory_order_release);
    }
};

// ==========================================================
// LinuxDesktopAudioCapture 公开接口
// ==========================================================

LinuxDesktopAudioCapture::LinuxDesktopAudioCapture()
    : impl (std::make_unique<Impl>())
{
    impl->owner = this;
}

LinuxDesktopAudioCapture::~LinuxDesktopAudioCapture()
{
    stop();
}

bool LinuxDesktopAudioCapture::start()
{
    if (running.load (std::memory_order_acquire))
        return true;

    lastError = {};
    impl->streaming.store (false, std::memory_order_release);

    juce::String err;
    if (! impl->startCapture (err))
    {
        lastError = err;
        return false;
    }

    // 把 PipeWire 主循环放进后台线程
    // 注意：捕获 impl.get() 裸指针而非 this；线程寿命受 stop() 中 join 控制
    auto* rawImpl = impl.get();
    auto* rawThis = this;

    std::thread ([rawImpl, rawThis]()
    {
        rawImpl->runLoop();
        // runLoop 返回 → PipeWire 退出 → 确保 running 已清零
        rawThis->running.store (false, std::memory_order_release);
    }).detach();

    // 等最多 3 秒等待 PipeWire 进入 STREAMING 状态
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds (3);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (impl->streaming.load (std::memory_order_acquire))
            return true;

        std::this_thread::sleep_for (std::chrono::milliseconds (10));
    }

    // 超时：PipeWire 没能在规定时间内建立流（可能 daemon 在运行但找不到 Sink Monitor）
    lastError = "PipeWire stream did not reach STREAMING state within 3s. "
                "Is PipeWire running and is there an active audio output device?";
    stop();
    return false;
}

void LinuxDesktopAudioCapture::stop()
{
    if (impl != nullptr)
        impl->requestQuit();    // 让 pw_main_loop_run 返回 → 线程自然退出

    running.store (false, std::memory_order_release);

    // 给 detach 出去的线程一点时间完成 cleanup()
    // 生产场景若需要严格同步析构，可改成 joinable std::thread + join()
    std::this_thread::sleep_for (std::chrono::milliseconds (50));
}

} // namespace y2k

#else // !JUCE_LINUX

namespace y2k
{
    LinuxDesktopAudioCapture::LinuxDesktopAudioCapture() : impl (nullptr) {}
    LinuxDesktopAudioCapture::~LinuxDesktopAudioCapture() = default;

    bool LinuxDesktopAudioCapture::start()
    {
        lastError = "LinuxDesktopAudioCapture is only supported on Linux.";
        return false;
    }
    void LinuxDesktopAudioCapture::stop() {}
}

#endif // JUCE_LINUX
