// 3D virtio-gpu через virglrenderer — см. PcGpu3d.h. Собирается с DIMOBOX_VIRGL: Android — EGL + GLES 3.x,
// Windows — WGL + OpenGL (ядро 4.x/3.3) в скрытом окне; без него — заглушка (3D нет, virtio-gpu остаётся 2D).
#include "PcGpu3d.h"

#if defined(DIMOBOX_VIRGL)

#if defined(_WIN32)
#include <windows.h>
#else
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <sys/uio.h>
#include <dlfcn.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#if defined(_WIN32)
struct iovec
{
    void* iov_base;
    size_t iov_len;
};
#endif

#if defined(_MSC_VER)
#define __attribute__(x)            // атрибуты GCC в заголовке virglrenderer (сама библиотека собрана clang)
#endif

extern "C"
{
#include "virglrenderer.h"
#include "virgl_hw.h"
}

#if defined(_MSC_VER)
#undef __attribute__
#endif

#if defined(_WIN32)
extern "C" void epoxy_dimobox_init(void);      // libepoxy (третья сторона, своя правка): без конструктора статической сборки
#endif


#include <cstdarg>
#if defined(__ANDROID__)
#include <android/log.h>
#endif

// сообщения 3D: stderr (dimocli, ПК) и logcat (приложение Android, там stderr никуда не идёт)
static void VirglLog(const char* fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    std::vfprintf(stderr, fmt, a);
    va_end(a);
#if defined(__ANDROID__)
    va_start(a, fmt);
    __android_log_vprint(ANDROID_LOG_INFO, "Dimobox", fmt, a);
    va_end(a);
#endif
}

namespace
{
#if defined(_WIN32)
    // контексты WGL для virglrenderer: скрытое окно (его DC), общий контекст и по одному на контекст гостя
    struct Egl
    {
        HWND window = nullptr;
        HDC dc = nullptr;
        HGLRC base = nullptr;
        int major = 3, minor = 3;

        typedef HGLRC (WINAPI *CreateAttribs)(HDC, HGLRC, const int*);
        CreateAttribs createAttribs = nullptr;

        HGLRC Create(int ma, int mi, bool compat, HGLRC share)
        {
            const int WGL_CONTEXT_MAJOR_VERSION_ARB = 0x2091, WGL_CONTEXT_MINOR_VERSION_ARB = 0x2092,
                WGL_CONTEXT_PROFILE_MASK_ARB = 0x9126, WGL_CONTEXT_CORE_PROFILE_BIT_ARB = 1, WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB = 2;
            const int attrs[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, ma, WGL_CONTEXT_MINOR_VERSION_ARB, mi, WGL_CONTEXT_PROFILE_MASK_ARB,
                compat ? WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB : WGL_CONTEXT_CORE_PROFILE_BIT_ARB, 0 };
            return createAttribs ? createAttribs(dc, share, attrs) : nullptr;
        }

        bool Init()
        {
            WNDCLASSW wc{};
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"DimoboxVirgl";
            RegisterClassW(&wc);

            window = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
            dc = window ? GetDC(window) : nullptr;

            if (!dc) return false;

            PIXELFORMATDESCRIPTOR pfd{};
            pfd.nSize = sizeof(pfd);
            pfd.nVersion = 1;
            pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
            pfd.iPixelType = PFD_TYPE_RGBA;
            pfd.cColorBits = 32;
            pfd.cDepthBits = 24;
            pfd.cStencilBits = 8;

            int pf = ChoosePixelFormat(dc, &pfd);

            if (!pf || !SetPixelFormat(dc, pf, &pfd)) return false;

            // временный старый контекст — только чтобы получить wglCreateContextAttribsARB
            HGLRC legacy = wglCreateContext(dc);

            if (!legacy || !wglMakeCurrent(dc, legacy)) return false;

            createAttribs = (CreateAttribs)wglGetProcAddress("wglCreateContextAttribsARB");

            static const int versions[][2] = { { 4, 6 }, { 4, 5 }, { 4, 3 }, { 4, 1 }, { 3, 3 } };

            for (auto& v : versions)
            {
                base = Create(v[0], v[1], false, nullptr);

                if (base)
                {
                    major = v[0];
                    minor = v[1];
                    break;
                }
            }

            wglMakeCurrent(nullptr, nullptr);
            wglDeleteContext(legacy);

            return base && wglMakeCurrent(dc, base);
        }

