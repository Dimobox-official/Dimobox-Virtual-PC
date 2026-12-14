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

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "PcMachine.h"
#include "PcGui.h"
#include "PcFrontend.h"
#include "SoundDevice.h"
#include "VmConfig.h"
#include "DiskImage.h"
#include "PcVolume.h"
#include "PcDisk.h"
#include "PcEmblem.h"
#include "PcMedia.h"
#include "PcHttp.h"
#include "PcShared.h"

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
        std::atomic<bool> running{ false };
        std::thread worker;
        std::thread painter;
        std::string error;
    };

    std::mutex gLock;
    std::unique_ptr<Session> gSession;

    std::mutex gWindowLock;
    ANativeWindow* gWindow = nullptr;

    // ---- декодеры Android для программ оболочки (MediaHelper.kt) ----
    JavaVM* gVm = nullptr;
    jclass gMedia = nullptr;
    jmethodID gDecodeImage = nullptr, gDecodeAudio = nullptr, gVideoFrame = nullptr, gFetch = nullptr;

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

    // поток эмуляции — на самые быстрые ядра (big.LITTLE: на «малом» ядре в 2-3 раза медленнее) и с высоким приоритетом
    void PinToFastCores()
    {
        long count = sysconf(_SC_NPROCESSORS_CONF);
        std::vector<long> freq((size_t)std::max(1L, count), 0);
        long best = 0;

        for (long i = 0; i < count; i++)
        {
            std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(i) + "/cpufreq/cpuinfo_max_freq");
            long v = 0;

            if (f >> v)
            {
                freq[(size_t)i] = v;
                best = std::max(best, v);
            }
        }

        if (best > 0)
        {
            cpu_set_t set;
            CPU_ZERO(&set);

            for (long i = 0; i < count; i++)
            {
                // самые быстрые ядра и те, что не медленнее 85% от них
                if (freq[(size_t)i] >= best * 85 / 100)
                {
                    CPU_SET((int)i, &set);
                }
            }

            sched_setaffinity(0, sizeof(set), &set);
        }

        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);
    }

    // размер последнего кадра (для пересчёта касаний в координаты гостя)
    std::atomic<int> gFrameW{ 640 }, gFrameH{ 480 };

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
        pc.sataMode = vm.sataMode;
        pc.biosRom = vm.biosRom;
        pc.showLogo = vm.showLogo;
        pc.postDelayMs = (int)vm.logoMs;
        pc.numLock = vm.numLock;
        pc.cpuSse = vm.sse;
        pc.jit = vm.jit || vm.turbo;
        pc.turbo = vm.turbo;
        pc.ac97 = vm.ac97;
        pc.win9xLogoFix = vm.win9xLogoFix;
        pc.acpi = vm.acpi;
        pc.cpu64 = vm.x64;
        pc.pae = vm.pae;
        pc.ioapic = vm.ioapic;
        pc.cpuLimit = (int)vm.cpuLimit;
        pc.firmware = vm.firmware;
        pc.uefiImage = vm.uefiImage;
        pc.sound = vm.sound;
        pc.voodoo = vm.voodoo;
        pc.hda = vm.hda;
        pc.network = vm.network;
        pc.logoImage = vm.logoImage;
        pc.guiWidth = vm.guiWidth;
        pc.guiHeight = vm.guiHeight;
        pc.textMode = vm.textMode;
    }

    // AAudio — с Android 8 (API 26); на старых (5..7) библиотеки нет: функции берутся через dlopen, без неё — без звука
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
            aa.requestStart(s.audio);
        }
        else
        {
            s.audio = nullptr;
        }

        aa.deleteBuilder(b);
    }

    // ---- вывод кадра: OpenGL ES (чёткое масштабирование без «мыла») или CPU (ANativeWindow_lock) ----
    std::atomic<bool> gUseGl{ true };
    std::atomic<bool> gSmooth{ false };

    // окно передаётся потоку рисования: он сам создаёт и уничтожает EGL на нём
    std::mutex gHandLock;
    std::condition_variable gHandCv;
    ANativeWindow* gPendingWindow = nullptr;
    int gWindowGen = 0;
    int gWindowAck = 0;
    std::atomic<bool> gPainterAlive{ false };

    struct Gl
    {
        EGLDisplay display = EGL_NO_DISPLAY;
        EGLSurface surface = EGL_NO_SURFACE;
        EGLContext context = EGL_NO_CONTEXT;
        GLuint program = 0, texture = 0, buffer = 0;
        int texW = 0, texH = 0;
        GLint aPos = -1, uTex = -1;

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

        static GLuint Shader(GLenum type, const char* src)
        {
            GLuint s = glCreateShader(type);
            glShaderSource(s, 1, &src, nullptr);
            glCompileShader(s);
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

            // кадр ядра в памяти — байты B G R A: переставляем в шейдере
            GLuint vs = Shader(GL_VERTEX_SHADER,
                "attribute vec2 p; varying vec2 uv; void main(){ uv = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5); gl_Position = vec4(p, 0.0, 1.0); }");
            GLuint fs = Shader(GL_FRAGMENT_SHADER,
                "precision mediump float; varying vec2 uv; uniform sampler2D t; void main(){ vec4 c = texture2D(t, uv); gl_FragColor = vec4(c.b, c.g, c.r, 1.0); }");

            program = glCreateProgram();
            glAttachShader(program, vs);
            glAttachShader(program, fs);
            glLinkProgram(program);
            glUseProgram(program);

            aPos = glGetAttribLocation(program, "p");
            uTex = glGetUniformLocation(program, "t");

            const float quad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };

            glGenBuffers(1, &buffer);
            glBindBuffer(GL_ARRAY_BUFFER, buffer);
            glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
            glGenTextures(1, &texture);
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

            return aPos >= 0;
        }

        void Draw(const uint32_t* px, int w, int h, bool smooth)
        {
            EGLint sw = 0, sh = 0;

            eglQuerySurface(display, surface, EGL_WIDTH, &sw);
            eglQuerySurface(display, surface, EGL_HEIGHT, &sh);

            glViewport(0, 0, sw, sh);
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, smooth ? GL_LINEAR : GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, smooth ? GL_LINEAR : GL_NEAREST);

            if (w != texW || h != texH)
            {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
                texW = w;
                texH = h;
            }
            else
            {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
            }

            glUniform1i(uTex, 0);
            glBindBuffer(GL_ARRAY_BUFFER, buffer);
            glEnableVertexAttribArray((GLuint)aPos);
            glVertexAttribPointer((GLuint)aPos, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            eglSwapBuffers(display, surface);
        }
    };

    void CpuDraw(ANativeWindow* win, const uint32_t* pixels, int w, int h, int& lastW, int& lastH)
    {
        if (w != lastW || h != lastH)
        {
            ANativeWindow_setBuffersGeometry(win, w, h, WINDOW_FORMAT_RGBX_8888);
            lastW = w;
            lastH = h;
        }

        ANativeWindow_Buffer buf;

        if (ANativeWindow_lock(win, &buf, nullptr) != 0)
        {
            return;
        }

        int cw = std::min(w, buf.width), ch = std::min(h, buf.height);

        for (int y = 0; y < ch; y++)
        {
            const uint32_t* src = pixels + (size_t)y * w;
            uint32_t* dst = (uint32_t*)buf.bits + (size_t)y * buf.stride;

            for (int x = 0; x < cw; x++)
            {
                uint32_t p = src[x];
                dst[x] = 0xFF000000u | ((p & 0xFF) << 16) | (p & 0xFF00) | ((p >> 16) & 0xFF);
            }
        }

        ANativeWindow_unlockAndPost(win);
    }

    void PaintLoop(Session* s)
    {
        std::vector<uint32_t> pixels((size_t)PcMaxFrameWidth * PcMaxFrameHeight);
        std::vector<uint32_t> previous;
        size_t previousN = 0;
        auto start = std::chrono::steady_clock::now();
        ANativeWindow* win = nullptr;
        int gen = -1;
        Gl gl;
        bool glOk = false;
        int lastW = 0, lastH = 0, idleFrames = 0, shotFrames = 0;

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

            int w = 640, h = 480;
            long ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(frameStart - start).count();

            RenderPcScreen(*s->machine, pixels.data(), w, h, (ms / 400) % 2 == 0);

            gFrameW = w;
            gFrameH = h;

            size_t n = (size_t)w * h;
            bool same = previousN == n && std::memcmp(previous.data(), pixels.data(), n * 4) == 0;

            // неизменный кадр не перерисовываем (экономия батареи), но раз в секунду — всё равно
            bool swapped = false;

            if (!same || ++idleFrames > 60)
            {
                idleFrames = 0;

                // новый кадр становится «предыдущим» обменом буферов, без копирования мегабайтов
                if (previous.size() != pixels.size()) previous.resize(pixels.size());
                std::swap(previous, pixels);
                previousN = n;

                // копия для снимка экрана — не каждый кадр (лишние мегабайты копирования на кадр)
                if (++shotFrames >= 15)
                {
                    shotFrames = 0;
                    std::lock_guard<std::mutex> lock(gShotLock);
                    gShot.assign(previous.begin(), previous.begin() + n);
                }

                if (win)
                {
                    if (glOk)
                    {
                        gl.Draw(previous.data(), w, h, gSmooth);
                        swapped = true;
                    }
                    else
                    {
                        CpuDraw(win, previous.data(), w, h, lastW, lastH);
                    }
                }
            }

            if (s->machine->powerOffRequested)
            {
                s->running = false;
                break;
            }

            // eglSwapBuffers уже ждёт кадровую развёртку экрана (~16 мс) — ещё 16 мс сна давали ~30 кадров/с.
            // После вывода через GL темп задаёт экран; без вывода (кадр не менялся) — пауза до следующей развёртки.
            // Рисование идёт в своём потоке на другом ядре — эмуляцию не тормозит, поэтому 60 кадров/с и в турбо
            int periodMs = swapped ? 4 : 8;
            std::this_thread::sleep_until(frameStart + std::chrono::milliseconds(periodMs));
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
        std::unique_ptr<Session> s;

        {
            std::lock_guard<std::mutex> lock(gLock);
            s = std::move(gSession);
        }

        if (!s)
        {
            return;
        }

        s->running = false;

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

    if (jclass c = env->FindClass("com/dimobox/MediaHelper"))
    {
        gMedia = (jclass)env->NewGlobalRef(c);
        gDecodeImage = env->GetStaticMethodID(gMedia, "decodeImage", "(Ljava/lang/String;)[I");
        gDecodeAudio = env->GetStaticMethodID(gMedia, "decodeAudio", "(Ljava/lang/String;)[S");
        gVideoFrame = env->GetStaticMethodID(gMedia, "videoFrame", "(Ljava/lang/String;JI)[I");
        gFetch = env->GetStaticMethodID(gMedia, "fetch", "(Ljava/lang/String;)[B");
    }

    env->ExceptionClear();

    std::string temp = gDimoboxDataDir + "/tmp";
    mkdir(temp.c_str(), 0700);
    PcMedia::SetHooks(ImageJ, AudioJ, FrameJ, temp);
    PcHttpSetHook(HttpJ);
}

