#include "PcHyper.h"

#include "PcMachine.h"

#if !defined(_WIN32) || !defined(_M_X64)

// Android, другие системы и 32-битная Windows: Windows Hypervisor Platform только для x64
struct PcHyper::Impl {};

bool PcHyper::Available(std::string* why) { if (why) *why = "Windows x64 only"; return false; }
PcHyper::PcHyper(PcMachine&) {}
PcHyper::~PcHyper() = default;
bool PcHyper::Start(std::string& error) { error = "Windows x64 only"; return false; }
void PcHyper::LoadState() {}
void PcHyper::SaveState() {}
bool PcHyper::Run() { return false; }
void PcHyper::Kick() {}
bool PcHyper::ReadVirtual(uint64_t, void*, uint32_t) { return false; }

#else

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <WinHvPlatform.h>
#include <WinHvEmulation.h>

#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#pragma comment(lib, "winmm.lib")


namespace
{
    // функции WinHvPlatform.dll / WinHvEmulation.dll берутся при запуске: без компонента Windows программа
    // всё равно запускается (просто без аппаратного ускорения)
    struct Api
    {
        decltype(&WHvGetCapability) GetCapability = nullptr;
        decltype(&WHvCreatePartition) CreatePartition = nullptr;
        decltype(&WHvSetupPartition) SetupPartition = nullptr;
        decltype(&WHvDeletePartition) DeletePartition = nullptr;
        decltype(&WHvSetPartitionProperty) SetPartitionProperty = nullptr;
        decltype(&WHvMapGpaRange) MapGpaRange = nullptr;
        decltype(&WHvUnmapGpaRange) UnmapGpaRange = nullptr;
        decltype(&WHvCreateVirtualProcessor) CreateVirtualProcessor = nullptr;
        decltype(&WHvDeleteVirtualProcessor) DeleteVirtualProcessor = nullptr;
        decltype(&WHvRunVirtualProcessor) RunVirtualProcessor = nullptr;
        decltype(&WHvCancelRunVirtualProcessor) CancelRunVirtualProcessor = nullptr;
        decltype(&WHvGetVirtualProcessorRegisters) GetRegisters = nullptr;
        decltype(&WHvSetVirtualProcessorRegisters) SetRegisters = nullptr;
        decltype(&WHvTranslateGva) TranslateGva = nullptr;
        decltype(&WHvEmulatorCreateEmulator) EmulatorCreate = nullptr;
        decltype(&WHvEmulatorDestroyEmulator) EmulatorDestroy = nullptr;
        decltype(&WHvEmulatorTryIoEmulation) EmulatorTryIo = nullptr;
        decltype(&WHvEmulatorTryMmioEmulation) EmulatorTryMmio = nullptr;
        bool ok = false;
        std::string error;
    };

    const Api& Load()
    {
        static Api api;
        static std::once_flag once;

        std::call_once(once, []
            {
                HMODULE hv = LoadLibraryW(L"WinHvPlatform.dll");
                HMODULE emu = LoadLibraryW(L"WinHvEmulation.dll");

                if (!hv || !emu)
                {
                    api.error = "WinHvPlatform.dll not found";
                    return;
                }

                auto get = [&](HMODULE mod, auto& fn, const char* name)
                {
                    fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(mod, name));
                    return fn != nullptr;
                };

                bool ok = get(hv, api.GetCapability, "WHvGetCapability") && get(hv, api.CreatePartition, "WHvCreatePartition") &&
                    get(hv, api.SetupPartition, "WHvSetupPartition") && get(hv, api.DeletePartition, "WHvDeletePartition") &&
                    get(hv, api.SetPartitionProperty, "WHvSetPartitionProperty") && get(hv, api.MapGpaRange, "WHvMapGpaRange") &&
                    get(hv, api.UnmapGpaRange, "WHvUnmapGpaRange") && get(hv, api.CreateVirtualProcessor, "WHvCreateVirtualProcessor") &&
                    get(hv, api.DeleteVirtualProcessor, "WHvDeleteVirtualProcessor") && get(hv, api.RunVirtualProcessor, "WHvRunVirtualProcessor") &&
                    get(hv, api.CancelRunVirtualProcessor, "WHvCancelRunVirtualProcessor") &&
                    get(hv, api.GetRegisters, "WHvGetVirtualProcessorRegisters") && get(hv, api.SetRegisters, "WHvSetVirtualProcessorRegisters") &&
                    get(hv, api.TranslateGva, "WHvTranslateGva") &&
                    get(emu, api.EmulatorCreate, "WHvEmulatorCreateEmulator") && get(emu, api.EmulatorDestroy, "WHvEmulatorDestroyEmulator") &&
                    get(emu, api.EmulatorTryIo, "WHvEmulatorTryIoEmulation") && get(emu, api.EmulatorTryMmio, "WHvEmulatorTryMmioEmulation");

                if (!ok)
                {
                    api.error = "WinHvPlatform.dll: old version";
                    return;
                }

                api.ok = true;
            });

        return api;
    }

    // регистры, которые переносятся между PcCpu и виртуальным процессором
    const WHV_REGISTER_NAME StateNames[] =
    {
        WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx,
        WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi,
        WHvX64RegisterR8, WHvX64RegisterR9, WHvX64RegisterR10, WHvX64RegisterR11,
        WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15,
        WHvX64RegisterRip, WHvX64RegisterRflags,
        WHvX64RegisterEs, WHvX64RegisterCs, WHvX64RegisterSs, WHvX64RegisterDs, WHvX64RegisterFs, WHvX64RegisterGs,
        WHvX64RegisterLdtr, WHvX64RegisterTr, WHvX64RegisterIdtr, WHvX64RegisterGdtr,
        WHvX64RegisterCr0, WHvX64RegisterCr2, WHvX64RegisterCr3, WHvX64RegisterCr4, WHvX64RegisterEfer,
    };

    const int StateCount = (int)(sizeof(StateNames) / sizeof(StateNames[0]));

    // индексы в StateNames
    enum { IRip = 16, IRflags = 17, ISeg = 18, ILdtr = 24, ITr = 25, IIdtr = 26, IGdtr = 27, ICr0 = 28, ICr2 = 29, ICr3 = 30, ICr4 = 31, IEfer = 32 };

    WHV_X64_SEGMENT_REGISTER ToHv(const PcSegment& s, bool usable)
    {
        WHV_X64_SEGMENT_REGISTER r{};

        r.Base = s.base;
        r.Limit = s.limit;
        r.Selector = s.sel;

        if (!usable)
        {
            r.Attributes = 0;       // Present = 0: «непригодный» сегмент (нулевой селектор)
            return r;
        }

        r.Attributes = s.access;

        // VT-x: у пригодного сегмента кода/данных бит «доступен» обязан быть 1
        if (r.NonSystemSegment)
        {
            r.SegmentType |= 1;
        }

        r.Default = s.big ? 1 : 0;
        r.Long = s.code64 ? 1 : 0;
        r.Granularity = s.limit > 0xFFFFF ? 1 : 0;
        return r;
    }

    void FromHv(PcSegment& s, const WHV_X64_SEGMENT_REGISTER& r)
    {
        s.sel = r.Selector;
        s.base = (uint32_t)r.Base;
        s.limit = r.Limit;
        s.access = (uint8_t)(r.Attributes & 0xFF);
        s.big = r.Default != 0;
        s.code64 = r.Long != 0;
        s.valid = r.Present != 0;
    }
}