        void MakeBase() { wglMakeCurrent(dc, base); }

        // контекст GL «текущий» только в одном потоке: после настройки отпускаем, поток машины берёт его сам
        bool IsCurrent() const { return wglGetCurrentContext() != nullptr; }
        void Release() { wglMakeCurrent(nullptr, nullptr); }
    };

    Egl gEgl;
    std::atomic<uint32_t> gLastFence{ 0 };

    void WriteFence(void*, uint32_t fence)
    {
        gLastFence = fence;
    }

    virgl_renderer_gl_context CreateContext(void*, int, struct virgl_renderer_gl_ctx_param* param)
    {
        return (virgl_renderer_gl_context)gEgl.Create(param->major_ver, param->minor_ver, param->compat_ctx != 0,
            param->shared ? gEgl.base : nullptr);
    }

    void DestroyContext(void*, virgl_renderer_gl_context ctx)
    {
        wglDeleteContext((HGLRC)ctx);
    }

    int MakeCurrent(void*, int, virgl_renderer_gl_context ctx)
    {
        return wglMakeCurrent(gEgl.dc, (HGLRC)ctx) ? 0 : -1;
    }

    const int HostGlFlags = 0;           // OpenGL ядра
#else
    // функции EGL: системные (GLES телефона) или из своей сборки Mesa — Zink (OpenGL поверх Vulkan Turnip).
    // Zink включает приложение: грузит Turnip, кладёт в окружение DIMOBOX_ZINK_EGL/GLES (пути к Mesa) и
    // DIMOBOX_VK_GIPA/GDPA (входы Vulkan). Те же пути берёт libepoxy (dispatch_common.c), поэтому GL идёт туда же.
    struct EglApi
    {
        decltype(&eglGetDisplay) GetDisplay = eglGetDisplay;
        decltype(&eglInitialize) Initialize = eglInitialize;
        decltype(&eglBindAPI) BindAPI = eglBindAPI;
        decltype(&eglChooseConfig) ChooseConfig = eglChooseConfig;
        decltype(&eglCreatePbufferSurface) CreatePbufferSurface = eglCreatePbufferSurface;
        decltype(&eglCreateContext) CreateContext = eglCreateContext;
        decltype(&eglDestroyContext) DestroyContext = eglDestroyContext;
        decltype(&eglMakeCurrent) MakeCurrent = eglMakeCurrent;
        decltype(&eglGetCurrentContext) GetCurrentContext = eglGetCurrentContext;
        decltype(&eglQueryString) QueryString = eglQueryString;
        bool zink = false;

        template <typename T> static bool Sym(void* lib, const char* name, T& f)
        {
            void* p = dlsym(lib, name);
            if (p) f = (T)p;
            return p != nullptr;
        }

        // Mesa из DIMOBOX_ZINK_EGL; при ошибке остаются системные функции
        void Load()
        {
            const char* path = std::getenv("DIMOBOX_ZINK_EGL");
            if (!path || !*path) return;

            void* lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            if (!lib)
            {
                VirglLog("virgl: zink: %s\n", dlerror());
                return;
            }

            EglApi m;
            bool ok = Sym(lib, "eglGetDisplay", m.GetDisplay) && Sym(lib, "eglInitialize", m.Initialize) &&
                Sym(lib, "eglBindAPI", m.BindAPI) && Sym(lib, "eglChooseConfig", m.ChooseConfig) &&
                Sym(lib, "eglCreatePbufferSurface", m.CreatePbufferSurface) && Sym(lib, "eglCreateContext", m.CreateContext) &&
                Sym(lib, "eglDestroyContext", m.DestroyContext) && Sym(lib, "eglMakeCurrent", m.MakeCurrent) &&
                Sym(lib, "eglGetCurrentContext", m.GetCurrentContext) && Sym(lib, "eglQueryString", m.QueryString);

            if (!ok)
            {
                VirglLog("virgl: zink: no EGL functions in %s\n", path);
                return;
            }

            *this = m;
            zink = true;
        }
    };