// vmDir — папка с vm.cfg; cd/floppy — пути, подставляемые вместо записанных (файлы из «Загрузок» через /proc/self/fd)
JNIEXPORT jstring JNICALL Java_com_dimobox_NativeBridge_start(JNIEnv* env, jclass, jstring vmDir, jstring cd, jstring floppy, jstring hdd)
{
    Stop();

    std::string dir = Str(env, vmDir);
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

    // JIT нет только на неизвестных процессорах (ARM64 и x86-64 — есть)
    if (!PC_JIT_HOST)
    {
        pc.jit = false;
    }

    auto s = std::make_unique<Session>();

    try
    {
        s->machine = std::make_unique<PcMachine>(pc);
    }
    catch (const std::exception& e)
    {
        return env->NewStringUTF(e.what());
    }

    PcMachine& m = *s->machine;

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

    s->running = true;

    Session* raw = s.get();

    s->worker = std::thread([raw] { PinToFastCores(); raw->machine->ThreadMain(raw->running); });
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

    if (gPendingWindow)
    {
        ANativeWindow_release(gPendingWindow);
    }

    gPendingWindow = win;
    int gen = ++gWindowGen;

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

    std::string message;

    if (!BuildSharedDisk(path, image, message))
    {
        return JNI_FALSE;
    }

    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();

    if (!m)
    {
        return JNI_FALSE;
    }

    m->config.sharedFolder = path;
    m->sharedAttachPending = true;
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
        std::vector<uint8_t> b((size_t)n);
        env->GetByteArrayRegion(codes, 0, n, (jbyte*)b.data());
        m->PressKeys(b.data(), (int)n);
    }
}

