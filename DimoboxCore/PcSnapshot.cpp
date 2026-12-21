#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "PcState.h"
#include "PcMachine.h"
#include "PcCpu.h"
#include "PcDevices.h"
#include "PcAcpi.h"
#include "PcChipset.h"
#include "PcAhci.h"
#include "PcPci.h"
#include "PcSb16.h"
#include "PcHda.h"
#include "PcNet.h"
#include "PcBios.h"
#include "PcDisk.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>

#ifdef __ANDROID__
BOOL DimoboxCopyImage(const char* from, const char* to, BOOL failIfExists);
#endif


// ============================================================
// Снимки состояния: процессор, устройства, ОЗУ, видеопамять, копии дисков
// ============================================================
//
// Папка снимка: state.bin (состояние) и копии образов жёстких дисков. Снимок делается, когда работает
// гостевая система (не экраны BIOS и не Dimobox Core). Соединения NAT после восстановления рвутся.

namespace
{
    const uint32_t Magic = 0x534D4244;      // "DBMS"
    // 2: добавлен Intel HD Audio (снимки версии 1 загружаются, звук HDA при этом сбрасывается)
    const uint32_t Version = 8;     // 3: + видеокарта Cirrus; 4: OPL3 (2 банка регистров, 36 операторов), Voodoo; 5: число процессоров, второй процессор

    // часы steady_clock в микросекундах (так считают APIC, HPET и звук)
    double SteadyUs()
    {
        using namespace std::chrono;

        return (double)duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count() / 1000.0;
    }

    std::filesystem::path PathOf(const std::string& utf8)
    {
        return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
    }

    bool CopySnapshotDisk(const std::filesystem::path& from, const std::filesystem::path& to, std::string& error)
    {
#ifdef __ANDROID__
        if (DimoboxCopyImage(from.c_str(), to.c_str(), FALSE))
        {
            return true;
        }
        error = std::error_code(errno, std::generic_category()).message();
#else
        if (CopyFileW(from.c_str(), to.c_str(), FALSE))
        {
            return true;
        }
        error = std::error_code((int)GetLastError(), std::system_category()).message();
#endif
        return false;
    }

    // файл состояния с большим буфером (запись и чтение гигабайт ОЗУ гостя страницами по 4 КБ)
    FILE* OpenState(const std::filesystem::path& path, bool write)
    {
#ifdef _WIN32
        FILE* f = nullptr;

        if (_wfopen_s(&f, path.c_str(), write ? L"wb" : L"rb") != 0)
        {
            f = nullptr;
        }
#else
        FILE* f = std::fopen(path.c_str(), write ? "wb" : "rb");
#endif

        if (f)
        {
            std::setvbuf(f, nullptr, _IOFBF, 4 << 20);
        }

        return f;
    }

    // Сравнение целой страницы использует векторизованный memcmp. Чтение
    // незатронутых страниц не выделяет физическую память под нули.
    alignas(64) constexpr uint8_t ZeroPage[4096] = {};
}


void PcState::Memory(uint8_t* p, uint64_t size)
{
    constexpr size_t pageSize = sizeof(ZeroPage);
    const uint64_t expected = size / pageSize + (size % pageSize != 0);
    uint64_t pages = expected;
    Pod(pages);
    // В файле число страниц должно точно совпадать с уже выделенным буфером.
    if (!ok || pages != expected)
    {
        ok = false;
        return;
    }

    auto length = [size](uint64_t i)
    {
        return (size_t)std::min<uint64_t>(sizeof(ZeroPage), size - i * sizeof(ZeroPage));
    };

    if (saving)
    {
        for (uint64_t i = 0; ok && i < pages; i++)
        {
            uint8_t* page = p + i * pageSize;
            const size_t n = length(i);
            if (std::memcmp(page, ZeroPage, n) != 0)
            {
                Pod(i);
                Bytes(page, n);
            }
        }
        uint64_t end = ~0ull;
        if (ok) Pod(end);
        return;
    }

    uint64_t next = 0;
    while (ok)
    {
        uint64_t i = 0;
        Pod(i);
        if (!ok || (i != ~0ull && (i >= pages || i < next)))
        {
            ok = false;
            return;
        }

        // Старые ненулевые данные в пропущенных страницах надо стереть,
        // в том числе в хвосте последней неполной страницы.
        const uint64_t stop = i == ~0ull ? pages : i;
        for (; next < stop; next++)
        {
            uint8_t* page = p + next * pageSize;
            const size_t n = length(next);
            if (std::memcmp(page, ZeroPage, n) != 0) std::memset(page, 0, n);
        }

        if (i == ~0ull) return;
        Bytes(p + i * pageSize, length(i));
        next = i + 1;
    }
}



// ============================================================
// Устройства
// ============================================================

void PcPic::Snapshot(PcState& s)
{
    s.Tag(0x50494331);
    s.Pod(c);
    s.Pod(pending);
}