struct PcHyper::Impl
{
    PcMachine& m;
    const Api& api;

    WHV_PARTITION_HANDLE part = nullptr;
    WHV_EMULATOR_HANDLE emu = nullptr;
    bool vpCreated = false;
    bool emuCpuid = false;      // CPUID отвечает эмулятор (DIMOBOX_HV_EMUCPUID=1 или список листов hex через запятую)
    std::vector<uint32_t> emuLeaves;
    uint32_t hostMix[4] = {};   // отладка: биты EAX/EBX/ECX/EDX эмулируемых листов, взятые у хоста (DIMOBOX_HV_MIX=a,b,c,d hex)

    bool halted = false;
    uint32_t mappedLfb = 0;
    size_t mappedLfbSize = 0;

    // окно A0000..AFFFF: банк VESA или ОЗУ (режим 13h, текст) — напрямую; 16-цветные режимы — через выходы
    uint8_t* window = nullptr;

    // раз в 1 мс выход из гостя: устройства, таймеры, прерывания
    std::thread kicker;
    std::atomic<bool> alive{ false };
    std::atomic<bool> inRun{ false };              // отменять вызов только когда он действительно идёт
    std::atomic<uint64_t> runStartMs{ 0 };         // (слепая отмена между записью события и входом съедала его)

    explicit Impl(PcMachine& machine) : m(machine), api(Load()) {}

    ~Impl()
    {
        alive = false;

        if (kicker.joinable())
        {
            kicker.join();
            timeEndPeriod(1);
        }

        if (emu)
        {
            api.EmulatorDestroy(emu);
        }

        if (vpCreated)
        {
            api.DeleteVirtualProcessor(part, 0);
        }

        if (part)
        {
            api.DeletePartition(part);
        }
    }

    HRESULT Get(const WHV_REGISTER_NAME* names, UINT32 count, WHV_REGISTER_VALUE* values)
    {
        return api.GetRegisters(part, 0, names, count, values);
    }

    HRESULT Set(const WHV_REGISTER_NAME* names, UINT32 count, const WHV_REGISTER_VALUE* values)
    {
        return api.SetRegisters(part, 0, names, count, values);
    }

    bool Map(void* host, uint64_t gpa, uint64_t size, WHV_MAP_GPA_RANGE_FLAGS flags)
    {
        return size == 0 || SUCCEEDED(api.MapGpaRange(part, host, gpa, size, flags));
    }

    // ---- обратные вызовы эмулятора инструкций (строковые IN/OUT, обращения к устройствам в памяти) ----

    static HRESULT CALLBACK IoCallback(VOID* ctx, WHV_EMULATOR_IO_ACCESS_INFO* io)
    {
        Impl* self = (Impl*)ctx;

        if (io->Direction)
        {
            self->m.IoWrite(io->Port, io->Data, io->AccessSize);
        }
        else
        {
            io->Data = self->m.IoRead(io->Port, io->AccessSize);
        }

        return S_OK;
    }

    static HRESULT CALLBACK MemoryCallback(VOID* ctx, WHV_EMULATOR_MEMORY_ACCESS_INFO* mem)
    {
        Impl* self = (Impl*)ctx;
        PcCpu& c = self->m.cpu;
        uint64_t a = mem->GpaAddress;

        if (mem->Direction)
        {
            uint64_t v = 0;
            std::memcpy(&v, mem->Data, 8);

            switch (mem->AccessSize)
            {
            case 1: c.PhysWrite8(a, (uint8_t)v); break;
            case 2: c.PhysWrite16(a, (uint16_t)v); break;
            case 4: c.PhysWrite32(a, (uint32_t)v); break;
            default:
                for (int i = 0; i < mem->AccessSize; i += 4)
                {
                    c.PhysWrite32(a + i, (uint32_t)(v >> (8 * i)));
                }
                break;
            }
        }
        else
        {
            uint64_t v = 0;

            switch (mem->AccessSize)
            {
            case 1: v = c.PhysRead8(a); break;
            case 2: v = c.PhysRead16(a); break;
            case 4: v = c.PhysRead32(a); break;
            default:
                for (int i = 0; i < mem->AccessSize; i += 4)
                {
                    v |= (uint64_t)c.PhysRead32(a + i) << (8 * i);
                }
                break;
            }

            std::memcpy(mem->Data, &v, 8);
        }

        return S_OK;
    }

    static HRESULT CALLBACK GetCallback(VOID* ctx, const WHV_REGISTER_NAME* names, UINT32 count, WHV_REGISTER_VALUE* values)
    {
        return ((Impl*)ctx)->Get(names, count, values);
    }

    static HRESULT CALLBACK SetCallback(VOID* ctx, const WHV_REGISTER_NAME* names, UINT32 count, const WHV_REGISTER_VALUE* values)
    {
        return ((Impl*)ctx)->Set(names, count, values);
    }

    static HRESULT CALLBACK TranslateCallback(VOID* ctx, WHV_GUEST_VIRTUAL_ADDRESS gva, WHV_TRANSLATE_GVA_FLAGS flags,
        WHV_TRANSLATE_GVA_RESULT_CODE* result, WHV_GUEST_PHYSICAL_ADDRESS* gpa)
    {
        Impl* self = (Impl*)ctx;
        WHV_TRANSLATE_GVA_RESULT r{};

        HRESULT hr = self->api.TranslateGva(self->part, 0, gva, flags, &r, gpa);

        *result = r.ResultCode;
        return hr;
    }
};


bool PcHyper::Available(std::string* why)
{
    const Api& api = Load();

    if (!api.ok)
    {
        if (why) *why = api.error;
        return false;
    }

    WHV_CAPABILITY cap{};
    UINT32 size = 0;

    if (FAILED(api.GetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof(cap), &size)) || !cap.HypervisorPresent)
    {
        if (why) *why = "Windows Hypervisor Platform is off";
        return false;
    }

    return true;
}


