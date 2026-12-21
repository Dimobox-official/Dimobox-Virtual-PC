// Dimobox для Android: машина PcMachine в своём потоке, кадр — в Surface (ANativeWindow),
// звук — AAudio, ввод — скан-коды и мышь из Kotlin (com.dimobox.NativeBridge).

#include <jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <aaudio/AAudio.h>
#include <dlfcn.h>
#include <type_traits>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <condition_variable>
#include <unistd.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "PcMachine.h"
#include "PcGui.h"
#include "PcGuiText.h"
#include "PcFrontend.h"
#include "SoundDevice.h"
#include "VmConfig.h"
#include "DiskImage.h"
#include "PcVolume.h"
#include "PcDisk.h"
#include "PcEmblem.h"
#include "PcMedia.h"
#include "PcHttp.h"
#include "PcDownload.h"
#include "PcCoreImport.h"
#include "PcShared.h"
#include "PcUsbDisk.h"
#include "AndroidFrame.h"
#include "AndroidPresentMeter.h"

#include <fstream>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "Dimobox", __VA_ARGS__)

extern std::string gDimoboxDataDir;
extern std::string gDimoboxDns;
extern uint16_t gDimoboxLangId;

namespace
{
    struct AudioMix : AudioSource
    {
        AudioSource* first = nullptr;
        AudioSource* second = nullptr;
        AudioSource* third = nullptr;

        void Mix(short* samples, int count, int rate) override
        {
            if (first) first->Mix(samples, count, rate);
            if (second) second->Mix(samples, count, rate);
            if (third) third->Mix(samples, count, rate);
        }
    };

    struct Session
    {
        std::unique_ptr<PcMachine> machine;
        AudioMix mix;
        SoundDevice speaker;
        AAudioStream* audio = nullptr;
        int32_t lastXruns = 0;
        std::atomic<bool> running{ false };
        std::chrono::steady_clock::time_point coldStart{};
        std::thread worker;
        std::thread painter;
        std::string error;
    };

    std::mutex gLock;

    // У каждого запуска свой номер, даже если пользователь снова открыл ту же ВМ.
    // Проверяем его до и после медленной подготовки накопителя.
    struct PendingUsbDisk
    {
        jlong ticket = 0;
        std::string vmDir;
        std::unique_ptr<PcImageFormat> disk;
        std::string name;
        bool writable = false;
        bool bootFirst = false;
    };

    std::mutex gUsbDiskLock;
    jlong gNextUsbTicket = 0;
    PendingUsbDisk gUsbDisk;
    std::shared_ptr<Session> gSession;

    std::mutex gWindowLock;
    ANativeWindow* gWindow = nullptr;

    // ---- декодеры Android для программ оболочки (MediaHelper.kt) ----
    JavaVM* gVm = nullptr;
    jclass gMedia = nullptr;
    jclass gGuiFonts = nullptr;
    jmethodID gRasterText = nullptr;
    jmethodID gDecodeImage = nullptr, gDecodeAudio = nullptr, gVideoFrame = nullptr, gFetch = nullptr, gDownload = nullptr;

    // поток, подключённый к Java ради декодеров/сети, отключается сам при завершении (иначе Android закрывает приложение)
    struct JniDetach
    {
        bool attached = false;
        ~JniDetach() { if (attached && gVm) gVm->DetachCurrentThread(); }
    };

    thread_local JniDetach tlDetach;

    JNIEnv* Env()
    {
        JNIEnv* env = nullptr;

        if (gVm && gVm->GetEnv((void**)&env, JNI_VERSION_1_6) == JNI_EDETACHED)
        {
            if (gVm->AttachCurrentThread(&env, nullptr) == JNI_OK)
            {
                tlDetach.attached = true;
            }
        }

        return env;
    }

    bool RasterTextJ(const std::string& text, PcGuiFont::Style style, int family, PcGuiText::Mask& out)
    {
        JNIEnv* env = Env();
        if (!env || !gGuiFonts || !gRasterText) return false;
        std::vector<jchar> utf16;
        for (size_t i = 0; i < text.size();)
        {
            uint32_t c = (uint8_t)text[i++];
            if (c >= 128)
            {
                int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
                c &= (1u << (6 - extra)) - 1;
                if (i + extra > text.size()) return false;
                for (int n = 0; n < extra; n++) c = (c << 6) | ((uint8_t)text[i++] & 63);
            }
            if (c > 0xFFFF) { c -= 0x10000; utf16.push_back((jchar)(0xD800 + (c >> 10))); utf16.push_back((jchar)(0xDC00 + (c & 1023))); }
            else utf16.push_back((jchar)c);
        }
        jstring string = env->NewString(utf16.data(), (jsize)utf16.size());
        if (!string) { env->ExceptionClear(); return false; }
        auto array = (jintArray)env->CallStaticObjectMethod(gGuiFonts, gRasterText, string, (jint)style, (jint)family);
        env->DeleteLocalRef(string);
        if (env->ExceptionCheck()) { env->ExceptionClear(); if (array) env->DeleteLocalRef(array); return false; }
        if (!array) return false;
        jsize count = env->GetArrayLength(array);
        jint header[3] = {};
        if (count >= 3) env->GetIntArrayRegion(array, 0, 3, header);
        bool ok = count >= 3 && header[0] > 0 && header[0] <= 4096 && header[1] > 0 && header[1] <= 96 && count == 3 + header[0] * header[1];
        if (ok)
        {
            out.width = header[0]; out.height = header[1]; out.advance = header[2];
            std::vector<jint> pixels((size_t)out.width * out.height);
            env->GetIntArrayRegion(array, 3, (jsize)pixels.size(), pixels.data());
            out.alpha.resize(pixels.size());
            for (size_t i = 0; i < pixels.size(); i++) out.alpha[i] = (uint8_t)((uint32_t)pixels[i] >> 24);
        }
        env->DeleteLocalRef(array);
        if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
        return ok;
    }

    bool ImageJ(const std::string& path, int& w, int& h, std::vector<uint32_t>& px)
    {
        JNIEnv* env = Env();

        if (!env || !gDecodeImage) return false;

        jstring s = env->NewStringUTF(path.c_str());
        auto a = (jintArray)env->CallStaticObjectMethod(gMedia, gDecodeImage, s);
        env->DeleteLocalRef(s);

        if (!a) return false;

        jsize n = env->GetArrayLength(a);
        std::vector<jint> v((size_t)n);
        env->GetIntArrayRegion(a, 0, n, v.data());
        env->DeleteLocalRef(a);

        if (n < 2) return false;

        w = v[0];
        h = v[1];
        px.assign((size_t)w * h, 0);

        for (size_t i = 0; i < px.size() && i + 2 < v.size(); i++) px[i] = (uint32_t)v[i + 2] & 0xFFFFFF;

        return w > 0 && h > 0;
    }

    bool AudioJ(const std::string& path, std::vector<int16_t>& mono, int& rate)
    {
        JNIEnv* env = Env();

        if (!env || !gDecodeAudio) return false;

        jstring s = env->NewStringUTF(path.c_str());
        auto a = (jshortArray)env->CallStaticObjectMethod(gMedia, gDecodeAudio, s);
        env->DeleteLocalRef(s);

        if (!a) return false;

        jsize n = env->GetArrayLength(a);

        if (n < 3) { env->DeleteLocalRef(a); return false; }

        std::vector<jshort> v((size_t)n);
        env->GetShortArrayRegion(a, 0, n, v.data());
        env->DeleteLocalRef(a);

        rate = (int)((uint16_t)v[0] | ((uint32_t)(uint16_t)v[1] << 16));
        mono.assign(v.begin() + 2, v.end());
        return rate > 0;
    }