void PcPit::Snapshot(PcState& s)
{
    s.Tag(0x50495431);

    for (Channel& c : ch)
    {
        s.Pod(c);

        if (!s.saving)
        {
            c.start += (uint64_t)s.pitShift;
        }
    }

    s.Pod(gate2);
}


void PcKbc::Snapshot(PcState& s)
{
    std::lock_guard<std::mutex> lock(hostMutex);

    s.Tag(0x4B424331);
    s.Deque(mouseQueue);
    s.Pod(mouseReporting);
    s.Pod(mouseId);
    s.Pod(mouseRate);
    s.Pod(mouseResolution);
    s.Pod(mouseArgument);
    s.Pod(rateHistory);
    s.Deque(hostKeys);
    s.Deque(replies);
    s.Pod(outByte);
    s.Pod(outFull);
    s.Pod(outAux);
    s.Pod(commandByte);
    s.Pod(pendingCommand);
    s.Pod(keyboardCommand);
    s.Pod(scanning);
    s.Pod(lastWasCommand);
}


void PcCmos::Snapshot(PcState& s)
{
    s.Tag(0x434D4F31);
    s.Pod(reg);
    s.Pod(index);
}


void PcVga::Snapshot(PcState& s)
{
    s.Tag(0x56474131);
    s.Atomic(mode);
    s.Atomic(textRows);
    s.Atomic(textColumns);
    s.Atomic(charHeight);
    s.Pod(crtc);
    s.Pod(seq);
    s.Pod(gc);
    s.Pod(attr);
    s.Pod(dac);
    s.Pod(misc);
    s.Pod(dacMask);
    s.Pod(planes);
    s.Pod(vbe);
    s.Pod(crtcIndex);
    s.Pod(seqIndex);
    s.Pod(gcIndex);
    s.Pod(attrIndex);
    s.Pod(attrFlip);
    s.Pod(dacWrite);
    s.Pod(dacRead);
    s.Pod(dacComponent);
    s.Pod(statusReads);
    s.Pod(latch);
}


void PcCirrus::Snapshot(PcState& s)
{
    s.Tag(0x43495231);
    s.Pod(sr);
    s.Pod(gr);
    s.Pod(cr);
    s.Pod(hdr);
    s.Pod(srIndex);
    s.Pod(grIndex);
    s.Pod(crIndex);
    s.Pod(hdrReads);
    s.Pod(cursorX);
    s.Pod(cursorY);
    s.Pod(cursorDac);
    s.Pod(dacIndex);
    s.Pod(dacComponent);
    s.Pod(bltWidth);
    s.Pod(bltHeight);
    s.Pod(bltDstPitch);
    s.Pod(bltSrcPitch);
    s.Pod(bltDst);
    s.Pod(bltSrc);
    s.Pod(bltMode);
    s.Pod(bltModeExt);
    s.Pod(bltRop);
    s.Pod(bltPixel);
    s.Vec(sysLine);
    s.Pod(sysLineBytes);
    s.Pod(sysRowsLeft);
    s.Pod(sysRow);
    s.Pod(sysFill);
    s.Pod(sysActive);
    s.Pod(active);
}


void PcAta::Snapshot(PcState& s)
{
    s.Tag(0x41544131);

    for (Unit& u : unit)
    {
        s.Pod(u.heads);
        s.Pod(u.sectorsPerTrack);
        s.Pod(u.multiple);
        s.Pod(u.transferMode);
        s.Pod(u.senseKey);
        s.Pod(u.asc);
        s.Pod(u.ascq);
    }

    s.Pod(feature);
    s.Pod(count);
    s.Pod(sector);
    s.Pod(cylLow);
    s.Pod(cylHigh);
    s.Pod(head);
    s.Pod(status);
    s.Pod(error);
    s.Pod(controlReg);
    s.Pod(hobFeature);
    s.Pod(hobCount);
    s.Pod(hobSector);
    s.Pod(hobCylLow);
    s.Pod(hobCylHigh);
    s.Pod(state);
    s.Pod(buffer);
    s.Pod(bufPos);
    s.Pod(bufLen);
    s.Pod(remaining);
    s.Pod(blockSize);
    s.Pod(lba);
    s.Pod(packet);
    s.Pod(cdLba);
    s.Pod(cdBlocks);
    s.Pod(pendingBytes);
    s.Pod(streaming);
    s.Pod(bmCommand);
    s.Pod(bmStatus);
    s.Pod(bmPrd);
    s.Pod(dmaPending);
    s.Pod(dmaWrite);
    s.Pod(packetDma);
    // У старых снимков есть только выбранное устройство.
    if (!s.saving) ResetTaskFile(1 - ((head >> 4) & 1));
}


void PcAta::SnapshotOther(PcState& s)
{
    s.Pod(other);
}


