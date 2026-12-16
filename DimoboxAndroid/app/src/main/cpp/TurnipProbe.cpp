// Turnip (открытый Vulkan-драйвер Mesa для Adreno) на Android: загрузка своего драйвера через libadrenotools
// (как в Winlator / Yuzu) и проверка — какой Vulkan видит программа. Это первый шаг: дальше на этот Vulkan
// встанет 3D гостя (Zink: OpenGL поверх Vulkan для SVGA3D/virgl, затем venus/DXVK).
//
//   NativeVk.probe(nativeLibDir, driverDir, driverLib, tmpDir) -> текст: устройство, драйвер, версии Vulkan.
//   driverLib пустой — системный драйвер (libvulkan.so телефона).

#include <jni.h>
#include <dlfcn.h>
#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <thread>
#include <unistd.h>
#include <android/log.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#ifdef DIMOBOX_ADRENOTOOLS
#include <adrenotools/driver.h>
#endif

namespace
{
    std::string Str(JNIEnv* env, jstring s)
    {
        if (!s) return std::string();
        const char* p = env->GetStringUTFChars(s, nullptr);
        std::string r = p ? p : "";
        if (p) env->ReleaseStringUTFChars(s, p);
        return r;
    }

    // stderr процесса -> logcat (тег DimoboxErr): Mesa и virgl пишут причины ошибок через fprintf(stderr)
    void StderrToLogcat()
    {
        static bool done = false;
        if (done) return;
        done = true;

        int fds[2];
        if (pipe(fds) != 0) return;
        setvbuf(stderr, nullptr, _IOLBF, 0);
        dup2(fds[1], 2);
        close(fds[1]);

        std::thread([fd = fds[0]]()
        {
            std::string line;
            char b[512];
            ssize_t n;
            while ((n = read(fd, b, sizeof(b))) > 0)
            {
                for (ssize_t i = 0; i < n; i++)
                {
                    if (b[i] == '\n')
                    {
                        __android_log_write(ANDROID_LOG_WARN, "DimoboxErr", line.c_str());
                        line.clear();
                    }
                    else
                    {
                        line += b[i];
                    }
                }
            }
        }).detach();
    }

    std::string VersionText(uint32_t v)
    {
        char b[48];
        snprintf(b, sizeof(b), "%u.%u.%u", VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v));
        return b;
    }

    // открыть libvulkan: свой драйвер через adrenotools или системный
    void* OpenVulkan(const std::string& nativeDir, const std::string& driverDir, const std::string& driverLib,
        const std::string& tmpDir, std::string& how)
    {
#ifdef DIMOBOX_ADRENOTOOLS
        if (!driverLib.empty())
        {
            std::string dir = driverDir;
            if (!dir.empty() && dir.back() != '/') dir += '/';
            std::string tmp = tmpDir;
            if (!tmp.empty() && tmp.back() != '/') tmp += '/';
            std::string hooks = nativeDir;
            if (!hooks.empty() && hooks.back() != '/') hooks += '/';

            void* h = adrenotools_open_libvulkan(RTLD_NOW | RTLD_LOCAL, ADRENOTOOLS_DRIVER_CUSTOM, tmp.c_str(), hooks.c_str(),
                dir.c_str(), driverLib.c_str(), nullptr, nullptr);

            if (h)
            {
                how = "adrenotools: " + driverLib;
                return h;
            }

            how = "adrenotools could not load " + driverLib + " (" + std::string(dlerror() ? dlerror() : "?") + "), system driver used";
        }
#else
        if (!driverLib.empty()) how = "custom drivers need ARM64; system driver used";
#endif
        void* h = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (how.empty()) how = "system libvulkan.so";
        return h;
    }
}

