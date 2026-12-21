// dimocli — ядро Dimobox без окна для замеров на телефоне (adb shell):
//   dimocli <папка ВМ> <секунд> [--nojit] [--jit]
// Раз в секунду печатает MIPS и где процессор гостя; в конце — среднее.
#include "PcMachine.h"
#include "PcJitTest.h"
#include "PcFrontend.h"
#include "VmConfig.h"
#include "SurfaceTest.h"
#include "PcBootHleTest.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <ucontext.h>
#include <map>
#include <vector>

// TurnipProbe.cpp (--zink): загрузить Turnip и включить Zink через окружение процесса
extern "C" void DimoboxZinkEnable(const char*, const char*, const char*, const char*, const char*, const char*, char*, int);

// --profile: раз в 0,5 мс процессорного времени запомнить адрес команды (SIGPROF); в конце — смещения от начала
// программы (имена — на ПК через llvm-addr2line)
namespace
{
    const int MaxSamples = 1 << 20;
    uintptr_t gSamples[MaxSamples];
    std::atomic<int> gCount{ 0 };

    void OnProf(int, siginfo_t*, void* context)
    {
        int i = gCount.fetch_add(1, std::memory_order_relaxed);

        if (i < MaxSamples)
        {
            gSamples[i] = (uintptr_t)((ucontext_t*)context)->uc_mcontext.pc;
        }
    }

    // кадр гостя -> BMP (32 бита, сверху вниз)
    void SaveFrame(PcMachine& m, const char* name)
    {
        static std::vector<uint32_t> px((size_t)PcMaxFrameWidth * PcMaxFrameHeight);
        int w = 640, h = 480;
        RenderPcScreen(m, px.data(), w, h, true);

        if (FILE* f = std::fopen(name, "wb"))
        {
            uint32_t size = 54 + (uint32_t)w * h * 4;
            uint8_t hdr[54] = { 0x42, 0x4D };
            std::memcpy(hdr + 2, &size, 4);
            hdr[10] = 54; hdr[14] = 40;
            int32_t hh = -h;
            std::memcpy(hdr + 18, &w, 4);
            std::memcpy(hdr + 22, &hh, 4);
            hdr[26] = 1; hdr[28] = 32;
            std::fwrite(hdr, 1, 54, f);
            std::fwrite(px.data(), 4, (size_t)w * h, f);
            std::fclose(f);
        }
    }

    // перезагрузка по просьбе гостя: кадр (синий экран) и где процессор
    void OnGuestReset(PcMachine& m)
    {
        static int resets = 0;
        char name[32];
        std::snprintf(name, sizeof(name), "reset_%d.bmp", ++resets);
        SaveFrame(m, name);
        std::printf("      guest reset request #%d at rip %016llX, %s\n", resets, (unsigned long long)m.cpu.Rip(), name);

        // последние исключения (кроме #PF): что сломалось до синего экрана
        uint32_t total = m.cpu.excCount;

        for (uint32_t k = total > 32 ? total - 32 : 0; k < total; k++)
        {
            const auto& rec = m.cpu.excRing[k & 31];
            std::printf("      exc #%d cpl %d rip %016llX err %X:", rec.vector, rec.cpl, (unsigned long long)rec.rip, rec.error);

            for (int i = 0; i < 15; i++)
            {
                std::printf(" %02X", rec.code[i]);
            }

            std::printf("\n        rax %llX rcx %llX rdx %llX rbx %llX rsp %llX rbp %llX rsi %llX rdi %llX\n",
                (unsigned long long)rec.regs[0], (unsigned long long)rec.regs[1], (unsigned long long)rec.regs[2], (unsigned long long)rec.regs[3],
                (unsigned long long)rec.regs[4], (unsigned long long)rec.regs[5], (unsigned long long)rec.regs[6], (unsigned long long)rec.regs[7]);
        }
        std::fflush(stdout);
    }
}

bool PcNatSelfTest();

extern std::string gDimoboxDns;

// Time the synchronous BLIT_GUEST path, including the ring doorbell. The
// guest CPU, 3D rendering, host compositor and vsync are outside this test.
static int TestGpuBlit()
{
    using G = PcDimoboxGpu;
    using Clock = std::chrono::steady_clock;
    PcConfig cfg;
    cfg.vga = "dimobox";
    cfg.ramMb = 64;
    cfg.vramMb = 64;
    cfg.postDelayMs = 0;
    auto m = std::make_unique<PcMachine>(cfg);
    m->PowerOn();
    m->SetA20(true);
    auto& gpu = m->dgpu;
    const uint16_t port = gpu.ioBase;
    auto set = [&](uint32_t r, uint32_t v) { gpu.Write(port, r, 4); gpu.Write(port + 4, v, 4); };
    auto get = [&](uint32_t r) { gpu.Write(port, r, 4); return gpu.Read(port + 4, 4); };
    constexpr uint32_t ring = 0x20000, src = 0x200000, ringSize = 4096;
    struct Mode { uint32_t width, height, pad, repeats; };
    for (Mode mode : {Mode{1280,720,0,24}, Mode{3392,2400,0,6}, Mode{3392,2400,64,6}})
    {
        const uint32_t row = mode.width * 4, pitch = row + mode.pad;
        if (src + size_t(pitch) * mode.height > m->ramSize ||
            size_t(row) * mode.height > m->vram.size()) return 1;
        set(G::RegWidth, mode.width);
        set(G::RegHeight, mode.height);
        set(G::RegBpp, 32);
        set(G::RegEnable, 1);
        set(G::RegRingLo, ring);
        set(G::RegRingHi, 0);
        set(G::RegRingSize, ringSize);
        if (!gpu.On() || get(G::RegPitch) != row || get(G::RegHeight) != mode.height) return 2;
        for (uint32_t y = 0; y < mode.height; ++y)
            for (uint32_t x = 0; x < pitch; ++x)
                m->ram[src + y*pitch + x] = uint8_t(x*23 + y*17 + (x >> 7));
        uint32_t tail = 0;
        auto blit = [&]() {
            const uint32_t cmd[] = {(8u << 16) | G::CmdBlitGuest, src, 0, pitch, 0, 0, mode.width, mode.height};
            ++m->ram[src];
            std::memcpy(m->ram + ring + tail, cmd, sizeof(cmd));
            tail = (tail + sizeof(cmd)) % ringSize;
            gpu.Write(port + 8, tail, 4);
        };
        blit();
        blit();
        const auto start = Clock::now();
        for (uint32_t i = 0; i < mode.repeats; ++i) blit();
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (get(G::RegError) || get(G::RegRingHead) != tail) return 3;
        for (uint32_t y = 0; y < mode.height; ++y)
            if (std::memcmp(m->vram.data() + y*row, m->ram + src + y*pitch, row)) return 4;
        std::printf("BLIT,%u,%u,%u,%u,%.6f,OK\n",
            mode.width, mode.height, mode.pad, mode.repeats, ms / mode.repeats);
    }
    return 0;
}