    EglApi gApi;

    // контексты EGL для virglrenderer: общий (ctx 0) и по одному на контекст гостя; поверхность — pbuffer 1x1
    struct Egl
    {
        EGLDisplay display = EGL_NO_DISPLAY;
        EGLConfig config = nullptr;
        EGLSurface surface = EGL_NO_SURFACE;
        EGLContext base = EGL_NO_CONTEXT;
        int major = 3, minor = 0;

        bool Init()
        {
            gApi.Load();

            if (gApi.zink && !std::getenv("MESA_LOADER_DRIVER_OVERRIDE"))
            {
                setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);
            }

            if (InitApi())
            {
                return true;
            }

            if (!gApi.zink)
            {
                return false;
            }

            // Zink не поднялся — GLES телефона (libepoxy берёт системные библиотеки, если путей нет)
            VirglLog("virgl: zink failed, system GLES used\n");
            unsetenv("DIMOBOX_ZINK_EGL");
            unsetenv("DIMOBOX_ZINK_GLES");
            gApi = EglApi();
            display = EGL_NO_DISPLAY;
            config = nullptr;
            surface = EGL_NO_SURFACE;
            base = EGL_NO_CONTEXT;
            return InitApi();
        }

        bool InitApi()
        {
            display = gApi.GetDisplay(EGL_DEFAULT_DISPLAY);

            if (display == EGL_NO_DISPLAY || !gApi.Initialize(display, nullptr, nullptr))
            {
                VirglLog("virgl: eglInitialize failed%s\n", gApi.zink ? " (zink)" : "");
                return false;
            }

            if (gApi.zink)
            {
                const char* v = gApi.QueryString(display, EGL_VENDOR);
                VirglLog("virgl: EGL %s (zink)\n", v ? v : "?");
            }

            gApi.BindAPI(EGL_OPENGL_ES_API);

            const EGLint attrs[] = { EGL_RENDERABLE_TYPE, 0x40 /* EGL_OPENGL_ES3_BIT */, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
            EGLint count = 0;

            if (!gApi.ChooseConfig(display, attrs, &config, 1, &count) || count < 1)
            {
                return false;
            }

            const EGLint pb[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
            surface = gApi.CreatePbufferSurface(display, config, pb);

            // самая новая версия GLES, которую даёт драйвер (virgl выбирает возможности по ней)
            for (int mi = 2; mi >= 0 && base == EGL_NO_CONTEXT; mi--)
            {
                const EGLint ca[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, mi, EGL_NONE };
                base = gApi.CreateContext(display, config, EGL_NO_CONTEXT, ca);
                minor = mi;
            }

            return base != EGL_NO_CONTEXT && surface != EGL_NO_SURFACE && gApi.MakeCurrent(display, surface, surface, base);
        }

        void MakeBase() { gApi.MakeCurrent(display, surface, surface, base); }

        // контекст GL «текущий» только в одном потоке: после настройки отпускаем, поток машины берёт его сам
        bool IsCurrent() const { return gApi.GetCurrentContext() != EGL_NO_CONTEXT; }
        void Release() { gApi.MakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); }
    };

    Egl gEgl;
    std::atomic<uint32_t> gLastFence{ 0 };

    void WriteFence(void*, uint32_t fence)
    {
        gLastFence = fence;
    }

    virgl_renderer_gl_context CreateContext(void*, int, struct virgl_renderer_gl_ctx_param* param)
    {
        const EGLint ca[] = { EGL_CONTEXT_MAJOR_VERSION, param->major_ver, EGL_CONTEXT_MINOR_VERSION, param->minor_ver, EGL_NONE };
        EGLContext c = gApi.CreateContext(gEgl.display, gEgl.config, param->shared ? gEgl.base : EGL_NO_CONTEXT, ca);

        return c == EGL_NO_CONTEXT ? nullptr : (virgl_renderer_gl_context)c;
    }

    void DestroyContext(void*, virgl_renderer_gl_context ctx)
    {
        gApi.DestroyContext(gEgl.display, (EGLContext)ctx);
    }