void PcPci::Snapshot(PcState& s)
{
    s.Tag(0x50434931);
    s.Pod(address);
    s.Vec(functions);
}


void PcAcpiPm::Snapshot(PcState& s)
{
    s.Tag(0x41504D31);
    s.Pod(base);
    s.Pod(sts);
    s.Pod(en);
    s.Pod(cnt);
    s.Pod(gpeSts);
    s.Pod(gpeEn);
}


void PcLapic::Snapshot(PcState& s)
{
    s.Tag(0x4C415031);
    s.Pod(baseMsr);
    s.Pod(lint0);
    s.Pod(lint1);
    s.Pod(irr);
    s.Pod(isr);
    s.Pod(tmr);
    s.Pod(tpr);
    s.Pod(svr);
    s.Pod(ldr);
    s.Pod(dfr);
    s.Pod(esr);
    s.Pod(icrLow);
    s.Pod(icrHigh);
    s.Pod(lvtTimer);
    s.Pod(lvtThermal);
    s.Pod(lvtPerf);
    s.Pod(lvtError);
    s.Pod(initialCount);
    s.Pod(divideConfig);
    s.Pod(timerArmed);
    s.Time(timerStartUs);
    s.Pod(pending);
    s.Pod(picRouted);
}


void PcIoApic::Snapshot(PcState& s)
{
    s.Tag(0x494F4131);
    s.Pod(redir);
    s.Pod(index);
    s.Pod(id);
}


void PcHpet::Snapshot(PcState& s)
{
    s.Tag(0x48504531);
    s.Pod(config);
    s.Pod(status);
    s.Pod(counterBase);
    s.Time(startUs);
    s.Pod(timers);
}


void PcFwCfg::Snapshot(PcState& s)
{
    s.Tag(0x46574331);
    s.Pod(selector);
    s.Pod(offset);
}


void PcAhci::Snapshot(PcState& s)
{
    s.Tag(0x41484331);
    s.Pod(ghc);
    s.Pod(is);
    s.Pod(clb);
    s.Pod(clbu);
    s.Pod(fb);
    s.Pod(fbu);
    s.Pod(pxIs);
    s.Pod(pxIe);
    s.Pod(pxCmd);
    s.Pod(tfd);
    s.Pod(sctl);
    s.Pod(serr);
    s.Pod(sact);
    s.Pod(ci);
}


void PcOpl2::Snapshot(PcState& s)
{
    s.Tag(0x4F504C31);

    // до версии 4 — OPL2: 256 регистров, 18 операторов, 9 каналов
    if (!s.saving && s.version && s.version < 4)
    {
        uint8_t oldReg[256];
        uint8_t oldIndex = 0;
        Op oldOps[18];
        bool oldKey[9];

        s.Pod(oldReg);
        s.Pod(oldIndex);
        s.Time(timerStart[0]);
        s.Time(timerStart[1]);
        s.Pod(timerRunning);
        s.Pod(status);
        s.Pod(oldOps);
        s.Pod(oldKey);
        s.Pod(lfoPhase);

        Reset();
        std::memcpy(reg, oldReg, sizeof(oldReg));
        index = oldIndex;

        for (int i = 0; i < 18; i++) ops[i] = oldOps[i];
        for (int i = 0; i < 9; i++) keyOn[i] = oldKey[i];

        return;
    }

    s.Pod(reg);
    s.Pod(index);
    s.Time(timerStart[0]);
    s.Time(timerStart[1]);
    s.Pod(timerRunning);
    s.Pod(status);
    s.Pod(ops);
    s.Pod(keyOn);
    s.Pod(lfoPhase);
}


void PcHda::Snapshot(PcState& s)
{
    s.Tag(0x48444131);
    s.Pod(reg);
    s.Pod(corbRp);
    s.Pod(corbRpReset);
    s.Pod(rirbWp);
    s.Pod(rirbCount);
    s.Pod(stream);
    s.Pod(dacStream);
    s.Pod(dacChannel);
    s.Pod(dacFormat);
    s.Pod(ampGain);
    s.Pod(ampMute);
    s.Pod(pinControl);
    s.Pod(power);
    s.Pod(unsolicited);
    s.Pod(eapd);
    s.Pod(configDefault);

    // часы потоков — заново от момента загрузки
    if (!s.saving)
    {
        for (Stream& st : stream)
        {
            st.lastUs = 0;
            st.owed = 0;
        }

        std::lock_guard<std::mutex> guard(lock);

        pcm.clear();
    }
}


