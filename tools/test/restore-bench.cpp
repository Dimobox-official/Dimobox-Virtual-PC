// Отдельная проверка штатного восстановления. Используем те же настройки, что и в основном EXE.
#define main DimoboxStandardMain
#include "../../DimoboxCore/DimoboxCore.cpp"
#undef main
#include <gdiplus.h>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static bool StoreFrame(const fs::path& path, std::vector<uint32_t>& pixels, int w, int h)
{
    if (w <= 0 || h <= 0 || w > PcMaxFrameWidth || h > PcMaxFrameHeight) return false;
    const CLSID png = { 0x557cf406, 0x1a04, 0x11d3, {0x9a,0x73,0x00,0x00,0xf8,0x1e,0xf3,0x2e} };
    Gdiplus::Bitmap image(w, h, w * 4, PixelFormat32bppRGB, reinterpret_cast<BYTE*>(pixels.data()));
    return image.Save(path.c_str(), &png, nullptr) == Gdiplus::Ok;
}

int main(int argc, char** argv)
{
    auto start = Clock::now();
    auto args = Utf8Arguments(argc, argv);
    auto fail = [](const char* text) { std::fprintf(stderr, "%s\n", text); return 1; };
    bool escape = args.size() == 4 && args[3] == "--escape";
    bool probe = escape || (args.size() == 4 && args[3] == "--probe");
    if (args.size() != 3 && !probe)
        return fail("Run in a disposable VM copy: RestoreBench.exe <snapshot folder> <output folder> [--probe|--escape]");
    const char* overlay = std::getenv("DIMOBOX_DISK_VOLATILE");
    if (!overlay || std::strcmp(overlay, "1") != 0) return fail("Set DIMOBOX_DISK_VOLATILE=1 first.");
    VmConfig vm;
    if (!VmConfig::Load("vm.cfg", vm) || !vm.IsPc() || vm.hdd.empty()) return fail("Expected PC vm.cfg with HDD.");
    if (!vm.shared.empty() || !vm.floppy.empty() || vm.network)
        return fail("Use a test copy without shared folder, floppy or networking.");
    auto src = fs::absolute(fs::u8path(args[1]));
    auto out = fs::absolute(fs::u8path(args[2]));
    auto disk = src / (fs::path("disk0") += fs::u8path(vm.hdd).extension());
    if (!fs::is_regular_file(src / "state.bin") || !fs::is_regular_file(disk))
        return fail("Incomplete snapshot, expected state.bin and matching disk0 image.");
    fs::create_directories(out);
    for (auto file : {L"first.png", L"after5s.png", L"probe.png", L"timing.txt"})
        if (fs::exists(out / file)) return fail("Use a new output directory.");
    std::ofstream timing(out / "timing.txt");
    if (!timing) return fail("Cannot open timing log.");
    auto record = [&](const char* name, double value)
    {
        std::printf("%s=%.3f\n", name, value);
        std::fflush(stdout);
        timing << name << "=" << value << std::endl;
    };
    auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    auto cwd = fs::current_path().u8string();
    gVmFolder.assign(cwd.begin(), cwd.end());
    PcConfig pc;
    PcFromVm(pc, vm);
    auto machine = std::make_unique<PcMachine>(pc);
    if (!machine->hdd[0].IsOpen() || !machine->hdd[0].volatileWrites)
        return fail("Primary disk is unavailable or not using volatile writes.");
    for (auto& scsi : machine->scsiDisks)
        if (scsi.IsOpen() && !scsi.volatileWrites) return fail("SCSI overlay unavailable.");
    auto snap = src.u8string();
    machine->snapshotDir.assign(snap.begin(), snap.end());
    machine->snapshotResult = 0;
    machine->snapshotCommand = 2;
    std::atomic<bool> running{true}, finished{false};
    auto launch = Clock::now();
    std::thread worker([&] { machine->ThreadMain(running); finished = true; });
    auto stop = [&] { running = false; worker.join(); };
    while (!machine->snapshotResult && !finished && Clock::now() - launch < std::chrono::minutes(3))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    auto ready = Clock::now();
    if (machine->snapshotResult != 1)
    {
        stop();
        timing << "restore_error=" << machine->snapshotError << std::endl;
        return fail(machine->snapshotError.empty() ? "No snapshot result." : machine->snapshotError.c_str());
    }
    record("thread_to_restore_ms", ms(launch, ready));
    record("main_to_restore_ms", ms(start, ready));
    std::vector<uint32_t> first(size_t(PcMaxFrameWidth) * PcMaxFrameHeight);
    int w = 0, h = 0, w2 = 0, h2 = 0;
    RenderPcScreen(*machine, first.data(), w, h, true);
    record("main_to_first_frame_ms", ms(start, Clock::now()));
    if (probe)
    {
        // Win+R or Escape only in the disposable guest. No command is typed.
        const uint8_t keys[]{ 0xE0, 0x5B, 0x13, 0x93, 0xE0, 0xDB };
        const uint8_t cancel[]{ 0x01, 0x81 };
        if (escape) machine->PressKeys(cancel, sizeof(cancel));
        else machine->PressKeys(keys, sizeof(keys));
        record("main_to_keys_ms", ms(start, Clock::now()));
    }
    std::vector<uint32_t> later(first.size());
    std::this_thread::sleep_until(ready + std::chrono::seconds(5));
    RenderPcScreen(*machine, later.data(), w2, h2, true);
    record("main_to_second_frame_ms", ms(start, Clock::now()));
    std::vector<uint32_t> test;
    int w3 = 0, h3 = 0;
    if (probe)
    {
        test.resize(first.size());
        std::this_thread::sleep_until(start + std::chrono::seconds(29));
        RenderPcScreen(*machine, test.data(), w3, h3, true);
        record("main_to_probe_ms", ms(start, Clock::now()));
    }
    stop();
    record("disk_volatile", machine->hdd[0].volatileWrites);
    record("disk_from_snapshot", fs::equivalent(fs::u8path(machine->hdd[0].path), disk));
    record("guest_instructions", double(machine->cpu.instructions));
    ULONG_PTR token = 0;
    Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) return fail("GDI+ failed.");
    bool ok = StoreFrame(out / L"first.png", first, w, h) && StoreFrame(out / L"after5s.png", later, w2, h2);
    if (probe) ok = ok && StoreFrame(out / L"probe.png", test, w3, h3);
    Gdiplus::GdiplusShutdown(token);
    return ok ? 0 : fail("PNG encoding failed.");
}