    int MakeCurrent(void*, int, virgl_renderer_gl_context ctx)
    {
        return gApi.MakeCurrent(gEgl.display, gEgl.surface, gEgl.surface, (EGLContext)ctx) ? 0 : -1;
    }

    const int HostGlFlags = VIRGL_RENDERER_USE_GLES;
#endif

    virgl_renderer_callbacks gCallbacks = []()
    {
        virgl_renderer_callbacks cb{};
        cb.version = 1;
        cb.write_fence = WriteFence;
        cb.create_gl_context = CreateContext;
        cb.destroy_gl_context = DestroyContext;
        cb.make_current = MakeCurrent;
        return cb;
    }();


    class Virgl final : public PcGpu3d
    {

    public:

        // вызовы приходят из потока машины: сделать базовый контекст текущим здесь, если ни один не текущий
        static void Use()
        {
            if (!gEgl.IsCurrent())
            {
                gEgl.MakeBase();
            }
        }

        uint32_t CapsetCount() override { Use(); return 2; }

        bool CapsetInfo(uint32_t index, uint32_t& id, uint32_t& maxVersion, uint32_t& maxSize) override
        {
            Use();
            if (index > 1) return false;

            id = index + 1;                 // 1 — VIRGL, 2 — VIRGL2
            virgl_renderer_get_cap_set(id, &maxVersion, &maxSize);
            return maxSize > 0;
        }

        bool Capset(uint32_t id, uint32_t version, std::vector<uint8_t>& out) override
        {
            Use();
            uint32_t maxVersion = 0, maxSize = 0;
            virgl_renderer_get_cap_set(id, &maxVersion, &maxSize);

            if (maxSize == 0 || version > maxVersion) return false;

            out.assign(maxSize, 0);
            virgl_renderer_fill_caps(id, version, out.data());
            return true;
        }

        bool ContextCreate(uint32_t ctx, const char* name, uint32_t nameLength) override
        {
            Use();
            return virgl_renderer_context_create(ctx, nameLength, name) == 0;
        }

        void ContextDestroy(uint32_t ctx) override { Use(); virgl_renderer_context_destroy(ctx); }
        void ContextAttach(uint32_t ctx, uint32_t resource) override { Use(); virgl_renderer_ctx_attach_resource((int)ctx, (int)resource); }
        void ContextDetach(uint32_t ctx, uint32_t resource) override { Use(); virgl_renderer_ctx_detach_resource((int)ctx, (int)resource); }

        bool ResourceCreate(const ResourceArgs& a) override
        {
            Use();
            virgl_renderer_resource_create_args args{};
            args.handle = a.handle;
            args.target = a.target;
            args.format = a.format;
            args.bind = a.bind;
            args.width = a.width;
            args.height = a.height;
            args.depth = a.depth;
            args.array_size = a.arraySize;
            args.last_level = a.lastLevel;
            args.nr_samples = a.samples;
            args.flags = a.flags;
            return virgl_renderer_resource_create(&args, nullptr, 0) == 0;
        }

        void ResourceUnref(uint32_t resource) override
        {
            Use();
            DetachBacking(resource);
            virgl_renderer_resource_unref(resource);
        }

        bool AttachBacking(uint32_t resource, const Iov& iov) override
        {
            Use();
            // virglrenderer хранит указатель на массив iovec до detach — массив живёт у нас (кусок памяти на ресурс)
            DetachBacking(resource);

            struct iovec* v = (struct iovec*)calloc(iov.size() ? iov.size() : 1, sizeof(struct iovec));

            for (size_t i = 0; i < iov.size(); i++)
            {
                v[i].iov_base = iov[i].first;
                v[i].iov_len = iov[i].second;
            }

            if (virgl_renderer_resource_attach_iov((int)resource, v, (int)iov.size()) != 0)
            {
                free(v);
                return false;
            }

            return true;
        }

        void DetachBacking(uint32_t resource) override
        {
            Use();
            struct iovec* v = nullptr;
            int n = 0;
            virgl_renderer_resource_detach_iov((int)resource, &v, &n);
            free(v);
        }