    bool FrameJ(const std::string& path, int64_t timeMs, int maxWidth, int& w, int& h, std::vector<uint32_t>& px, int64_t& duration)
    {
        JNIEnv* env = Env();

        if (!env || !gVideoFrame) return false;

        jstring s = env->NewStringUTF(path.c_str());
        auto a = (jintArray)env->CallStaticObjectMethod(gMedia, gVideoFrame, s, (jlong)timeMs, (jint)maxWidth);
        env->DeleteLocalRef(s);

        if (!a) return false;

        jsize n = env->GetArrayLength(a);
        std::vector<jint> v((size_t)n);
        env->GetIntArrayRegion(a, 0, n, v.data());
        env->DeleteLocalRef(a);

        if (n < 3) return false;

        w = v[0];
        h = v[1];
        duration = v[2];
        px.assign((size_t)w * h, 0);

        for (size_t i = 0; i < px.size() && i + 3 < v.size(); i++) px[i] = (uint32_t)v[i + 3] & 0xFFFFFF;

        return w > 0 && h > 0;
    }

    // браузер оболочки: загрузка через Java (HTTPS, перенаправления). Ответ: "код\nтип\nадрес\nошибка\n\0" + тело
    thread_local const PcDownloadProgress* downloadProgress = nullptr;
    bool DownloadJ(const std::string& url, const std::string& path, uint64_t limit,
        const PcDownloadProgress& progress, std::string& error)
    {
        JNIEnv* env = Env();
        if (!env || !gDownload) { error = "Android downloader is unavailable"; return false; }
        jstring u = env->NewStringUTF(url.c_str()), p = env->NewStringUTF(path.c_str());
        downloadProgress = &progress;
        auto result = (jstring)env->CallStaticObjectMethod(gMedia, gDownload, u, p, (jlong)limit);
        downloadProgress = nullptr;
        env->DeleteLocalRef(u); env->DeleteLocalRef(p);
        if (env->ExceptionCheck()) { env->ExceptionClear(); error = "Android download failed"; return false; }
        if (!result) { error = "Empty download result"; return false; }
        const char* chars = env->GetStringUTFChars(result, nullptr);
        error = chars ? chars : "Download failed";
        if (chars) env->ReleaseStringUTFChars(result, chars);
        env->DeleteLocalRef(result);
        return error.empty();
    }

    bool HttpJ(const std::string& url, PcHttpResult& r)
    {
        JNIEnv* env = Env();

        if (!env || !gFetch) return false;

        jstring s = env->NewStringUTF(url.c_str());
        auto a = (jbyteArray)env->CallStaticObjectMethod(gMedia, gFetch, s);
        env->DeleteLocalRef(s);

        if (env->ExceptionCheck()) { env->ExceptionClear(); return false; }
        if (!a) return false;

        jsize n = env->GetArrayLength(a);
        std::string data((size_t)n, '\0');
        env->GetByteArrayRegion(a, 0, n, (jbyte*)data.data());
        env->DeleteLocalRef(a);

        size_t zero = data.find('\0');

        if (zero == std::string::npos) return false;

        std::string head = data.substr(0, zero);
        std::string parts[4];
        size_t at = 0;

        for (int i = 0; i < 4; i++)
        {
            size_t nl = head.find('\n', at);
            parts[i] = head.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
            at = nl == std::string::npos ? head.size() : nl + 1;
        }

        r.status = std::atoi(parts[0].c_str());
        r.contentType = parts[1];
        r.url = parts[2].empty() ? url : parts[2];
        r.error = parts[3];
        r.body = data.substr(zero + 1);
        r.ok = r.error.empty();
        return true;
    }

    // последний кадр (для снимка экрана)
    std::mutex gShotLock;
    std::vector<uint32_t> gShot;
    int gShotW = 0, gShotH = 0;

    // Потоки AP наследуют маску основного процессора. Если в неё попало слишком
    // мало ядер, ApMain сбрасывает привязку. Для 3–4 vCPU добавляем недостающие
    // ядра в порядке частоты, в пределах маски, разрешённой потоку при запуске.
    void PinToFastCores(int cpuCount)
    {
        const long count = std::min<long>(sysconf(_SC_NPROCESSORS_CONF), CPU_SETSIZE);
        std::vector<std::pair<long, int>> cores;
        cpu_set_t allowed;
        CPU_ZERO(&allowed);
        const bool haveMask = sched_getaffinity(0, sizeof(allowed), &allowed) == 0;

        for (int i = 0; haveMask && i < count; i++)
        {
            if (!CPU_ISSET(i, &allowed)) continue;
            std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(i) + "/cpufreq/cpuinfo_max_freq");
            long v = 0;

            if (f >> v && v > 0) cores.emplace_back(v, i);
        }