PcHyper::PcHyper(PcMachine& machine) : d(std::make_unique<Impl>(machine)) {}


PcHyper::~PcHyper() = default;


bool PcHyper::Start(std::string& error)
{
    if (!Available(&error))
    {
        return false;
    }

    const Api& api = d->api;
    PcMachine& m = d->m;

    if (FAILED(api.CreatePartition(&d->part)))
    {
        error = "WHvCreatePartition";
        return false;
    }

    WHV_PARTITION_PROPERTY prop{};

    prop.ProcessorCount = 1;
    api.SetPartitionProperty(d->part, WHvPartitionPropertyCodeProcessorCount, &prop, sizeof(prop));

    // выходы на CPUID (спрятать гипервизор и x2APIC), MSR (APIC), исключения (#UD — вызовы BIOS)
    prop = {};
    prop.ExtendedVmExits.X64CpuidExit = 1;
    prop.ExtendedVmExits.X64MsrExit = 1;
    prop.ExtendedVmExits.ExceptionExit = 1;

    if (FAILED(api.SetPartitionProperty(d->part, WHvPartitionPropertyCodeExtendedVmExits, &prop, sizeof(prop))))
    {
        error = "ExtendedVmExits";
        return false;
    }

    // CPUID с выходом: 1, 7, 0Dh, 80000001h (XSAVE/AVX прячутся — их состояние не переносится в снимок и на JIT);
    // DIMOBOX_HV_EMUCPUID=1 — все листы отвечает эмулятор (тот же процессор, что и у JIT; отладка)
    UINT32 leaves[] = { 0, 1, 2, 4, 7, 0xB, 0xD, 0x15, 0x16, 0x80000000, 0x80000001, 0x80000002, 0x80000003, 0x80000004, 0x80000008 };
    char* emuCpuid = nullptr;
    size_t emuCpuidLength = 0;
    _dupenv_s(&emuCpuid, &emuCpuidLength, "DIMOBOX_HV_EMUCPUID");
    d->emuCpuid = emuCpuid && emuCpuid[0] == '1' && emuCpuid[1] == 0;

    for (const char* p = emuCpuid && !d->emuCpuid ? emuCpuid : ""; *p; )
    {
        char* end = nullptr;
        d->emuLeaves.push_back((uint32_t)std::strtoul(p, &end, 16));
        p = *end ? end + 1 : end;
    }

    free(emuCpuid);

    char* mix = nullptr;
    size_t mixLength = 0;
    _dupenv_s(&mix, &mixLength, "DIMOBOX_HV_MIX");

    if (mix)
    {
        const char* p = mix;

        for (int i = 0; i < 4 && *p; i++)
        {
            char* end = nullptr;
            d->hostMix[i] = (uint32_t)std::strtoul(p, &end, 16);
            p = *end ? end + 1 : end;
        }

        free(mix);
    }
    api.SetPartitionProperty(d->part, WHvPartitionPropertyCodeCpuidExitList, leaves, sizeof(leaves));

    prop = {};
    // #UD — вызовы BIOS (0F FF), #GP — служебный порт 5658h из кольца 3 (гостевые дополнения)
    prop.ExceptionExitBitmap = (1ull << WHvX64ExceptionTypeInvalidOpcodeFault) | (1ull << WHvX64ExceptionTypeGeneralProtectionFault);
    api.SetPartitionProperty(d->part, WHvPartitionPropertyCodeExceptionExitBitmap, &prop, sizeof(prop));
    excBitmap = prop.ExceptionExitBitmap;

    if (FAILED(api.SetupPartition(d->part)))
    {
        error = "WHvSetupPartition";
        return false;
    }

    // память гостя целиком закреплена (без «подкачки по первому обращению» эмулятора)
    size_t total = (size_t)m.TotalRam();

    if (!VirtualAlloc(m.ram, total, MEM_COMMIT, PAGE_READWRITE))
    {
        error = "VirtualAlloc";
        return false;
    }

    auto rwx = (WHV_MAP_GPA_RANGE_FLAGS)(WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute);
    auto rx = (WHV_MAP_GPA_RANGE_FLAGS)(WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagExecute);

    // 0..A0000 — ОЗУ; A0000..B0000 — окно VGA (плоскости, банки VESA) через выходы; B0000..C0000 — текст и 13h;
    // C0000..100000 — ПЗУ (запись — через выходы); выше 1 МБ — ОЗУ; выше 4 ГБ — остаток ОЗУ
    bool ok = d->Map(m.ram, 0, 0xA0000, rwx) &&
        d->Map(m.ram + 0xB0000, 0xB0000, 0x10000, rwx) &&
        d->Map(m.ram + 0xC0000, 0xC0000, 0x40000, rx) &&
        d->Map(m.ram + 0x100000, 0x100000, m.ramSize - 0x100000, rwx) &&
        d->Map(m.ram + m.ramSize, 0x100000000ull, m.highSize, rwx);

    if (!ok)
    {
        error = "WHvMapGpaRange";
        return false;
    }

    if (FAILED(api.CreateVirtualProcessor(d->part, 0, 0)))
    {
        error = "WHvCreateVirtualProcessor";
        return false;
    }

    d->vpCreated = true;

    WHV_EMULATOR_CALLBACKS callbacks{};

    callbacks.Size = sizeof(callbacks);
    callbacks.WHvEmulatorIoPortCallback = Impl::IoCallback;
    callbacks.WHvEmulatorMemoryCallback = Impl::MemoryCallback;
    callbacks.WHvEmulatorGetVirtualProcessorRegisters = Impl::GetCallback;
    callbacks.WHvEmulatorSetVirtualProcessorRegisters = Impl::SetCallback;
    callbacks.WHvEmulatorTranslateGvaPage = Impl::TranslateCallback;

    if (FAILED(api.EmulatorCreate(&callbacks, &d->emu)))
    {
        error = "WHvEmulatorCreateEmulator";
        return false;
    }

    timeBeginPeriod(1);
    d->alive = true;

    Impl* impl = d.get();

    static const uint64_t kickAfterTicks = (uint64_t)std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::microseconds(900)).count();

    d->kicker = std::thread([impl]
        {
            while (impl->alive)
            {
                Sleep(1);

                // «пнуть» гипервизор, только если вызов RunVirtualProcessor сейчас идёт и затянулся;
                // отмена на пустом месте сбрасывала ожидающее прерывание/исключение гостя
                // часы точные: GetTickCount64 меняется раз в ~16 мс, и гость получал таймер 64 раза в секунду
                // (Linux с HZ=300 и выше: паника «IO-APIC + timer doesn't work», остальным — рваные прерывания)
                if (impl->inRun && (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count() - impl->runStartMs.load() >= kickAfterTicks)
                {
                    impl->api.CancelRunVirtualProcessor(impl->part, 0, 0);
                }
            }
        });

    LoadState();
    return true;
}