void PcSb16::Snapshot(PcState& s)
{
    std::lock_guard<std::mutex> guard(lock);

    s.Tag(0x53423631);
    opl.Snapshot(s);
    s.Deque(output);
    s.Vec(params);
    s.Pod(command);
    s.Pod(paramsWanted);
    s.Pod(resetLatch);
    s.Pod(speaker);
    s.Pod(testRegister);
    s.Pod(rate);
    s.Pod(blockSize);
    s.Pod(lastRead);
    s.Pod(active);
    s.Pod(paused);
    s.Pod(autoInit);
    s.Pod(bits16);
    s.Pod(stereo);
    s.Pod(signedData);
    s.Pod(blockBytes);
    s.Pod(remaining);
    s.Time(lastUs);
    s.Pod(owed);
    s.Pod(exitAuto);
    s.Pod(irq8);
    s.Pod(irq16);
    s.Pod(mixerIndex);
    s.Pod(mixer);
    s.Deque(pcm);
    s.Pod(pcmRate);
    s.Pod(pcmPos);
    if (!s.saving)
    {
        pcmStreaming = active && autoInit;
        pcmPrimed = !pcm.empty();
    }
}


void PcNe2000::Snapshot(PcState& s)
{
    s.Tag(0x4E455431);
    s.Pod(base);
    s.Pod(memory);
    s.Pod(cr);
    s.Pod(pstart);
    s.Pod(pstop);
    s.Pod(bnry);
    s.Pod(curr);
    s.Pod(tpsr);
    s.Pod(tbcr);
    s.Pod(isr);
    s.Pod(imr);
    s.Pod(rsar);
    s.Pod(rbcr);
    s.Pod(rcr);
    s.Pod(tcr);
    s.Pod(dcr);
    s.Pod(mar);
    s.Pod(tsr);
    s.Pod(rsr);

    // RTL8139
    s.Pod(model);
    s.Pod(rtlTsd);
    s.Pod(rtlTsad);
    s.Pod(rtlRbStart);
    s.Pod(rtlRcr);
    s.Pod(rtlTcr);
    s.Pod(rtlImr);
    s.Pod(rtlIsr);
    s.Pod(rtlCapr);
    s.Pod(rtlCbr);
    s.Pod(rtlCr);
    s.Pod(rtlMar);
    s.Pod(rtl9346);
    s.Pod(rtlConfig);
    s.Pod(rtlBmcr);

    // Intel e1000 — только у машин с этой картой (в старых снимках её нет)
    if (model == 2)
    {
        s.Pod(e1k);
        s.Pod(e1kEeprom);
        s.Pod(e1kPhy);
        s.Pod(e1kIoAddr);
        s.Pod(e1kCtx);
    }
}


void PcCpu::Snapshot(PcState& s)
{
    s.Tag(0x43505531);
    s.Pod(g);
    s.Pod(ripHigh);
    s.Pod(eip);
    s.Pod(eflags);
    s.Pod(seg);
    s.Pod(memHigh);
    s.Pod(ldtr);
    s.Pod(tr);
    s.Pod(gdtBase);
    s.Pod(gdtLimit);
    s.Pod(idtBase);
    s.Pod(idtLimit);
    s.Pod(cr0);
    s.Pod(cr2);
    s.Pod(cr3);
    s.Pod(cr4);
    s.Pod(dr);
    s.Pod(cpl);
    s.Pod(halted);
    s.Pod(instructions);
    // TSC — значением (часы хоста в другом запуске другие)
    {
        uint64_t tsc = Tsc();

        s.Pod(tsc);

        if (!s.saving)
        {
            SetTsc(tsc);
        }
    }
    s.Pod(sysenterCs);
    s.Pod(sysenterEsp);
    s.Pod(sysenterEip);
    s.Pod(mxcsr);
    s.Pod(xmm);
    s.Pod(mm);
    s.Pod(mmxUsed);
    s.Pod(efer);
    s.Pod(fsBase);
    s.Pod(gsBase);
    s.Pod(kernelGsBase);
    s.Pod(star);
    s.Pod(lstar);
    s.Pod(cstar);
    s.Pod(fmask);
    s.Pod(tscAux);
    s.Pod(gdtBaseHigh);
    s.Pod(idtBaseHigh);
    s.Pod(ldtBaseHigh);
    s.Pod(trBaseHigh);
    s.Pod(cr3High);
    s.Pod(cr2High);
    s.Pod(fpu);
    s.Pod(inhibitIrq);

    if (!s.saving)
    {
        // кэши трансляции и JIT строятся заново
        inhibitNext = false;
        exceptionDepth = 0;
        decode64 = false;
        FlushTlb();
        JitFlush();
    }
}