        const size_t minCores = cpuCount >= 3 ? (size_t)cpuCount : 1;
        if (cores.size() >= minCores)
        {
            std::sort(cores.rbegin(), cores.rend());
            const long cutoff = cores.front().first * 85 / 100;
            cpu_set_t set;
            CPU_ZERO(&set);

            for (size_t i = 0; i < cores.size(); i++)
            {
                if (i >= minCores && cores[i].first < cutoff) break;
                CPU_SET(cores[i].second, &set);
            }

            sched_setaffinity(0, sizeof(set), &set);
        }

        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);
    }

    // размер последнего кадра (для пересчёта касаний в координаты гостя)
    std::atomic<int> gFrameW{ 640 }, gFrameH{ 480 };
    std::atomic<int> gPaintFps{ 0 };
    std::atomic<int> gGuest3dRate{ -1 };

    std::string Str(JNIEnv* env, jstring s)
    {
        if (!s) return {};
        const char* c = env->GetStringUTFChars(s, nullptr);
        std::string r = c ? c : "";
        env->ReleaseStringUTFChars(s, c);
        return r;
    }

    void PcFromVm(PcConfig& pc, const VmConfig& vm)
    {
        pc.ramMb = vm.ramMb;
        pc.floppy = vm.floppy;
        pc.hdd = vm.hdd;
        pc.cdrom = vm.cdrom;
        pc.sharedFolder = vm.shared;
        pc.nic = vm.nic;
        pc.nic2 = vm.nic2;
        pc.vga = vm.vga;
        pc.bootFirst = vm.boot;
        pc.audio = vm.audio;
        pc.vramMb = vm.vramMb;
        pc.bootOrder = vm.bootOrder;
        pc.timeOffset = vm.timeOffset;
        pc.secureBoot = vm.secureBoot;
        pc.secureDb = vm.secureDb;
        pc.scsi = vm.scsi; pc.scsiImages = vm.scsiImages; pc.scsiCd = vm.scsiCd;
    pc.isaOnly = vm.isaOnly;
    pc.sataMode = vm.sataMode;
        pc.biosRom = vm.biosRom;
        pc.showLogo = vm.showLogo;
        pc.postDelayMs = (int)vm.logoMs;
        pc.numLock = vm.numLock;
        pc.cpuSse = vm.sse;
        pc.jit = vm.jit || vm.turbo;
        pc.turbo = vm.turbo;
        pc.fastMode = vm.fastMode;
        pc.bootHle = vm.bootHle;
        pc.ac97 = vm.ac97;
        pc.win9xLogoFix = vm.win9xLogoFix;
        pc.acpi = vm.acpi;
    pc.hpetEnabled = vm.hpetEnabled; pc.tscEnabled = vm.tscEnabled; pc.multiThread = vm.multiThread;
        pc.cpu64 = vm.x64;
        pc.pae = vm.pae;
        pc.ioapic = vm.ioapic;
        pc.cpuLimit = (int)vm.cpuLimit;
        pc.cpus = (int)vm.cpus;
        pc.firmware = vm.firmware;
        pc.uefiImage = vm.uefiImage;
        pc.sound = vm.sound;
        pc.voodoo = vm.voodoo;
        pc.hda = vm.hda;
        pc.usb = vm.usb;
        pc.touch = vm.touch;
        pc.modem = vm.modem;
    pc.network = vm.network;
    pc.networkMode = vm.networkMode; pc.dnsServer = vm.dnsServer; pc.hostForward = vm.hostForward;
    pc.forwardBind = vm.forwardBind; pc.tapAdapter = vm.tapAdapter;
        pc.logoImage = vm.logoImage;
        pc.guiWidth = vm.guiWidth;
        pc.guiHeight = vm.guiHeight;
        pc.textMode = vm.textMode;
    }

    // AAudio с Android 8. При отказе открытия или старта остаётся AudioTrack.
    struct AudioApi
    {
        bool ok = false;
        aaudio_result_t (*createBuilder)(AAudioStreamBuilder**) = nullptr;
        void (*setSampleRate)(AAudioStreamBuilder*, int32_t) = nullptr;
        void (*setChannelCount)(AAudioStreamBuilder*, int32_t) = nullptr;
        void (*setFormat)(AAudioStreamBuilder*, aaudio_format_t) = nullptr;
        void (*setPerformanceMode)(AAudioStreamBuilder*, aaudio_performance_mode_t) = nullptr;
        void (*setDataCallback)(AAudioStreamBuilder*, AAudioStream_dataCallback, void*) = nullptr;
        aaudio_result_t (*openStream)(AAudioStreamBuilder*, AAudioStream**) = nullptr;
        aaudio_result_t (*deleteBuilder)(AAudioStreamBuilder*) = nullptr;
        aaudio_result_t (*requestStart)(AAudioStream*) = nullptr;
        aaudio_result_t (*requestStop)(AAudioStream*) = nullptr;
        aaudio_result_t (*close)(AAudioStream*) = nullptr;
        int32_t (*getXruns)(AAudioStream*) = nullptr;
        int32_t (*getBurst)(AAudioStream*) = nullptr;
        int32_t (*getSize)(AAudioStream*) = nullptr;
        int32_t (*getCapacity)(AAudioStream*) = nullptr;
        aaudio_result_t (*setSize)(AAudioStream*, int32_t) = nullptr;
    };

    const AudioApi& Audio()
    {
        static AudioApi api = []()
        {
            AudioApi a;
            void* lib = dlopen("libaaudio.so", RTLD_NOW);

            if (!lib)
            {
                return a;
            }

            auto get = [&](auto& f, const char* name) { f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(dlsym(lib, name)); return f != nullptr; };

            a.ok = get(a.createBuilder, "AAudio_createStreamBuilder") && get(a.setSampleRate, "AAudioStreamBuilder_setSampleRate") &&
                get(a.setChannelCount, "AAudioStreamBuilder_setChannelCount") && get(a.setFormat, "AAudioStreamBuilder_setFormat") &&
                get(a.setPerformanceMode, "AAudioStreamBuilder_setPerformanceMode") && get(a.setDataCallback, "AAudioStreamBuilder_setDataCallback") &&
                get(a.openStream, "AAudioStreamBuilder_openStream") && get(a.deleteBuilder, "AAudioStreamBuilder_delete") &&
                get(a.requestStart, "AAudioStream_requestStart") && get(a.requestStop, "AAudioStream_requestStop") && get(a.close, "AAudioStream_close");
            get(a.getXruns, "AAudioStream_getXRunCount");
            get(a.getBurst, "AAudioStream_getFramesPerBurst");
            get(a.getSize, "AAudioStream_getBufferSizeInFrames");
            get(a.getCapacity, "AAudioStream_getBufferCapacityInFrames");
            get(a.setSize, "AAudioStream_setBufferSizeInFrames");
            return a;
        }();

        return api;
    }

    aaudio_data_callback_result_t AudioCallback(AAudioStream*, void* user, void* data, int32_t frames)
    {
        Session* s = (Session*)user;
        s->speaker.Fill((short*)data, frames);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    void StartAudio(Session& s)
    {
        const AudioApi& aa = Audio();
        AAudioStreamBuilder* b = nullptr;

        if (!aa.ok || aa.createBuilder(&b) != AAUDIO_OK)
        {
            return;
        }

        aa.setSampleRate(b, SoundDevice::SampleRate);
        aa.setChannelCount(b, 1);
        aa.setFormat(b, AAUDIO_FORMAT_PCM_I16);
        aa.setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        aa.setDataCallback(b, AudioCallback, &s);

        if (aa.openStream(b, &s.audio) == AAUDIO_OK)
        {
            if (aa.requestStart(s.audio) != AAUDIO_OK)
            {
                aa.close(s.audio);
                s.audio = nullptr;
            }
        }
        else
        {
            s.audio = nullptr;
        }

        aa.deleteBuilder(b);
    }

    // Только при реальных пропусках добавляем одну порцию устройства, максимум до 50 мс.
    // Проверка в потоке статистики, вне callback. Частота, DMA и сами отсчёты не меняются.
    void CheckAudio(Session& s)
    {
        if (!s.audio) return;
        const auto& api = Audio();
        if (!api.getXruns || !api.getBurst || !api.getSize || !api.getCapacity || !api.setSize) return;
        const int xruns = api.getXruns(s.audio);
        if (xruns <= s.lastXruns) return;
        s.lastXruns = xruns;
        const int burst = api.getBurst(s.audio);
        const int size = api.getSize(s.audio);
        const int limit = std::min(api.getCapacity(s.audio), SoundDevice::SampleRate / 20);
        if (burst > 0 && size > 0 && size < limit) api.setSize(s.audio, size + std::min(burst, limit - size));
    }

    // ---- вывод кадра: OpenGL ES (чёткое масштабирование без «мыла») или CPU (ANativeWindow_lock) ----
    std::atomic<bool> gUseGl{ true };
    std::atomic<bool> gSmooth{ false };
    std::atomic<bool> gCrt{ false };

    // окно передаётся потоку рисования: он сам создаёт и уничтожает EGL на нём
    std::mutex gHandLock;
    std::condition_variable gHandCv;
    ANativeWindow* gPendingWindow = nullptr;
    int gWindowGen = 0;
    int gWindowAck = 0;
    std::atomic<bool> gPainterAlive{ false };
    std::atomic<unsigned> gInputGen{ 0 };
    std::atomic<bool> gForceDraw{ false };

    void WakePainter()
    {
        gInputGen.fetch_add(1, std::memory_order_relaxed);
        gHandCv.notify_all();
    }

    struct Gl
    {
        EGLDisplay display = EGL_NO_DISPLAY;
        EGLSurface surface = EGL_NO_SURFACE;
        EGLContext context = EGL_NO_CONTEXT;
        GLuint program = 0, texture = 0, buffer = 0;
        int texW = 0, texH = 0;
        GLint maxTexture = 0;
        GLenum filter = 0;
        GLint aPos = -1, uTex = -1, uCrt = -1;
        std::vector<uint32_t> packed;

        void Destroy()
        {
            if (display != EGL_NO_DISPLAY)
            {
                eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

                if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
                if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);

                eglTerminate(display);
            }

            *this = Gl();
        }

        static GLuint Shader(GLenum type, const char* precision, const char* src)
        {
            GLuint s = glCreateShader(type);
            if (!s) return 0;
            const char* parts[] = { precision, src };
            glShaderSource(s, 2, parts, nullptr);
            glCompileShader(s);
            GLint ok = 0;
            glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
            if (!ok) { glDeleteShader(s); return 0; }
            return s;
        }

        bool Init(ANativeWindow* win)
        {
            display = eglGetDisplay(EGL_DEFAULT_DISPLAY);

            if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr))
            {
                return false;
            }

            const EGLint attr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
            EGLConfig config;
            EGLint count = 0;

            if (!eglChooseConfig(display, attr, &config, 1, &count) || count < 1)
            {
                return false;
            }

            const EGLint ctx[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };

            surface = eglCreateWindowSurface(display, config, win, nullptr);
            context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx);

            if (surface == EGL_NO_SURFACE || context == EGL_NO_CONTEXT || !eglMakeCurrent(display, surface, surface, context))
            {
                return false;
            }

            eglSwapInterval(display, 1);

            // При 3392×2400 mediump может округлить соседние координаты до
            // одной колонки. Точность varying должна совпадать у обоих шейдеров.
            GLint range[2] = {}, bits = 0;
            glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER, GL_HIGH_FLOAT, range, &bits);
            const char* precision = bits > 0 ? "precision highp float;\n" : "precision mediump float;\n";
            GLuint vs = Shader(GL_VERTEX_SHADER, precision,
                "attribute highp vec2 p; varying vec2 uv; void main(){ uv = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5); gl_Position = vec4(p, 0.0, 1.0); }");
            GLuint fs = Shader(GL_FRAGMENT_SHADER, precision,
                "varying vec2 uv; uniform sampler2D t; uniform float crt;"
                "void main(){ vec3 c = texture2D(t, uv).bgr;"
                "if (crt > 0.0 && fract(gl_FragCoord.y * 0.5) > 0.5) c *= 0.76;"
                "gl_FragColor = vec4(c, 1.0); }");

            if (!vs || !fs) return false;
            program = glCreateProgram();
            glAttachShader(program, vs);
            glAttachShader(program, fs);
            glLinkProgram(program);
            glDeleteShader(vs);
            glDeleteShader(fs);
            GLint linked = 0;
            glGetProgramiv(program, GL_LINK_STATUS, &linked);
            if (!linked) return false;
            glUseProgram(program);

            aPos = glGetAttribLocation(program, "p");
            uTex = glGetUniformLocation(program, "t");
            uCrt = glGetUniformLocation(program, "crt");
            if (aPos < 0 || uTex < 0 || uCrt < 0) return false;

            const float quad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };

            glGenBuffers(1, &buffer);
            glBindBuffer(GL_ARRAY_BUFFER, buffer);
            glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
            glGenTextures(1, &texture);
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexture);
            glUniform1i(uTex, 0);
            glEnableVertexAttribArray((GLuint)aPos);
            glVertexAttribPointer((GLuint)aPos, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

            return maxTexture > 0 && glGetError() == GL_NO_ERROR;
        }

        enum class Result { Posted, Resizing, Failed };

        Result Draw(const uint32_t* px, int w, int h, bool smooth, bool crt, const AndroidFrame::Damage& damage)
        {
            EGLint sw = 0, sh = 0;
            if (w > maxTexture || h > maxTexture ||
                !eglQuerySurface(display, surface, EGL_WIDTH, &sw) ||
                !eglQuerySurface(display, surface, EGL_HEIGHT, &sh))
                return Result::Failed;
            // При повороте размер поверхности может временно стать нулевым.
            if (sw <= 0 || sh <= 0) return Result::Resizing;

            glViewport(0, 0, sw, sh);
            const GLenum desired = smooth ? GL_LINEAR : GL_NEAREST;
            if (filter != desired)
            {
                filter = desired;
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
            }

            // У контекста одна постоянная текстура. Обновляем в ней полосы,
            // а в очередной буфер EGL всегда рисуем весь экран.
            if (w != texW || h != texH)
            {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
                texW = w;
                texH = h;
            }
            else for (int i = 0; i < damage.count; ++i)
            {
                const auto rect = damage.bands[i];
                glTexSubImage2D(GL_TEXTURE_2D, 0, rect.left, rect.first, rect.right - rect.left,
                    rect.end - rect.first, GL_RGBA, GL_UNSIGNED_BYTE, AndroidFrame::Upload(px, w, rect, packed));
            }

            glUniform1f(uCrt, crt ? 1.0f : 0.0f);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            return glGetError() == GL_NO_ERROR && eglSwapBuffers(display, surface) == EGL_TRUE
                ? Result::Posted : Result::Failed;
        }
    };

    bool CpuDraw(ANativeWindow* win, const uint32_t* pixels, int w, int h, int& lastW, int& lastH,
        const AndroidFrame::Damage& damage)
    {
        const bool resized = w != lastW || h != lastH;
        if (resized)
        {
            if (ANativeWindow_setBuffersGeometry(win, w, h, WINDOW_FORMAT_RGBX_8888) != 0) return false;
            lastW = w;
            lastH = h;
        }

        const auto rows = damage.bounds();
        const bool partial = !resized && damage.count && rows.pixels() < size_t(w) * h;
        ARect repair = partial ? ARect{rows.left, rows.first, rows.right, rows.end} : ARect{0, 0, w, h};
        ANativeWindow_Buffer buf{};
        if (ANativeWindow_lock(win, &buf, partial ? &repair : nullptr) != 0) return false;
        const bool valid = buf.bits && buf.width == w && buf.height == h && buf.stride >= w &&
            (buf.format == WINDOW_FORMAT_RGBX_8888 || buf.format == WINDOW_FORMAT_RGBA_8888);
        if (valid)
        {
            // Android вправе расширить регион (другой буфер в очереди).
            AndroidFrame::BlitRgbx(pixels, w, h, static_cast<uint32_t*>(buf.bits),
                buf.stride, repair.left, repair.top, repair.right, repair.bottom);
        }
        else lastW = lastH = 0;
        return ANativeWindow_unlockAndPost(win) == 0 && valid;
    }

    // Обычная линейная VESA 32 bpp уже хранит BGRX. Альфа игнорируется шейдером
    // и выставляется отдельно при сохранении PNG и выводе через CPU. Режимы
    // с курсором или отдельным дисплеем всегда проходят общий RenderPcScreen.
    const uint8_t* LinearVbe(const PcMachine& m, int& w, int& h, size_t& pitch)
    {
        const auto v = m.vga.vbe;
        if (!v.enabled || v.bpp != 32 || v.width <= 0 || v.width > PcMaxFrameWidth ||
            v.height <= 0 || v.height > PcMaxFrameHeight ||
            !AndroidFrame::Fits(m.vram.size(), v.start, v.pitch, v.width, v.height) ||
            m.cirrus.enabled || m.vmsvga.enabled || m.virtioGpu.enabled || m.dgpu.enabled || m.voodoo.enabled)
            return nullptr;
        w = v.width;
        h = v.height;
        pitch = v.pitch;
        return m.vram.data() + v.start;
    }

    void PaintLoop(Session* s)
    {
        std::vector<uint32_t> pixels;
        // Последний представленный кадр одновременно служит источником скриншотов.
        // Вне потока рисования он только читается и только под gShotLock.
        auto& previous = gShot;
        {
            std::lock_guard<std::mutex> lock(gShotLock);
            gShotW = gShotH = 0;
        }
        size_t previousN = 0;
        bool previousCrt = false;
        auto start = std::chrono::steady_clock::now();
        auto lastPresent = start, fpsStart = start, activeUntil = start, burstUntil = start;
        unsigned inputGen = gInputGen.load();
        int frames = 0;
        gPaintFps = 0;
        gGuest3dRate = -1;
        AndroidPresentMeter::Window guest3d;
        ANativeWindow* win = nullptr;
        int gen = -1;
        Gl gl;
        bool glOk = false;
        int lastW = 0, lastH = 0, idleFrames = 0;

        gPainterAlive = true;

        while (s->running)
        {
            auto frameStart = std::chrono::steady_clock::now();

            // новое окно (или его нет): EGL пересоздаётся здесь же, в потоке рисования
            {
                std::unique_lock<std::mutex> lock(gHandLock);

                if (gen != gWindowGen)
                {
                    gl.Destroy();
                    glOk = false;

                    if (win)
                    {
                        ANativeWindow_release(win);
                    }

                    win = gPendingWindow;

                    if (win)
                    {
                        ANativeWindow_acquire(win);
                    }

                    gen = gWindowGen;
                    gWindowAck = gen;
                    lastW = lastH = 0;
                    previousN = 0;
                    gHandCv.notify_all();
                    // Своя ссылка на новое окно уже получена, старое освобождено.
                    // Компиляция шейдеров не должна удерживать поток интерфейса.
                    lock.unlock();

                    if (win && gUseGl)
                    {
                        glOk = gl.Init(win);

                        if (!glOk)
                        {
                            gl.Destroy();
                        }
                    }
                }
            }

            // При свёрнутом приложении нет потребителя кадра. Не конвертируем
            // и не сравниваем мегабайты видеопамяти 125 раз в секунду в фоне.
            if (!win || s->machine->snapshotCommand.load() != 0 || s->machine->suspendHold)
            {
                if (s->machine->powerOffRequested) { s->running = false; break; }
                std::unique_lock<std::mutex> lock(gHandLock);
                gHandCv.wait_for(lock, std::chrono::milliseconds(win ? 16 : 100), [&] { return gen != gWindowGen || !s->running; });
                continue;
            }

            const unsigned input = gInputGen.load(std::memory_order_relaxed);
            if (input != inputGen)
            {
                inputGen = input;
                activeUntil = frameStart + std::chrono::milliseconds(150);
                if (s->machine->config.fastMode)
                    burstUntil = frameStart + std::chrono::milliseconds(40);
            }
            int w = 640, h = 480;
            long ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(frameStart - start).count();

            size_t pitch = 0;
            const uint8_t* linear = LinearVbe(*s->machine, w, h, pitch);
            if (!linear)
            {
                pixels.resize((size_t)PcMaxFrameWidth * PcMaxFrameHeight);
                RenderPcScreen(*s->machine, pixels.data(), w, h, (ms / 400) % 2 == 0);
                pitch = size_t(w) * 4;
            }

            gFrameW = w;
            gFrameH = h;

            size_t n = (size_t)w * h;
            auto damage = AndroidFrame::Damage::Full(w, h);
            if (previousN == n && w == gShotW && h == gShotH)
            {
                damage = AndroidFrame::Compare(linear ? linear : reinterpret_cast<const uint8_t*>(pixels.data()),
                    pitch, previous.data(), w, h);
            }
            const bool same = damage.count == 0;
            idleFrames = same ? std::min(idleFrames + 1, 100) : 0;

            // неизменный кадр не перерисовываем (экономия батареи), но раз в секунду — всё равно
            const bool crt = gCrt.load();
            const bool force = gForceDraw.exchange(false);
            bool retry = false;
            if (!same || crt != previousCrt || force || frameStart - lastPresent >= std::chrono::seconds(1))
            {
                if (!same)
                {
                    std::lock_guard<std::mutex> lock(gShotLock);
                    if (linear)
                    {
                        if (previous.size() < n) previous.resize(n);
                        AndroidFrame::Copy(linear, pitch, previous.data(), w, damage);
                    }
                    else
                    {
                        std::swap(previous, pixels);
                    }
                    gShotW = w;
                    gShotH = h;
                }
                previousN = n;
                previousCrt = crt;

                bool posted = false;
                if (glOk)
                {
                    const auto result = gl.Draw(previous.data(), w, h,
                        gSmooth || s->machine->bios.CurrentApplet() == PcBios::Applet::Gui, crt, damage);
                    posted = result == Gl::Result::Posted;
                    if (result == Gl::Result::Failed)
                    {
                        // Неподдерживаемый размер текстуры или потеря контекста.
                        // Освободить производителя EGL, прежде чем захватывать очередь CPU.
                        gl.Destroy();
                        glOk = false;
                        lastW = lastH = 0;
                    }
                }
                if (!glOk) posted = CpuDraw(win, previous.data(), w, h, lastW, lastH, damage);
                if (posted)
                {
                    if (!same) ++frames;
                    lastPresent = frameStart;
                }
                else { previousN = 0; retry = true; }
            }

            const double seconds = std::chrono::duration<double>(frameStart - fpsStart).count();
            if (seconds >= 1.0)
            {
                // Только успешно отправленные изменившиеся кадры. Опрос экрана не считается.
                gPaintFps = int(frames / seconds + 0.5);
                gGuest3dRate = guest3d.Rate(seconds);
                frames = 0;
                fpsStart = frameStart;
            }

            if (s->machine->powerOffRequested)
            {
                s->running = false;
                break;
            }

            // При движении EGL задаёт темп экрана. На неподвижном рабочем столе
            // снижаем частоту проверок до 30 Гц, не задерживая следующий ввод.
            int periodMs = retry ? 33 : 8;
            // After an input event the guest may still be drawing. Recheck
            // sooner on small linear desktops, without spinning on 4K frames.
            if (!retry && linear && frameStart < burstUntil && n <= 2304000 &&
                (same || damage.bounds().pixels() < n / 4)) periodMs = 4;
            if (!retry && same && frameStart >= activeUntil && idleFrames > 8) periodMs = idleFrames > 24 ? 33 : 16;
            std::unique_lock<std::mutex> lock(gHandLock);
            gHandCv.wait_until(lock, frameStart + std::chrono::milliseconds(periodMs), [&] {
                return gen != gWindowGen || !s->running || gForceDraw.load() ||
                    (!retry && periodMs > 4 && inputGen != gInputGen.load(std::memory_order_relaxed));
            });
        }

        gl.Destroy();

        if (win)
        {
            ANativeWindow_release(win);
        }

        std::lock_guard<std::mutex> lock(gHandLock);
        gPainterAlive = false;
        gWindowAck = gWindowGen;
        gHandCv.notify_all();
    }

    void Stop()
    {
        std::shared_ptr<Session> s;

        {
            std::lock_guard<std::mutex> lock(gLock);
            s = std::move(gSession);
        }

        if (!s)
        {
            return;
        }

        s->running = false;
        gHandCv.notify_all();

        if (s->painter.joinable()) s->painter.join();
        if (s->worker.joinable()) s->worker.join();

        if (s->audio)
        {
            Audio().requestStop(s->audio);
            Audio().close(s->audio);
        }

        if (s->machine)
        {
            s->machine->FlushDisks();
        }
    }

    PcMachine* Machine()
    {
        return gSession && gSession->machine ? gSession->machine.get() : nullptr;
    }
}