int main(int argc, char** argv)
{
    if (argc == 2 && !std::strcmp(argv[1], "--test-boot-hle")) return TestBootHle();
    if (argc == 2 && !std::strcmp(argv[1], "--test-write-aliases")) return TestWriteAliases();
    if (argc == 2 && !std::strcmp(argv[1], "--test-jit-startup")) return PcJitStartupTest();
    if (argc == 2 && !std::strcmp(argv[1], "--test-gpu-blit")) return TestGpuBlit();
    if (argc == 2 && !std::strcmp(argv[1], "--test-gpu-surfaces")) return TestGpuSurfaces();
    // dimocli --test-inet [сайт]: интернет через NAT, как у гостя (ping, DNS 10.0.2.3, HTTP)
    if (argc > 1 && !std::strcmp(argv[1], "--test-inet"))
    {
        if (const char* dns = std::getenv("DIMOBOX_DNS"))
        {
            gDimoboxDns = dns;      // DNS, как его передаёт приложение
        }

        return PcNatInternetTest(argc > 2 ? argv[2] : "example.com") ? 0 : 1;
    }

    // dimocli --test-voodoo [папка]: самотест 3dfx Voodoo (BMP в папку)
    if (argc > 1 && !std::strcmp(argv[1], "--test-voodoo"))
    {
        return PcVoodooSelfTest(argc > 2 ? argv[2] : ".") == 0 ? 0 : 1;
    }

    // dimocli --test-nat: TCP гостя через NAT к серверу на телефоне
    if (argc > 1 && !std::strcmp(argv[1], "--test-devices"))
    {
        extern bool PcPppSelfTest();
        bool ppp = PcPppSelfTest();
        std::puts(ppp ? "PPP: OK" : "PPP: FAIL");
        const int errors = RunPcUsbPassthroughTests();
        return ppp && !errors ? 0 : 1;
    }
    if (argc > 1 && !std::strcmp(argv[1], "--test-nat"))
    {
        extern bool PcNetworkSettingsTest();
        bool ok = PcNatSelfTest() && PcNetworkSettingsTest();
        std::puts(ok ? "nat: ok" : "nat: FAIL");
        return ok ? 0 : 1;
    }

    // dimocli --jit-test [N]: JIT ARM64 против интерпретатора
    if (argc > 1 && !std::strcmp(argv[1], "--jit-test"))
    {
        { int n = argc > 2 ? std::atoi(argv[2]) : 3000; int f = PcJitRandomTest(n, true); f += PcJit64RandomTest(n, true); f += PcJit16RandomTest(n, true); f += PcJitCompatRandomTest(n, true); return f == 0 ? 0 : 1; }
    }

    if (argc < 3)
    {
        std::printf("usage: dimocli <vm folder> <seconds> [--nojit|--jit]\n");
        return 1;
    }

    std::string dir = argv[1];
    int seconds = std::atoi(argv[2]);
    VmConfig vm;

    if (!OpenVm(dir, vm))
    {
        std::printf("cannot open %s/vm.cfg\n", dir.c_str());
        return 1;
    }

    chdir(dir.c_str());

    PcConfig pc;
    pc.ramMb = vm.ramMb;
    pc.floppy = vm.floppy;
    pc.hdd = vm.hdd;
    pc.cdrom = vm.cdrom;
    pc.nic = vm.nic;
    pc.nic2 = vm.nic2;
    pc.vga = vm.vga;
    pc.bootFirst = vm.boot;
    pc.audio = false;
    pc.vramMb = vm.vramMb;
    pc.bootOrder = vm.bootOrder;
    pc.scsi = vm.scsi; pc.scsiImages = vm.scsiImages; pc.scsiCd = vm.scsiCd;
    pc.isaOnly = vm.isaOnly;
    pc.sataMode = vm.sataMode;
    pc.showLogo = false;
    pc.postDelayMs = 0;
    pc.cpuSse = vm.sse;
    pc.jit = vm.jit;
    pc.cpus = (int)vm.cpus;
    pc.turbo = vm.turbo;
    pc.fastMode = vm.fastMode;
    pc.bootHle = vm.bootHle;
    pc.ac97 = vm.ac97;
    pc.acpi = vm.acpi;
    pc.cpu64 = vm.x64;
    pc.firmware = vm.firmware;
    pc.sound = vm.sound;
    pc.voodoo = vm.voodoo;
    pc.hda = vm.hda;
    pc.usb = vm.usb;
    pc.touch = vm.touch;
    bool measureSb16 = false;
    pc.modem = vm.modem;
    pc.network = false;
    pc.vmFolder = dir;

    for (int i = 3; i < argc; i++)
    {
        if (!std::strcmp(argv[i], "--sb16-meter")) measureSb16 = true;
        if (!std::strcmp(argv[i], "--nojit")) pc.jit = false;
        if (!std::strcmp(argv[i], "--jit")) pc.jit = true;
        // --zink папка: Turnip + Zink из папки (драйвер, хуки adrenotools, libEGL_dimobox/libGLESv2_dimobox)
        if (!std::strcmp(argv[i], "--zink") && i + 1 < argc)
        {
#ifdef DIMOBOX_ADRENOTOOLS
            std::string zd = argv[i + 1];
            while (!zd.empty() && zd.back() == '/') zd.pop_back();
            char err[512];
            DimoboxZinkEnable(zd.c_str(), zd.c_str(), "libvulkan_freedreno.so", zd.c_str(),
                (zd + "/libEGL_dimobox.so").c_str(), (zd + "/libGLESv2_dimobox.so").c_str(), err, sizeof(err));
            std::printf("zink: %s\n", err[0] ? err : "Turnip + Zink enabled");
#else
            std::printf("zink: only arm64 builds\n");
#endif
        }
        if (!std::strcmp(argv[i], "--net"))
        {
            pc.network = vm.network;
            pc.networkMode = vm.networkMode;
            pc.dnsServer = vm.dnsServer;
        }
        if (!std::strcmp(argv[i], "--shared") && i + 1 < argc) pc.sharedFolder = argv[i + 1];   // общая папка (диск D:)
    }

    bool profile = false;
    bool shots = false;
    bool lumShot = false;

    // --trace: журнал ядра (исключения #UD с байтами команды и т. п.) в trace.txt папки ВМ
    for (int i = 3; i < argc; i++)
    {
        if (!std::strcmp(argv[i], "--trace"))
        {
            pcTrace = std::fopen("trace.txt", "w");     // уже в папке ВМ (chdir выше)
        }
    }
    bool peek = false;

    for (int i = 3; i < argc; i++)
    {
        peek = peek || !std::strcmp(argv[i], "--peek");
    }

    for (int i = 3; i < argc; i++)
    {
        shots = shots || !std::strcmp(argv[i], "--shots");
    }

    for (int i = 3; i < argc; i++)
    {
        profile = profile || !std::strcmp(argv[i], "--profile");
    }

    // --profile-from N: выборки только с N-й секунды (фаза ядра Windows)
    int profileFrom = 0;

    for (int i = 3; i + 1 < argc; i++)
    {
        if (!std::strcmp(argv[i], "--profile-from")) { profileFrom = std::atoi(argv[i + 1]); profile = true; }
    }

    if (profile)
    {
        struct sigaction sa {};
        extern bool gJitLogOn;
        gJitLogOn = true;
        sa.sa_sigaction = OnProf;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigaction(SIGPROF, &sa, nullptr);

        itimerval t{};
        t.it_interval.tv_usec = 500;
        t.it_value.tv_usec = 500;

        if (profileFrom == 0)
        {
            setitimer(ITIMER_PROF, &t, nullptr);
        }
    }

    PcMachine m(pc);
    m.dgpu.svga3d.measureFrames = true;
    if (shots) m.resetHook = OnGuestReset;

    // --load папка: начать со снимка состояния (повторяемый замер с одного места игры);
    // --save-at N папка: на N-й секунде сохранить снимок
    int saveAt = 0;
    int saveCommand = 1;
    std::string saveDir;

    for (int i = 3; i + 1 < argc; i++)
    {
        if (!std::strcmp(argv[i], "--load"))
        {
            m.snapshotDir = argv[i + 1];
            m.snapshotCommand = 2;
        }
        else if ((!std::strcmp(argv[i], "--save-at") || !std::strcmp(argv[i], "--suspend-at")) && i + 2 < argc)
        {
            saveAt = std::atoi(argv[i + 1]);
            saveDir = argv[i + 2];
            saveCommand = argv[i][2] == 's' && argv[i][3] == 'u' ? 3 : 1;
        }
    }

    // сколько длится снимок (быстрый старт): поток ждёт, пока машина выполнит команду
    std::thread snapWatch([&]
    {
        for (int round = 0; round < 2; round++)
        {
            while (m.snapshotCommand.load() == 0 && round == 1 && saveAt > 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }

            auto t0 = std::chrono::steady_clock::now();

            if (m.snapshotCommand.load() == 0)
            {
                continue;
            }

            while (m.snapshotCommand.load() != 0)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }

            std::printf("snapshot %s: %s in %lld ms\n", round == 0 ? "load" : "save", m.snapshotResult.load() == 1 ? "ok" : m.snapshotError.c_str(),
                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
            std::fflush(stdout);
        }
    });
    snapWatch.detach();
    std::atomic<bool> running{ true };
    using Clock = std::chrono::steady_clock;
    std::atomic<Clock::duration::rep> bootStart{ 0 };
    std::thread worker([&]
    {
        if (shots)
        {
            // ThreadMain сначала подключает общую папку, затем вызывает PowerOn.
            bootStart.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        }

        m.ThreadMain(running);
    });

    // кадры гостя в секунду: каждые 4 мс хэш видимой картинки графического режима (VBE/Cirrus) — сменился ли кадр
    std::atomic<int> guestFrames{ 0 };
    // --sb16-meter drains the same guest mixer as Android, without opening a
    // playback or recording device. Report energy only, never retain audio.
    std::thread audioMeter;
    if (measureSb16 && pc.sound)
    {
        audioMeter = std::thread([&]
        {
            unsigned long long total = 0, nonSilent = 0;
            int peak = 0;
            auto next = std::chrono::steady_clock::now();
            while (running)
            {
                short samples[480]{};
                m.sb16.Mix(samples, 480, 48000);
                for (short sample : samples)
                {
                    int amplitude = sample < 0 ? -int(sample) : int(sample);
                    if (amplitude > peak) peak = amplitude;
                    nonSilent += amplitude > 0;
                    ++total;
                }
                next += std::chrono::milliseconds(10);
                auto now = std::chrono::steady_clock::now();
                if (now > next) next = now;
                std::this_thread::sleep_until(next);
            }
            std::printf("SB16 mixer: %llu of %llu samples nonzero, peak %d\n", nonSilent, total, peak);
        });
    }
    std::thread fpsThread([&]
    {
        uint64_t last = 0;

        while (running)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(8));

            const auto& v = m.vga.vbe;

            if (!v.enabled || v.width == 0 || v.height == 0)
            {
                continue;
            }

            size_t row = (size_t)v.width * ((v.bpp + 7) / 8);
            uint64_t h = 1469598103934665603ull;

            for (uint32_t y = 0; y < v.height; y += 6)
            {
                size_t at = (size_t)v.start + (size_t)y * v.pitch;

                if (at + row > m.vram.size())
                {
                    break;
                }

                const uint64_t* q = (const uint64_t*)(m.vram.data() + at);

                for (size_t i = 0; i < row / 8; i += 8)
                {
                    h = (h ^ q[i]) * 1099511628211ull;
                }
            }

            if (h != last)
            {
                last = h;
                guestFrames++;
            }
        }
    });

    double sum = 0;

    // --type-at N "текст": на N-й секунде набрать текст на клавиатуре гостя (\n — Enter); можно несколько раз
    std::vector<std::pair<int, std::string>> typing;

    for (int i = 3; i + 2 < argc; i++)
    {
        if (!std::strcmp(argv[i], "--type-at"))
        {
            typing.push_back({ std::atoi(argv[i + 1]), argv[i + 2] });
        }
    }

    auto typeText = [&](const std::string& text)
    {
        static const char* rows[] = { "1234567890-=", "qwertyuiop[]", "asdfghjkl;'", "zxcvbnm,./" };
        static const uint8_t starts[] = { 0x02, 0x10, 0x1E, 0x2C };
        static const char* shifted = "!@#$%^&*()_+QWERTYUIOP{}ASDFGHJKL:\"ZXCVBNM<>?";
        static const char* plain = "1234567890-=qwertyuiop[]asdfghjkl;'zxcvbnm,./";
        std::vector<uint8_t> codes;

        auto tap = [&](uint8_t sc, bool shift)
        {
            if (shift) codes.push_back(0x2A);
            codes.push_back(sc);
            codes.push_back((uint8_t)(sc | 0x80));
            if (shift) codes.push_back(0xAA);
        };

        for (size_t i = 0; i < text.size(); i++)
        {
            char ch = text[i];

            if (ch == '\\' && i + 1 < text.size() && text[i + 1] == 'n') { tap(0x1C, false); i++; continue; }
            if (ch == ' ') { tap(0x39, false); continue; }
            if (ch == '|') { tap(0x2B, true); continue; }
            if (ch == '\\') { tap(0x2B, false); continue; }

            const char* at = std::strchr(plain, ch);
            bool shift = false;

            if (!at) { at = std::strchr(shifted, ch); shift = at != nullptr; if (at) at = plain + (at - shifted); }
            if (!at) continue;

            int idx = (int)(at - plain), row = 0;
            while (row < 3 && idx >= (int)std::strlen(rows[row])) { idx -= (int)std::strlen(rows[row]); row++; }
            tap((uint8_t)(starts[row] + idx), shift);
        }

        m.PressKeys(codes.data(), (int)codes.size());
    };

    int probeAt = 0;
    for (int i = 3; i + 1 < argc; ++i)
        if (!std::strcmp(argv[i], "--win-r-at")) probeAt = std::atoi(argv[i + 1]);

    for (int s = 1; s <= seconds; s++)
    {
        std::this_thread::sleep_for(std::chrono::seconds(1));

        for (auto& [when, text] : typing)
        {
            if (when == s) typeText(text);
        }

        // keys.txt в папке ВМ (кладётся через adb): «t текст» (\n — Enter), «k 1C 9C» — скан-коды, «m dx dy кнопки»
        if (FILE* kf = std::fopen("keys.txt", "rb"))
        {
            char line[512];

            while (std::fgets(line, sizeof(line), kf))
            {
                std::string l(line);
                while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();

                if (l.rfind("t ", 0) == 0) typeText(l.substr(2));
                else if (l.rfind("k ", 0) == 0)
                {
                    std::vector<uint8_t> codes;
                    char* q = l.data() + 2;
                    while (*q) { char* e = nullptr; unsigned long v = std::strtoul(q, &e, 16); if (e == q) break; codes.push_back((uint8_t)v); q = e; }
                    if (!codes.empty()) m.PressKeys(codes.data(), (int)codes.size());
                }
                else if (l.rfind("m ", 0) == 0)
                {
                    int dx = 0, dy = 0, b = 0;
                    std::sscanf(l.c_str() + 2, "%d %d %d", &dx, &dy, &b);
                    m.MoveMouse(dx, dy, 0, (uint8_t)b);
                }
            }

            std::fclose(kf);
            std::remove("keys.txt");
        }

        if (saveAt > 0 && s == saveAt)
        {
            m.snapshotDir = saveDir;
            m.snapshotCommand = saveCommand;
        }

        if (profileFrom > 0 && s == profileFrom)
        {
            extern void PcJitResetStepStats();
            PcJitResetStepStats();

            itimerval t{};
            t.it_interval.tv_usec = 500;
            t.it_value.tv_usec = 500;
            setitimer(ITIMER_PROF, &t, nullptr);
        }

        double mips = m.mips.load();
        sum += mips;

        // время процессора хоста за секунду (все потоки): ~100% — эмулятор занят, меньше — гость простаивает (HLT)
        {
            static double prevCpu = 0;
            rusage ru{};
            getrusage(RUSAGE_SELF, &ru);
            double cpuNow = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
            std::printf("cpu %3.0f%% ", (cpuNow - prevCpu) * 100);
            prevCpu = cpuNow;

            // SMP: прерывания за секунду у каждого процессора — частые векторы
            if (m.cpuCount > 1)
            {
                static uint32_t prevIrq[2][256] = {};

                for (int c = 0; c < 2; c++)
                {
                    std::printf("irq%d", c);
                    int shown = 0;

                    for (int v = 0; v < 256; v++)
                    {
                        uint32_t d = m.cpus[c]->irqCount[v] - prevIrq[c][v];
                        prevIrq[c][v] = m.cpus[c]->irqCount[v];

                        if (d && shown++ < 6) std::printf(" %02X:%u", v, d);
                    }

                    std::printf(" | ");
                }

                static uint64_t prevL[2][4] = {};

                for (int c = 0; c < 2; c++)
                {
                    const PcCpu& x = *m.cpus[c];
                    std::printf("lock%d %llu/%llu/%llu msg %llu | ", c, (unsigned long long)(x.smpLockOps - prevL[c][0]), (unsigned long long)(x.smpLockSlow - prevL[c][1]),
                        (unsigned long long)(x.smpLockRetry - prevL[c][2]), (unsigned long long)(x.smpMsgs - prevL[c][3]));
                    prevL[c][0] = x.smpLockOps; prevL[c][1] = x.smpLockSlow; prevL[c][2] = x.smpLockRetry; prevL[c][3] = x.smpMsgs;
                }
            }

            // второй процессор гостя: миллионов команд за секунду, ждёт ли SIPI, стоит ли на HLT
            if (m.cpuCount > 1 && m.cpus[1])
            {
                static uint64_t prevAp = 0;
                const PcCpu& ap = *m.cpus[1];

                std::printf("ap %.0f M%s%s %04X:%08X%08X if%d ", (ap.instructions - prevAp) / 1e6, ap.waitSipi ? " sipi" : "", ap.halted ? " hlt" : "",
                    ap.seg[PcCpu::CS].sel, ap.ripHigh, ap.eip, (ap.eflags & PcCpu::FlagIF) ? 1 : 0);
                prevAp = ap.instructions;
            }

            // SMP: отладка — раз в 10 с состояние каждого процессора и его LAPIC (DIMOBOX_SMPDBG=1)
            static const bool smpDbg = std::getenv("DIMOBOX_SMPDBG") != nullptr;

            if (smpDbg && m.cpuCount > 1 && s % 10 == 0)
            {
                std::printf("\n");

                for (int c = 0; c < m.cpuCount; c++)
                {
                    PcCpu& x = *m.cpus[c];
                    std::printf("  dbg cpu%d %04X:%08X%08X%s%s if%d rax %llX rcx %llX rdx %llX rbx %llX rsi %llX rdi %llX | %s\n", c, x.seg[PcCpu::CS].sel, x.ripHigh, x.eip,
                        x.waitSipi ? " sipi" : "", x.halted ? " hlt" : "", (x.eflags & PcCpu::FlagIF) ? 1 : 0,
                        (unsigned long long)x.g[0], (unsigned long long)x.g[1], (unsigned long long)x.g[2], (unsigned long long)x.g[3],
                        (unsigned long long)x.g[6], (unsigned long long)x.g[7], x.lapic->Debug().c_str());
                }
            }
        }

        static uint64_t previousVoodooSwaps = 0;
        uint64_t totalVoodooSwaps = m.voodoo.swaps;
        uint64_t voodooSwaps = totalVoodooSwaps - previousVoodooSwaps;
        previousVoodooSwaps = totalVoodooSwaps;

        std::printf("%3d s  %7.1f MIPS  cs:eip %04X:%08X  cr0 %08X  jit %.0f%%  fps %d  voodoo %llu  mode %ux%u\n", s, mips, m.cpu.seg[PcCpu::CS].sel, m.cpu.eip, m.cpu.cr0,
            m.cpu.instructions ? 100.0 * (double)m.cpu.jitInstructions / (double)m.cpu.instructions : 0.0, guestFrames.exchange(0),
            (unsigned long long)voodooSwaps, m.vga.vbe.enabled ? m.vga.vbe.width : 0u, m.vga.vbe.enabled ? m.vga.vbe.height : 0u);

        // Dimobox GPU: 3D за секунду (рисования/кадры), раз в 10 с — полное состояние карты
        if (m.dgpu.enabled)
        {
            static uint64_t prevDraws = 0, prevPresents = 0;
            uint64_t draws = m.dgpu.svga3d.draws, presents = m.dgpu.svga3d.presents;

            if (draws != prevDraws || presents != prevPresents)
            {
                std::printf("      dgpu 3d draws %llu presents %llu (total %llu/%llu)\n", (unsigned long long)(draws - prevDraws),
                    (unsigned long long)(presents - prevPresents), (unsigned long long)draws, (unsigned long long)presents);
            }

            prevDraws = draws;
            prevPresents = presents;

            if (s % 10 == 0)
            {
                std::printf("      %s\n", m.dgpu.Status().c_str());
            }
        }

        // порты и страницы MMIO за секунду: при входе в простой печатаются и данные секунды перед ним
        {
            static std::vector<uint32_t> prevIo(65536), prevMmio(65536);
            static std::string lastTop;
            static bool wasIdle = false;
            std::vector<std::pair<uint32_t, uint32_t>> io, mm;
            for (uint32_t k = 0; k < 65536; k++)
            {
                if (m.ioCount[k] != prevIo[k]) io.push_back({ m.ioCount[k] - prevIo[k], k });
                if (m.mmioCount[k] != prevMmio[k]) mm.push_back({ m.mmioCount[k] - prevMmio[k], k });
                prevIo[k] = m.ioCount[k];
                prevMmio[k] = m.mmioCount[k];
            }
            std::sort(io.rbegin(), io.rend());
            std::sort(mm.rbegin(), mm.rend());
            char t[600];
            int n = std::snprintf(t, sizeof(t), "io:");
            for (size_t k = 0; k < io.size() && k < 10 && n < 500; k++) n += std::snprintf(t + n, sizeof(t) - n, " %X=%u", io[k].second, io[k].first);
            n += std::snprintf(t + n, sizeof(t) - n, " | mmio pages:");
            for (size_t k = 0; k < mm.size() && k < 8 && n < 580; k++) n += std::snprintf(t + n, sizeof(t) - n, " %04X=%u", mm[k].second, mm[k].first);
            bool idle = mips < 2 && s > 20;
            if (idle && !wasIdle) std::printf("      before idle %s\n", lastTop.c_str());
            if (idle) std::printf("      idle %s\n", t);
            else if (s % 10 == 0) std::printf("      %s\n", t);
            wasIdle = idle;
            lastTop = t;
        }

        // простой гостя (HLT, ждёт прерывания): состояние APIC, I/O APIC (линии 14/15) и дисков
        if (mips < 2 && s > 20)
        {
            std::printf("      idle: if %d | lapic %s | ioapic 14 %016llX 15 %016llX | ata0 %s | ata1 %s\n", (m.cpu.eflags & PcCpu::FlagIF) ? 1 : 0,
                m.lapic.Debug().c_str(), (unsigned long long)m.ioapic.redir[14], (unsigned long long)m.ioapic.redir[15],
                m.ata.Debug().c_str(), m.ata2.Debug().c_str());
            if (m.cpuCount > 1)
            {
                const PcCpu& c1 = *m.cpus[1];
                std::printf("      idle: ap if %d hlt %d sipi %d smp %d | lapic1 %s\n", (c1.eflags & PcCpu::FlagIF) ? 1 : 0, c1.halted ? 1 : 0,
                    c1.waitSipi ? 1 : 0, c1.smpAny.load() ? 1 : 0, m.lapics[1]->Debug().c_str());
            }

            std::printf("      idle: hpet %s | ioapic 0 %016llX 2 %016llX 8 %016llX\n", m.hpet.Debug().c_str(),
                (unsigned long long)m.ioapic.redir[0], (unsigned long long)m.ioapic.redir[2], (unsigned long long)m.ioapic.redir[8]);
        }

        // сеть e1000: самые частые регистры за 10 с (драйвер в цикле опроса — видно, какой бит он ждёт)
        if (pc.network && (s % 10) == 0)
        {
            static std::vector<uint32_t> prevR(0x8000), prevW(0x8000);
            std::vector<std::pair<uint32_t, uint32_t>> r, w;
            for (uint32_t k = 0; k < 0x8000; k++)
            {
                if (m.net.e1kReads[k] != prevR[k]) r.push_back({ m.net.e1kReads[k] - prevR[k], k * 4 });
                if (m.net.e1kWrites[k] != prevW[k]) w.push_back({ m.net.e1kWrites[k] - prevW[k], k * 4 });
                prevR[k] = m.net.e1kReads[k];
                prevW[k] = m.net.e1kWrites[k];
            }
            std::sort(r.rbegin(), r.rend());
            std::sort(w.rbegin(), w.rend());
            std::printf("      e1000 reads:");
            for (size_t k = 0; k < r.size() && k < 8; k++) std::printf(" %05X=%u", r[k].second, r[k].first);
            std::printf(" | writes:");
            for (size_t k = 0; k < w.size() && k < 8; k++) std::printf(" %05X=%u", w[k].second, w[k].first);
            std::printf("\n");
        }

        if (m.virtioGpu.enabled && (s % 10) == 0)
        {
            std::printf("      gpu: 3d lib %d, virgl %d, cmds %llu, 3d cmds %llu, contexts %u\n", (int)m.virtioGpu.Has3d(), (int)m.virtioGpu.Active3d(),
                (unsigned long long)m.virtioGpu.commands, (unsigned long long)m.virtioGpu.commands3d, m.virtioGpu.contexts3d);
        }
        std::fflush(stdout);

        // исключения гостя за секунду: #PF (14), #GP (13), #UD (6), #NM (7) и прочие
        {
            static uint64_t prev[32] = {};
            std::printf("      exc/s:");

            for (int k = 0; k < 32; k++)
            {
                uint64_t d = m.cpu.exceptionCount[k] - prev[k];
                prev[k] = m.cpu.exceptionCount[k];
                if (d) std::printf(" #%d=%llu", k, (unsigned long long)d);
            }

            // секторы диска и CD за секунду
            static uint64_t prevHdd = 0, prevCd = 0;
            uint64_t hddNow = PcDisk::sectorsRead, cdNow = PcCdrom::sectorsRead;
            std::printf("  hdd %llu cd %llu", (unsigned long long)(hddNow - prevHdd), (unsigned long long)(cdNow - prevCd));
            prevHdd = hddNow;
            prevCd = cdNow;
            {
                // «прыжок времени» на HLT за секунду (мс времени гостя без ожидания)
                static uint64_t prevWarp = 0;
                uint64_t w = m.warpedNs.load();
                std::printf("  warp %llu ms", (unsigned long long)((w - prevWarp) / 1000000));
                prevWarp = w;
                static uint64_t prevFill = 0;
                std::printf(" rfill %llu", (unsigned long long)(m.cpu.jitReviveFills - prevFill));
                prevFill = m.cpu.jitReviveFills;
                static uint64_t prevSame = 0;
                std::printf(" cr3same %llu", (unsigned long long)(m.cpu.cr3SameUser - prevSame));
                prevSame = m.cpu.cr3SameUser;
                static uint64_t prevCov = 0;
                std::printf(" covered %llu", (unsigned long long)(m.cpu.jitCoveredCompiles - prevCov));
                prevCov = m.cpu.jitCoveredCompiles;
            }

            static uint64_t prevRuns = 0, prevComp = 0;
            static uint64_t prevInv = 0, prevFl = 0;
            static uint64_t prevNs = 0;
            std::printf("  compile %llu ms", (unsigned long long)((m.cpu.jitCompileNs - prevNs) / 1000000));
            prevNs = m.cpu.jitCompileNs;
            std::printf(" (%.0f B/instr, hot %.0f, refused %llu, exits %llu %llu %llu %llu)", m.cpu.jitCodeInstrs ? (double)m.cpu.jitCodeBytes / (double)m.cpu.jitCodeInstrs : 0.0, m.cpu.jitCodeInstrs ? (double)m.cpu.jitHotBytes / (double)m.cpu.jitCodeInstrs : 0.0, (unsigned long long)m.cpu.jitSplitRefused, (unsigned long long)m.cpu.jitExitKind[0], (unsigned long long)m.cpu.jitExitKind[1], (unsigned long long)m.cpu.jitExitKind[2], (unsigned long long)m.cpu.jitExitKind[3]);
            std::printf("  runs %llu comp %llu inv %llu fl %llu", (unsigned long long)(m.cpu.jitRuns - prevRuns), (unsigned long long)(m.cpu.jitCompiles - prevComp),
                (unsigned long long)(m.cpu.jitInvalidations - prevInv), (unsigned long long)(m.cpu.jitFlushes - prevFl));
            prevInv = m.cpu.jitInvalidations;

            static uint64_t prevFast = 0, prevFind = 0;
            std::printf(" fast %llu find %llu", (unsigned long long)(m.cpu.jitFastHits - prevFast), (unsigned long long)(m.cpu.jitMapFinds - prevFind));
            prevFast = m.cpu.jitFastHits;
            prevFind = m.cpu.jitMapFinds;

            static uint64_t prevWhy[4] = {};
            std::printf(" miss empty %llu epoch %llu ring %llu high %llu", (unsigned long long)(m.cpu.jitMissWhy[0] - prevWhy[0]),
                (unsigned long long)(m.cpu.jitMissWhy[1] - prevWhy[1]), (unsigned long long)(m.cpu.jitMissWhy[2] - prevWhy[2]), (unsigned long long)(m.cpu.jitMissWhy[3] - prevWhy[3]));
            for (int k = 0; k < 4; k++) prevWhy[k] = m.cpu.jitMissWhy[k];
            {
                static uint64_t prevExit[5] = {};
                std::printf(" exit budget %llu stop %llu fault %llu known %llu miss %llu",
                    (unsigned long long)(m.cpu.jitExitWhy[0] - prevExit[0]), (unsigned long long)(m.cpu.jitExitWhy[1] - prevExit[1]),
                    (unsigned long long)(m.cpu.jitExitWhy[2] - prevExit[2]), (unsigned long long)(m.cpu.jitExitWhy[3] - prevExit[3]),
                    (unsigned long long)(m.cpu.jitExitWhy[4] - prevExit[4]));
                for (int k = 0; k < 5; k++) prevExit[k] = m.cpu.jitExitWhy[k];
            }
            {
                static uint64_t prevFlush = 0, prevCr3 = 0;
                std::printf(" tlbflush %llu cr3 %llu", (unsigned long long)(m.cpu.tlbFlushes - prevFlush), (unsigned long long)(m.cpu.cr3Writes - prevCr3));
                static uint64_t prevNf[6] = {};
                std::printf(" notflat cs16 %llu ss16 %llu ds %llu es %llu ss %llu rm %llu", (unsigned long long)(m.cpu.jitNotFlat[0] - prevNf[0]), (unsigned long long)(m.cpu.jitNotFlat[1] - prevNf[1]),
                    (unsigned long long)(m.cpu.jitNotFlat[2] - prevNf[2]), (unsigned long long)(m.cpu.jitNotFlat[3] - prevNf[3]), (unsigned long long)(m.cpu.jitNotFlat[4] - prevNf[4]), (unsigned long long)(m.cpu.jitNotFlat[5] - prevNf[5]));
                for (int q = 0; q < 6; q++) prevNf[q] = m.cpu.jitNotFlat[q];
                prevFlush = m.cpu.tlbFlushes;
                prevCr3 = m.cpu.cr3Writes;
            }

            // раз в 20 с: частые RIP входов в JitRun и байты команды перед ними нельзя узнать — печатаем RIP
            if (s % 20 == 0)
            {
                std::map<uint64_t, int> top;
                for (uint64_t r : m.cpu.jitRunRip) top[r]++;
                std::vector<std::pair<int, uint64_t>> sorted;
                for (auto& [r, c] : top) sorted.push_back({ c, r });
                std::sort(sorted.rbegin(), sorted.rend());
                std::printf("\n      top rips:");
                for (size_t k = 0; k < sorted.size() && k < 8; k++) std::printf(" %llX(%d)", (unsigned long long)sorted[k].second, sorted[k].first);

                // байты по топ-3 адресам: видно, что за цикл крутится (через трансляцию текущего CR3)
                for (size_t k = 0; k < sorted.size() && k < 3; k++)
                {
                    uint64_t rip = sorted[k].second;
                    std::printf("\n        %llX:", (unsigned long long)rip);

                    try
                    {
                        uint64_t ph = (m.cpu.efer & PcCpu::EferLma) ? m.cpu.Translate64(rip, false, false) : (uint64_t)(m.cpu.seg[PcCpu::CS].base + (uint32_t)rip);

                        for (int q = 0; q < 24; q++) std::printf(" %02X", ph + q < m.ramSize ? m.ram[ph + q] : 0);
                    }
                    catch (...)
                    {
                        std::printf(" (не отображён)");
                    }
                }
            }
            prevFl = m.cpu.jitFlushes;
            prevRuns = m.cpu.jitRuns;
            prevComp = m.cpu.jitCompiles;

            // каналы IDE: записи в порты и команды за секунду, последняя команда
            static uint64_t prevW[2] = {}, prevC[2] = {};
            PcAta* ch[2] = { &m.ata, &m.ata2 };

            for (int c = 0; c < 2; c++)
            {
                std::printf("  ata%d w%llu c%llu last %02X", c, (unsigned long long)(ch[c]->portWrites - prevW[c]),
                    (unsigned long long)(ch[c]->commands - prevC[c]), ch[c]->lastCommand);
                prevW[c] = ch[c]->portWrites;
                prevC[c] = ch[c]->commands;
            }

            // новые пакеты ATAPI (до 6): код/ошибка
            static uint32_t prevPackets = 0;
            uint32_t total = m.ata2.packetCount;

            for (uint32_t k = std::max(prevPackets, total > 6 ? total - 6 : 0u); k < total; k++)
            {
                const auto& rec = m.ata2.packetLog[k & 15];
                std::printf("  pkt %02X/%02X:%X/%02X", rec.op, rec.cdb4, rec.key, rec.asc);
            }

            prevPackets = total;

            std::printf("\n");
        }

        // --peek: полный RIP, байты команды и регистры (что за цикл крутится)
        if (peek)
        {
            uint64_t rip = m.cpu.Rip();
            std::printf("      rip %016llX:", (unsigned long long)rip);

            try
            {
                uint64_t ph = (m.cpu.efer & PcCpu::EferLma) ? m.cpu.Translate64(rip, false, false) : (uint64_t)(m.cpu.seg[PcCpu::CS].base + m.cpu.eip);

                for (int k = (ph & 0xFFF) >= 96 ? -96 : 0; k < 24; k++)
                {
                    if (k == 0) std::printf(" |");
                    std::printf(" %02X", ph + k < m.ramSize ? m.ram[ph + k] : 0);
                }
            }
            catch (...)
            {
                std::printf(" (не отображён)");
            }

            for (int si : { PcCpu::DS, PcCpu::ES, PcCpu::SS })
            {
                const PcSegment& sg = m.cpu.seg[si];
                std::printf("\n      seg%d sel %04X base %08X lo %08X hi %08X v%d r%d w%d big%d", si, sg.sel, sg.base, sg.lo, sg.hi,
                    sg.valid ? 1 : 0, sg.readable ? 1 : 0, sg.writable ? 1 : 0, sg.big ? 1 : 0);
            }

            // остальные процессоры: RIP и 64 байта кода с него (отладка, читается без блокировки)
            for (int ci = 1; ci < m.cpuCount; ci++)
            {
                PcCpu& oc = *m.cpus[ci];
                uint64_t orip = oc.Rip();
                std::printf("\n      cpu%d rip %016llX:", ci, (unsigned long long)orip);

                try
                {
                    uint64_t ph = (oc.efer & PcCpu::EferLma) ? oc.Translate64(orip, false, false) : (uint64_t)(oc.seg[PcCpu::CS].base + oc.eip);

                    for (int k = (ph & 0xFFF) >= 32 ? -32 : 0; k < 64; k++)
                    {
                        if (k == 0) std::printf(" |");
                        std::printf(" %02X", ph + k < m.ramSize ? m.ram[ph + k] : 0);
                    }
                }
                catch (...)
                {
                    std::printf(" (не отображён)");
                }
            }

            std::printf("\n      rax %llX rcx %llX rdx %llX rbx %llX rsp %llX rsi %llX rdi %llX fl %X\n",
                (unsigned long long)m.cpu.g[0], (unsigned long long)m.cpu.g[1], (unsigned long long)m.cpu.g[2], (unsigned long long)m.cpu.g[3],
                (unsigned long long)m.cpu.g[4], (unsigned long long)m.cpu.g[6], (unsigned long long)m.cpu.g[7], m.cpu.eflags);

            for (int k = 0; k < 6; k++)
            {
                const auto& rec = m.cpu.pfRing[(m.cpu.exceptionCount[14] - k) & 63];
                std::printf("      pf rip %016llX cr2 %016llX err %X\n", (unsigned long long)rec.rip, (unsigned long long)rec.cr2, rec.error);
            }
            std::fflush(stdout);
        }

        // --shots: каждые 10 с — кадр гостя в screen.bmp (32 бита, сверху вниз)
        // перезагрузка гостя (из защищённого режима в реальный): сохранить кадры последних секунд
        static bool wasProtected = false;
        static std::vector<std::vector<uint32_t>> ring(8);
        static int ringW[8], ringH[8];

        if (shots && wasProtected && !(m.cpu.cr0 & 1))
        {
            std::printf("      guest reset: frames saved as before_N.bmp\n");

            for (int k = 1; k <= 7; k++)
            {
                const auto& fr = ring[(s - k) & 7];

                if (fr.empty()) continue;

                char name[32];
                std::snprintf(name, sizeof(name), "before_%d.bmp", k);

                if (FILE* f = std::fopen(name, "wb"))
                {
                    int w = ringW[(s - k) & 7], h = ringH[(s - k) & 7];
                    uint32_t size = 54 + (uint32_t)w * h * 4;
                    uint8_t hdr[54] = { 0x42, 0x4D };
                    std::memcpy(hdr + 2, &size, 4);
                    hdr[10] = 54; hdr[14] = 40;
                    int32_t hh = -h;
                    std::memcpy(hdr + 18, &w, 4);
                    std::memcpy(hdr + 22, &hh, 4);
                    hdr[26] = 1; hdr[28] = 32;
                    std::fwrite(hdr, 1, 54, f);
                    std::fwrite(fr.data(), 4, (size_t)w * h, f);
                    std::fclose(f);
                }
            }
        }

        wasProtected = (m.cpu.cr0 & 1) != 0;

        if (shots && wasProtected)
        {
            static std::vector<uint32_t> tmp((size_t)PcMaxFrameWidth * PcMaxFrameHeight);
            int w = 640, h = 480;
            RenderPcScreen(m, tmp.data(), w, h, true);
            ring[s & 7].assign(tmp.begin(), tmp.begin() + (size_t)w * h);
            ringW[s & 7] = w;
            ringH[s & 7] = h;

            // средняя яркость кадра: по скачку видно секунду появления экрана входа / рабочего стола
            uint64_t sum = 0;
            for (size_t i = 0; i < (size_t)w * h; i += 7) { uint32_t c = tmp[i]; sum += (c & 255) + ((c >> 8) & 255) + ((c >> 16) & 255); }
            static int lastLum = -100;
            int lum = (int)(sum * 7 / ((uint64_t)w * h * 3));
            if (std::abs(lum - lastLum) >= 4)
            {
                auto start = bootStart.load(std::memory_order_relaxed);
                auto elapsed = Clock::now().time_since_epoch() - Clock::duration(start);

                std::printf("      screen lum %d at %d s\n", lum, s);

                if (start != 0)
                {
                    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
                    std::printf("      screen mono lum %d at %lld ms since vm thread start\n", lum, (long long)ms);
                }

                lastLum = lum;
                lumShot = true;     // кадр скачка яркости — в lum_N.bmp (видно, что на экране)
            }
        }

        const bool probeShot = probeAt > 0 && s >= probeAt && s <= probeAt + 5;
        if (shots && (s % 10 == 0 || lumShot || probeShot))
        {
            static std::vector<uint32_t> px((size_t)PcMaxFrameWidth * PcMaxFrameHeight);
            int w = 640, h = 480;
            RenderPcScreen(m, px.data(), w, h, true);

            char shotName[32];
            std::snprintf(shotName, sizeof(shotName), lumShot ? "lum_%d.bmp" : s % 30 == 0 ? "shot_%d.bmp" : "screen.bmp", s);
            lumShot = false;
            if (probeShot)
            {
                std::snprintf(shotName, sizeof(shotName), "probe_%d.bmp", s);
                const auto elapsed = Clock::now().time_since_epoch() - Clock::duration(bootStart.load());
                std::printf("      probe %s at %lld ms since vm thread start\n", shotName,
                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
            }

            if (FILE* f = std::fopen(shotName, "wb"))
            {
                uint32_t size = 54 + (uint32_t)w * h * 4;
                uint8_t hdr[54] = { 0x42, 0x4D };
                std::memcpy(hdr + 2, &size, 4);
                hdr[10] = 54; hdr[14] = 40;
                int32_t hh = -h;
                std::memcpy(hdr + 18, &w, 4);
                std::memcpy(hdr + 22, &hh, 4);
                hdr[26] = 1; hdr[28] = 32;
                std::fwrite(hdr, 1, 54, f);
                std::fwrite(px.data(), 4, (size_t)w * h, f);
                std::fclose(f);
            }
            if (probeAt == s)
            {
                // Open the guest Run dialog only. Do not execute anything.
                const uint8_t keys[]{ 0xE0, 0x5B, 0x13, 0x93, 0xE0, 0xDB };
                m.PressKeys(keys, sizeof(keys));
            }
        }
    }

    running = false;
    worker.join();
    fpsThread.join();
    if (audioMeter.joinable()) audioMeter.join();

    if (m.dgpu.enabled && m.dgpu.svga3d.presents)
    {
        const auto& gpu = m.dgpu.svga3d;
        std::printf("dgpu time (ms): commands %.2f, draw %.2f, readback %.2f, dma %.2f\n",
            gpu.nsCommand / 1e6, gpu.nsDraw / 1e6, gpu.nsSync / 1e6, gpu.nsDma / 1e6);
        std::printf("dgpu output: %llu presents, %llu readbacks\n",
            (unsigned long long)gpu.presents, (unsigned long long)gpu.syncs);
    }

    const auto& frameStats = m.dgpu.svga3d;
    if (frameStats.frameIntervals)
    {
        const uint64_t p99Rank = frameStats.frameIntervals - frameStats.frameIntervals / 100;
        uint64_t seen = 0;
        size_t p99 = 0;
        for (; p99 + 1 < frameStats.frameMs.size(); ++p99)
        {
            seen += frameStats.frameMs[p99];
            if (seen >= p99Rank)
            {
                break;
            }
        }
        const double missed = 100.0 * frameStats.framesOverBudget / frameStats.frameIntervals;
        std::printf("dgpu frame intervals after warmup: p99 %zu ms%s, >16.67 ms %.1f%% (%llu/%llu)\n",
            p99, p99 + 1 == frameStats.frameMs.size() ? "+" : "", missed,
            (unsigned long long)frameStats.framesOverBudget, (unsigned long long)frameStats.frameIntervals);
    }

    std::printf("average %.1f MIPS\n", sum / (seconds > 0 ? seconds : 1));
    const auto& boot = m.bootHleStats;
    std::printf("boot HLE enabled=%d copy=%llu fill=%llu scan=%llu pio=%llu bytes\n",
        int(m.config.bootHle), (unsigned long long)boot.copyBytes, (unsigned long long)boot.fillBytes,
        (unsigned long long)boot.scanBytes, (unsigned long long)boot.pioBytes);
    {
        extern std::atomic<uint64_t> gZeroLoopDropped, gZeroLoopWritten;
        std::printf("zero loop: %llu pages dropped, %llu written\n", (unsigned long long)gZeroLoopDropped.load(), (unsigned long long)gZeroLoopWritten.load());
    }
    PcDisk::PrintIoStats();
    PcJitPrintStepStats();

    // SMP: страницы кода, где стоят процессоры, -> rip0.bin / rip1.bin (адрес страницы в выводе)
    for (int i = 0; i < m.cpuCount; i++)
    {
        PcCpu& c = *m.cpus[i];
        uint64_t rip = ((uint64_t)c.ripHigh << 32) | c.eip;

        try
        {
            uint64_t ph = c.Translate64(rip & ~0xFFFull, false, false);

            if (ph + 4096 <= m.ramSize)
            {
                char name[32];
                std::snprintf(name, sizeof(name), "rip%d.bin", i);
                FILE* f = std::fopen(name, "wb");
                if (f) { std::fwrite(m.ram + ph, 1, 4096, f); std::fclose(f); }

                // соседние страницы (цикл может идти через границу) -> ripNp.bin / ripNn.bin
                for (int k = -1; k <= 1; k += 2)
                {
                    try
                    {
                        uint64_t q = c.Translate64((rip & ~0xFFFull) + (int64_t)k * 4096, false, false);
                        std::snprintf(name, sizeof(name), "rip%d%c.bin", i, k < 0 ? 'p' : 'n');
                        FILE* g = q + 4096 <= m.ramSize ? std::fopen(name, "wb") : nullptr;
                        if (g) { std::fwrite(m.ram + q, 1, 4096, g); std::fclose(g); }
                    }
                    catch (...)
                    {
                    }
                }
                std::printf("cpu%d rip %016llX rsp %016llX rax %016llX rcx %016llX rdx %016llX -> %s\n", i, (unsigned long long)rip,
                    (unsigned long long)c.g[PcCpu::ESP], (unsigned long long)c.g[0], (unsigned long long)c.g[1], (unsigned long long)c.g[2], name);
            }
        }
        catch (...)
        {
        }
    }

    // самая частая страница интерпретатора -> hotpage.bin (разбор дизассемблером на ПК)
    {
        extern uint64_t PcJitTopStatPage();
        uint64_t page = PcJitTopStatPage();

        if (page)
        {
            try
            {
                uint64_t ph = (m.cpu.efer & PcCpu::EferLma) ? m.cpu.Translate64(page, false, false) : page;

                if (ph + 4096 <= m.ramSize)
                {
                    FILE* f = std::fopen("hotpage.bin", "wb");
                    if (f) { std::fwrite(m.ram + ph, 1, 4096, f); std::fclose(f); }
                    std::printf("hotpage %016llX -> hotpage.bin\n", (unsigned long long)page);
                }
            }
            catch (...)
            {
            }
        }
    }

    if (profile)
    {
        itimerval off{};
        setitimer(ITIMER_PROF, &off, nullptr);

        Dl_info info{};
        dladdr((void*)&main, &info);
        uintptr_t base = (uintptr_t)info.dli_fbase;

        std::map<uintptr_t, int> hist;
        int n = std::min(gCount.load(), MaxSamples);

        // выборки в коде JIT -> RIP блока гостя
        extern uint64_t PcJitGuestForHost(uintptr_t host);
        std::map<uint64_t, int> guest;
        int inJit = 0;

        for (int i = 0; i < n; i++)
        {
            hist[gSamples[i] - base]++;

            if (uint64_t rip = PcJitGuestForHost(gSamples[i]))
            {
                guest[rip]++;
                inJit++;
            }
        }

        {
            std::vector<std::pair<int, uint64_t>> v;
            for (auto& [rip, count] : guest) v.push_back({ count, rip });
            std::sort(v.rbegin(), v.rend());
            std::printf("jit blocks: %d samples of %d\n", inJit, n);

            // по областям гостя (64 КБ): чей код — игра, DLL Windows, ядро
            {
                std::map<uint64_t, int> regions;
                for (auto& [rip, count] : guest) regions[rip >> 16] += count;
                std::vector<std::pair<int, uint64_t>> rv;
                for (auto& [r, c] : regions) rv.push_back({ c, r });
                std::sort(rv.rbegin(), rv.rend());
                for (size_t i = 0; i < rv.size() && i < 15; i++) std::printf("  region %08llX  %d\n", (unsigned long long)(rv[i].second << 16), rv[i].first);
            }

            // по модулям Windows: назад от адреса до заголовка MZ/PE, имя — из таблицы экспорта (или «?»)
            {
                auto byteAt = [&](uint64_t lin, uint8_t& out) -> bool
                {
                    try
                    {
                        if (!(m.cpu.efer & PcCpu::EferLma)) return false;
                        uint64_t ph = m.cpu.Translate64(lin, false, false);
                        if (ph >= m.ramSize) return false;
                        out = m.ram[ph];
                        return true;
                    }
                    catch (...) { return false; }
                };
                auto u32At = [&](uint64_t lin, uint32_t& v) -> bool
                {
                    v = 0;
                    for (int k = 0; k < 4; k++) { uint8_t b; if (!byteAt(lin + k, b)) return false; v |= (uint32_t)b << (k * 8); }
                    return true;
                };

                std::map<uint64_t, std::string> nameOfBase;
                std::map<uint64_t, uint64_t> baseOfPage;

                auto moduleOf = [&](uint64_t rip) -> std::string
                {
                    uint64_t page = rip & ~0xFFFull;
                    auto cached = baseOfPage.find(page);
                    uint64_t base = 0;

                    if (cached != baseOfPage.end()) base = cached->second;
                    else
                    {
                        for (uint64_t a = page, n2 = 0; n2 < 8192 && a >= 0x1000; a -= 0x1000, n2++)
                        {
                            uint8_t b0, b1;
                            if (!byteAt(a, b0) || !byteAt(a + 1, b1)) continue;
                            if (b0 != 'M' || b1 != 'Z') continue;
                            uint32_t pe = 0, sig = 0;
                            if (!u32At(a + 0x3C, pe) || pe > 0x1000 || !u32At(a + pe, sig) || sig != 0x4550) continue;
                            base = a;
                            break;
                        }

                        baseOfPage[page] = base;
                    }

                    if (!base) return "?";

                    auto known = nameOfBase.find(base);
                    if (known != nameOfBase.end()) return known->second;

                    std::string name = "?";
                    uint32_t pe = 0, magic = 0, expRva = 0, nameRva = 0;

                    if (u32At(base + 0x3C, pe) && u32At(base + pe + 0x18, magic))
                    {
                        uint32_t dirAt = (magic & 0xFFFF) == 0x20B ? 0x88 : 0x78;       // PE32+ / PE32: каталог экспорта

                        if (u32At(base + pe + dirAt, expRva) && expRva && u32At(base + expRva + 0x0C, nameRva) && nameRva)
                        {
                            name.clear();
                            for (int k = 0; k < 64; k++) { uint8_t c; if (!byteAt(base + nameRva + k, c) || !c) break; name += (char)c; }
                            if (name.empty()) name = "?";
                        }
                        else
                        {
                            char t[32];
                            std::snprintf(t, sizeof(t), "(noexp %llX)", (unsigned long long)base);
                            name = t;
                        }
                    }

                    nameOfBase[base] = name;
                    return name;
                };

                std::map<std::string, int> mods;
                for (auto& [rip, count] : guest) mods[moduleOf(rip)] += count;
                std::vector<std::pair<int, std::string>> mv;
                for (auto& [nm, c] : mods) mv.push_back({ c, nm });
                std::sort(mv.rbegin(), mv.rend());
                for (size_t i = 0; i < mv.size() && i < 25; i++) std::printf("  module %-28s %5d  %.1f%%\n", mv[i].second.c_str(), mv[i].first, 100.0 * mv[i].first / std::max(1, n));
            }

            for (size_t i = 0; i < v.size() && i < 25; i++)
            {
                std::printf("  %5d  %016llX:", v[i].first, (unsigned long long)v[i].second);

                try
                {
                    uint64_t ph = (m.cpu.efer & PcCpu::EferLma) ? m.cpu.Translate64(v[i].second, false, false) :
                        ((m.cpu.cr0 & 0x80000000u) ? [&](uint32_t lin) -> uint64_t {
                            // обход таблиц без PAE (Windows 9x): каталог -> таблица (или страница 4 МБ)
                            uint32_t pde; std::memcpy(&pde, m.ram + ((m.cpu.cr3 & ~0xFFFu) + (lin >> 22) * 4), 4);
                            if ((pde & 0x81) == 0x81) return (pde & 0xFFC00000u) | (lin & 0x3FFFFF);
                            uint32_t pte; std::memcpy(&pte, m.ram + ((pde & ~0xFFFu) + ((lin >> 12) & 0x3FF) * 4), 4);
                            return (pte & ~0xFFFu) | (lin & 0xFFF); }((uint32_t)v[i].second) : v[i].second);

                    for (int k = 0; k < 20; k++) std::printf(" %02X", ph + k < m.ramSize ? m.ram[ph + k] : 0);

                    // страница самого частого блока -> jitpage.bin (разбор дизассемблером на ПК)
                    if (i == 0 && (ph & ~0xFFFull) + 4096 <= m.ramSize)
                    {
                        FILE* jf = std::fopen("jitpage.bin", "wb");
                        if (jf) { std::fwrite(m.ram + (ph & ~0xFFFull), 1, 4096, jf); std::fclose(jf); }
                    }
                }
                catch (...)
                {
                    std::printf(" ?");
                }

                std::printf("\n");
            }
        }

        FILE* f = std::fopen("profile.txt", "w");

        if (f)
        {
            std::fprintf(f, "%d\n", n);

            for (auto& [off, count] : hist)
            {
                std::fprintf(f, "%llx %d\n", (unsigned long long)off, count);
            }

            std::fclose(f);
        }

        // три самых горячих блока JIT: машинный код ARM -> jitcode_K.bin, выборки по словам -> jitcode_K.txt
        {
            extern std::map<uintptr_t, std::pair<uint32_t, uint64_t>> gJitLog;
            std::map<uintptr_t, int> blockHits;

            for (int i = 0; i < n; i++)
            {
                auto it = gJitLog.upper_bound(gSamples[i]);

                if (it != gJitLog.begin())
                {
                    --it;

                    if (gSamples[i] - it->first < it->second.first)
                    {
                        blockHits[it->first]++;
                    }
                }
            }

            std::vector<std::pair<int, uintptr_t>> order;
            for (auto& [start, hits] : blockHits) order.push_back({ hits, start });
            std::sort(order.rbegin(), order.rend());

            for (size_t k = 0; k < order.size() && k < 3; k++)
            {
                uintptr_t start = order[k].second;
                uint32_t size = gJitLog[start].first;
                char name[64];

                std::snprintf(name, sizeof(name), "jitcode_%d.bin", (int)k);
                if (FILE* f = std::fopen(name, "wb")) { std::fwrite((const void*)start, 1, size, f); std::fclose(f); }

                std::vector<int> words(size / 4 + 1, 0);

                for (int i = 0; i < n; i++)
                {
                    if (gSamples[i] >= start && gSamples[i] - start < size) words[(gSamples[i] - start) / 4]++;
                }

                std::snprintf(name, sizeof(name), "jitcode_%d.txt", (int)k);

                if (FILE* f = std::fopen(name, "w"))
                {
                    std::fprintf(f, "guest %llx hits %d size %u\n", (unsigned long long)gJitLog[start].second, order[k].first, size);
                    for (size_t w = 0; w < words.size(); w++) if (words[w]) std::fprintf(f, "%zx %d\n", w * 4, words[w]);
                    std::fclose(f);
                }
            }
        }

        // слова машинного кода ARM под выборками в блоках JIT (вид команды и её окрестность) -> jitwords.txt:
        // «слово предыдущее текущее число» — разбор по видам команд на ПК (objdump)
        {
            std::map<std::pair<uint32_t, uint32_t>, int> words;
            for (int i = 0; i < n; i++)
            {
                if (PcJitGuestForHost(gSamples[i]) && (gSamples[i] & 3) == 0)
                {
                    const uint32_t* w = (const uint32_t*)gSamples[i];
                    words[{ w[-1], w[0] }]++;
                }
            }

            if (FILE* f = std::fopen("jitwords.txt", "w"))
            {
                for (auto& [k, c] : words) std::fprintf(f, "%08x %08x %d\n", k.first, k.second, c);
                std::fclose(f);
            }
        }

        // самая горячая страница вне блоков JIT и вне образов (общие подпрограммы JIT) -> thunks.bin (адрес — в начале)
        {
            std::map<uintptr_t, int> pages;
            for (int i = 0; i < n; i++)
            {
                Dl_info di{};
                if (!PcJitGuestForHost(gSamples[i]) && !dladdr((void*)gSamples[i], &di)) pages[gSamples[i] & ~(uintptr_t)4095]++;
            }

            uintptr_t best = 0;
            int bestN = 0;
            for (auto& [pg, c] : pages) if (c > bestN) { bestN = c; best = pg; }

            if (best)
            {
                if (FILE* f = std::fopen("thunks.bin", "wb")) { std::fwrite((const void*)best, 1, 4096, f); std::fclose(f); }
                std::printf("thunk page %llx: %d samples\n", (unsigned long long)best, bestN);
            }
        }

        // карта памяти процесса (смещения profile.txt — от начала dimocli: base) -> чужие библиотеки по maps.txt
        if (FILE* in = std::fopen("/proc/self/maps", "r"))
        {
            if (FILE* out = std::fopen("maps.txt", "w"))
            {
                std::fprintf(out, "base %llx\n", (unsigned long long)base);
                char line[512];
                while (std::fgets(line, sizeof(line), in)) std::fputs(line, out);
                std::fclose(out);
            }

            std::fclose(in);
        }

        std::printf("profile: %d samples -> profile.txt\n", n);
    }
    return 0;
}