        bool TransferToHost(uint32_t resource, uint32_t ctx, uint32_t level, uint32_t stride, uint32_t layerStride,
            const Box& b, uint64_t offset) override
        {
            Use();
            virgl_box box{ b.x, b.y, b.z, b.w, b.h, b.d };
            return virgl_renderer_transfer_write_iov(resource, ctx, (int)level, stride, layerStride, &box, offset, nullptr, 0) == 0;
        }

        bool TransferFromHost(uint32_t resource, uint32_t ctx, uint32_t level, uint32_t stride, uint32_t layerStride,
            const Box& b, uint64_t offset) override
        {
            Use();
            virgl_box box{ b.x, b.y, b.z, b.w, b.h, b.d };
            return virgl_renderer_transfer_read_iov(resource, ctx, level, stride, layerStride, &box, offset, nullptr, 0) == 0;
        }

        bool Submit(uint32_t ctx, const uint8_t* data, uint32_t bytes) override
        {
            Use();
            // команды по 32-битным словам; буфер — копия (virgl читает его, пока выполняет)
            std::vector<uint32_t> words((bytes + 3) / 4);
            std::memcpy(words.data(), data, bytes);
            return virgl_renderer_submit_cmd(words.data(), (int)ctx, (int)words.size()) == 0;
        }

        void Finish(uint64_t fence, uint32_t ctx) override
        {
            Use();
            uint32_t id = (uint32_t)fence;

            if (virgl_renderer_create_fence((int)id, ctx) != 0)
            {
                return;
            }

            auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);

            while ((int32_t)(gLastFence.load() - id) < 0 && std::chrono::steady_clock::now() < until)
            {
                virgl_renderer_poll();

                if ((int32_t)(gLastFence.load() - id) < 0)
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }
            }
        }

        bool ReadPixels(uint32_t resource, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t* out) override
        {
            Use();
            struct iovec v;
            v.iov_base = out;
            v.iov_len = (size_t)w * h * 4;

            virgl_box box{ x, y, 0, w, h, 1 };
            return virgl_renderer_transfer_read_iov(resource, 0, 0, w * 4, 0, &box, 0, &v, 1) == 0;
        }
    };
}


// контекст GL хоста для SVGA3D (PcSvga3dGl.cpp): создать при первом вызове и сделать текущим в этом потоке
static int gHostGl = 0;      // 0 — не пробовали, 1 — есть, -1 — нет

bool PcHostGlUse()
{
    if (!gHostGl)
    {
#if defined(_WIN32)
        epoxy_dimobox_init();
#endif
        gHostGl = gEgl.Init() ? 1 : -1;
    }

    if (gHostGl < 0)
    {
        return false;
    }

    gEgl.MakeBase();
    return true;
}


std::unique_ptr<PcGpu3d> PcCreateGpu3d()
{
    static bool tried = false, ok = false;

    if (!tried)
    {
        tried = true;

        // сообщения библиотеки — в stderr (dimocli) / logcat
        virgl_set_log_callback([](enum virgl_log_level_flags level, const char* message, void*)
        {
            if (level >= VIRGL_LOG_LEVEL_WARNING) VirglLog("virgl: %s", message);
        }, nullptr, nullptr);

#if defined(_WIN32)
        if (!gHostGl) epoxy_dimobox_init();
#endif

        if (gHostGl > 0 || gEgl.Init())
        {
            gHostGl = 1;
            int rc = virgl_renderer_init(&gEgl, HostGlFlags, &gCallbacks);     // cookie не может быть nullptr
            ok = rc == 0;

            if (!ok) VirglLog("virgl: init error %d\n", rc);
        }

        VirglLog("virgl: %s (GL %d.%d)\n", ok ? "ready" : "unavailable", gEgl.major, gEgl.minor);
    }

    if (!ok)
    {
        return nullptr;
    }

    // библиотека одна на процесс: после сброса машины — новые контексты в том же состоянии
    gEgl.MakeBase();
    virgl_renderer_reset();
    gEgl.Release();
    return std::make_unique<Virgl>();
}

#else

bool PcHostGlUse()
{
    return false;
}


std::unique_ptr<PcGpu3d> PcCreateGpu3d()
{
    return nullptr;
}

#endif