extern "C" {

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_init(JNIEnv* env, jclass, jstring dataDir, jint langId, jstring dns)
{
    gDimoboxDataDir = Str(env, dataDir);
    gDimoboxLangId = (uint16_t)langId;
    gDimoboxDns = Str(env, dns);

    env->GetJavaVM(&gVm);
    if (!gGuiFonts)
    {
        if (jclass fonts = env->FindClass("com/dimobox/GuiFonts"))
        {
            gGuiFonts = (jclass)env->NewGlobalRef(fonts);
            gRasterText = env->GetStaticMethodID(gGuiFonts, "raster", "(Ljava/lang/String;II)[I");
            env->DeleteLocalRef(fonts);
        }
        env->ExceptionClear();
    }
    PcGuiText::SetRenderer(RasterTextJ);

    if (jclass c = env->FindClass("com/dimobox/MediaHelper"))
    {
        gMedia = (jclass)env->NewGlobalRef(c);
        gDecodeImage = env->GetStaticMethodID(gMedia, "decodeImage", "(Ljava/lang/String;)[I");
        gDecodeAudio = env->GetStaticMethodID(gMedia, "decodeAudio", "(Ljava/lang/String;)[S");
        gVideoFrame = env->GetStaticMethodID(gMedia, "videoFrame", "(Ljava/lang/String;JI)[I");
        gDownload = env->GetStaticMethodID(gMedia, "download", "(Ljava/lang/String;Ljava/lang/String;J)Ljava/lang/String;");
        gFetch = env->GetStaticMethodID(gMedia, "fetch", "(Ljava/lang/String;)[B");
    }

    env->ExceptionClear();

    std::string temp = gDimoboxDataDir + "/tmp";
    mkdir(temp.c_str(), 0700);
    PcMedia::SetHooks(ImageJ, AudioJ, FrameJ, temp);
    if (jclass c = env->FindClass("com/dimobox/CoreFilePicker"))
    {
        auto cls = (jclass)env->NewGlobalRef(c);
        auto request = env->GetStaticMethodID(cls,"request","()V");
        PcCoreSetImportPicker([cls,request] {
            if (auto e=Env()) { e->CallStaticVoidMethod(cls,request); if (e->ExceptionCheck()) { e->ExceptionClear(); PcCoreFinishImport({"","","Ошибка выбора файла"}); } }
        });
        env->DeleteLocalRef(c);
    }
    PcHttpSetHook(HttpJ);
    PcSetDownloadHook(DownloadJ);
}

// vmDir — папка с vm.cfg; cd/floppy — пути, подставляемые вместо записанных (файлы из «Загрузок» через /proc/self/fd)
JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_coreFilePicked(JNIEnv* env,jclass,jstring path,jstring name,jstring error)
{
    auto get=[&](jstring s) { const char* p=env->GetStringUTFChars(s,nullptr); std::string value=p?p:""; if(p)env->ReleaseStringUTFChars(s,p); return value; };
    PcCoreFinishImport({get(path),get(name),get(error)});
}

JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_downloadProgress(JNIEnv*, jclass, jlong done, jlong total)
{
    return !downloadProgress || !*downloadProgress || (*downloadProgress)((uint64_t)done, (uint64_t)total);
}

JNIEXPORT jstring JNICALL Java_com_dimobox_NativeBridge_start(JNIEnv* env, jclass, jstring vmDir, jstring cd, jstring floppy, jstring hdd, jobjectArray scsiPaths, jstring restore, jlong usbTicket)
{
    std::string dir = Str(env, vmDir);
    PendingUsbDisk usb;
    if (usbTicket != 0)
    {
        std::lock_guard<std::mutex> lock(gUsbDiskLock);
        if (gUsbDisk.ticket != usbTicket || gUsbDisk.vmDir != dir || !gUsbDisk.disk)
            return env->NewStringUTF("USB drive selection expired. Select the drive again.");
        usb = std::move(gUsbDisk);
        gUsbDisk = {};
    }

    Stop();

    VmConfig vm;

    if (!OpenVm(dir, vm))
    {
        return env->NewStringUTF("vm.cfg");
    }

    chdir(dir.c_str());

    PcConfig pc;
    PcFromVm(pc, vm);
    pc.vmFolder = dir;

    std::string c = Str(env, cd), f = Str(env, floppy), h = Str(env, hdd);

    if (!c.empty()) pc.cdrom = c;
    if (!f.empty()) pc.floppy = f;
    if (!h.empty()) pc.hdd = h;
    if (scsiPaths) for (jsize i = 0; i < std::min<jsize>(7, env->GetArrayLength(scsiPaths)); i++)
    {
        auto value = static_cast<jstring>(env->GetObjectArrayElement(scsiPaths, i));
        std::string path = Str(env, value);
        if (!path.empty()) pc.scsiImages[i] = path;
        env->DeleteLocalRef(value);
    }

    // JIT нет только на неизвестных процессорах (ARM64 и x86-64 — есть)
    if (!PC_JIT_HOST)
    {
        pc.jit = false;
    }

    pc.usbBootFirst = usb.disk && usb.bootFirst;

    // Older builds silently capped 256 MiB at 128 MiB. Match that buffer
    // only for this resume. LoadState still validates the entire snapshot.
    const std::string restoreDir = restore ? Str(env, restore) : std::string();
    if (!restoreDir.empty() && pc.vramMb > 128)
    {
        if (FILE* f = std::fopen((restoreDir + "/state.bin").c_str(), "rb"))
        {
            // DBMS versions 1..8: magic, version, ram32, high64, video64.
            uint32_t header[7] = {};
            const bool read = std::fread(header, sizeof(header), 1, f) == 1;
            std::fclose(f);
            const bool svga = pc.vga == "vmsvga" || pc.vga == "vmsvga3d" || pc.vga == "vboxsvga";
            const size_t legacyBytes = (128u << 20) + (svga ? PcVmsvga::FifoSize : 0u);
            if (read && header[0] == 0x534D4244 && header[1] >= 1 && header[1] <= 8 &&
                header[5] == legacyBytes && header[6] == 0)
                pc.vramMb = 128;
        }
    }

    auto s = std::make_shared<Session>();

    try
    {
        s->machine = std::make_unique<PcMachine>(pc);
    }
    catch (const std::exception& e)
    {
        return env->NewStringUTF(e.what());
    }

    PcMachine& m = *s->machine;
    if (pc.scsi) for (unsigned i = 0; i < 7; i++)
    {
        if (!pc.scsiImages[i].empty() && !m.scsi.targets[i].read)
        {
            std::string error = "Cannot open SCSI ID " + std::to_string(i);
            return env->NewStringUTF(error.c_str());
        }
    }

    // флешка — до включения: BIOS при POST увидит её в списке дисков и в порядке загрузки
    if (usb.disk)
    {
        m.AttachUsbDisk(std::move(usb.disk), usb.name, usb.writable);
    }

    s->mix.first = pc.sound ? (AudioSource*)&m.sb16 : nullptr;
    s->mix.second = pc.hda ? (AudioSource*)&m.hda : nullptr;
    s->mix.third = pc.ac97 ? (AudioSource*)&m.ac97 : nullptr;

    if (pc.audio)
    {
        m.speaker = &s->speaker;

        if (s->mix.first || s->mix.second || s->mix.third)
        {
            s->speaker.source = &s->mix;
        }

        StartAudio(*s);
    }

    // Снимок подключён до первого RunSlice: BIOS не успеет записать что-либо на диск.
    if (restore)
    {
        m.snapshotDir = restoreDir;
        m.snapshotResult = 0;
        m.snapshotCommand = 2;
    }
    s->running = true;

    Session* raw = s.get();

    if (!restore) s->coldStart = std::chrono::steady_clock::now();
    s->worker = std::thread([raw] { PinToFastCores(raw->machine->cpuCount); raw->machine->ThreadMain(raw->running); });
    s->painter = std::thread([raw] { PaintLoop(raw); });

    std::lock_guard<std::mutex> lock(gLock);
    gSession = std::move(s);

    return nullptr;
}

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_stop(JNIEnv*, jclass)
{
    Stop();
}

JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_isRunning(JNIEnv*, jclass)
{
    std::lock_guard<std::mutex> lock(gLock);
    return gSession && gSession->running ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_setSurface(JNIEnv* env, jclass, jobject surface)
{
    ANativeWindow* win = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    std::unique_lock<std::mutex> lock(gHandLock);

    // surfaceCreated и следующий surfaceChanged обычно указывают на одну очередь.
    // При изменении размера достаточно обновить viewport существующего EGL.
    if (win && gPendingWindow == win)
    {
        ANativeWindow_release(win);
        gForceDraw = true;
        gHandCv.notify_all();
        return;
    }

    if (gPendingWindow)
    {
        ANativeWindow_release(gPendingWindow);
    }

    gPendingWindow = win;
    int gen = ++gWindowGen;
    gHandCv.notify_all();

    // ждём, пока поток рисования отпустит старое окно (иначе EGL рисует в уничтоженную поверхность)
    if (gPainterAlive)
    {
        gHandCv.wait_for(lock, std::chrono::milliseconds(700), [gen] { return gWindowAck >= gen || !gPainterAlive; });
    }
}

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_setRender(JNIEnv*, jclass, jboolean gl, jboolean smooth)
{
    gUseGl = gl == JNI_TRUE;
    gSmooth = smooth == JNI_TRUE;
}


JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_setCrt(JNIEnv*, jclass, jboolean enabled)
{
    gCrt = enabled == JNI_TRUE;
    gForceDraw = true;
    gHandCv.notify_all();
}


JNIEXPORT jstring JNICALL Java_com_dimobox_NativeBridge_serialLog(JNIEnv* env, jclass)
{
    std::lock_guard<std::mutex> lock(gLock);
    auto* machine = Machine();
    const auto text = machine ? machine->SerialLog() : std::string();
    return env->NewStringUTF(text.c_str());
}


// энергосбережение: доля времени работы процессора гостя (100 — без ограничения)
// общая папка на ходу: образ собирается вне блокировки (большая папка — долго, иначе «Приложение не отвечает»)
JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_attachShared(JNIEnv* env, jclass, jstring folder)
{
    std::string path = Str(env, folder), image;

    {
        std::lock_guard<std::mutex> lock(gLock);
        PcMachine* m = Machine();

        if (!m)
        {
            return JNI_FALSE;
        }

        if (m->SharedAttached())
        {
            m->sharedSyncRequest = true;
            m->sharedRescan = true;
            return JNI_TRUE;
        }

        image = m->config.sharedImage;
    }

    // виртуальный диск из папки: только список файлов, без копирования (папка любого размера)
    std::string message;
    std::unique_ptr<PcImageFormat> disk = OpenSharedFolder(path, image, message);

    if (!disk)
    {
        return JNI_FALSE;
    }

    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();

    if (!m)
    {
        return JNI_FALSE;
    }

    m->QueueShared(path, std::move(disk));
    return JNI_TRUE;
}

// размер, который просим у гостя (гостевые дополнения меняют разрешение под экран телефона)
JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_setDesiredSize(JNIEnv*, jclass, jint w, jint h)
{
    std::lock_guard<std::mutex> lock(gLock);

    if (PcMachine* m = Machine())
    {
        m->desiredWidth = w & ~7;
        m->desiredHeight = h & ~1;
    }
}

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_setSpeedLimit(JNIEnv*, jclass, jint percent)
{
    std::lock_guard<std::mutex> lock(gLock);

    if (PcMachine* m = Machine())
    {
        m->speedLimit = percent < 25 ? 25 : (percent > 100 ? 100 : percent);
    }
}


// скан-коды набора 1 (с E0 для extended)
JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_keys(JNIEnv* env, jclass, jbyteArray codes)
{
    std::lock_guard<std::mutex> lock(gLock);

    if (PcMachine* m = Machine())
    {
        jsize n = env->GetArrayLength(codes);
        uint8_t stack[16];
        std::vector<uint8_t> large;
        if (n > (jsize)sizeof(stack)) large.resize((size_t)n);
        uint8_t* b = large.empty() ? stack : large.data();
        env->GetByteArrayRegion(codes, 0, n, (jbyte*)b);
        m->PressKeys(b, (int)n);
        WakePainter();
    }
}

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_mouse(JNIEnv*, jclass, jint dx, jint dy, jint wheel, jint buttons)
{
    std::lock_guard<std::mutex> lock(gLock);

    if (PcMachine* m = Machine())
    {
        m->MoveMouse(dx, -dy, -wheel, (uint8_t)buttons);
        WakePainter();
    }
}

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_command(JNIEnv*, jclass, jint cmd)
{
    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();

    if (!m) return;

    switch (cmd)
    {
    case 1: m->paused = !m->paused; break;
    case 2: m->RequestReset(); break;
    case 3: m->acpiPm.powerButtonRequest = true; break;
    case 4: gSession->speaker.muted = !gSession->speaker.muted; break;
    case 5: m->suspendHold = false; break;      // вернулись из фона после снимка 4 — продолжить работу
    default: break;
    }
}

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_changeMedia(JNIEnv* env, jclass, jstring floppy, jstring cd)
{
    std::lock_guard<std::mutex> lock(gLock);

    if (PcMachine* m = Machine())
    {
        m->ChangeMedia(Str(env, floppy), Str(env, cd));
    }
}

JNIEXPORT jlong JNICALL Java_com_dimobox_NativeBridge_usbDiskBegin(JNIEnv* env, jclass, jstring vmDir)
{
    PendingUsbDisk previous;
    std::lock_guard<std::mutex> lock(gUsbDiskLock);
    previous = std::move(gUsbDisk);
    gUsbDisk = {};
    gUsbDisk.ticket = ++gNextUsbTicket;
    gUsbDisk.vmDir = Str(env, vmDir);
    return gUsbDisk.ticket;
}

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_usbDiskCancel(JNIEnv*, jclass, jlong ticket)
{
    PendingUsbDisk previous;
    std::lock_guard<std::mutex> lock(gUsbDiskLock);
    if (ticket != 0 && gUsbDisk.ticket == ticket)
    {
        previous = std::move(gUsbDisk);
        gUsbDisk = {};
    }
}

// USB-флешка как диск машины (установка Windows с флешки): дескриптор usbfs от UsbManager.openDevice (копируется).
// Флешка открывается сразу (INQUIRY, ёмкость — до ~10 с, звать не из потока интерфейса) и ждёт запуска машины.
// "+<название> · <МБ>" — готово, "-<ошибка>" — не вышло
JNIEXPORT jstring JNICALL Java_com_dimobox_NativeBridge_usbDiskPrepare(JNIEnv* env, jclass, jlong ticket, jint fd, jboolean writable, jboolean bootFirst)
{
    {
        std::lock_guard<std::mutex> lock(gUsbDiskLock);
        if (ticket == 0 || ticket != gUsbDisk.ticket || gUsbDisk.disk)
            return env->NewStringUTF("-USB drive selection expired");
    }
    std::string error, product;
    std::unique_ptr<PcImageFormat> disk = OpenUsbStorageFd(fd, writable == JNI_TRUE, error, &product);

    if (!disk)
    {
        return env->NewStringUTF(("-" + error).c_str());
    }

    std::string text = "+" + (product.empty() ? std::string("USB") : product) + " · " + std::to_string(disk->Size() / (1024 * 1024)) + " MB";

    std::lock_guard<std::mutex> lock(gUsbDiskLock);

    if (ticket != gUsbDisk.ticket || gUsbDisk.disk)
        return env->NewStringUTF("-USB drive selection expired");
    gUsbDisk.disk = std::move(disk);
    gUsbDisk.name = product.empty() ? "USB flash drive" : product;
    gUsbDisk.writable = writable == JNI_TRUE;
    gUsbDisk.bootFirst = bootFirst == JNI_TRUE;

    return env->NewStringUTF(text.c_str());
}

// проброс USB: дескриптор usbfs от UsbManager.openDevice (копируется), номер устройства в контроллере или -1
JNIEXPORT jint JNICALL Java_com_dimobox_NativeBridge_usbAttach(JNIEnv* env, jclass, jint fd, jstring name)
{
    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();

    if (!m || !m->usb.enabled)
    {
        return -1;
    }

    std::unique_ptr<UsbDevice> device = CreateUsbHostDevice(fd, Str(env, name));

    if (!device)
    {
        return -2;
    }

    return m->usb.Attach(std::move(device));
}

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_usbDetach(JNIEnv*, jclass, jint id)
{
    std::lock_guard<std::mutex> lock(gLock);

    if (PcMachine* m = Machine())
    {
        m->usb.Detach(id);
    }
}

JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_usbEnabled(JNIEnv*, jclass)
{
    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();

    return m && m->usb.enabled ? JNI_TRUE : JNI_FALSE;
}

// сенсорный экран: палец id (0..9), x, y — 0..32767 по кадру гостя
JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_touch(JNIEnv*, jclass, jint id, jint x, jint y, jboolean down)
{
    std::lock_guard<std::mutex> lock(gLock);

    if (PcMachine* m = Machine(); m && m->usbInput)
    {
        m->usbInput->Touch(id, x, y, down != JNI_FALSE);
        WakePainter();
    }
}

// акселерометр: ускорение в g по осям экрана гостя (как у Windows: X вправо, Y вверх, Z из экрана; лёжа экраном вверх Z = -1)
JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_accel(JNIEnv*, jclass, jfloat x, jfloat y, jfloat z)
{
    std::lock_guard<std::mutex> lock(gLock);

    if (PcMachine* m = Machine(); m && m->usbInput)
    {
        m->usbInput->Accel(x, y, z);
    }
}

// 1 — гость пользуется сенсорным экраном (мультитач), 2 — как абсолютной мышью, 0 — нет экрана или гость его не опрашивает
JNIEXPORT jint JNICALL Java_com_dimobox_NativeBridge_touchState(JNIEnv*, jclass)
{
    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();

    return m && m->usbInput ? m->usbInput->State() : 0;
}

// включить/выключить сенсорный экран и датчик наклона на ходу
JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_setTouch(JNIEnv*, jclass, jboolean on)
{
    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();

    return m && m->SetTouch(on != JNI_FALSE) ? JNI_TRUE : JNI_FALSE;
}

// включён ли в машине сенсорный экран
JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_touchEnabled(JNIEnv*, jclass)
{
    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();

    return m && m->usbInput ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL Java_com_dimobox_NativeBridge_status(JNIEnv* env, jclass)
{
    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();
    char text[160];

    if (!m)
    {
        return env->NewStringUTF("");
    }

    CheckAudio(*gSession);
    char rate[32]{};
    const int guestRate = gGuest3dRate.load();
    if (guestRate >= 0) std::snprintf(rate, sizeof(rate), "  3D %d/s", guestRate);
    std::snprintf(text, sizeof(text), "%.0f MIPS  %d FPS%s  %dx%d%s%s%s", m->mips.load(), gPaintFps.load(), rate, gFrameW.load(), gFrameH.load(),
        m->paused ? "  ||" : "", (PC_JIT_HOST && m->config.jit) ? "  JIT" : "", m->config.turbo ? "  TURBO" : "");

    std::string statusText;
    if (gSession->coldStart != std::chrono::steady_clock::time_point{})
    {
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - gSession->coldStart).count();
        if (elapsed < 180) statusText = "+" + std::to_string(elapsed) + "s  ";
    }
    if (m->showBootHle.load(std::memory_order_relaxed)) statusText += "HLE  ";
    statusText += text;
    if (!m->net.nat.Error().empty()) statusText += " | " + m->net.nat.Error();
    return env->NewStringUTF(statusText.c_str());
}

JNIEXPORT jintArray JNICALL Java_com_dimobox_NativeBridge_frameSize(JNIEnv* env, jclass)
{
    jint v[4] = { gFrameW.load(), gFrameH.load(), PcMaxFrameWidth, PcMaxFrameHeight };
    jintArray a = env->NewIntArray(4);
    if (a) env->SetIntArrayRegion(a, 0, 4, v);
    return a;
}

// format: ddi | vhd | img; fs: none | fat32 (раздел MBR)
JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_createDisk(JNIEnv* env, jclass, jstring path, jint mb, jstring format)
{
    std::string p = Str(env, path), f = Str(env, format);
    bool ok = f == "vhd" ? CreateVhdDisk(p, (uint32_t)mb) : f == "img" ? CreateRawDisk(p, (uint32_t)mb) :
        f == "vdi" ? CreateVdiDisk(p, (uint32_t)mb) : f == "vmdk" ? CreateVmdkDisk(p, (uint32_t)mb) :
        f == "qcow2" ? CreateQcow2Disk(p, (uint32_t)mb) : CreateDdiDisk(p, (uint32_t)mb);
    return ok ? JNI_TRUE : JNI_FALSE;
}

// снимок состояния: 1 — сохранить, 2 — восстановить, 3 — приостановить (без копий дисков) в папку dir; 0 — дождаться восстановления при запуске. Пусто — успех, иначе ошибка
JNIEXPORT jstring JNICALL Java_com_dimobox_NativeBridge_snapshot(JNIEnv* env, jclass, jint cmd, jstring dir)
{
    // Удерживаем сессию до ответа, даже если Activity закрыли во время записи.
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(gLock);
        session = gSession;
    }
    if (!session || !session->running) return env->NewStringUTF("no machine");
    PcMachine* m = session->machine.get();
    // cmd=0 только ждёт операцию, поставленную в очередь в start().
    if (cmd != 0)
    {
        if (m->snapshotCommand.load() != 0) return env->NewStringUTF("Snapshot in progress");
        m->snapshotDir = Str(env, dir);
        m->snapshotResult = 0;
        m->snapshotCommand = cmd;
    }
    // Не удалять недописанный снимок по таймауту. Файлы больших ВМ на SD-карте
    // могут писаться несколько минут. Ожидание идёт на выделенной очереди.
    while (m->snapshotCommand.load() != 0)
    {
        if (!session->running) return env->NewStringUTF("no machine");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return env->NewStringUTF(m->snapshotResult == 1 ? "" : (m->snapshotError.empty() ? "Snapshot failed" : m->snapshotError.c_str()));
}

// снимок экрана в PNG
JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_screenshot(JNIEnv* env, jclass, jstring path)
{
    int w, h;
    std::vector<uint32_t> argb;
    {
        std::lock_guard<std::mutex> lock(gShotLock);
        w = gShotW;
        h = gShotH;
        if (w <= 0 || h <= 0 || gShot.size() < (size_t)w * h) return JNI_FALSE;
        argb.assign(gShot.begin(), gShot.begin() + (size_t)w * h);
    }

    for (uint32_t& c : argb)
    {
        c |= 0xFF000000u;
    }

    return PcEmblem::WritePng(Str(env, path), argb.data(), w, h) ? JNI_TRUE : JNI_FALSE;
}

// оболочка Dimobox Core ждёт текст (адрес браузера, поле на странице, Блокнот, Консоль) — показать клавиатуру телефона
JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_wantsText(JNIEnv*, jclass)
{
    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();

    if (!m || !m->bios.HasGui() || m->bios.CurrentApplet() != PcBios::Applet::Gui)
    {
        return JNI_FALSE;
    }

    return m->bios.Gui().WantsText() ? JNI_TRUE : JNI_FALSE;
}
JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_hasJit(JNIEnv*, jclass)
{
    return PC_JIT_HOST ? JNI_TRUE : JNI_FALSE;
}

}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_dimobox_NativeBridge_needsLegacyAudio(JNIEnv*, jclass)
{
    std::lock_guard<std::mutex> lock(gLock);
    return gSession && gSession->running && gSession->machine->config.audio && !gSession->audio;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_dimobox_NativeBridge_fillLegacyAudio(JNIEnv* env, jclass, jshortArray pcm)
{
    std::lock_guard<std::mutex> lock(gLock);
    if (!gSession || !gSession->running || gSession->audio || !gSession->machine->config.audio) return JNI_FALSE;
    jsize count = env->GetArrayLength(pcm);
    if (count < 1 || count > 4096) return JNI_FALSE;
    short samples[4096];
    gSession->speaker.Fill(samples, count);
    env->SetShortArrayRegion(pcm, 0, count, samples);
    return JNI_TRUE;
}