// остальные процессоры (SMP): регистры, LAPIC, ожидание SIPI и ещё не разобранные INIT/SIPI. Процессоры остановлены
void PcMachine::SnapshotAps(PcState& s)
{
    for (int i = 1; i < cpuCount; i++)
    {
        PcCpu& c = *cpus[i];

        s.Tag(0x41503031);
        c.Snapshot(s);
        lapics[i]->Snapshot(s);
        s.Pod(c.waitSipi);

        std::vector<PcCpu::SmpMsg> keep;

        if (s.saving)
        {
            std::lock_guard<std::mutex> lock(c.smpMutex);

            for (const auto& msg : c.smpBox)
            {
                if (msg.kind == PcCpu::SmpInit || msg.kind == PcCpu::SmpSipi) keep.push_back(msg);
            }
        }

        uint32_t count = (uint32_t)keep.size();

        s.Pod(count);
        keep.resize(count);

        for (auto& msg : keep)
        {
            s.Pod(msg.kind);
            s.Pod(msg.a);
            s.Pod(msg.b);
        }

        if (!s.saving)
        {
            // TSC у всех процессоров общий (Windows проверяет синхронность)
            c.tscOffset = cpu.tscOffset;

            std::lock_guard<std::mutex> lock(c.smpMutex);

            c.smpBox = keep;
            c.smpAny.store(!keep.empty(), std::memory_order_release);
        }
    }

    if (!s.saving)
    {
        // барьеры памяти — если какой-то из остальных процессоров уже запущен
        bool live = false;

        for (int i = 1; i < cpuCount; i++)
        {
            live = live || !cpus[i]->waitSipi;
        }

        // старые сообщения о коде и чужие страницы JIT — недействительны (JIT строится заново)
        for (int i = 0; i < cpuCount; i++)
        {
            cpus[i]->smpLive = live;
            std::fill(cpus[i]->jitForeign.begin(), cpus[i]->jitForeign.end(), 0);

            if (i == 0)
            {
                std::lock_guard<std::mutex> lock(cpus[0]->smpMutex);

                cpus[0]->smpBox.clear();
                cpus[0]->smpAny.store(false, std::memory_order_release);
            }
        }
    }
}


void PcBios::Snapshot(PcState& s)
{
    s.Tag(0x42494F31);
    s.Pod(elTorito);
    s.Pod(bootNext);
}



// ============================================================
// Машина целиком
// ============================================================