void PcHyper::LoadState()
{
    PcCpu& c = d->m.cpu;
    WHV_REGISTER_VALUE v[StateCount] = {};

    for (int i = 0; i < 16; i++)
    {
        v[i].Reg64 = c.g[i];
    }

    v[IRip].Reg64 = c.Rip();
    v[IRflags].Reg64 = c.eflags | 2;

    bool pm = (c.cr0 & PcCpu::Cr0PE) != 0;

    for (int s = 0; s < 6; s++)
    {
        v[ISeg + s].Segment = ToHv(c.seg[s], !pm || c.seg[s].valid || s == PcCpu::CS);
    }

    v[ISeg + PcCpu::FS].Segment.Base = c.fsBase ? c.fsBase : c.seg[PcCpu::FS].base;
    v[ISeg + PcCpu::GS].Segment.Base = c.gsBase ? c.gsBase : c.seg[PcCpu::GS].base;

    // реальный режим: проверки VT-x требуют сегменты с правильными типами
    if (!pm)
    {
        for (int s = 0; s < 6; s++)
        {
            WHV_X64_SEGMENT_REGISTER& sg = v[ISeg + s].Segment;
            sg.Attributes = s == PcCpu::CS ? 0x9B : 0x93;
            // «нереальный» режим (предел 4 ГБ после возврата из PM): предел и бит G должны быть согласованы
            sg.Granularity = sg.Limit > 0xFFFFF ? 1 : 0;
            if (sg.Granularity) sg.Limit |= 0xFFF;
        }
    }

    // LDTR и TR: у PcCpu до загрузки ОС там «пусто» — нужны допустимые системные типы
    v[ILdtr].Segment = ToHv(c.ldtr, true);
    v[ILdtr].Segment.Base |= (uint64_t)c.ldtBaseHigh << 32;

    if (c.ldtr.sel == 0)
    {
        // пустой LDTR: допустимый для VT-x (предел без бита G — не больше FFFFFh)
        v[ILdtr].Segment.Limit = 0xFFFF;
        v[ILdtr].Segment.Attributes = 0x82;
    }

    v[ITr].Segment = ToHv(c.tr, true);
    v[ITr].Segment.Base |= (uint64_t)c.trBaseHigh << 32;

    if ((v[ITr].Segment.SegmentType != 3 && v[ITr].Segment.SegmentType != 11) || v[ITr].Segment.NonSystemSegment)
    {
        v[ITr].Segment.Attributes = 0x8B;
    }

    // предел и бит G должны быть согласованы
    for (int i : { (int)ILdtr, (int)ITr })
    {
        WHV_X64_SEGMENT_REGISTER& sg = v[i].Segment;
        sg.Granularity = sg.Limit > 0xFFFFF ? 1 : 0;
        if (sg.Granularity) sg.Limit |= 0xFFF;
    }

    v[IIdtr].Table.Base = c.idtBase | ((uint64_t)c.idtBaseHigh << 32);
    v[IIdtr].Table.Limit = (UINT16)c.idtLimit;
    v[IGdtr].Table.Base = c.gdtBase | ((uint64_t)c.gdtBaseHigh << 32);
    v[IGdtr].Table.Limit = (UINT16)c.gdtLimit;

    v[ICr0].Reg64 = c.cr0 | PcCpu::Cr0ET;
    v[ICr2].Reg64 = c.cr2 | ((uint64_t)c.cr2High << 32);
    v[ICr3].Reg64 = c.cr3 | ((uint64_t)c.cr3High << 32);
    v[ICr4].Reg64 = c.cr4;
    v[IEfer].Reg64 = c.efer;

    if (FAILED(d->Set(StateNames, StateCount, v)))
    {
        failed = true;
        failure = "set registers";
    }

    // «тень» прерывания после STI (STI; ловушка BIOS) закончилась вместе с вызовом BIOS — иначе прерывание
    // в ожидании BIOS (клавиша, диск) никогда не будет доставлено
    WHV_REGISTER_VALUE shadow{};
    const WHV_REGISTER_NAME shadowName = WHvRegisterInterruptState;
    d->Set(&shadowName, 1, &shadow);

    // 64-битный режим: IRQL (CR8) = TPR эмулируемого APIC
    if (c.efer & 0x400)
    {
        WHV_REGISTER_VALUE cr8{};
        const WHV_REGISTER_NAME cr8Name = WHvX64RegisterCr8;
        cr8.Reg64 = (d->m.lapic.Read(0x80) >> 4) & 15;
        d->Set(&cr8Name, 1, &cr8);
    }

    d->halted = c.halted;
}


void PcHyper::SaveState()
{
    PcCpu& c = d->m.cpu;
    WHV_REGISTER_VALUE v[StateCount] = {};

    if (FAILED(d->Get(StateNames, StateCount, v)))
    {
        return;
    }

    for (int i = 0; i < 16; i++)
    {
        c.g[i] = v[i].Reg64;
    }

    c.SetRip(v[IRip].Reg64);
    c.eflags = (uint32_t)v[IRflags].Reg64;

    for (int s = 0; s < 6; s++)
    {
        FromHv(c.seg[s], v[ISeg + s].Segment);
        PcCpu::ComputeRights(c.seg[s]);
    }

    c.fsBase = v[ISeg + PcCpu::FS].Segment.Base;
    c.gsBase = v[ISeg + PcCpu::GS].Segment.Base;

    FromHv(c.ldtr, v[ILdtr].Segment);
    c.ldtBaseHigh = (uint32_t)(v[ILdtr].Segment.Base >> 32);
    FromHv(c.tr, v[ITr].Segment);
    c.trBaseHigh = (uint32_t)(v[ITr].Segment.Base >> 32);

    c.idtBase = (uint32_t)v[IIdtr].Table.Base;
    c.idtBaseHigh = (uint32_t)(v[IIdtr].Table.Base >> 32);
    c.idtLimit = v[IIdtr].Table.Limit;
    c.gdtBase = (uint32_t)v[IGdtr].Table.Base;
    c.gdtBaseHigh = (uint32_t)(v[IGdtr].Table.Base >> 32);
    c.gdtLimit = v[IGdtr].Table.Limit;

    c.cr0 = (uint32_t)v[ICr0].Reg64;
    c.cr2 = (uint32_t)v[ICr2].Reg64;
    c.cr2High = (uint32_t)(v[ICr2].Reg64 >> 32);
    c.cr3 = (uint32_t)v[ICr3].Reg64;
    c.cr3High = (uint32_t)(v[ICr3].Reg64 >> 32);
    c.cr4 = (uint32_t)v[ICr4].Reg64;
    c.efer = v[IEfer].Reg64;

    if (c.efer & 0x400)
    {
        WHV_REGISTER_VALUE cr8{};
        const WHV_REGISTER_NAME cr8Name = WHvX64RegisterCr8;

        if (SUCCEEDED(d->Get(&cr8Name, 1, &cr8)))
        {
            d->m.lapic.Write(0x80, (uint32_t)((cr8.Reg64 & 15) << 4));
        }
    }

    c.cpl = (c.cr0 & PcCpu::Cr0PE) ? ((c.eflags & 0x20000) ? 3 : (c.seg[PcCpu::CS].access >> 5) & 3) : 0;
    c.halted = d->halted;
    c.FlushTlb();
}