JNIEXPORT void JNICALL Java_com_dimobox_NativeBridge_mouse(JNIEnv*, jclass, jint dx, jint dy, jint wheel, jint buttons)
{
    std::lock_guard<std::mutex> lock(gLock);

    if (PcMachine* m = Machine())
    {
        m->MoveMouse(dx, -dy, -wheel, (uint8_t)buttons);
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

JNIEXPORT jstring JNICALL Java_com_dimobox_NativeBridge_status(JNIEnv* env, jclass)
{
    std::lock_guard<std::mutex> lock(gLock);
    PcMachine* m = Machine();
    char text[160];

    if (!m)
    {
        return env->NewStringUTF("");
    }

    std::snprintf(text, sizeof(text), "%.0f MIPS  %dx%d%s%s%s", m->mips.load(), gFrameW.load(), gFrameH.load(),
        m->paused ? "  ||" : "", (PC_JIT_HOST && m->config.jit) ? "  JIT" : "", m->config.turbo ? "  TURBO" : "");

    return env->NewStringUTF(text);
}

JNIEXPORT jintArray JNICALL Java_com_dimobox_NativeBridge_frameSize(JNIEnv* env, jclass)
{
    jint v[2] = { gFrameW.load(), gFrameH.load() };
    jintArray a = env->NewIntArray(2);
    env->SetIntArrayRegion(a, 0, 2, v);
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

// снимок состояния: 1 — сохранить, 2 — восстановить, 3 — приостановить (без копий дисков) в папку dir; ждёт окончания (до 180 с). Пусто — успех, иначе ошибка
JNIEXPORT jstring JNICALL Java_com_dimobox_NativeBridge_snapshot(JNIEnv* env, jclass, jint cmd, jstring dir)
{
    PcMachine* m = nullptr;

    {
        std::lock_guard<std::mutex> lock(gLock);
        m = Machine();
    }

    if (!m)
    {
        return env->NewStringUTF("no machine");
    }

    m->snapshotDir = Str(env, dir);
    m->snapshotResult = 0;
    m->snapshotCommand = cmd;

    // до 3 минут: приостановка Windows 10 (гигабайты ОЗУ) на медленной памяти телефона
    for (int i = 0; i < 18000 && m->snapshotCommand.load() != 0; i++)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    return env->NewStringUTF(m->snapshotResult == 1 ? "" : (m->snapshotError.empty() ? "timeout" : m->snapshotError.c_str()));
}

// снимок экрана в PNG
JNIEXPORT jboolean JNICALL Java_com_dimobox_NativeBridge_screenshot(JNIEnv* env, jclass, jstring path)
{
    std::lock_guard<std::mutex> lock(gShotLock);

    int w = gFrameW, h = gFrameH;

    if (gShot.size() < (size_t)w * h)
    {
        return JNI_FALSE;
    }

    std::vector<uint32_t> argb(gShot.begin(), gShot.begin() + (size_t)w * h);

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