bool PcMachine::SaveState(const std::string& dir, std::string& error, bool disks)
{
    std::error_code ec;
    auto targetFolder = PathOf(dir).lexically_normal();
    if (targetFolder.filename().empty())
    {
        targetFolder = targetFolder.parent_path();
    }
    if (targetFolder.empty() || targetFolder == targetFolder.root_path() || targetFolder.filename() == "." || targetFolder.filename() == "..")
    {
        error = "Choose a separate folder for the snapshot.";
        return false;
    }

    // Не заменять произвольную папку, переданную через командную строку.
    const auto targetStatus = std::filesystem::symlink_status(targetFolder, ec);
    if (ec == std::errc::no_such_file_or_directory)
    {
        ec.clear();
    }
    if (std::filesystem::is_directory(targetStatus))
    {
        std::filesystem::directory_iterator it(targetFolder, ec), end;
        if (!ec && it != end &&
            !std::filesystem::is_regular_file(std::filesystem::symlink_status(targetFolder / "state.bin", ec)))
        {
            error = "The destination is neither empty nor an existing snapshot.";
            return false;
        }
        for (; !ec && it != end; it.increment(ec))
        {
            const auto& path = it->path();
            const auto name = path.filename();
            const auto stem = path.stem();
            bool scsiCopy = false;
            for (int i = 0; i < 7; ++i)
            {
                if (!scsiDisks[i].IsOpen()) continue;
                auto expected = std::filesystem::path("disk" + std::to_string(i + 2));
                expected += PathOf(scsiDisks[i].path).extension();
                if (name == expected) scsiCopy = true;
            }
            if (!std::filesystem::is_regular_file(it->symlink_status(ec)) ||
                (name != "state.bin" && name != "state.bin.tmp" && stem != "disk0" && stem != "disk1" && !scsiCopy))
            {
                error = "The snapshot folder contains files that Dimobox cannot replace safely.";
                return false;
            }
        }
    }
    else if (std::filesystem::exists(targetStatus))
    {
        error = "The snapshot path is not a directory.";
        return false;
    }

    const auto parent = targetFolder.parent_path();
    if (!ec && !parent.empty())
    {
        std::filesystem::create_directories(parent, ec);
    }
    auto folder = targetFolder;
    folder += ".packing-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    if (ec || !std::filesystem::create_directory(folder, ec))
    {
        error = "Cannot create a temporary snapshot folder: " + ec.message();
        return false;
    }
    struct Cleanup
    {
        const std::filesystem::path& path;
        ~Cleanup()
        {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } cleanup{ folder };

    FlushDisks();

    // состояние пишется сразу в файл (state.bin.tmp); готовым снимок станет после переименования в state.bin
    std::filesystem::path statePath = folder / L"state.bin";
    std::filesystem::path tempPath = folder / L"state.bin.tmp";

    PcState s;

    s.saving = true;
    s.file = OpenState(tempPath, true);

    if (!s.file)
    {
        error = "Cannot write state.bin in the snapshot folder.";
        return false;
    }

    uint32_t magic = Magic;
    uint32_t version = Version;
    uint32_t ram32 = ramSize;
    uint64_t high = highSize;
    uint64_t video = vram.size();
    double nowUs = SteadyUs();
    uint64_t nowPit = pit.Clock();

    s.Pod(magic);
    s.Pod(version);
    s.Pod(ram32);
    s.Pod(high);
    s.Pod(video);
    s.Pod(nowUs);
    s.Pod(nowPit);

    // версия 5: число процессоров
    uint32_t cpus32 = (uint32_t)cpuCount;

    s.Pod(cpus32);
    uint32_t hardware = (config.modem ? 8u : 0u) | (config.isaOnly ? 1u : 0u) | (config.scsi ? 2u : 0u) |
        (sharedOnPrimary ? 4u : 0u);
    s.Pod(hardware);
    for (const auto& target : scsi.targets)
    {
        uint64_t blocks = target.read ? target.blocks : 0;
        uint32_t blockSize = target.blockSize;
        s.Pod(blocks); s.Pod(blockSize);
    }

    cpu.Snapshot(s);
    pic.Snapshot(s);
    pit.Snapshot(s);
    kbc.Snapshot(s);
    cmos.Snapshot(s);
    vga.Snapshot(s);
    ata.Snapshot(s);
    ata2.Snapshot(s);
    pci.Snapshot(s);
    acpiPm.Snapshot(s);
    lapic.Snapshot(s);
    SnapshotAps(s);
    ioapic.Snapshot(s);
    hpet.Snapshot(s);
    fwcfg.Snapshot(s);
    ahci.Snapshot(s);
    sb16.Snapshot(s);
    scsi.Snapshot(s);
    net.Snapshot(s);
    hda.Snapshot(s);
    bios.Snapshot(s);
    cirrus.Snapshot(s);

    if (voodoo.enabled)
    {
        voodoo.Snapshot(s);
    }

    if (vmsvga.enabled)
    {
        vmsvga.Snapshot(s);
    }

    if (dgpu.enabled)
    {
        dgpu.Snapshot(s);
    }

    // USB-раздел есть, только если контроллер был при сохранении (теперь он включён по умолчанию: старые снимки — без него)
    if (s.saving ? usb.enabled : s.PeekTag(0x55534231))
    {
        usb.Snapshot(s);
    }

    s.Tag(0x4D434831);
    s.Pod(a20Mask);
    s.Pod(port61);
    s.Pod(port92);
    s.Pod(dmaWord);
    s.Pod(dmaCur);
    s.Pod(dmaMode);
    s.Pod(dmaMasked);
    s.Pod(dmaStatus);
    s.Pod(dispiIndex);
    s.Pod(dispi);
    s.Pod(dmaPage);
    s.Pod(dmaMisc);
    s.Pod(dmaFlip);
    s.Pod(postCode);
    s.Pod(lfb);
    s.Pod(config.timeOffset);

    s.Memory(ram, (uint64_t)ramSize + highSize);
    s.Memory(vram.data(), vram.size());

    SnapshotSerial(s);
    bios.SnapshotApplet(s);
    // Необязательное расширение в конце v8. Старые версии заканчивают чтение после апплета.
    s.Tag(0x41544132);
    ata.SnapshotOther(s);
    ata2.SnapshotOther(s);

    // копии дисков: снимок вместе с данными на них (образ открыт без общего доступа — закрыть на время копии)
    for (int d = 0; d < 9 && disks; d++)
    {
        // Общая папка — живая виртуальная FAT, её путь ведёт к каталогу, а не файлу.
        if (d == 1 && sharedReady) continue;
        PcDisk& disk = d < 2 ? hdd[d] : scsiDisks[d - 2];
        if (!disk.IsOpen() || disk.path.empty())
        {
            continue;
        }

        std::string path = disk.path;
        std::filesystem::path source = PathOf(path);

#ifndef __ANDROID__
        // снимок хранит полную копию образа диска: заранее проверить место (иначе копия обрывается на середине)
        std::error_code sec;
        uint64_t need = std::filesystem::file_size(source, sec);
        std::filesystem::space_info room = std::filesystem::space(folder, sec);

        if (!sec && need > 0 && room.available < need + (64ull << 20))
        {
            std::fclose(s.file);
            char text[256];
            std::snprintf(text, sizeof(text), "Not enough free space for the snapshot: it keeps a full copy of the hard disk image "
                "(%.1f GB needed, %.1f GB free).", need / 1073741824.0, room.available / 1073741824.0);
            error = text;
            return false;
        }

#endif

        const auto destination = folder / (std::filesystem::path("disk" + std::to_string(d)) += source.extension());
#ifdef __ANDROID__
        const bool copied = CopySnapshotDisk(source, destination, error);
        const bool reopened = true;
#else
        disk.Close();
        const bool copied = CopySnapshotDisk(source, destination, error);
        const bool reopened = disk.Open(path, false);
#endif

        if (!copied || !reopened)
        {
            std::fclose(s.file);
            error = !copied ? "Cannot copy the hard disk image into the snapshot: " + error :
                "Cannot reopen the hard disk image after saving the snapshot.";
            return false;
        }
    }

    // состояние — последним: снимок без state.bin не считается готовым
    bool written = s.ok && std::fflush(s.file) == 0;

    written = std::fclose(s.file) == 0 && written;

    if (written)
    {
        std::filesystem::rename(tempPath, statePath, ec);
        written = !ec;
    }

    if (!written)
    {
        error = "Cannot write state.bin in the snapshot folder.";
        return false;
    }

    auto previous = folder;
    previous += ".previous";
    const bool hadPrevious = std::filesystem::exists(targetFolder, ec);
    if (!ec && hadPrevious)
    {
        std::filesystem::rename(targetFolder, previous, ec);
    }
    if (ec)
    {
        error = "Cannot replace the previous snapshot: " + ec.message();
        return false;
    }

    std::filesystem::rename(folder, targetFolder, ec);
    if (ec)
    {
        error = "Cannot publish the snapshot: " + ec.message();
        if (hadPrevious)
        {
            std::filesystem::rename(previous, targetFolder, ec);
            if (ec)
            {
                error += ". The previous snapshot is in " + previous.filename().string();
            }
        }
        return false;
    }
    if (hadPrevious)
    {
        std::filesystem::remove_all(previous, ec);
    }
    return true;
}


bool PcMachine::LoadState(const std::string& dir, std::string& error)
{
    std::error_code ec;
    std::filesystem::path folder = PathOf(dir);

    PcState s;

    s.saving = false;

    // читать прямо из файла (без копии всего снимка в памяти); файл закрывается при любом выходе
    s.fileSize = std::filesystem::file_size(folder / L"state.bin", ec);
    s.file = ec ? nullptr : OpenState(folder / L"state.bin", false);

    if (!s.file)
    {
        error = "The snapshot has no state.bin.";
        return false;
    }

    struct Closer { FILE* f; ~Closer() { std::fclose(f); } } closer{ s.file };

    uint32_t magic = 0;
    uint32_t version = 0;
    uint32_t ram32 = 0;
    uint64_t high = 0;
    uint64_t video = 0;
    double savedUs = 0;
    uint64_t savedPit = 0;

    s.Pod(magic);
    s.Pod(version);
    s.Pod(ram32);
    s.Pod(high);
    s.Pod(video);
    s.Pod(savedUs);
    s.Pod(savedPit);

    s.version = version;

    if (!s.ok || magic != Magic || (version != Version && version != 1 && version != 2 && version != 3 && version != 4 && version != 5 && version != 6 && version != 7))
    {
        error = "The snapshot was made by another version of Dimobox.";
        return false;
    }

    uint32_t cpus32 = 1;

    if (version >= 5)
    {
        s.Pod(cpus32);
    }

    bool primaryShare = false;
    if (version >= 8)
    {
        uint32_t hardware = 0;
        s.Pod(hardware);
        primaryShare = (hardware & 4u) != 0;
        if (primaryShare && (!sharedReady || pci.ahci || usbDisk.IsOpen() || !hdd[0].IsOpen()))
        {
            error = "Restore the shared folder and primary IDE disk without a USB disk before loading this snapshot.";
            return false;
        }
        if ((hardware & ~4u) != ((config.modem ? 8u : 0u) | (config.isaOnly ? 1u : 0u) | (config.scsi ? 2u : 0u)))
        {
            error = "The machine bus, modem or SCSI controller was changed after the snapshot.";
            return false;
        }
        for (const auto& target : scsi.targets)
        {
            uint64_t blocks = 0; uint32_t blockSize = 0;
            s.Pod(blocks); s.Pod(blockSize);
            if (blocks != (target.read ? target.blocks : 0) || blockSize != target.blockSize)
            {
                error = "The SCSI devices were changed after the snapshot.";
                return false;
            }
        }
    }
    else if (config.isaOnly || config.scsi || config.modem)
    {
        error = "A cold boot is required after changing the machine bus or SCSI controller.";
        return false;
    }

    if (cpus32 != (uint32_t)cpuCount)
    {
        error = "The number of processors of the machine was changed after the snapshot.";
        return false;
    }

    if (ram32 != ramSize || high != highSize || video != vram.size())
    {
        error = "The memory size of the machine was changed after the snapshot (RAM or video memory).";
        return false;
    }

    // диски — обратно из снимка
    for (int d = 0; d < 9; d++)
    {
        if (d == 1 && sharedReady) continue;
        PcDisk& disk = d < 2 ? hdd[d] : scsiDisks[d - 2];
        if (!disk.IsOpen() || disk.path.empty())
        {
            continue;
        }

        std::string path = disk.path;
        std::filesystem::path target = PathOf(path);
        std::filesystem::path copy = folder / (std::filesystem::path("disk" + std::to_string(d)) += target.extension());

        if (!std::filesystem::exists(copy, ec))
        {
            continue;
        }

        const bool volatileWrites = disk.volatileWrites;
        if (disk.readOnly && !volatileWrites)
        {
            error = "Cannot restore the hard disk image: it is read-only.";
            return false;
        }
        disk.Close();

        // замеры (DIMOBOX_DISK_VOLATILE): запись в память — копия из снимка открывается как есть, без копирования
        if (volatileWrites)
        {
            auto u8 = copy.u8string();
            if (!disk.Open(std::string(u8.begin(), u8.end()), false))
            {
                error = "Cannot open the hard disk image from the snapshot.";
                disk.Open(path, false);
                return false;
            }
            continue;
        }

        const bool copied = CopySnapshotDisk(copy, target, error);
        const bool reopened = disk.Open(path, false);

        if (!copied || !reopened)
        {
            error = !copied ? "Cannot restore the hard disk image: " + error :
                "Cannot reopen the restored hard disk image.";
            return false;
        }
    }

    s.usShift = SteadyUs() - savedUs;
    s.pitShift = (int64_t)(pit.Clock() - savedPit);

    // У старых снимков общая папка всегда была на вторичном канале.
    // Переставляем диск до чтения регистров, включая незавершённые PIO/DMA.
    if (sharedReady && sharedOnPrimary != primaryShare) ConnectShared(primaryShare);

    cpu.Snapshot(s);
    pic.Snapshot(s);
    pit.Snapshot(s);
    kbc.Snapshot(s);
    cmos.Snapshot(s);
    vga.Snapshot(s);
    ata.Snapshot(s);
    ata2.Snapshot(s);
    pci.Snapshot(s);
    acpiPm.Snapshot(s);
    lapic.Snapshot(s);

    if (version >= 5)
    {
        SnapshotAps(s);
    }

    ioapic.Snapshot(s);
    hpet.Snapshot(s);
    fwcfg.Snapshot(s);
    ahci.Snapshot(s);
    sb16.Snapshot(s);
    if (version >= 8) scsi.Snapshot(s);
    else scsi.Reset();
    net.Snapshot(s);

    if (version >= 2)
    {
        hda.Snapshot(s);
    }
    else
    {
        hda.Reset();
    }

    bios.Snapshot(s);

    if (version >= 3)
    {
        cirrus.Snapshot(s);
    }

    if (version >= 4 && voodoo.enabled)
    {
        voodoo.Snapshot(s);
    }

    if (version >= 4 && vmsvga.enabled)
    {
        vmsvga.Snapshot(s);
    }

    if (dgpu.enabled)
    {
        dgpu.Snapshot(s);
    }

    // USB-раздел есть, только если контроллер был при сохранении (теперь он включён по умолчанию: старые снимки — без него)
    if (s.saving ? usb.enabled : s.PeekTag(0x55534231))
    {
        usb.Snapshot(s);
    }

    s.Tag(0x4D434831);
    s.Pod(a20Mask);
    s.Pod(port61);
    s.Pod(port92);
    s.Pod(dmaWord);
    s.Pod(dmaCur);
    s.Pod(dmaMode);
    s.Pod(dmaMasked);
    s.Pod(dmaStatus);
    s.Pod(dispiIndex);
    s.Pod(dispi);
    s.Pod(dmaPage);
    s.Pod(dmaMisc);
    s.Pod(dmaFlip);
    s.Pod(postCode);
    s.Pod(lfb);
    s.Pod(config.timeOffset);

    s.Memory(ram, (uint64_t)ramSize + highSize);
    s.Memory(vram.data(), vram.size());

    if (version >= 6) SnapshotSerial(s);
    else ResetSerial();
    if (version >= 7) bios.SnapshotApplet(s);
    else bios.SetApplet(PcBios::Applet::None);
    if (version >= 8 && s.Left())
    {
        s.Tag(0x41544132);
        ata.SnapshotOther(s);
        ata2.SnapshotOther(s);
    }

    if (!s.ok)
    {
        error = "The snapshot file is damaged; the machine will be reset.";
        RequestReset();
        return false;
    }

    // Restoring an existing session is not a cold boot.
    bootHleArmed = false;
#if defined(__ANDROID__)
    showBootHle.store(false, std::memory_order_relaxed);
#endif
    bootHleStats = {};

    // базы устройств из PCI, кэши процессора
    SyncPci();

    for (int i = 0; i < cpuCount; i++)
    {
        cpus[i]->FlushTlb();
        cpus[i]->JitFlush();
    }

    return true;
}