extern "C" JNIEXPORT jstring JNICALL Java_com_dimobox_NativeVk_probe(JNIEnv* env, jclass, jstring jNative, jstring jDir, jstring jLib, jstring jTmp)
{
    std::string how;
    std::string out;
    void* lib = OpenVulkan(Str(env, jNative), Str(env, jDir), Str(env, jLib), Str(env, jTmp), how);

    out += "loader: " + how + "\n";

    if (!lib)
    {
        out += "ERROR: libvulkan not opened\n";
        return env->NewStringUTF(out.c_str());
    }

    auto getProc = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    auto createInstance = getProc ? (PFN_vkCreateInstance)getProc(nullptr, "vkCreateInstance") : nullptr;
    auto enumVersion = getProc ? (PFN_vkEnumerateInstanceVersion)getProc(nullptr, "vkEnumerateInstanceVersion") : nullptr;

    if (!createInstance)
    {
        out += "ERROR: vkCreateInstance not found\n";
        return env->NewStringUTF(out.c_str());
    }

    uint32_t instanceVersion = VK_API_VERSION_1_0;
    if (enumVersion) enumVersion(&instanceVersion);

    VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "Dimobox";
    app.apiVersion = instanceVersion >= VK_API_VERSION_1_1 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0;

    VkInstanceCreateInfo ci{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ci.pApplicationInfo = &app;

    VkInstance instance = VK_NULL_HANDLE;
    VkResult r = createInstance(&ci, nullptr, &instance);

    if (r != VK_SUCCESS)
    {
        out += "ERROR: vkCreateInstance = " + std::to_string((int)r) + "\n";
        return env->NewStringUTF(out.c_str());
    }

    auto enumDevices = (PFN_vkEnumeratePhysicalDevices)getProc(instance, "vkEnumeratePhysicalDevices");
    auto getProps = (PFN_vkGetPhysicalDeviceProperties)getProc(instance, "vkGetPhysicalDeviceProperties");
    auto getProps2 = (PFN_vkGetPhysicalDeviceProperties2)getProc(instance, "vkGetPhysicalDeviceProperties2");
    auto enumExt = (PFN_vkEnumerateDeviceExtensionProperties)getProc(instance, "vkEnumerateDeviceExtensionProperties");
    auto destroy = (PFN_vkDestroyInstance)getProc(instance, "vkDestroyInstance");

    uint32_t count = 0;
    if (enumDevices) enumDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    if (count) enumDevices(instance, &count, devices.data());

    out += "instance: Vulkan " + VersionText(instanceVersion) + ", devices: " + std::to_string(count) + "\n";

    for (VkPhysicalDevice d : devices)
    {
        VkPhysicalDeviceProperties p{};
        getProps(d, &p);
        out += "device: " + std::string(p.deviceName) + "\n";
        out += "api: Vulkan " + VersionText(p.apiVersion) + "\n";

        // имя и версия драйвера (VK_KHR_driver_properties / Vulkan 1.2): у Turnip — «turnip Mesa driver», «Mesa 24.x»
        uint32_t extCount = 0;
        bool hasDriverProps = false;
        if (enumExt) enumExt(d, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> ext(extCount);
        if (extCount) enumExt(d, nullptr, &extCount, ext.data());
        for (auto& e : ext)
        {
            if (std::string(e.extensionName) == VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME) hasDriverProps = true;
        }

        if (getProps2 && (hasDriverProps || p.apiVersion >= VK_API_VERSION_1_2))
        {
            VkPhysicalDeviceDriverProperties drv{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
            VkPhysicalDeviceProperties2 p2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
            p2.pNext = &drv;
            getProps2(d, &p2);
            out += "driver: " + std::string(drv.driverName) + " " + std::string(drv.driverInfo) + "\n";
        }
        else
        {
            char b[32];
            snprintf(b, sizeof(b), "0x%08X", p.driverVersion);
            out += std::string("driver version: ") + b + "\n";
        }

        out += "extensions: " + std::to_string(extCount) + "\n";
    }

    if (destroy) destroy(instance, nullptr);

    __android_log_print(ANDROID_LOG_INFO, "DimoboxVk", "%s", out.c_str());
    return env->NewStringUTF(out.c_str());
}

// Zink: загрузить Turnip (adrenotools) и передать его входы Vulkan нашей Mesa через окружение процесса.
// Дальше PcVirgl.cpp открывает EGL из mesaEgl (Zink), а libepoxy — те же EGL/GLES. Вызывать до запуска машины.
// err пустой — Zink включён; иначе текст причины (остаётся GLES телефона). Общая для приложения и dimocli (--zink).
extern "C" void DimoboxZinkEnable(const char* nativeDir, const char* driverDir, const char* driverLib,
    const char* tmpDir, const char* egl, const char* gles, char* err, int errLen)
{
    err[0] = 0;
    StderrToLogcat();

    std::string how;
    void* lib = OpenVulkan(nativeDir, driverDir, driverLib, tmpDir, how);

    if (!lib || how.rfind("adrenotools:", 0) != 0)
    {
        snprintf(err, errLen, "zink: %s", how.c_str());
        return;
    }

    void* gipa = dlsym(lib, "vkGetInstanceProcAddr");
    void* gdpa = dlsym(lib, "vkGetDeviceProcAddr");

    if (!gipa || !gdpa)
    {
        snprintf(err, errLen, "zink: vkGetInstanceProcAddr/vkGetDeviceProcAddr not found");
        return;
    }

    // библиотека остаётся загруженной до конца процесса
    char b[32];
    snprintf(b, sizeof(b), "%llx", (unsigned long long)(uintptr_t)gipa);
    setenv("DIMOBOX_VK_GIPA", b, 1);
    snprintf(b, sizeof(b), "%llx", (unsigned long long)(uintptr_t)gdpa);
    setenv("DIMOBOX_VK_GDPA", b, 1);
    setenv("DIMOBOX_ZINK_EGL", egl, 1);
    setenv("DIMOBOX_ZINK_GLES", gles, 1);
    setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);
    // Turnip без строгих проверок соответствия (как в Winlator/Termux) — больше возможностей для Zink
    setenv("TU_DEBUG", "noconform", 0);

    __android_log_print(ANDROID_LOG_INFO, "DimoboxVk", "zink: Turnip %s ready", driverLib);
}

extern "C" JNIEXPORT jstring JNICALL Java_com_dimobox_NativeVk_zink(JNIEnv* env, jclass, jstring jNative, jstring jDir, jstring jLib,
    jstring jTmp, jstring jEgl, jstring jGles)
{
    char err[512];
    DimoboxZinkEnable(Str(env, jNative).c_str(), Str(env, jDir).c_str(), Str(env, jLib).c_str(),
        Str(env, jTmp).c_str(), Str(env, jEgl).c_str(), Str(env, jGles).c_str(), err, sizeof(err));
    return env->NewStringUTF(err);
}

// проверка Zink (после zink()): контексты OpenGL ES и настоящего OpenGL через Mesa EGL, их имя и версия
extern "C" JNIEXPORT jstring JNICALL Java_com_dimobox_NativeVk_zinkProbe(JNIEnv* env, jclass, jstring jEgl)
{
    typedef void* (*GetDisplay)(void*);
    typedef unsigned (*Initialize)(void*, int*, int*);
    typedef unsigned (*BindApi)(unsigned);
    typedef unsigned (*ChooseConfig)(void*, const int*, void**, int, int*);
    typedef void* (*CreatePbuffer)(void*, void*, const int*);
    typedef void* (*CreateContext)(void*, void*, void*, const int*);
    typedef unsigned (*MakeCurrent)(void*, void*, void*, void*);
    typedef unsigned (*DestroyContext)(void*, void*);
    typedef void* (*GetProc)(const char*);
    typedef const unsigned char* (*GetString)(unsigned);

    std::string path = Str(env, jEgl);
    void* lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);

    if (!lib)
    {
        return env->NewStringUTF(("zink: " + std::string(dlerror() ? dlerror() : "?")).c_str());
    }

    auto getDisplay = (GetDisplay)dlsym(lib, "eglGetDisplay");
    auto initialize = (Initialize)dlsym(lib, "eglInitialize");
    auto bindApi = (BindApi)dlsym(lib, "eglBindAPI");
    auto chooseConfig = (ChooseConfig)dlsym(lib, "eglChooseConfig");
    auto createPbuffer = (CreatePbuffer)dlsym(lib, "eglCreatePbufferSurface");
    auto createContext = (CreateContext)dlsym(lib, "eglCreateContext");
    auto makeCurrent = (MakeCurrent)dlsym(lib, "eglMakeCurrent");
    auto destroyContext = (DestroyContext)dlsym(lib, "eglDestroyContext");
    auto getProc = (GetProc)dlsym(lib, "eglGetProcAddress");

    if (!getDisplay || !initialize || !getProc)
    {
        return env->NewStringUTF("zink: no EGL functions");
    }

    void* display = getDisplay(nullptr);
    int major = 0, minor = 0;

    if (!display || !initialize(display, &major, &minor))
    {
        return env->NewStringUTF("zink: eglInitialize failed (Mesa could not start Zink on this Vulkan)");
    }

    std::string out;
    auto getString = (GetString)getProc("glGetString");

    // 0x30A0 EGL_OPENGL_ES_API (бит 0x40 ES3), 0x30A2 EGL_OPENGL_API (бит 0x08)
    const struct { unsigned api; int bit; const char* name; int ver[2]; } tries[] = {
        { 0x30A0, 0x40, "GLES", { 3, 2 } },
        { 0x30A2, 0x08, "GL", { 4, 6 } },
    };

    for (auto& t : tries)
    {
        bindApi(t.api);
        const int attrs[] = { 0x3040 /* RENDERABLE_TYPE */, t.bit, 0x3033 /* SURFACE_TYPE */, 0x0001 /* PBUFFER */,
            0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3038 };
        void* config = nullptr;
        int count = 0;

        if (!chooseConfig(display, attrs, &config, 1, &count) || count < 1)
        {
            out += std::string(t.name) + ": no config\n";
            continue;
        }

        const int pb[] = { 0x3057, 16, 0x3056, 16, 0x3038 };
        void* surface = createPbuffer(display, config, pb);
        const int ca[] = { 0x3098 /* MAJOR */, t.ver[0], 0x30FB /* MINOR */, t.ver[1], 0x3038 };
        void* ctx = createContext(display, config, nullptr, ca);

        if (!ctx)
        {
            const int ca0[] = { 0x3098, t.ver[0], 0x3038 };
            ctx = createContext(display, config, nullptr, ca0);
        }

        if (!ctx || !surface || !makeCurrent(display, surface, surface, ctx))
        {
            out += std::string(t.name) + ": no context\n";
            continue;
        }

        const char* renderer = getString ? (const char*)getString(0x1F01) : nullptr;
        const char* version = getString ? (const char*)getString(0x1F02) : nullptr;
        out += std::string(t.name) + ": " + (version ? version : "?") + "\n";
        if (renderer && t.api == 0x30A0) out += std::string("renderer: ") + renderer + "\n";

        makeCurrent(display, nullptr, nullptr, nullptr);
        destroyContext(display, ctx);
    }

    __android_log_print(ANDROID_LOG_INFO, "DimoboxVk", "zink probe:\n%s", out.c_str());
    return env->NewStringUTF(out.c_str());
}