void PcHyper::Kick()
{
    Impl& h = *d;

    if (h.inRun)
    {
        h.api.CancelRunVirtualProcessor(h.part, 0, 0);
    }
}


bool PcHyper::ReadVirtual(uint64_t gva, void* out, uint32_t bytes)
{
    auto& h = *d;
    const Api& api = h.api;
    uint8_t* to = static_cast<uint8_t*>(out);

    for (uint32_t i = 0; i < bytes;)
    {
        WHV_TRANSLATE_GVA_RESULT r{};
        WHV_GUEST_PHYSICAL_ADDRESS gpa = 0;

        if (FAILED(api.TranslateGva(h.part, 0, gva + i, WHvTranslateGvaFlagValidateRead, &r, &gpa)) || r.ResultCode != WHvTranslateGvaResultSuccess)
        {
            return false;
        }

        uint32_t n = std::min(bytes - i, 4096u - (uint32_t)((gva + i) & 0xFFF));
        h.m.MemRead((uint32_t)gpa, to + i, n);
        i += n;
    }

    return true;
}


bool PcHyper::Run()
{
    Impl& h = *d;
    PcMachine& m = h.m;
    const Api& api = h.api;

    if (failed)
    {
        return false;
    }

    // ОС перенесла буфер кадра (BAR0 видеокарты) — отобразить заново
    if (m.lfb != h.mappedLfb || m.vram.size() != h.mappedLfbSize)
    {
        if (h.mappedLfb)
        {
            api.UnmapGpaRange(h.part, h.mappedLfb, h.mappedLfbSize);
        }

        h.mappedLfb = 0;

        if (m.lfb >= m.ramSize && SUCCEEDED(api.MapGpaRange(h.part, m.vram.data(), m.lfb, m.vram.size(),
            (WHV_MAP_GPA_RANGE_FLAGS)(WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite))))
        {
            h.mappedLfb = m.lfb;
            h.mappedLfbSize = m.vram.size();
        }
    }

    // окно A0000: что сейчас в нём должно быть видно
    {
        uint8_t* want = nullptr;

        if (m.VbeWindow())
        {
            size_t off = (size_t)m.vga.vbe.bank * 65536;
            want = off + 65536 <= m.vram.size() ? m.vram.data() + off : nullptr;
        }
        else if (!m.vga.Planar() && !m.vga.FontAccess())
        {
            want = m.ram + 0xA0000;
        }

        if (want != h.window)
        {
            if (h.window)
            {
                api.UnmapGpaRange(h.part, 0xA0000, 0x10000);
            }

            h.window = nullptr;

            if (want && SUCCEEDED(api.MapGpaRange(h.part, want, 0xA0000, 0x10000,
                (WHV_MAP_GPA_RANGE_FLAGS)(WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute))))
            {
                h.window = want;
            }
        }
    }

    auto start = std::chrono::steady_clock::now();

    for (;;)
    {
        // забор от потока команд 3D — сразу, а не на такте устройств (под VT-x это ~16 мс)
        if (m.vmsvga.enabled)
        {
            m.vmsvga.ServiceIrq();
        }

        // прерывание от устройств: доставить, если гость готов; иначе попросить выход, когда будет готов
        if (m.IrqPending() || m.lapic.Requested())
        {
            const WHV_REGISTER_NAME names[] = { WHvX64RegisterRflags, WHvRegisterInterruptState, WHvRegisterPendingInterruption,
                WHvX64RegisterEfer, WHvX64RegisterCr8 };
            WHV_REGISTER_VALUE v[5] = {};

            if (SUCCEEDED(h.Get(names, 5, v)))
            {
                // 64-битный режим: IRQL Windows — это CR8 (= TPR APIC). Гость пишет его без выхода, поэтому TPR
                // эмулируемого APIC берётся отсюда; иначе прерывание приходит на «закрытом» IRQL (взаимоблокировки)
                if (v[3].Reg64 & 0x400)
                {
                    m.lapic.Write(0x80, (uint32_t)((v[4].Reg64 & 15) << 4));
                }

                bool open = m.IrqPending();
                lastCr8 = v[4].Reg64;
                trail[trailAt++ & 31] = (lastExitReason << 16) | ((uint32_t)(v[4].Reg64 & 15) << 8) | ((uint32_t)m.lapic.RequestedClass() << 4) | ((v[0].Reg64 & 0x200) ? 1 : 0) | (open ? 2 : 0);
                if (!(v[0].Reg64 & 0x200)) irqBlocked[0]++;
                if (v[1].InterruptState.InterruptShadow) irqBlocked[1]++;
                if (v[2].PendingInterruption.InterruptionPending) irqBlocked[2]++;
                if (!open) irqBlocked[3]++;
                bool ready = (v[0].Reg64 & 0x200) && !v[1].InterruptState.InterruptShadow && !v[2].PendingInterruption.InterruptionPending && open;

                if (pcTrace && v[2].PendingInterruption.InterruptionPending)
                {
                    static uint64_t pendLog = 0;

                    if (++pendLog <= 8 || pendLog % 10000 == 0)
                    {
                        std::fprintf(pcTrace, "hv pending: %llu type %u vector %u if %d shadow %d open %d\n", (unsigned long long)pendLog,
                            (unsigned)v[2].PendingInterruption.InterruptionType, (unsigned)v[2].PendingInterruption.InterruptionVector,
                            (v[0].Reg64 & 0x200) ? 1 : 0, (int)v[1].InterruptState.InterruptShadow, (int)open);
                        std::fflush(pcTrace);
                    }
                }

                if (ready)
                {
                    int vector = m.AcknowledgeIrq();

                    injected[vector & 0xFF]++;

                    WHV_REGISTER_VALUE p{};
                    p.PendingInterruption.InterruptionPending = 1;
                    p.PendingInterruption.InterruptionType = WHvX64PendingInterrupt;
                    p.PendingInterruption.InterruptionVector = (UINT16)vector;

                    const WHV_REGISTER_NAME name = WHvRegisterPendingInterruption;
                    h.Set(&name, 1, &p);
                    h.halted = false;
                }
                else if (open && !v[2].PendingInterruption.InterruptionPending)
                {
                    // окно прерывания имеет смысл просить, только когда не висит наше событие:
                    // иначе при IF=1 выход InterruptWindow срабатывает ДО входа в гостя, висящее
                    // исключение никогда не доставляется, а прерывание устройства ждёт его — взаимоблокировка
                    WHV_REGISTER_VALUE n{};
                    n.DeliverabilityNotifications.InterruptNotification = 1;

                    const WHV_REGISTER_NAME name = WHvX64RegisterDeliverabilityNotifications;
                    h.Set(&name, 1, &n);
                }
                else if ((v[3].Reg64 & 0x400) && m.lapic.Requested() && m.lapic.RequestedClass() > 0)
                {
                    // закрыто CR8 (IRQL): гость опускает его без выхода, и запрос ждал бы следующего таймера
                    // (диск под Windows x64 — миллисекунды на каждую операцию). Попросить выход, когда CR8 станет ниже
                    WHV_REGISTER_VALUE n{};
                    n.DeliverabilityNotifications.InterruptPriority = (UINT64)m.lapic.RequestedClass();
                    prioArmed++;

                    // IF = 0 (конец обработчика: mov cr8 и iret): снижение CR8 при запрещённых прерываниях выхода не даёт, а после
                    // iret CR8 уже не меняется — запрос висел бы до следующего таймера. Выход и при IF = 1, тогда проверим заново
                    if (!(v[0].Reg64 & 0x200))
                    {
                        n.DeliverabilityNotifications.InterruptNotification = 1;
                    }

                    const WHV_REGISTER_NAME name = WHvX64RegisterDeliverabilityNotifications;
                    h.Set(&name, 1, &n);
                }
            }
        }

        if (h.halted)
        {
            return false;
        }

        WHV_RUN_VP_EXIT_CONTEXT exit{};

        lastExitReason = 0;
        h.runStartMs = (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count();
        h.inRun = true;
        HRESULT hrRun = api.RunVirtualProcessor(h.part, 0, &exit, sizeof(exit));
        h.inRun = false;

        if (FAILED(hrRun))
        {
            failed = true;
            failure = "WHvRunVirtualProcessor";
            return false;
        }

        exits++;

        const WHV_VP_EXIT_CONTEXT& vp = exit.VpContext;

        // выходы по исключениям нужны только для ловушек BIOS (0F FF в реальном/V86-режиме) и служебного
        // порта из кольца 3; в 64-битном ядре гостя их быть не должно — пусть #UD/#GP обрабатывает сам
        // процессор и IDT гостя (например, защищённые драйверы исполняют тысячи UD2 подряд, и каждый
        // выход в гипервизор со вбросом назад рискует рассинхронизировать доставку)
        {
            bool lma = vp.ExecutionState.EferLma != 0;
            uint64_t want = !lma ? (1ull << WHvX64ExceptionTypeInvalidOpcodeFault) | (1ull << WHvX64ExceptionTypeGeneralProtectionFault)
                : (1ull << WHvX64ExceptionTypeGeneralProtectionFault);      // всегда: выход в кольцо 3 идёт без выхода к нам, а порт спрашивают оттуда

            if (want != excBitmap)
            {
                WHV_PARTITION_PROPERTY xp{};
                xp.ExceptionExitBitmap = want;

                if (SUCCEEDED(api.SetPartitionProperty(h.part, WHvPartitionPropertyCodeExceptionExitBitmap, &xp, sizeof(xp))))
                {
                    excBitmap = want;
                }
            }
        }

        // служебный порт Dimobox (см. PcCpu::Backdoor): регистры гостя -> PcCpu -> обратно, RIP за IN
        auto backdoor = [&](uint64_t next) -> bool
        {
            const WHV_REGISTER_NAME names[] = { WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx, WHvX64RegisterRip };
            WHV_REGISTER_VALUE v[5] = {};

            if (FAILED(h.Get(names, 4, v)) || (uint16_t)v[2].Reg64 != 0x5658)
            {
                return false;
            }

            PcCpu& c = m.cpu;
            uint64_t save[4] = { c.g[0], c.g[1], c.g[2], c.g[3] };

            for (int i = 0; i < 4; i++)
            {
                c.g[i] = v[i].Reg64;
            }

            bool ok = c.Backdoor(0x5658, 4);

            if (ok)
            {
                for (int i = 0; i < 4; i++)
                {
                    v[i].Reg64 = c.g[i];
                }

                v[4].Reg64 = next;
                h.Set(names, 5, v);
            }

            for (int i = 0; i < 4; i++)
            {
                c.g[i] = save[i];
            }

            return ok;
        };

        lastExitReason = (uint32_t)exit.ExitReason;

        if (exit.ExitReason == WHvRunVpExitReasonCanceled && pcTrace)
        {
            ripSamples[exit.VpContext.Rip >> 8]++;
        }

        switch (exit.ExitReason)
        {
        case WHvRunVpExitReasonX64IoPortAccess:
        {
            const WHV_X64_IO_PORT_ACCESS_CONTEXT& io = exit.IoPortAccess;

            ports[io.PortNumber]++;

            // смена банка VESA или режима VGA меняет то, что видно в окне A0000: выйти, чтобы перестроить отображение
            bool video = (io.PortNumber >= 0x1CE && io.PortNumber <= 0x1CF) || (io.PortNumber >= 0x3C4 && io.PortNumber <= 0x3CF);

            if (!io.AccessInfo.StringOp && io.PortNumber == 0x5658 && !io.AccessInfo.IsWrite && io.AccessInfo.AccessSize == 4 &&
                backdoor(vp.Rip + vp.InstructionLength))
            {
            }
            else if (!io.AccessInfo.StringOp)
            {
                // обычный IN/OUT — без эмулятора инструкций
                int size = io.AccessInfo.AccessSize;
                uint64_t mask = size == 1 ? 0xFF : size == 2 ? 0xFFFF : 0xFFFFFFFF;
                uint64_t rax = io.Rax;

                if (io.AccessInfo.IsWrite)
                {
                    m.IoWrite(io.PortNumber, (uint32_t)(rax & mask), size);
                }
                else
                {
                    uint32_t value = m.IoRead(io.PortNumber, size);
                    rax = size == 4 ? value : ((rax & ~mask) | (value & mask));
                }

                const WHV_REGISTER_NAME names[] = { WHvX64RegisterRax, WHvX64RegisterRip };
                WHV_REGISTER_VALUE v[2] = {};
                v[0].Reg64 = rax;
                v[1].Reg64 = vp.Rip + vp.InstructionLength;
                h.Set(names, 2, v);

                if (video && io.AccessInfo.IsWrite)
                {
                    return true;
                }
            }
            else
            {
                WHV_EMULATOR_STATUS status{};

                if (FAILED(api.EmulatorTryIo(h.emu, &h, &vp, &io, &status)) || !status.EmulationSuccessful)
                {
                    failed = true;
                    failure = "string I/O";
                    return false;
                }

                // OUTS/REP OUTS меняют VGA так же, как OUT: следующая запись в A0000
                // уже должна попасть в выбранную плоскость, а не в старое отображение ОЗУ.
                if (video && io.AccessInfo.IsWrite)
                {
                    return true;
                }
            }
            break;
        }

        case WHvRunVpExitReasonMemoryAccess:
        {
            mmioExits++;
            lastMmio = exit.MemoryAccess.Gpa;

            WHV_EMULATOR_STATUS status{};

            // TPR APIC в 64-битном режиме — тот же регистр, что CR8 (HAL Windows 7 пишет то в CR8, то в FEE00080h)
            const WHV_REGISTER_NAME cr8Name = WHvX64RegisterCr8;
            bool tprAccess = vp.ExecutionState.EferLma && (exit.MemoryAccess.Gpa & ~0xFFFull) == m.lapic.Base() &&
                (exit.MemoryAccess.Gpa & 0xFF0) == 0x80;

            if (tprAccess)
            {
                WHV_REGISTER_VALUE cr8{};

                if (SUCCEEDED(h.Get(&cr8Name, 1, &cr8)))
                {
                    m.lapic.Write(0x80, (uint32_t)((cr8.Reg64 & 15) << 4));
                }
            }

            if (FAILED(api.EmulatorTryMmio(h.emu, &h, &vp, &exit.MemoryAccess, &status)) || !status.EmulationSuccessful)
            {
                failed = true;
                failure = "MMIO at " + std::to_string(exit.MemoryAccess.Gpa);
                return false;
            }

            if (tprAccess)
            {
                WHV_REGISTER_VALUE cr8{};
                cr8.Reg64 = (m.lapic.Read(0x80) >> 4) & 15;
                h.Set(&cr8Name, 1, &cr8);
            }
            break;
        }

        case WHvRunVpExitReasonX64Halt:
            h.halted = true;

            // HLT, а запрос уже есть: доставить сразу. Иначе пауза до следующего такта устройств, за неё снова приходит RTC (вектор
            // D2, 1024 Гц) и всегда оказывается старше ждущих D1 и клавиатуры — Win7 x64 «висла» через минуты после входа
            if (m.lapic.Requested() || m.IrqPending())
            {
                break;
            }

            return false;

        case WHvRunVpExitReasonX64InterruptWindow:
        {
            windowExits++;
            WHV_REGISTER_VALUE n{};
            const WHV_REGISTER_NAME name = WHvX64RegisterDeliverabilityNotifications;
            h.Set(&name, 1, &n);
            break;
        }

        case WHvRunVpExitReasonX64Cpuid:
        {
            const WHV_X64_CPUID_ACCESS_CONTEXT& q = exit.CpuidAccess;
            uint32_t leaf = (uint32_t)q.Rax;
            uint64_t a = q.DefaultResultRax, b = q.DefaultResultRbx, cc = q.DefaultResultRcx, dd = q.DefaultResultRdx;

            if (d->emuCpuid || std::find(d->emuLeaves.begin(), d->emuLeaves.end(), leaf) != d->emuLeaves.end())
            {
                PcCpu& c = m.cpu;
                uint64_t saved[4] = { c.g[0], c.g[1], c.g[2], c.g[3] };

                c.g[0] = leaf;
                c.g[1] = (uint32_t)q.Rcx;
                c.Cpuid();
                a = (uint32_t)c.g[0];
                cc = (uint32_t)c.g[1];
                dd = (uint32_t)c.g[2];
                b = (uint32_t)c.g[3];
                std::memcpy(c.g, saved, sizeof(saved));

                a = (a & ~(uint64_t)d->hostMix[0]) | (q.DefaultResultRax & d->hostMix[0]);
                b = (b & ~(uint64_t)d->hostMix[1]) | (q.DefaultResultRbx & d->hostMix[1]);
                cc = (cc & ~(uint64_t)d->hostMix[2]) | (q.DefaultResultRcx & d->hostMix[2]);
                dd = (dd & ~(uint64_t)d->hostMix[3]) | (q.DefaultResultRdx & d->hostMix[3]);
            }
            else if (leaf == 1)
            {
                // XSAVE, OSXSAVE, AVX, FMA, F16C — нет
                cc &= ~((1ull << 26) | (1ull << 27) | (1ull << 28) | (1ull << 12) | (1ull << 29));

                // без VMX, x2APIC, TSC-deadline, MONITOR и бита «работаю под гипервизором»: Windows не ищет Hyper-V
                cc &= ~((1ull << 5) | (1ull << 21) | (1ull << 24) | (1ull << 3) | (1ull << 31));

                // один процессор с APIC ID 0 (как у APIC эмулятора)
                b = (b & 0xFFFF) | (1ull << 16);
            }
            else if (leaf == 7)
            {
                // только BMI1, BMI2, ERMS (без AVX2/AVX-512 и прочего)
                b &= (1ull << 3) | (1ull << 8) | (1ull << 9);
                a = cc = dd = 0;
            }
            else if (leaf == 0xD)
            {
                a = b = cc = dd = 0;
            }
            else if (leaf >= 0x40000000 && leaf < 0x40010000)
            {
                a = b = cc = dd = 0;
            }
            else if (leaf == 0x80000001 && !m.config.cpu64)
            {
                dd &= ~(1ull << 29);
            }

            const WHV_REGISTER_NAME names[] = { WHvX64RegisterRax, WHvX64RegisterRbx, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRip };
            WHV_REGISTER_VALUE v[5] = {};
            v[0].Reg64 = (uint32_t)a;
            v[1].Reg64 = (uint32_t)b;
            v[2].Reg64 = (uint32_t)cc;
            v[3].Reg64 = (uint32_t)dd;
            v[4].Reg64 = vp.Rip + vp.InstructionLength;
            h.Set(names, 5, v);
            break;
        }

        case WHvRunVpExitReasonX64MsrAccess:
        {
            const WHV_X64_MSR_ACCESS_CONTEXT& q = exit.MsrAccess;
            uint64_t value = 0;

            if (q.AccessInfo.IsWrite)
            {
                uint64_t written = (q.Rax & 0xFFFFFFFF) | (q.Rdx << 32);

                if (q.MsrNumber == 0x1B)
                {
                    m.lapic.SetBaseMsr(written);
                }
            }
            else if (q.MsrNumber == 0x1B)
            {
                value = m.lapic.baseMsr;
            }

            const WHV_REGISTER_NAME names[] = { WHvX64RegisterRax, WHvX64RegisterRdx, WHvX64RegisterRip };
            WHV_REGISTER_VALUE v[3] = {};
            v[0].Reg64 = q.AccessInfo.IsWrite ? q.Rax : (value & 0xFFFFFFFF);
            v[1].Reg64 = q.AccessInfo.IsWrite ? q.Rdx : (value >> 32);
            v[2].Reg64 = vp.Rip + vp.InstructionLength;
            h.Set(names, 3, v);
            break;
        }

        case WHvRunVpExitReasonException:
        {
            const WHV_VP_EXCEPTION_CONTEXT& e = exit.VpException;
            uint8_t bytes[3] = {};
            bool have = e.InstructionByteCount >= 3;

            if (have)
            {
                std::memcpy(bytes, e.InstructionBytes, 3);
            }
            else
            {
                // байты инструкции не пришли — прочитать по линейному адресу CS:IP
                WHV_TRANSLATE_GVA_RESULT r{};
                WHV_GUEST_PHYSICAL_ADDRESS gpa = 0;
                uint64_t lin = vp.Cs.Base + vp.Rip;

                if (SUCCEEDED(api.TranslateGva(h.part, 0, lin, WHvTranslateGvaFlagValidateRead, &r, &gpa)) &&
                    r.ResultCode == WHvTranslateGvaResultSuccess)
                {
                    for (int i = 0; i < 3; i++)
                    {
                        bytes[i] = m.cpu.PhysRead8(gpa + i);
                    }

                    have = true;
                }
            }

            if (e.ExceptionType == WHvX64ExceptionTypeInvalidOpcodeFault && have && bytes[0] == 0x0F && bytes[1] == 0xFF)
            {
                // вызов BIOS: обработчик работает с регистрами PcCpu
                SaveState();

                PcCpu& c = m.cpu;
                uint64_t rip = vp.Rip;

                c.startEip = (uint32_t)rip;
                c.SetRip(rip + 3);
                c.halted = false;

                m.Hle(bytes[2]);

                // ожидание в BIOS (клавиша, диск): ловушка выполнится снова после прерывания
                d->halted = c.halted;
                LoadState();

                if (failed)
                {
                    return false;
                }

                // BIOS мог сменить видеорежим (INT 10h) — перестроить окно A0000 до следующей команды гостя
                return true;
            }
            else if (e.ExceptionType == WHvX64ExceptionTypeGeneralProtectionFault && have && bytes[0] == 0xED && backdoor(vp.Rip + 1))
            {
                // IN EAX, DX из кольца 3 — команда гостевых дополнений выполнена
            }
            else
            {
                // настоящая ошибка гостя — вернуть ему то же исключение
                guestFaults++;
                lastFaultRip = vp.Rip;
                std::memcpy(lastFaultBytes, bytes, 3);

                WHV_REGISTER_VALUE p{};
                p.PendingInterruption.InterruptionPending = 1;
                p.PendingInterruption.InterruptionType = WHvX64PendingException;
                p.PendingInterruption.InterruptionVector = e.ExceptionType;
                p.PendingInterruption.DeliverErrorCode = e.ExceptionInfo.ErrorCodeValid;
                p.PendingInterruption.ErrorCode = e.ErrorCode;

                const WHV_REGISTER_NAME name = WHvRegisterPendingInterruption;
                HRESULT hrExc = h.Set(&name, 1, &p);

                if (pcTrace && (guestFaults <= 8 || guestFaults % 10000 == 0 || FAILED(hrExc)))
                {
                    std::fprintf(pcTrace, "hv exc %llu: type %u rip %llX bytes %02X %02X %02X have %d ecv %d hr %08lX\n",
                        (unsigned long long)guestFaults, (unsigned)e.ExceptionType, (unsigned long long)vp.Rip,
                        bytes[0], bytes[1], bytes[2], (int)have, (int)e.ExceptionInfo.ErrorCodeValid, (long)hrExc);
                    std::fflush(pcTrace);
                }
            }
            break;
        }

        case WHvRunVpExitReasonUnrecoverableException:
            // тройная ошибка — перезагрузка, как у настоящего ПК
            m.RequestReset();
            return true;

        case WHvRunVpExitReasonCanceled:
            return true;

        default:
        {
            failed = true;
            failure = "exit " + std::to_string((int)exit.ExitReason);

            // для отладки: состояние, которое не понравилось гипервизору
            WHV_REGISTER_VALUE v[StateCount] = {};

            if (SUCCEEDED(h.Get(StateNames, StateCount, v)))
            {
                char text[600];
                std::snprintf(text, sizeof(text), " rip %llX fl %llX cr0 %llX cr4 %llX efer %llX", (unsigned long long)v[IRip].Reg64,
                    (unsigned long long)v[IRflags].Reg64, (unsigned long long)v[ICr0].Reg64, (unsigned long long)v[ICr4].Reg64,
                    (unsigned long long)v[IEfer].Reg64);
                failure += text;

                static const char* names[] = { "es", "cs", "ss", "ds", "fs", "gs", "ldtr", "tr" };

                for (int i = 0; i < 8; i++)
                {
                    const WHV_X64_SEGMENT_REGISTER& sg = v[ISeg + i].Segment;
                    std::snprintf(text, sizeof(text), " %s %04X/%llX/%X/%04X", names[i], sg.Selector, (unsigned long long)sg.Base, sg.Limit, sg.Attributes);
                    failure += text;
                }
            }

            return false;
        }
        }

        if (m.resetRequested || std::chrono::steady_clock::now() - start > std::chrono::milliseconds(2))
        {
            return true;
        }
    }
}

#endif
