#include "PcCpu.h"
#include "PcMachine.h"
#include "PcJitTest.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <intrin.h>
#include "PcInt128.h"


// Режим x86-64 (long mode): 64-битный код (CS.L = 1) исполняется здесь; код совместимости
// (32-битный внутри long mode) — обычным 32-битным исполнителем. Регистры общие (g[16]),
// SSE, MMX и x87 работают через общий код с 64-битным декодером ModRM.


namespace
{

    [[noreturn]] void Fault(uint8_t vector)
    {
        throw PcFault{ vector, false, 0 };
    }

    [[noreturn]] void FaultErr(uint8_t vector, uint32_t error)
    {
        throw PcFault{ vector, true, error };
    }

    [[noreturn]] void GP0()
    {
        throw PcFault{ 13, true, 0 };
    }

    [[noreturn]] void UD()
    {
        throw PcFault{ 6, false, 0 };
    }

    bool Canonical(uint64_t a)
    {
        return (uint64_t)((int64_t)(a << 16) >> 16) == a;
    }

    uint64_t Mask(int bits)
    {
        return bits == 64 ? ~0ull : ((1ull << bits) - 1);
    }

    int64_t Sext(uint64_t v, int bits)
    {
        return bits == 64 ? (int64_t)v : ((int64_t)(v << (64 - bits)) >> (64 - bits));
    }

    const uint32_t CF = PcCpu::FlagCF, PF = PcCpu::FlagPF, AF = PcCpu::FlagAF, ZF = PcCpu::FlagZF,
        SF = PcCpu::FlagSF, OF = PcCpu::FlagOF, DF = PcCpu::FlagDF;

    void SZP(int bits, uint64_t res, uint32_t& fl)
    {
        res &= Mask(bits);

        uint8_t low = (uint8_t)res;

        low ^= low >> 4;
        low ^= low >> 2;
        low ^= low >> 1;

        fl = (fl & ~(SF | ZF | PF)) | (res == 0 ? ZF : 0u) | (((res >> (bits - 1)) & 1) ? SF : 0u) | ((low & 1) ? 0u : PF);
    }

    // ADD OR ADC SBB AND SUB XOR CMP
    uint64_t Alu64(int op, int bits, uint64_t a, uint64_t b, uint32_t& fl)
    {
        uint64_t m = Mask(bits);
        uint64_t sign = 1ull << (bits - 1);

        a &= m;
        b &= m;

        uint64_t res;
        bool cf = false, of = false, af = false;

        switch (op)
        {
        case 0: case 2:
        {
            uint64_t carry = (op == 2 && (fl & CF)) ? 1 : 0;

            res = (a + b + carry) & m;
            cf = bits == 64 ? (res < a || (carry && res == a)) : ((a + b + carry) >> bits) != 0;
            of = ((a ^ res) & (b ^ res) & sign) != 0;
            af = ((a ^ b ^ res) & 0x10) != 0;
            break;
        }

        case 3: case 5: case 7:
        {
            uint64_t borrow = (op == 3 && (fl & CF)) ? 1 : 0;

            res = (a - b - borrow) & m;
            cf = a < b || (borrow && a == b);
            of = ((a ^ b) & (a ^ res) & sign) != 0;
            af = ((a ^ b ^ res) & 0x10) != 0;
            break;
        }

        case 1: res = a | b; break;
        case 4: res = a & b; break;
        default: res = a ^ b; break;
        }

        fl = (fl & ~(CF | OF | AF)) | (cf ? CF : 0u) | (of ? OF : 0u) | (af ? AF : 0u);

        SZP(bits, res, fl);

        return res;
    }

    // ROL ROR RCL RCR SHL SHR SAL SAR
    uint64_t Shift64(int kind, int bits, uint64_t v, unsigned count, uint32_t& fl)
    {
        uint64_t m = Mask(bits);

        count &= bits == 64 ? 63 : 31;
        v &= m;

        if (count == 0)
        {
            return v;
        }

        uint64_t res = v;
        bool cf = (fl & CF) != 0;

        switch (kind)
        {
        case 0:
        {
            unsigned c = count % bits;

            res = c ? ((v << c) | (v >> (bits - c))) & m : v;
            cf = res & 1;
            fl = (fl & ~(CF | OF)) | (cf ? CF : 0u) | ((((res >> (bits - 1)) & 1) ^ (cf ? 1 : 0)) ? OF : 0u);
            return res;
        }

        case 1:
        {
            unsigned c = count % bits;

            res = c ? ((v >> c) | (v << (bits - c))) & m : v;
            cf = (res >> (bits - 1)) & 1;
            fl = (fl & ~(CF | OF)) | (cf ? CF : 0u) | ((((res >> (bits - 1)) ^ (res >> (bits - 2))) & 1) ? OF : 0u);
            return res;
        }

        case 2: case 3:
        {
            unsigned c = count % (bits + 1);

            for (unsigned i = 0; i < c; i++)
            {
                if (kind == 2)
                {
                    bool out = (res >> (bits - 1)) & 1;

                    res = ((res << 1) | (cf ? 1 : 0)) & m;
                    cf = out;
                }
                else
                {
                    bool out = res & 1;

                    res = (res >> 1) | ((cf ? 1ull : 0ull) << (bits - 1));
                    cf = out;
                }
            }

            bool of = kind == 2 ? ((((res >> (bits - 1)) & 1) != 0) != cf) : ((((res >> (bits - 1)) ^ (res >> (bits - 2))) & 1) != 0);

            fl = (fl & ~(CF | OF)) | (cf ? CF : 0u) | (of ? OF : 0u);
            return res;
        }

        case 4: case 6:
            res = count >= (unsigned)bits ? 0 : (v << count) & m;
            cf = count <= (unsigned)bits ? ((v >> (bits - count)) & 1) : false;
            fl = (fl & ~(CF | OF | AF)) | (cf ? CF : 0u) | (((((res >> (bits - 1)) & 1) != 0) != cf) ? OF : 0u);
            break;

        case 5:
            res = count >= (unsigned)bits ? 0 : v >> count;
            cf = (v >> (count - 1)) & 1;
            fl = (fl & ~(CF | OF | AF)) | (cf ? CF : 0u) | (((v >> (bits - 1)) & 1) ? OF : 0u);
            break;

        default:
        {
            int64_t s = Sext(v, bits);

            res = (uint64_t)(s >> (count >= (unsigned)bits ? bits - 1 : count)) & m;
            cf = (s >> (count >= (unsigned)bits ? bits - 1 : count - 1)) & 1;
            fl = (fl & ~(CF | OF | AF)) | (cf ? CF : 0u);
            break;
        }
        }

        SZP(bits, res, fl);
        return res;
    }

}



// ============================================================
// Страницы в 4 уровня и память по 64-битным адресам
// ============================================================

uint64_t PcCpu::Walk4(uint64_t lin, bool write, bool user, uint8_t& perm)
{
    uint64_t table = (((uint64_t)cr3High << 32) | cr3) & 0x000FFFFFFFFFF000ull;

    bool nxe = (efer & EferNxe) != 0;
    bool userOk = true, writeOk = true, nx = false;

    auto fault = [&](bool present)
    {
        // пробный обход (JitFill64): без исключения C++ — только отметка
        if (walkProbe)
        {
            walkFailed = true;
            walkError = (present ? 1u : 0u) | (write ? 2u : 0u) | (user ? 4u : 0u);
            return;
        }

        cr2 = (uint32_t)lin;
        cr2High = (uint32_t)(lin >> 32);

        FaultErr(14, (present ? 1u : 0u) | (write ? 2u : 0u) | (user ? 4u : 0u));
    };

    static const int shifts[4] = { 39, 30, 21, 12 };

    uint64_t frame = 0;
    bool dirty = false, global = false;

    for (int level = 0; level < 4; level++)
    {
        uint64_t address = table + ((lin >> shifts[level]) & 0x1FF) * 8;
        uint64_t e;

        // таблицы страниц — в обычном ОЗУ выше 1 МБ: одно чтение 8 байт без проверок PhysRead32
        if (address >= 0x100000 && address + 8 <= m.ramSize)
        {
            std::memcpy(&e, m.ram + address, 8);
        }
        else
        {
            e = ((uint64_t)PhysRead32(address + 4) << 32) | PhysRead32(address);
        }

        uint32_t lo = (uint32_t)e;

        if (!(e & 1))
        {
            fault(false);
            return 0;
        }

        userOk = userOk && (e & 4);
        writeOk = writeOk && (e & 2);
        nx = nx || (nxe && (e >> 63));

        bool large = level > 0 && level < 3 && (e & 0x80);

        if (large)
        {
            if (level == 1) largeGiant = true;
            else largeRegions[((lin >> 21) >> 6) & 63] |= 1ull << ((lin >> 21) & 63);
        }

        if (level == 3 || large)
        {
            if ((user && !userOk) || (write && !writeOk && (user || (cr0 & Cr0WP))))
            {
                fault(true);
                return 0;
            }

            uint32_t updated = lo | 0x20 | (write ? 0x40u : 0u);

            if (updated != lo)
            {
                PteUpdate(address, lo, updated);
            }

            dirty = (updated & 0x40) != 0;
            global = (lo & 0x100) && (cr4 & Cr4PGE);

            uint64_t size = level == 3 ? 0x1000 : (level == 2 ? 0x200000ull : 0x40000000ull);

            frame = (e & 0x000FFFFFFFFFF000ull & ~(size - 1)) | (lin & (size - 1) & ~0xFFFull);
            break;
        }

        if (!(lo & 0x20))
        {
            PteUpdate(address, lo, lo | 0x20);
        }

        table = e & 0x000FFFFFFFFFF000ull;
    }

    perm = (uint8_t)((userOk ? 1 : 0) | (writeOk ? 2 : 0) | (dirty ? 4 : 0) | (nx ? 8 : 0) | (global ? 0x10 : 0));

    return frame | (lin & 0xFFF);
}


uint64_t PcCpu::Translate64(uint64_t lin, bool write, bool user)
{
    if (!(cr0 & Cr0PG))
    {
        return lin;
    }

    if (!Canonical(lin))
    {
        GP0();
    }

    uint64_t page = lin >> 12;
    Tlb64& e = tlb64[page & (Tlb64Size - 1)];

    if (e.tag == page + 1)
    {
        bool ok = !(user && !(e.perm & 1)) &&
            !(write && ((!(e.perm & 2) && (user || (cr0 & Cr0WP))) || !(e.perm & 4)));

        if (ok)
        {
            return e.frame | (lin & 0xFFF);
        }
    }

    uint8_t perm;
    uint64_t phys = Walk4(lin, write, user, perm);

    if (walkFailed)
    {
        return 0;
    }

    e.tag = page + 1;
    e.frame = phys & ~0xFFFull;
    e.perm = perm;
    if (!(perm & 0x10))
        nonGlobalTlb64[(page & (Tlb64Size - 1)) >> 6] |= 1ull << (page & 63);

    return phys;
}


// INVLPG: адрес может лежать в большой странице (2 МБ) — Linux для неё делает один INVLPG на всю страницу,
// а TLB хранит её кусками по 4 КБ: сбросить все записи этих 2 МБ (раньше устаревшие куски жили до смены CR3;
// с PTI она была на каждом системном вызове, без PTI — падали программы)
void PcCpu::Invlpg64(uint64_t lin)
{
    uint64_t region = lin >> 21;

    // кэш возвратов JIT: продолжения могли вести на старое отображение
    std::memset(jitRsb, 0, sizeof(jitRsb));

    // обычная страница 4 КБ (в этой области больших страниц в TLB не было): одна запись. Ядро Windows сбрасывает
    // диапазоны по странице (сотни INVLPG подряд) — полный обход стоил ~50 мкс на команду
    if (!largeGiant && !((largeRegions[(region >> 6) & 63] >> (region & 63)) & 1))
    {
        uint64_t page = lin >> 12;
        int i = (int)(page & (Tlb64Size - 1));
        int h = (int)(page & (HostPages64 - 1));    // кэш страниц хоста шире TLB

        if (tlb64[i].tag == page + 1) tlb64[i].tag = 0;
        if (read64[h].tag && ((read64[h].tag & ~(1ull << 63)) - 1) == page) read64[h].tag = 0;
        if (write64[h].tag && ((write64[h].tag & ~(1ull << 63)) - 1) == page) write64[h].tag = 0;

        tlb[(page & 0xFFFFF) & (TlbSize - 1)].tag = 0;
        ForgetPage((uint32_t)lin & ~0xFFFu);
        fetchLin64 = ~0ull;
        fetchLin = 0xFFFFFFFF;
        return;
    }

    for (int i = 0; i < Tlb64Size; i++)
    {
        if (tlb64[i].tag && ((tlb64[i].tag - 1) >> 9) == region)
        {
            tlb64[i].tag = 0;
        }
    }

    for (int i = 0; i < HostPages64; i++)
    {
        if (read64[i].tag && (((read64[i].tag & ~(1ull << 63)) - 1) >> 9) == region)
        {
            read64[i].tag = 0;
        }

        if (write64[i].tag && (((write64[i].tag & ~(1ull << 63)) - 1) >> 9) == region)
        {
            write64[i].tag = 0;
        }
    }

    uint32_t base = (uint32_t)lin & ~0x1FFFFFu;

    for (uint32_t k = 0; k < 512; k++)
    {
        uint32_t page = base + (k << 12);

        tlb[(page >> 12) & (TlbSize - 1)].tag = 0;
        ForgetPage(page);
    }

    fetchLin64 = ~0ull;
    fetchLin = 0xFFFFFFFF;
}


void PcCpu::Cache64(uint64_t lin, uint64_t phys, bool write)
{
    if (!(cr0 & Cr0PG))
    {
        return;
    }

    uint64_t page = phys & ~0xFFFull;
    uint8_t* host = nullptr;
    static const bool slowInterpWrites = []()
    {
        char* value = nullptr;
        _dupenv_s(&value, nullptr, "DIMOBOX_NOINTERPWRITE64");
        const bool off = value && value[0] == '1';
        free(value);
        return off;
    }();

    // Состояние 2 означает, что блоки страницы удалены, а новые не создаются.
    // В 32-битном пути такие страницы тоже можно писать напрямую.
    auto blocksWrite = [&](uint8_t state)
    {
        return state == 1 || (state == 2 && slowInterpWrites);
    };

    if (page >> 32)
    {
        host = m.HighPtr(page);

        // страница выше 4 ГБ с переведённым кодом: запись — медленным путём (сброс блоков)
        if (host && write)
        {
            uint64_t off = (uint64_t)(host - m.ram);

            if (off < jitHostLimit && blocksWrite(jitCode[off >> 12]))
            {
                return;
            }

            if ((off >> 12) < jitForeign.size() && jitForeign[off >> 12])
            {
                return;
            }
        }
    }
    else if (m.IsFast((uint32_t)page) && m.IsFast((uint32_t)page + 0xFFF))
    {
        // страница с переведённым кодом: запись — медленным путём (сброс блоков JIT)
        if (write && (page >> 12) < jitCode.size() && blocksWrite(jitCode[page >> 12]))
        {
            return;
        }

        // SMP: блоки другого процессора
        if (write && (page >> 12) < jitForeign.size() && jitForeign[page >> 12])
        {
            return;
        }

        host = m.ram + page;
    }
    else if ((uint32_t)page >= m.ramSize)
    {
        host = m.DirectVram((uint32_t)page);
    }

    if (host)
    {
        uint32_t index = (uint32_t)(lin >> 12) & (HostPages64 - 1);
        HostPage64& e = (write ? write64 : read64)[index];

        if (dirty64Count < DirtyMax64) dirty64[dirty64Count] = (uint16_t)(index | (write ? 0x1000 : 0));
        if (dirty64Count <= DirtyMax64) dirty64Count++;

        e.tag = Tag64(lin);
        if (write) IndexWrite(index, host);
        e.host = (uint8_t*)((uintptr_t)host - (uintptr_t)(lin & ~0xFFFull));     // поправка (как в QEMU): хост = адрес + поправка
    }
}


// чтение/запись по линейному адресу: сначала кэш страниц хоста, иначе обход таблиц (и заполнение кэша)
uint64_t PcCpu::ReadPhys64Slow(uint64_t lin, bool write)
{
    uint64_t phys = Translate64(lin, write, cpl == 3);

    Cache64(lin, phys, write);
    return phys;
}


uint8_t PcCpu::Lin8(uint64_t lin)
{
    if (lockTx) return (uint8_t)LockRead(lin, 1, true);

    if (uint8_t* p = Host64(read64, lin)) return *p;

    return PhysRead8(ReadPhys64Slow(lin, false));
}

uint16_t PcCpu::Lin16(uint64_t lin)
{
    if (lockTx) return (uint16_t)LockRead(lin, 2, true);

    if ((lin & 0xFFF) <= 0xFFE)
    {
        if (uint8_t* p = Host64(read64, lin)) { uint16_t v; std::memcpy(&v, p, 2); return v; }

        return PhysRead16(ReadPhys64Slow(lin, false));
    }

    return (uint16_t)(Lin8(lin) | (Lin8(lin + 1) << 8));
}

uint32_t PcCpu::Lin32(uint64_t lin)
{
    if (lockTx) return (uint32_t)LockRead(lin, 4, true);

    if ((lin & 0xFFF) <= 0xFFC)
    {
        if (uint8_t* p = Host64(read64, lin)) { uint32_t v; std::memcpy(&v, p, 4); return v; }

        return PhysRead32(ReadPhys64Slow(lin, false));
    }

    return (uint32_t)Lin16(lin) | ((uint32_t)Lin16(lin + 2) << 16);
}

uint64_t PcCpu::Lin64(uint64_t lin)
{
    if (lockTx) return (uint64_t)LockRead(lin, 8, true);

    if ((lin & 0xFFF) <= 0xFF8)
    {
        if (uint8_t* p = Host64(read64, lin)) { uint64_t v; std::memcpy(&v, p, 8); return v; }
    }

    return (uint64_t)Lin32(lin) | ((uint64_t)Lin32(lin + 4) << 32);
}

void PcCpu::LinW8(uint64_t lin, uint8_t v)
{
    if (lockTx && LockWrite(lin, 1, v)) return;

    if (uint8_t* p = Host64(write64, lin)) { *p = v; return; }

    PhysWrite8(ReadPhys64Slow(lin, true), v);
}

void PcCpu::LinW16(uint64_t lin, uint16_t v)
{
    if (lockTx && LockWrite(lin, 2, v)) return;

    if ((lin & 0xFFF) <= 0xFFE)
    {
        if (uint8_t* p = Host64(write64, lin)) { std::memcpy(p, &v, 2); return; }

        PhysWrite16(ReadPhys64Slow(lin, true), v);
        return;
    }

    Translate64(lin + 1, true, cpl == 3);
    LinW8(lin, (uint8_t)v);
    LinW8(lin + 1, (uint8_t)(v >> 8));
}

void PcCpu::LinW32(uint64_t lin, uint32_t v)
{
    if (lockTx && LockWrite(lin, 4, v)) return;

    if ((lin & 0xFFF) <= 0xFFC)
    {
        if (uint8_t* p = Host64(write64, lin)) { std::memcpy(p, &v, 4); return; }

        PhysWrite32(ReadPhys64Slow(lin, true), v);
        return;
    }

    Translate64(lin + 3, true, cpl == 3);
    LinW16(lin, (uint16_t)v);
    LinW16(lin + 2, (uint16_t)(v >> 16));
}

void PcCpu::LinW64(uint64_t lin, uint64_t v)
{
    if (lockTx && LockWrite(lin, 8, v)) return;

    if ((lin & 0xFFF) <= 0xFF8)
    {
        if (uint8_t* p = Host64(write64, lin)) { std::memcpy(p, &v, 8); return; }
    }

    Translate64(lin + 7, true, cpl == 3);
    LinW32(lin, (uint32_t)v);
    LinW32(lin + 4, (uint32_t)(v >> 32));
}


void PcCpu::FillFetch64(uint64_t rip)
{
    if (!Canonical(rip))
    {
        GP0();
    }

    uint64_t phys = Translate64(rip, false, cpl == 3);

    // NX: пусть исключение выдаст интерпретатор
    if ((cr0 & Cr0PG) && (tlb64[(rip >> 12) & (Tlb64Size - 1)].perm & 8))
    {
        return;
    }

    uint64_t page = phys & ~0xFFFull;

    if (!(page >> 32) && m.IsFast((uint32_t)page) && m.IsFast((uint32_t)page + 0xFFF))
    {
        fetchLin64 = rip & ~0xFFFull;
        fetchHost64 = m.ram + page;
    }
}


uint8_t PcCpu::FetchSlow64(uint64_t rip)
{
    if (!Canonical(rip))
    {
        GP0();
    }

    uint64_t phys = Translate64(rip, false, cpl == 3);

    // запрет исполнения (NX)
    if ((cr0 & Cr0PG) && (tlb64[(rip >> 12) & (Tlb64Size - 1)].perm & 8))
    {
        cr2 = (uint32_t)rip;
        cr2High = (uint32_t)(rip >> 32);
        FaultErr(14, 0x11u | (cpl == 3 ? 4u : 0u));
    }

    uint64_t page = phys & ~0xFFFull;
    uint8_t* host = nullptr;

    if (page >> 32)
    {
        host = m.HighPtr(page);
    }
    else if (m.IsFast((uint32_t)page) && m.IsFast((uint32_t)page + 0xFFF))
    {
        host = m.ram + page;
    }

    SetRip(rip + 1);

    if (host)
    {
        fetchLin64 = rip & ~0xFFFull;
        fetchHost64 = host;
        return host[rip & 0xFFF];
    }

    return PhysRead8(phys);
}



// ============================================================
// Прерывания в long mode
// ============================================================

void PcCpu::InterruptLong(uint8_t vector, IntSource source, bool hasError, uint32_t error)
{
    uint64_t idt = ((uint64_t)idtBaseHigh << 32) | idtBase;

    // отладка: исключения кольца 3 (кроме #PF) в журнал — DIMOBOX_TRACE_UEXC=1 (поиск 0xc0000005 в процессах)
    static const bool traceUexc = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_TRACE_UEXC"); bool r = v && v[0] == '1'; free(v); return r; }();
    static int uexcCount = 0;

    if (traceUexc && pcTrace && cpl == 3 && source == IntSource::Exception && vector != 14 && uexcCount < 400)
    {
        uexcCount++;
        fprintf(pcTrace, "uexc v%u err %X cs %04X rip %016llX rsp %016llX cr2 %08X%08X\n", vector, hasError ? error : 0,
            seg[CS].sel, (unsigned long long)Rip(), (unsigned long long)g[ESP], cr2High, cr2);
        fflush(pcTrace);
    }

    if ((uint32_t)vector * 16 + 15 > idtLimit)
    {
        FaultErr(13, (uint32_t)vector * 8 + 2);
    }

    uint64_t lo;
    uint32_t high;

    {
        SystemAccess system(*this);

        lo = Lin64(idt + (uint64_t)vector * 16);
        high = Lin32(idt + (uint64_t)vector * 16 + 8);
    }

    int type = (int)((lo >> 40) & 0xF);
    int dpl = (int)((lo >> 45) & 3);

    if ((type != 0xE && type != 0xF) || !((lo >> 47) & 1))
    {
        FaultErr((lo >> 47) & 1 ? 13 : 11, (uint32_t)vector * 8 + 2);
    }

    if (source == IntSource::Software && dpl < cpl)
    {
        FaultErr(13, (uint32_t)vector * 8 + 2);
    }

    uint16_t selector = (uint16_t)(lo >> 16);
    uint64_t offset = (lo & 0xFFFF) | ((lo >> 32) & 0xFFFF0000ull) | ((uint64_t)high << 32);
    int ist = (int)((lo >> 32) & 7);

    PcDesc d;

    if ((selector & 0xFFFC) == 0 || !ReadDesc(selector, d) || !d.Present())
    {
        FaultErr(13, selector & 0xFFFC);
    }

    int newCpl = d.Dpl();

    uint64_t oldRsp = g[ESP];
    uint16_t oldSs = seg[SS].sel;
    uint16_t oldCs = seg[CS].sel;
    uint64_t oldRip = Rip();
    uint32_t oldFlags = GetFlags();

    uint64_t rsp = oldRsp;

    // стек из TSS: при смене кольца или по IST. TSS читается с правами системы (как у процессора), иначе
    // прерывание из кольца 3 давало #PF на странице TSS ядра -> двойная -> тройная ошибка (Windows 7 x64)
    uint64_t tss = ((uint64_t)trBaseHigh << 32) | tr.base;
    int savedCpl = cpl;

    cpl = 0;

    try
    {
        if (ist)
        {
            rsp = Lin64(tss + 0x24 + (uint64_t)(ist - 1) * 8);
        }
        else if (newCpl < savedCpl)
        {
            rsp = Lin64(tss + 4 + (uint64_t)newCpl * 8);
        }
    }
    catch (...)
    {
        cpl = savedCpl;
        throw;
    }

    rsp &= ~0xFull;

    cpl = newCpl;       // запись в стек ядра — с правами нового кольца

    auto push = [&](uint64_t v)
    {
        rsp -= 8;
        LinW64(rsp, v);
    };

    try
    {
        push(oldSs);
        push(oldRsp);
        push(oldFlags);
        push(oldCs);
        push(oldRip);

        if (hasError)
        {
            push(error);
        }
    }
    catch (...)
    {
        cpl = savedCpl;
        throw;
    }

    CacheFromDesc(seg[CS], (uint16_t)((selector & 0xFFFC) | newCpl), d);

    if (newCpl != savedCpl)
    {
        // SS в 64-битном режиме — нулевой с RPL нового кольца
        PcSegment& ss = seg[SS];

        ss.sel = (uint16_t)newCpl;
        ss.base = 0;
        ss.limit = 0xFFFFFFFF;
        ss.valid = true;
        ss.readable = ss.writable = true;
        ss.lo = 0;
        ss.hi = 0xFFFFFFFF;
        ss.big = true;
        ss.code64 = false;
    }

    eflags &= ~(FlagTF | FlagNT | FlagRF | FlagVM);

    if (type == 0xE)
    {
        eflags &= ~FlagIF;
    }

    g[ESP] = rsp;
    SetRip(offset);

    fetchLin = 0xFFFFFFFF;
    fetchLin64 = ~0ull;
    halted = false;
}



// ============================================================
// Декодер ModRM для общих частей (SSE, x87, MMX)
// ============================================================

// Операнд целиком на проверенной странице кода — одна загрузка вместо 2–8
// вызовов Fetch64. При пересечении границы сохраняем порядок байтов и #PF/NX.
template<class T>
static inline T FetchImm64(PcCpu& cpu)
{
    const uint64_t ip = cpu.Rip();
    const unsigned offset = (unsigned)(ip & 4095);
    if ((ip & ~0xFFFull) == cpu.fetchLin64 && offset <= 4096 - sizeof(T))
    {
        T value;
        std::memcpy(&value, cpu.fetchHost64 + offset, sizeof(value));
        cpu.SetRip(ip + sizeof(value));
        return value;
    }
    uint64_t value = 0;
    for (size_t i = 0; i < sizeof(T); i++)
    {
        value |= uint64_t(cpu.Fetch64()) << (8 * i);
    }
    return (T)value;
}

void PcCpu::DecodeModRM64(ModRM& mr)
{
    uint8_t b = Fetch64();

    mr.mod = b >> 6;
    mr.reg = (uint8_t)(((b >> 3) & 7) | ((rex & 4) ? 8 : 0));
    mr.rm = (uint8_t)(b & 7);

    if (mr.mod == 3)
    {
        mr.isReg = true;
        mr.rm = (uint8_t)(mr.rm | ((rex & 1) ? 8 : 0));
        return;
    }

    mr.isReg = false;

    uint64_t ea = 0;
    bool ripRelative = false;

    if (mr.rm == 4)
    {
        uint8_t sib = Fetch64();
        int scale = sib >> 6;
        int index = ((sib >> 3) & 7) | ((rex & 2) ? 8 : 0);
        int base = (sib & 7) | ((rex & 1) ? 8 : 0);

        if (index != 4)
        {
            ea += g[index] << scale;
        }

        if ((base & 7) == 5 && mr.mod == 0)
        {
            ea += (uint64_t)(int64_t)(int32_t)FetchImm64<uint32_t>(*this);
        }
        else
        {
            ea += g[base];
        }
    }
    else if (mr.rm == 5 && mr.mod == 0)
    {
        ripRelative = true;
    }
    else
    {
        ea += g[mr.rm | ((rex & 1) ? 8 : 0)];
    }

    if (mr.mod == 1)
    {
        ea += (uint64_t)(int64_t)(int8_t)Fetch64();
    }
    else if (mr.mod == 2 || ripRelative)
    {
        uint32_t d = FetchImm64<uint32_t>(*this);

        ea += (uint64_t)(int64_t)(int32_t)d;
    }

    if (ripRelative)
    {
        ea += Rip() + (uint64_t)ripExtra;
    }

    if (!ad32)
    {
        // 67h: 32-битный адрес
        ea &= 0xFFFFFFFF;
    }

    if (segOverride == FS)
    {
        ea += fsBase;
    }
    else if (segOverride == GS)
    {
        ea += gsBase;
    }

    mr.seg = Seg64;
    mr.off = (uint32_t)ea;
    memHigh = ea & 0xFFFFFFFF00000000ull;
}



// ============================================================
// 64-битное исполнение
// ============================================================

// Run a single page-bounded portion of a repeated memory operation.
// Only consume existing translations. A miss goes through the original
// instruction for one element, preserving fault order and page A/D bits.
bool PcCpu::BootString64(uint8_t code, int bytes, uint8_t repeat)
{
    const uint64_t di = g[EDI], si = g[ESI];
    const unsigned kind = code & ~1u;
    const bool copy = kind == 0xA4, fill = kind == 0xAA, compare = kind == 0xA6;
    if (!copy && !fill && !compare && kind != 0xAE) return false;
    const bool useSource = copy || compare;
    const bool write = copy || fill;
    if (!Canonical(di) || (useSource && !Canonical(si))) return false;

    const bool backwards = (eflags & DF) != 0;
    if (backwards && !write) return false;
    auto available = [&](uint64_t address) -> size_t {
        const size_t off = address & 4095;
        if (off + bytes > 4096) return 0;
        return backwards ? 1 + off / bytes : (4096 - off) / bytes;
    };
    size_t n = available(di);
    if (useSource)
    {
        const size_t avail = available(si);
        if (avail < n) n = avail;
    }
    if (g[ECX] < n) n = (size_t)g[ECX];
    size_t len = n * bytes;
    if (len < 32) return false;
    const uint64_t retreat = backwards ? len - bytes : 0;
    uint8_t* dst = Host64(write ? write64 : read64, di - retreat);
    const uint8_t* src = useSource ? Host64(read64, si - retreat) : nullptr;
    auto direct = [&](const uint8_t* p) {
        if (!p) return false;
        if (m.TotalRam() >= len && (uintptr_t)p - (uintptr_t)m.ram <= m.TotalRam() - len)
            return true;
        // Only a cached mapping of the plain linear framebuffer. Never bypass
        // banked VGA, GPU commands, device registers or an active blitter.
        if (!m.config.fastMode || !write || !m.vga.vbe.enabled || m.cirrus.enabled ||
            m.vmsvga.enabled || m.virtioGpu.enabled || m.dgpu.enabled || m.voodoo.enabled)
            return false;
        const uintptr_t off = (uintptr_t)p - (uintptr_t)m.vram.data();
        return m.vram.size() >= len && off <= m.vram.size() - len &&
            m.DirectVram(m.lfb + (uint32_t(off) & ~4095u)) == p - (off & 4095);
    };
    if (!direct(dst) || (useSource && !direct(src))) return false;

    if (copy)
    {
        // Overlap in the direction of travel propagates the initial pattern.
        // A partial element still needs the exact scalar read/write order.
        const uintptr_t gap = backwards ? uintptr_t(src) - uintptr_t(dst) : uintptr_t(dst) - uintptr_t(src);
        if (gap && gap < len)
        {
            if (gap % bytes) return false;
            size_t done = gap;
            if (backwards) std::memcpy(dst + len - gap, src + len - gap, gap);
            else std::memcpy(dst, src, gap);
            while (done < len)
            {
                const size_t more = std::min(done, len - done);
                if (backwards) std::memcpy(dst + len - done - more, dst + len - more, more);
                else std::memcpy(dst + done, dst, more);
                done += more;
            }
        }
        else std::memmove(dst, src, len);
        m.bootHleStats.copyBytes += len;
    }
    else if (fill)
    {
        const uint64_t pattern = g[EAX];
        if (bytes == 1 || (pattern & Mask(bytes * 8)) == (0x0101010101010101ull * uint8_t(pattern) & Mask(bytes * 8)))
            std::memset(dst, uint8_t(pattern), len);
        else
        {
            std::memcpy(dst, &pattern, bytes);
            for (size_t step = bytes; step < len; step *= 2)
                std::memcpy(dst + step, dst, step < len - step ? step : len - step);
        }
        m.bootHleStats.fillBytes += len;
    }
    else
    {
        // Find the last element actually consumed, including the first one
        // that terminates the repeat. Reconstruct flags once, at guest width.
        uint64_t lhs = 0, rhs = 0;
        if (compare && repeat == 0xF3 && !std::memcmp(src, dst, len))
        {
            // Equal operands always give the same SUB flags.
        }
        else if (!compare && repeat == 0xF2 && bytes == 1)
        {
            lhs = uint8_t(g[EAX]);
            if (auto* hit = static_cast<uint8_t*>(std::memchr(dst, int(lhs), len)))
                n = len = size_t(hit - dst) + 1;
            rhs = dst[len - 1];
        }
        else
        {
            auto scan = [&](auto zero) {
                using T = decltype(zero);
                T a = T(g[EAX]), b = 0;
                for (size_t i = 0; i < n; ++i)
                {
                    if (compare) std::memcpy(&a, src + i * sizeof(T), sizeof(T));
                    std::memcpy(&b, dst + i * sizeof(T), sizeof(T));
                    if ((a == b) != (repeat == 0xF3)) { n = i + 1; break; }
                }
                len = n * sizeof(T);
                lhs = a;
                rhs = b;
            };
            if (bytes == 1) scan(uint8_t{});
            else if (bytes == 2) scan(uint16_t{});
            else if (bytes == 4) scan(uint32_t{});
            else scan(uint64_t{});
        }
        Alu64(7, bytes * 8, lhs, rhs, eflags);
        m.bootHleStats.scanBytes += len;
    }
    const uint64_t delta = backwards ? 0ull - uint64_t(len) : uint64_t(len);
    if (useSource) g[ESI] += delta;
    g[EDI] += delta;
    g[ECX] -= n;
    return true;
}

void PcCpu::Execute64()
{
    // префиксы
    bool p66 = false;
    bool a32 = false;
    uint8_t repeat = 0;
    uint8_t op = 0;

    segOverride = -1;
    rex = 0;

    if (lockTx)
    {
        lockTx = false;
        lockHost = nullptr;
    }

    for (int n = 0; ; n++)
    {
        if (n > 14)
        {
            GP0();
        }

        op = Fetch64();

        switch (op)
        {
        case 0x66: p66 = true; rex = 0; continue;
        case 0x67: a32 = true; rex = 0; continue;
        case 0x26: case 0x2E: case 0x36: case 0x3E: rex = 0; continue;
        case 0x64: segOverride = FS; rex = 0; continue;
        case 0x65: segOverride = GS; rex = 0; continue;
        case 0xF0: rex = 0; lockTx = smp; continue;
        case 0xF2: case 0xF3: repeat = op; rex = 0; continue;
        default: break;
        }

        if ((op & 0xF0) == 0x40)
        {
            rex = op;
            continue;
        }

        break;
    }

    bool W = (rex & 8) != 0;

    // отладка SMP (DIMOBOX_LOCKSTAT=1): какие LOCK-команды выполняет интерпретатор — опкод, следующий байт, размер
    if (lockTx)
    {
        static const bool lockStat = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_LOCKSTAT"); bool r = v != nullptr; free(v); return r; }();

        if (lockStat)
        {
            static uint64_t counts[0x1200] = {};
            static uint64_t total = 0;
            int next = DebugByte64(Rip());
            int key = (op << 4) | ((next >= 0 ? (next >> 3) & 7 : 0) << 1) | (W ? 1 : 0);

            if (op == 0x0F && next >= 0)
            {
                key = 0x1000 + ((next & 0xFF) << 1) + (W ? 1 : 0);
            }

            counts[key]++;

            if (++total % 500000 == 0)
            {
                std::printf("lockstat:");

                for (int t = 0; t < 8; t++)
                {
                    int best = 0;

                    for (int i = 1; i < 0x1200; i++) if (counts[i] > counts[best]) best = i;

                    std::printf(" %04X=%llu", best, (unsigned long long)counts[best]);
                    counts[best] = 0;
                }

                std::printf("\n");
            }
        }
    }

    {
        static const bool stat = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_JITSTAT"); bool r = v && v[0] == '1'; free(v); return r; }();

        if (stat)
        {
            uint64_t at = Rip();
            int code = op;

            if (op == 0x0F && (at & ~0xFFFull) == fetchLin64)
            {
                code = 0x100 | fetchHost64[at & 0xFFF];
            }

            PcJitStatOp64(code, jitFromFail != 0);
            jitFromFail = 0;

            {
                extern void PcJitStatPage64(uint64_t page);
                uint64_t page = at >> 12;
                bool only = false;

                if ((at & ~0xFFFull) == fetchLin64 && fetchHost64 >= m.ram && fetchHost64 < m.ram + m.ramSize)
                {
                    uint64_t physPage = (uint64_t)(fetchHost64 - m.ram) >> 12;
                    only = physPage < jitCode.size() && jitCode[physPage] == 2;
                }

                // DIMOBOX_STATOP=F7 (или 17E для 0F 7E): страницы и адреса только этой команды
                static const int statOp = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_STATOP"); int r = v ? (int)std::strtol(v, nullptr, 16) : -1; free(v); return r; }();

                if (statOp < 0 || statOp == code)
                {
                    PcJitStatPage64(page | (only ? (1ull << 63) : 0));
                }

                if (statOp == code)
                {
                    extern void PcJitStatRip64(uint64_t rip);
                    PcJitStatRip64(at);
                }
            }
        }
    }
    int osz = W ? 64 : (p66 ? 16 : 32);
    int obytes = osz / 8;

    // общие части (SSE, x87) пользуются этими полями
    ad32 = !a32;            // здесь ad32 = «64-битный адрес» для DecodeModRM64
    op32 = !p66;
    prefix66 = p66;
    repPrefix = repeat;

    // ---- регистры ----
    auto getR = [&](int bits, int i) -> uint64_t
    {
        if (bits == 8 && !rex && i >= 4 && i < 8)
        {
            return (g[i - 4] >> 8) & 0xFF;
        }

        return g[i] & Mask(bits);
    };

    auto setR = [&](int bits, int i, uint64_t v)
    {
        switch (bits)
        {
        case 8:
            if (!rex && i >= 4 && i < 8)
            {
                g[i - 4] = (g[i - 4] & ~0xFF00ull) | ((v & 0xFF) << 8);
            }
            else
            {
                g[i] = (g[i] & ~0xFFull) | (v & 0xFF);
            }
            break;

        case 16: g[i] = (g[i] & ~0xFFFFull) | (v & 0xFFFF); break;
        case 32: g[i] = (uint32_t)v; break;
        default: g[i] = v; break;
        }
    };

    // ---- память ----
    auto rd = [&](uint64_t lin, int bits) -> uint64_t
    {
        switch (bits)
        {
        case 8: return Lin8(lin);
        case 16: return Lin16(lin);
        case 32: return Lin32(lin);
        default: return Lin64(lin);
        }
    };

    auto wr = [&](uint64_t lin, int bits, uint64_t v)
    {
        switch (bits)
        {
        case 8: LinW8(lin, (uint8_t)v); break;
        case 16: LinW16(lin, (uint16_t)v); break;
        case 32: LinW32(lin, (uint32_t)v); break;
        default: LinW64(lin, v); break;
        }
    };

    auto fetch = [&](int bytes) -> uint64_t
    {
        switch (bytes)
        {
        case 1: return Fetch64();
        case 2: return FetchImm64<uint16_t>(*this);
        case 4: return FetchImm64<uint32_t>(*this);
        default: return FetchImm64<uint64_t>(*this);
        }
    };

    // непосредственное: до 32 бит со знаковым расширением (у MOV r64, imm64 — отдельно)
    auto imm = [&](int bits) -> uint64_t
    {
        if (bits == 8) return (uint64_t)(int64_t)(int8_t)fetch(1);
        if (bits == 16) return (uint64_t)(int64_t)(int16_t)fetch(2);
        return (uint64_t)(int64_t)(int32_t)fetch(4);
    };

    struct Operand
    {
        bool isReg;
        int reg;
        int rm;
        uint64_t lin;
    };

    // ModRM: extra — сколько байтов непосредственного идёт после (для адресов от RIP)
    auto modrm = [&](int extra) -> Operand
    {
        ripExtra = extra;

        ModRM mr;

        DecodeModRM64(mr);

        ripExtra = 0;

        return { mr.isReg, mr.reg, mr.rm, memHigh + mr.off };
    };

    auto rdOp = [&](const Operand& o, int bits) { return o.isReg ? getR(bits, o.rm) : rd(o.lin, bits); };
    auto wrOp = [&](const Operand& o, int bits, uint64_t v) { if (o.isReg) setR(bits, o.rm, v); else wr(o.lin, bits, v); };

    // ---- стек ----
    auto push = [&](uint64_t v, int bytes)
    {
        uint64_t rsp = g[ESP] - (uint64_t)bytes;

        wr(rsp, bytes * 8, v);
        g[ESP] = rsp;
    };

    auto pop = [&](int bytes) -> uint64_t
    {
        uint64_t v = rd(g[ESP], bytes * 8);

        g[ESP] += (uint64_t)bytes;
        return v;
    };

    int stackBytes = p66 ? 2 : 8;

    auto jump = [&](uint64_t target)
    {
        if (!Canonical(target))
        {
            GP0();
        }

        SetRip(target);
    };

    auto cond = [&](int c) -> bool
    {
        bool r;

        switch (c >> 1)
        {
        case 0: r = (eflags & OF) != 0; break;
        case 1: r = (eflags & CF) != 0; break;
        case 2: r = (eflags & ZF) != 0; break;
        case 3: r = (eflags & (CF | ZF)) != 0; break;
        case 4: r = (eflags & SF) != 0; break;
        case 5: r = (eflags & PF) != 0; break;
        case 6: r = ((eflags & SF) != 0) != ((eflags & OF) != 0); break;
        default: r = (eflags & ZF) || (((eflags & SF) != 0) != ((eflags & OF) != 0)); break;
        }

        return (c & 1) ? !r : r;
    };

    auto loadSeg = [&](int s, uint16_t sel)
    {
        PcSegment& sg = seg[s];

        if ((sel & 0xFFFC) == 0)
        {
            if (s == SS && cpl == 3)
            {
                GP0();
            }

            sg.sel = sel;
            sg.base = 0;
            sg.valid = s == SS;
            sg.readable = sg.writable = true;
            sg.lo = 0;
            sg.hi = 0xFFFFFFFF;
            sg.code64 = false;

            if (s == FS) fsBase = 0;
            if (s == GS) gsBase = 0;
            return;
        }

        PcDesc d;

        if (!ReadDesc(sel, d))
        {
            FaultErr(13, sel & 0xFFFC);
        }

        if (!d.Present())
        {
            FaultErr(s == SS ? 12 : 11, sel & 0xFFFC);
        }

        CacheFromDesc(sg, sel, d);

        if (s == FS) fsBase = d.Base();
        if (s == GS) gsBase = d.Base();
    };

    auto loadCs = [&](uint16_t sel, int newCpl)
    {
        PcDesc d;

        if ((sel & 0xFFFC) == 0 || !ReadDesc(sel, d) || !d.Present())
        {
            FaultErr(13, sel & 0xFFFC);
        }

        CacheFromDesc(seg[CS], (uint16_t)((sel & 0xFFFC) | newCpl), d);
        cpl = newCpl;
        fetchLin = 0xFFFFFFFF;
        fetchLin64 = ~0ull;
    };

    // строковые операции: адреса RSI/RDI (или ESI/EDI с 67h), счётчик RCX
    auto addrMask = [&]() -> uint64_t { return a32 ? 0xFFFFFFFFull : ~0ull; };

    auto srcBase = [&]() -> uint64_t { return segOverride == FS ? fsBase : (segOverride == GS ? gsBase : 0); };

    auto stringOp = [&](uint8_t code)
    {
        int bits = (code & 1) ? osz : 8;
        int bytes = bits / 8;
        int64_t step = (eflags & DF) ? -bytes : bytes;
        uint64_t am = addrMask();

        auto count = [&]() -> uint64_t { return g[ECX] & am; };

        if (repeat && count() == 0)
        {
            return;
        }

        const bool bulk = repeat && !a32 && !smp && !lockTx && !watchPhys &&
            !(eflags & FlagTF) && segOverride < 0 &&
            (m.BootHleActive() || (m.config.fastMode && m.cpuCount == 1 && !m.hv)) &&
            (!(eflags & DF) || (code & 0xFE) == 0xA4 || (code & 0xFE) == 0xAA) &&
            ((code & 0xFE) == 0xA4 || (code & 0xFE) == 0xAA ||
             (code & 0xFE) == 0xA6 || (code & 0xFE) == 0xAE);
        bool primed = false;
        uint64_t retryAt = count();
        for (;;)
        {
            uint64_t si = g[ESI] & am, di = g[EDI] & am;

            if (bulk && count() >= 4 && count() == retryAt)
            {
                if (BootString64(code, bytes, repeat))
                {
                    const bool comparing = (code & 0xFE) == 0xA6 || (code & 0xFE) == 0xAE;
                    if (!count() || (comparing && ((repeat == 0xF3) != ((eflags & ZF) != 0)))) return;
                    primed = false;
                    retryAt = count();
                    continue;
                }
                // Retry a cold translation after one normal access. A run
                // that still cannot be batched stays scalar until a new page.
                if (!primed) retryAt = count() - 1;
                else
                {
                    auto toBoundary = [&](uint64_t addr) {
                        return step < 0 ? (addr & 4095) / bytes + 1 : (4096 - (addr & 4095) + bytes - 1) / bytes;
                    };
                    uint64_t skip = toBoundary(di);
                    if (code <= 0xA7)
                    {
                        const uint64_t source = toBoundary(si);
                        if (source < skip) skip = source;
                    }
                    retryAt = skip < count() ? count() - skip : 0;
                }
                primed = !primed;
            }

            switch (code)
            {
            case 0xA4: case 0xA5: wr(di, bits, rd(srcBase() + si, bits)); g[ESI] = (g[ESI] & ~am) | ((si + step) & am); g[EDI] = (g[EDI] & ~am) | ((di + step) & am); break;
            case 0xAA: case 0xAB: wr(di, bits, getR(bits, EAX)); g[EDI] = (g[EDI] & ~am) | ((di + step) & am); break;
            case 0xAC: case 0xAD: setR(bits, EAX, rd(srcBase() + si, bits)); g[ESI] = (g[ESI] & ~am) | ((si + step) & am); break;
            case 0xA6: case 0xA7: Alu64(7, bits, rd(srcBase() + si, bits), rd(di, bits), eflags); g[ESI] = (g[ESI] & ~am) | ((si + step) & am); g[EDI] = (g[EDI] & ~am) | ((di + step) & am); break;
            case 0xAE: case 0xAF: Alu64(7, bits, getR(bits, EAX), rd(di, bits), eflags); g[EDI] = (g[EDI] & ~am) | ((di + step) & am); break;
            case 0x6C: case 0x6D: wr(di, bits, m.IoRead((uint16_t)g[EDX], bytes)); g[EDI] = (g[EDI] & ~am) | ((di + step) & am); break;
            default: m.IoWrite((uint16_t)g[EDX], (uint32_t)rd(srcBase() + si, bits), bytes); g[ESI] = (g[ESI] & ~am) | ((si + step) & am); break;
            }

            if (!repeat)
            {
                return;
            }

            g[ECX] = (g[ECX] & ~am) | ((count() - 1) & am);

            if (count() == 0)
            {
                return;
            }

            bool compare = code == 0xA6 || code == 0xA7 || code == 0xAE || code == 0xAF;

            if (compare && ((repeat == 0xF3) != ((eflags & ZF) != 0)))
            {
                return;
            }
        }
    };

    auto requireCpl0 = [&]() { if (cpl != 0) GP0(); };

    auto ioAllowed = [&]() { if (cpl > (int)((eflags >> 12) & 3)) GP0(); };

    // ---------------- однобайтовые опкоды ----------------

    // ALU 00..3F (формы 0..5)
    if (op < 0x40 && (op & 7) < 6)
    {
        int aluOp = op >> 3;

        switch (op & 7)
        {
        case 0: case 1:
        {
            int bits = (op & 1) ? osz : 8;
            Operand o = modrm(0);
            uint64_t res = Alu64(aluOp, bits, rdOp(o, bits), getR(bits, o.reg), eflags);

            if (aluOp != 7) wrOp(o, bits, res);
            return;
        }

        case 2: case 3:
        {
            int bits = (op & 1) ? osz : 8;
            Operand o = modrm(0);
            uint64_t res = Alu64(aluOp, bits, getR(bits, o.reg), rdOp(o, bits), eflags);

            if (aluOp != 7) setR(bits, o.reg, res);
            return;
        }

        case 4:
        {
            uint64_t res = Alu64(aluOp, 8, getR(8, EAX), fetch(1), eflags);

            if (aluOp != 7) setR(8, EAX, res);
            return;
        }

        default:
        {
            uint64_t res = Alu64(aluOp, osz, getR(osz, EAX), imm(osz == 16 ? 16 : 32), eflags);

            if (aluOp != 7) setR(osz, EAX, res);
            return;
        }
        }
    }

    switch (op)
    {
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        push(getR(stackBytes * 8, (op & 7) | ((rex & 1) ? 8 : 0)), stackBytes);
        return;

    case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
    {
        uint64_t v = pop(stackBytes);

        setR(stackBytes * 8, (op & 7) | ((rex & 1) ? 8 : 0), v);
        return;
    }

    case 0x63:      // MOVSXD
    {
        Operand o = modrm(0);
        uint64_t v = rdOp(o, 32);

        setR(osz, o.reg, W ? (uint64_t)(int64_t)(int32_t)v : v);
        return;
    }

    case 0x68: push(imm(osz == 16 ? 16 : 32), stackBytes); return;
    case 0x6A: push(imm(8), stackBytes); return;

    case 0x69: case 0x6B:       // IMUL r, r/m, imm
    {
        Operand o = modrm(op == 0x6B ? 1 : (osz == 16 ? 2 : 4));
        int64_t b = (int64_t)imm(op == 0x6B ? 8 : (osz == 16 ? 16 : 32));
        int64_t a = Sext(rdOp(o, osz), osz);

        int64_t high;
        int64_t low = _mul128(a, b, &high);
        uint64_t res = (uint64_t)low & Mask(osz);
        bool overflow = osz == 64 ? (high != (low >> 63)) : (Sext(res, osz) != low);

        setR(osz, o.reg, res);
        eflags = (eflags & ~(CF | OF)) | (overflow ? (CF | OF) : 0u);
        return;
    }

    case 0x6C: case 0x6D: case 0x6E: case 0x6F:
        ioAllowed();
        stringOp(op);
        return;

    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F:
    {
        int64_t d = (int8_t)fetch(1);

        if (cond(op & 15)) jump(Rip() + (uint64_t)d);
        return;
    }

    case 0x80: case 0x81: case 0x83:
    {
        int bits = op == 0x80 ? 8 : osz;
        int ib = (op == 0x81) ? (osz == 16 ? 2 : 4) : 1;
        Operand o = modrm(ib);
        uint64_t b = op == 0x81 ? imm(osz == 16 ? 16 : 32) : (op == 0x80 ? fetch(1) : imm(8));
        uint64_t res = Alu64(o.reg & 7, bits, rdOp(o, bits), b, eflags);

        if ((o.reg & 7) != 7) wrOp(o, bits, res);
        return;
    }

    case 0x84: case 0x85:
    {
        int bits = op == 0x84 ? 8 : osz;
        Operand o = modrm(0);

        Alu64(4, bits, rdOp(o, bits), getR(bits, o.reg), eflags);
        return;
    }

    case 0x86: case 0x87:
    {
        int bits = op == 0x86 ? 8 : osz;
        Operand o = modrm(0);
        lockTx = smp && !o.isReg;       // XCHG с памятью — всегда атомарный
        uint64_t a = rdOp(o, bits);

        wrOp(o, bits, getR(bits, o.reg));
        setR(bits, o.reg, a);
        return;
    }

    case 0x88: case 0x89:
    {
        int bits = op == 0x88 ? 8 : osz;
        Operand o = modrm(0);

        wrOp(o, bits, getR(bits, o.reg));
        return;
    }

    case 0x8A: case 0x8B:
    {
        int bits = op == 0x8A ? 8 : osz;
        Operand o = modrm(0);

        setR(bits, o.reg, rdOp(o, bits));
        return;
    }

    case 0x8C:      // MOV r/m, Sreg
    {
        Operand o = modrm(0);
        uint16_t v = (o.reg & 7) < 6 ? seg[o.reg & 7].sel : 0;

        if (o.isReg) setR(osz, o.rm, v); else wr(o.lin, 16, v);
        return;
    }

    case 0x8D:      // LEA
    {
        Operand o = modrm(0);

        if (o.isReg) UD();

        // адрес без базы FS/GS
        uint64_t ea = o.lin - (segOverride == FS ? fsBase : (segOverride == GS ? gsBase : 0));

        setR(osz, o.reg, ea);
        return;
    }

    case 0x8E:      // MOV Sreg, r/m16
    {
        Operand o = modrm(0);
        int s = o.reg & 7;

        if (s == CS || s > GS) UD();

        loadSeg(s, (uint16_t)rdOp(o, 16));

        if (s == SS) inhibitNext = true;
        return;
    }

    case 0x8F:
    {
        uint64_t v = pop(stackBytes);
        Operand o = modrm(0);

        wrOp(o, stackBytes * 8, v);
        return;
    }

    case 0x90:
        if (rex & 1)
        {
            uint64_t a = getR(osz, EAX);

            setR(osz, EAX, getR(osz, 8));
            setR(osz, 8, a);
        }
        else if (smp && repeat == 0xF3 && (++pauseSpins & 15) == 0)
        {
            // PAUSE (цикл ожидания другого процессора): отдать ядро хоста — второй процессор мог остаться без него.
            // Раз в 16 команд: sched_yield на каждую PAUSE стоил ~3% загрузки Win10 на телефоне
            std::this_thread::yield();
        }
        return;     // NOP / PAUSE

    case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
    {
        int i = (op & 7) | ((rex & 1) ? 8 : 0);
        uint64_t a = getR(osz, EAX);

        setR(osz, EAX, getR(osz, i));
        setR(osz, i, a);
        return;
    }

    case 0x98:      // CBW / CWDE / CDQE
        setR(osz, EAX, (uint64_t)Sext(g[EAX], osz / 2));
        return;

    case 0x99:      // CWD / CDQ / CQO
        setR(osz, EDX, (Sext(g[EAX], osz) < 0) ? ~0ull : 0);
        return;

    case 0x9B:      // WAIT / FWAIT (перед FSTCW/FSTSW и т. п.: без него программы Windows x64 падали с #UD)
        if ((cr0 & (Cr0MP | Cr0TS)) == (Cr0MP | Cr0TS))
        {
            Fault(7);
        }

        FpuCheckPending();
        return;

    case 0x9C:
        push(GetFlags() & ~(FlagVM | FlagRF), stackBytes);
        return;

    case 0x9D:
    {
        uint32_t v = (uint32_t)pop(stackBytes);
        uint32_t keep = FlagVM | FlagRF | 0xFFC00000u;

        if (cpl > 0) keep |= 0x3000;                                // IOPL
        if (cpl > (int)((eflags >> 12) & 3)) keep |= FlagIF;

        eflags = ((eflags & keep) | (v & ~keep)) | 2;
        return;
    }

    // SAHF / LAHF: всегда AH, даже с REX (не SPL)
    case 0x9E: eflags = (eflags & ~0xD5u) | ((uint32_t)(g[EAX] >> 8) & 0xD5) | 2; return;
    case 0x9F: g[EAX] = (g[EAX] & ~0xFF00ull) | ((uint64_t)((eflags & 0xD7) | 2) << 8); return;

    case 0xA0: case 0xA1: case 0xA2: case 0xA3:       // MOV moffs (64-битный адрес)
    {
        int bits = (op & 1) ? osz : 8;
        uint64_t address = fetch(a32 ? 4 : 8) + srcBase();

        if (op < 0xA2) setR(bits, EAX, rd(address, bits));
        else wr(address, bits, getR(bits, EAX));
        return;
    }

    case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
        stringOp(op);
        return;

    case 0xA8: Alu64(4, 8, getR(8, EAX), fetch(1), eflags); return;
    case 0xA9: Alu64(4, osz, getR(osz, EAX), imm(osz == 16 ? 16 : 32), eflags); return;

    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        setR(8, (op & 7) | ((rex & 1) ? 8 : 0), fetch(1));
        return;

    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        setR(osz, (op & 7) | ((rex & 1) ? 8 : 0), fetch(obytes));       // с REX.W — imm64
        return;

    case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3:
    {
        int bits = (op & 1) ? osz : 8;
        Operand o = modrm(op < 0xC2 ? 1 : 0);
        unsigned count = op < 0xC2 ? (unsigned)fetch(1) : (op < 0xD2 ? 1u : (unsigned)(g[ECX] & 0xFF));

        wrOp(o, bits, Shift64(o.reg & 7, bits, rdOp(o, bits), count, eflags));
        return;
    }

    case 0xC2: case 0xC3:
    {
        uint64_t n = op == 0xC2 ? fetch(2) : 0;
        uint64_t target = pop(stackBytes);

        g[ESP] += n;
        jump(target);
        return;
    }

    case 0xC6: case 0xC7:
    {
        int bits = op == 0xC6 ? 8 : osz;
        Operand o = modrm(op == 0xC6 ? 1 : (osz == 16 ? 2 : 4));

        wrOp(o, bits, op == 0xC6 ? fetch(1) : imm(osz == 16 ? 16 : 32));
        return;
    }

    case 0xC8:      // ENTER (уровень 0)
    {
        uint64_t size = fetch(2);
        uint64_t level = fetch(1) & 31;

        push(g[EBP], 8);

        uint64_t frame = g[ESP];

        for (uint64_t i = 1; i < level; i++)
        {
            g[EBP] -= 8;
            push(rd(g[EBP], 64), 8);
        }

        if (level) push(frame, 8);

        g[EBP] = frame;
        g[ESP] -= size;
        return;
    }

    case 0xC9:      // LEAVE
        g[ESP] = g[EBP];
        g[EBP] = pop(8);
        return;

    case 0xCA: case 0xCB:       // RETF
    {
        uint64_t n = op == 0xCA ? fetch(2) : 0;
        int size = W ? 8 : 4;
        uint64_t target = pop(size);
        uint16_t cs = (uint16_t)pop(size);
        int newCpl = cs & 3;

        if (newCpl < cpl) GP0();

        g[ESP] += n;

        if (newCpl > cpl)
        {
            uint64_t rsp = pop(size);
            uint16_t ss = (uint16_t)pop(size);

            loadCs(cs, newCpl);
            loadSeg(SS, ss);
            g[ESP] = rsp + n;
        }
        else
        {
            loadCs(cs, newCpl);
        }

        SetRip(seg[CS].code64 ? target : (uint32_t)target);
        return;
    }

    case 0xCC: DebugStack64("#BP"); Interrupt(3, IntSource::Software, false, 0); return;
    case 0xCD: Interrupt((uint8_t)fetch(1), IntSource::Software, false, 0); return;

    case 0xCF:      // IRET / IRETQ
    {
        int size = W ? 8 : (p66 ? 2 : 4);

        // сбой посреди IRETQ (дескриптор SS, страница стека) не должен оставить новый CS/кольцо и сдвинутый RSP
        uint64_t savedRsp = g[ESP];
        PcSegment savedCs = seg[CS];
        PcSegment savedSs = seg[SS];
        int savedCpl = cpl;

        try
        {
            uint64_t target = pop(size);
            uint16_t cs = (uint16_t)pop(size);
            uint32_t flags = (uint32_t)pop(size);
            uint64_t rsp = pop(size);
            uint16_t ss = (uint16_t)pop(size);
            int newCpl = cs & 3;

            if (newCpl < cpl) GP0();

            uint32_t keep = FlagVM | 0xFFC00000u;

            if (cpl > 0) keep |= 0x3000;
            if (cpl > (int)((eflags >> 12) & 3)) keep |= FlagIF;

            loadCs(cs, newCpl);

            if ((ss & 0xFFFC) == 0)
            {
                seg[SS].sel = ss;
                seg[SS].valid = true;
                seg[SS].base = 0;
            }
            else
            {
                loadSeg(SS, ss);
            }

            eflags = ((eflags & keep) | (flags & ~keep)) | 2;
            g[ESP] = rsp;

            SetRip(seg[CS].code64 ? target : (uint32_t)target);

            // отладка (DIMOBOX_TRACE_UEXC=1): ядро Windows x64 передаёт процессу исключение — KiUserExceptionDispatcher,
            // CONTEXT по RSP, EXCEPTION_RECORD по RSP+0x4F0; журнал: код, адрес, параметры, байты кода, регистры
            static const bool traceUexc = []() { char* v = nullptr; size_t len = 0; _dupenv_s(&v, &len, "DIMOBOX_TRACE_UEXC"); bool r = v && v[0] == '1'; free(v); return r; }();

            if (traceUexc && pcTrace && newCpl == 3 && seg[CS].code64)
            {
                auto peek32 = [this](uint64_t a) -> int64_t
                {
                    uint32_t v = 0;

                    for (int i = 0; i < 4; i++)
                    {
                        int b = DebugByte64(a + i);

                        if (b < 0) return -1;
                        v |= (uint32_t)b << (i * 8);
                    }

                    return v;
                };
                auto peek64 = [&](uint64_t a) -> uint64_t
                {
                    int64_t lo = peek32(a), hi = peek32(a + 4);
                    return (lo < 0 || hi < 0) ? ~0ull : ((uint64_t)hi << 32) | (uint64_t)lo;
                };

                uint64_t er = rsp + 0x4F0;
                int64_t code = peek32(er);

                if (code >= 0 && ((uint32_t)code & 0xF0000000u) == 0xC0000000u && peek64(er + 0x10) == peek64(rsp + 0xF8))
                {
                    static int count = 0;

                    if (count++ < 200)
                    {
                        uint64_t addr = peek64(er + 0x10);

                        fprintf(pcTrace, "uexc64 code %08X addr %016llX p0 %llX p1 %016llX cr3 %08X%08X\n  code:", (uint32_t)code,
                            (unsigned long long)addr, (unsigned long long)peek64(er + 0x20), (unsigned long long)peek64(er + 0x28),
                            cr3High, cr3);

                        for (int i = 0; i < 16; i++)
                        {
                            int b = DebugByte64(addr + i);
                            fprintf(pcTrace, b < 0 ? " --" : " %02X", b);
                        }

                        // CONTEXT x64: Rax 0x78 .. R15 0xF0 (по 8 байт), Rip 0xF8
                        static const char* names[16] = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                            "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };

                        fprintf(pcTrace, "\n ");

                        for (int i = 0; i < 16; i++)
                        {
                            fprintf(pcTrace, " %s=%llX", names[i], (unsigned long long)peek64(rsp + 0x78 + i * 8));
                        }

                        fprintf(pcTrace, " mxcsr=%X\n  stack:", (uint32_t)peek32(rsp + 0x34));

                        uint64_t urSp = peek64(rsp + 0x98);

                        for (int i = 0; i < 48; i++)
                        {
                            fprintf(pcTrace, "%s%llX", i % 8 ? " " : "\n   ", (unsigned long long)peek64(urSp + i * 8));
                        }

                        fprintf(pcTrace, "\n");
                        fflush(pcTrace);

                        // первый раз — снимок образа модуля, где упало (заголовок MZ ищется вниз по 64 КБ), в uexc_<база>.bin
                        if (count == 1)
                        {
                            uint64_t base = addr & ~0xFFFFull;

                            for (int k = 0; k < 64 && peek32(base) >= 0 && (peek32(base) & 0xFFFF) != 0x5A4D; k++)
                            {
                                base -= 0x10000;
                            }

                            int64_t peOff = peek32(base + 0x3C);
                            int64_t imageSize = peOff >= 0 ? peek32(base + peOff + 0x50) : -1;

                            if (imageSize > 0 && imageSize < 0x4000000)
                            {
                                char name[64];
                                snprintf(name, sizeof(name), "uexc_%llX.bin", (unsigned long long)base);

                                FILE* f = nullptr;
                                fopen_s(&f, name, "wb");

                                if (f)
                                {
                                    for (int64_t i = 0; i < imageSize; i++)
                                    {
                                        int b = DebugByte64(base + i);
                                        fputc(b < 0 ? 0 : b, f);
                                    }

                                    fclose(f);
                                    fprintf(pcTrace, "  module %llX size %llX -> %s\n", (unsigned long long)base, (unsigned long long)imageSize, name);
                                }
                            }
                        }
                    }
                }
            }
        }
        catch (...)
        {
            g[ESP] = savedRsp;
            seg[CS] = savedCs;
            seg[SS] = savedSs;
            cpl = savedCpl;
            fetchLin = 0xFFFFFFFF;
            fetchLin64 = ~0ull;
            throw;
        }

        return;
    }

    case 0xD7:      // XLAT
        setR(8, EAX, rd(srcBase() + ((g[EBX] + (g[EAX] & 0xFF)) & addrMask()), 8));
        return;

    case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        // x87 — общий код, операнды через 64-битный ModRM
        decode64 = true;

        try
        {
            Fpu(op);
        }
        catch (...)
        {
            decode64 = false;
            throw;
        }

        decode64 = false;
        return;

    case 0xE0: case 0xE1: case 0xE2: case 0xE3:       // LOOPNE, LOOPE, LOOP, JRCXZ
    {
        int64_t d = (int8_t)fetch(1);
        uint64_t am = addrMask();
        bool take;

        if (op == 0xE3)
        {
            take = (g[ECX] & am) == 0;
        }
        else
        {
            g[ECX] = (g[ECX] & ~am) | ((g[ECX] - 1) & am);

            bool nz = (g[ECX] & am) != 0;

            take = op == 0xE2 ? nz : (op == 0xE1 ? nz && (eflags & ZF) : nz && !(eflags & ZF));
        }

        if (take) jump(Rip() + (uint64_t)d);
        return;
    }

    case 0xE4: case 0xE5: case 0xEC: case 0xED:
    {
        if (op == 0xED && osz != 16 && Backdoor((uint16_t)g[EDX], 4)) return;

        ioAllowed();

        uint16_t port = (op & 8) ? (uint16_t)g[EDX] : (uint16_t)fetch(1);
        int bits = (op & 1) ? (osz == 16 ? 16 : 32) : 8;

        setR(bits, EAX, m.IoRead(port, bits / 8));
        return;
    }

    case 0xE6: case 0xE7: case 0xEE: case 0xEF:
    {
        ioAllowed();

        uint16_t port = (op & 8) ? (uint16_t)g[EDX] : (uint16_t)fetch(1);
        int bits = (op & 1) ? (osz == 16 ? 16 : 32) : 8;

        m.IoWrite(port, (uint32_t)getR(bits, EAX), bits / 8);
        return;
    }

    case 0xE8:
    {
        int64_t d = (int32_t)fetch(4);

        push(Rip(), 8);
        jump(Rip() + (uint64_t)d);
        return;
    }

    case 0xE9: { int64_t d = (int32_t)fetch(4); jump(Rip() + (uint64_t)d); return; }
    case 0xEB: { int64_t d = (int8_t)fetch(1); jump(Rip() + (uint64_t)d); return; }

    case 0xF4:
        requireCpl0();
        halted = true;
        return;

    case 0xF5: eflags ^= CF; return;

    case 0xF6: case 0xF7:
    {
        int bits = op == 0xF6 ? 8 : osz;
        int sub = 0;

        // у TEST (reg 0/1) после ModRM идёт непосредственное: для адреса от RIP узнаём заранее
        int peekReg = (Lin8(Rip()) >> 3) & 7;
        Operand o = modrm(peekReg < 2 ? (op == 0xF6 ? 1 : (osz == 16 ? 2 : 4)) : 0);

        sub = o.reg & 7;

        if (sub == 0 || sub == 1)
        {
            uint64_t b = op == 0xF6 ? fetch(1) : imm(osz == 16 ? 16 : 32);

            Alu64(4, bits, rdOp(o, bits), b, eflags);
            return;
        }

        uint64_t v = rdOp(o, bits);

        switch (sub)
        {
        case 2: wrOp(o, bits, ~v); return;
        case 3:
        {
            uint64_t res = Alu64(5, bits, 0, v, eflags);

            wrOp(o, bits, res);
            eflags = (eflags & ~CF) | ((v & Mask(bits)) ? CF : 0u);
            return;
        }

        case 4: case 5:     // MUL, IMUL
        {
            uint64_t a = getR(bits, EAX);
            uint64_t lo, hi;

            if (sub == 4)
            {
                lo = _umul128(a, v, &hi);

                if (bits < 64)
                {
                    hi = lo >> bits;
                    lo &= Mask(bits);
                }
            }
            else
            {
                int64_t h;
                int64_t l = _mul128(Sext(a, bits), Sext(v, bits), &h);

                lo = (uint64_t)l;
                hi = (uint64_t)h;

                if (bits < 64)
                {
                    hi = (uint64_t)(l >> bits) & Mask(bits);
                    lo = (uint64_t)l & Mask(bits);
                }
            }

            bool overflow = sub == 4 ? (hi & Mask(bits)) != 0
                : (bits == 64 ? (int64_t)hi != ((int64_t)lo >> 63) : Sext(lo, bits) != (int64_t)((hi << bits) | lo) && true);

            if (sub == 5 && bits < 64)
            {
                int64_t full = Sext(a, bits) * Sext(v, bits);

                overflow = full != Sext((uint64_t)full, bits);
            }

            if (bits == 8)
            {
                g[EAX] = (g[EAX] & ~0xFFFFull) | (lo & 0xFF) | ((hi & 0xFF) << 8);
            }
            else
            {
                setR(bits, EAX, lo);
                setR(bits, EDX, hi);
            }

            eflags = (eflags & ~(CF | OF)) | (overflow ? (CF | OF) : 0u);
            return;
        }

        default:        // DIV, IDIV
        {
            if ((v & Mask(bits)) == 0)
            {
                Fault(0);
            }

            uint64_t lo = bits == 8 ? (g[EAX] & 0xFFFF) : getR(bits, EAX);
            uint64_t hi = bits == 8 ? 0 : getR(bits, EDX);

            if (bits < 64 && bits > 8)
            {
                lo |= hi << bits;
                hi = 0;
            }

            if (sub == 6)
            {
                uint64_t d = v & Mask(bits);

                if (bits == 64 && hi >= d)
                {
                    Fault(0);
                }

                uint64_t rem;
                uint64_t q = bits == 64 ? _udiv128(hi, lo, d, &rem) : lo / d;

                if (bits < 64)
                {
                    rem = lo % d;

                    if (q > Mask(bits)) Fault(0);
                }

                if (bits == 8) g[EAX] = (g[EAX] & ~0xFFFFull) | (q & 0xFF) | ((rem & 0xFF) << 8);
                else { setR(bits, EAX, q); setR(bits, EDX, rem); }
                return;
            }

            // IDIV
            int64_t d = Sext(v, bits);

            if (bits < 64)
            {
                int64_t n = bits == 8 ? (int64_t)(int16_t)lo : Sext(lo, bits * 2);
                int64_t q = n / d, rem = n % d;

                if (q != Sext((uint64_t)q, bits)) Fault(0);

                if (bits == 8) g[EAX] = (g[EAX] & ~0xFFFFull) | ((uint64_t)q & 0xFF) | (((uint64_t)rem & 0xFF) << 8);
                else { setR(bits, EAX, (uint64_t)q); setR(bits, EDX, (uint64_t)rem); }
                return;
            }

            // 128/64 со знаком через беззнаковое деление
            bool negative = (int64_t)hi < 0;
            uint64_t nh = hi, nl = lo;

            if (negative)
            {
                nl = ~nl + 1;
                nh = ~nh + (nl == 0 ? 1 : 0);
            }

            uint64_t ad = d < 0 ? (uint64_t)(-d) : (uint64_t)d;

            if (nh >= ad)
            {
                Fault(0);
            }

            uint64_t rem;
            uint64_t q = _udiv128(nh, nl, ad, &rem);
            bool qNeg = negative != (d < 0);

            if ((!qNeg && q > 0x7FFFFFFFFFFFFFFFull) || (qNeg && q > 0x8000000000000000ull))
            {
                Fault(0);
            }

            g[EAX] = qNeg ? (uint64_t)(-(int64_t)q) : q;
            g[EDX] = negative ? (uint64_t)(-(int64_t)rem) : rem;
            return;
        }
        }
    }

    case 0xF8: eflags &= ~CF; return;
    case 0xF9: eflags |= CF; return;
    case 0xFA: if (cpl > (int)((eflags >> 12) & 3)) GP0(); eflags &= ~FlagIF; return;
    case 0xFB: if (cpl > (int)((eflags >> 12) & 3)) GP0(); eflags |= FlagIF; inhibitNext = true; return;
    case 0xFC: eflags &= ~DF; return;
    case 0xFD: eflags |= DF; return;

    case 0xFE: case 0xFF:
    {
        Operand o = modrm(0);
        int sub = o.reg & 7;
        int bits = op == 0xFE ? 8 : osz;

        if (sub < 2)
        {
            uint32_t carry = eflags & CF;
            uint64_t res = Alu64(sub == 0 ? 0 : 5, bits, rdOp(o, bits), 1, eflags);

            eflags = (eflags & ~CF) | carry;
            wrOp(o, bits, res);
            return;
        }

        if (op == 0xFE) UD();

        switch (sub)
        {
        case 2:     // CALL r/m64
        {
            uint64_t target = rdOp(o, 64);

            push(Rip(), 8);
            jump(target);
            return;
        }

        case 4: jump(rdOp(o, 64)); return;      // JMP r/m64

        case 3: case 5:     // CALL/JMP far m16:32/64
        {
            if (o.isReg) UD();

            int size = W ? 8 : 4;
            uint64_t target = rd(o.lin, size * 8);
            uint16_t cs = (uint16_t)rd(o.lin + size, 16);

            if (sub == 3)
            {
                push(seg[CS].sel, size);
                push(Rip(), size);
            }

            loadCs(cs, cpl);
            SetRip(seg[CS].code64 ? target : (uint32_t)target);
            return;
        }

        case 6: push(rdOp(o, stackBytes * 8), stackBytes); return;

        default: UD();
        }
    }

    case 0x0F:
        break;

    default:
        UD();       // в 64-битном режиме нет: BCD, PUSHA/POPA, LDS/LES, BOUND, ARPL, INTO, 06/07/0E/16/17/1E/1F
    }

    // ---------------- 0F xx ----------------

    op = Fetch64();

    switch (op)
    {
    case 0x02: case 0x03:       // LAR, LSL (Windows x64: GetCurrentProcessorNumber — LSL по селектору 53h)
    {
        Operand o = modrm(0);
        uint16_t sel = (uint16_t)rdOp(o, 16);
        PcDesc d;
        bool ok = (sel & 0xFFFC) && ReadDesc(sel, d);

        if (ok)
        {
            int rpl = sel & 3;
            int type = d.Type();

            if (d.IsSystem())
            {
                // 64-битный режим: LDT (2), TSS (9, B); LAR ещё и шлюзы вызова (C)
                ok = (type == 2 || type == 9 || type == 0xB || (op == 0x02 && type == 0xC)) && d.Dpl() >= cpl && d.Dpl() >= rpl;
            }
            else if (!d.Conforming())
            {
                ok = d.Dpl() >= cpl && d.Dpl() >= rpl;
            }
        }

        if (ok)
        {
            uint32_t v = op == 0x02 ? (d.hi & 0x00F0FF00u) : d.Limit();

            setR(osz == 16 ? 16 : 32, o.reg, v);
            if (osz == 64) g[o.reg] = v;
        }

        eflags = (eflags & ~ZF) | (ok ? ZF : 0u);
        return;
    }

    case 0x38:      // CRC32 (F2 0F 38 F0/F1, SSE4.2); остальное 0F 38 — общий исполнитель SSE
    {
        uint8_t third = Lin8(Rip());

        if (repeat != 0xF2 || (third != 0xF0 && third != 0xF1))
        {
            break;
        }

        Fetch64();
        Operand o = modrm(0);
        int bits = third == 0xF0 ? 8 : (W ? 64 : (p66 ? 16 : 32));
        uint64_t v = rdOp(o, bits);
        uint32_t crc = (uint32_t)g[o.reg];

        for (int i = 0; i < bits / 8; i++)
        {
            crc ^= (uint8_t)(v >> (8 * i));

            for (int b = 0; b < 8; b++)
            {
                crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1)));
            }
        }

        g[o.reg] = crc;
        return;
    }

    case 0x00:      // SLDT, STR, LLDT, LTR, VERR, VERW
    {
        Operand o = modrm(0);
        int sub = o.reg & 7;

        if (sub == 0) { if (o.isReg) setR(osz, o.rm, ldtr.sel); else wr(o.lin, 16, ldtr.sel); return; }
        if (sub == 1) { if (o.isReg) setR(osz, o.rm, tr.sel); else wr(o.lin, 16, tr.sel); return; }

        if (sub == 2 || sub == 3)
        {
            requireCpl0();

            uint16_t sel = (uint16_t)rdOp(o, 16);

            if (sub == 2 && (sel & 0xFFFC) == 0)
            {
                ldtr.sel = 0;
                ldtr.valid = false;
                return;
            }

            PcDesc d;

            if (!ReadDesc(sel, d) || !d.Present())
            {
                FaultErr(13, sel & 0xFFFC);
            }

            // 16-байтный системный дескриптор: старшие 32 бита базы
            uint64_t gdt = ((uint64_t)gdtBaseHigh << 32) | gdtBase;
            uint32_t high = Lin32(gdt + (sel & 0xFFF8) + 8);
            PcSegment& target = sub == 2 ? ldtr : tr;

            target.sel = sel;
            target.base = d.Base();
            target.limit = d.Limit();
            target.access = d.Access();
            target.valid = true;

            if (sub == 2)
            {
                ldtBaseHigh = high;
            }
            else
            {
                trBaseHigh = high;
                LinW8(gdt + (sel & 0xFFF8) + 5, (uint8_t)((d.hi >> 8) | 0x02));     // занят
            }

            return;
        }

        // VERR/VERW: ZF — доступность сегмента
        uint16_t sel = (uint16_t)rdOp(o, 16);
        PcDesc d;
        bool ok = (sel & 0xFFFC) && ReadDesc(sel, d) && !d.IsSystem();

        eflags = (eflags & ~ZF) | (ok ? ZF : 0u);
        return;
    }

    case 0x01:
    {
        uint8_t peek = 0;

        Operand o = modrm(0);

        (void)peek;

        if (o.isReg)
        {
            uint8_t b = (uint8_t)(0xC0 | ((o.reg & 7) << 3) | (o.rm & 7));

            if (b == 0xF8)          // SWAPGS
            {
                requireCpl0();

                uint64_t t = gsBase;

                gsBase = kernelGsBase;
                kernelGsBase = t;
                return;
            }

            if (b == 0xF9)          // RDTSCP
            {
                if (!m.config.tscEnabled) UD();
                uint64_t t = ReadTsc();

                g[EAX] = (uint32_t)t;
                g[EDX] = (uint32_t)(t >> 32);
                g[ECX] = (uint32_t)tscAux;
                return;
            }

            if ((o.reg & 7) == 4)   // SMSW r
            {
                setR(osz, o.rm, cr0);
                return;
            }

            if ((o.reg & 7) == 6)   // LMSW r
            {
                requireCpl0();
                cr0 = (cr0 & ~0xEu) | ((uint32_t)g[o.rm] & 0xE);
                return;
            }

            UD();       // MONITOR, MWAIT, XGETBV и др. — нет
        }

        switch (o.reg & 7)
        {
        case 0: case 1:     // SGDT, SIDT: 2 + 8 байт
        {
            bool idt = (o.reg & 7) == 1;

            wr(o.lin, 16, idt ? idtLimit : gdtLimit);
            wr(o.lin + 2, 64, idt ? (((uint64_t)idtBaseHigh << 32) | idtBase) : (((uint64_t)gdtBaseHigh << 32) | gdtBase));
            return;
        }

        case 2: case 3:     // LGDT, LIDT
        {
            requireCpl0();

            uint16_t limit = (uint16_t)rd(o.lin, 16);
            uint64_t base = rd(o.lin + 2, 64);

            if ((o.reg & 7) == 2)
            {
                gdtLimit = limit;
                gdtBase = (uint32_t)base;
                gdtBaseHigh = (uint32_t)(base >> 32);
            }
            else
            {
                idtLimit = limit;
                idtBase = (uint32_t)base;
                idtBaseHigh = (uint32_t)(base >> 32);
            }

            return;
        }

        case 4: wr(o.lin, 16, cr0); return;                 // SMSW m16
        case 6: requireCpl0(); cr0 = (cr0 & ~0xEu) | ((uint32_t)rd(o.lin, 16) & 0xE); return;

        case 7:         // INVLPG
            requireCpl0();
            Invlpg64(o.lin);
            return;

        default:
            UD();
        }
    }

    case 0x05:      // SYSCALL
    {
        if (!(efer & EferSce)) UD();

        g[ECX] = Rip();
        g[11] = GetFlags() & ~FlagRF;

        uint16_t cs = (uint16_t)((star >> 32) & 0xFFFC);

        FlatSeg(CS, cs, 0x9B);
        FlatSeg(SS, (uint16_t)(cs + 8), 0x93);
        seg[CS].code64 = true;
        seg[CS].big = false;
        cpl = 0;

        eflags = (eflags & ~(uint32_t)fmask & ~FlagRF) | 2;
        fetchLin64 = ~0ull;
        jump(lstar);
        return;
    }

    case 0x07:      // SYSRET
    {
        if (!(efer & EferSce)) UD();

        requireCpl0();

        uint16_t base = (uint16_t)((star >> 48) & 0xFFFC);

        if (W)
        {
            FlatSeg(CS, (uint16_t)((base + 16) | 3), 0xFB);
            seg[CS].code64 = true;
            seg[CS].big = false;
        }
        else
        {
            FlatSeg(CS, (uint16_t)(base | 3), 0xFB);
        }

        FlatSeg(SS, (uint16_t)((base + 8) | 3), 0xF3);
        cpl = 3;

        eflags = ((uint32_t)g[11] & ~(FlagRF | FlagVM)) | 2;
        fetchLin64 = ~0ull;

        SetRip(W ? g[ECX] : (uint32_t)g[ECX]);
        return;
    }

    case 0x06: requireCpl0(); cr0 &= ~Cr0TS; return;       // CLTS
    case 0x08: case 0x09: requireCpl0(); return;           // INVD, WBINVD
    case 0x0B: UD();
    case 0x0D: case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: case 0x1F:
        modrm(0);       // PREFETCH и NOP с ModRM
        return;

    case 0x20: case 0x22:       // MOV r64, CRn / MOV CRn, r64
    {
        requireCpl0();

        uint8_t b = Fetch64();
        int crIndex = ((b >> 3) & 7) | ((rex & 4) ? 8 : 0);
        int regIndex = (b & 7) | ((rex & 1) ? 8 : 0);

        if (op == 0x20)
        {
            switch (crIndex)
            {
            case 0: g[regIndex] = cr0; return;
            case 2: g[regIndex] = ((uint64_t)cr2High << 32) | cr2; return;
            case 3: g[regIndex] = ((uint64_t)cr3High << 32) | cr3; return;
            case 4: g[regIndex] = cr4; return;
            case 8: { PcMachine::DevLock lock(m); g[regIndex] = (lapic->Read(0x80) >> 4) & 15; return; }
            default: UD();
            }
        }

        uint64_t v = g[regIndex];

        switch (crIndex)
        {
        case 3:
        {
            const uint64_t old = ((uint64_t)cr3High << 32) | cr3;

            cr3 = (uint32_t)v;
            cr3High = (uint32_t)(v >> 32);
            cr3Writes++;

            if (Cr3SwitchKeepsUser(old, v))
            {
                cr3SameUser++;
                FlushTlbKernelOnly();
            }
            else
            {
                FlushTlbUser();
            }

            return;
        }

        case 8:
        {
            // IRQL Windows x64 (KeRaiseIrql/KeLowerIrql — очень часто): блок JIT не прерываем; выйти из цепочки
            // нужно, только если TPR понижен и в IRR есть запрос — тогда прерывание может стать доступным
            PcMachine::DevLock lock(m);
            uint32_t old = lapic->Read(0x80);
            uint32_t now = (uint32_t)(v & 15) << 4;

            lapic->Write(0x80, now);

            if (now < old && lapic->Requested())
            {
                JitRequestStop();
            }

            return;
        }

        case 2:
            cr2 = (uint32_t)v;
            cr2High = (uint32_t)(v >> 32);
            return;

        case 0: case 4:
            if (crIndex == 4 && !(v & Cr4PAE)) GP0();       // в long mode PAE обязателен
            MovCr(true, crIndex, regIndex);
            return;

        default:
            UD();
        }
    }

    case 0x21: case 0x23:       // MOV DRn
    {
        requireCpl0();

        uint8_t b = Fetch64();
        int index = (b >> 3) & 7;
        int regIndex = (b & 7) | ((rex & 1) ? 8 : 0);

        if (index == 4 || index == 5) index += 2;

        if (op == 0x21) g[regIndex] = dr[index]; else dr[index] = (uint32_t)g[regIndex];
        return;
    }

    case 0x30: requireCpl0(); WriteMsr((uint32_t)g[ECX], ((uint64_t)(uint32_t)g[EDX] << 32) | (uint32_t)g[EAX]); return;

    case 0x31:
        if (!m.config.tscEnabled) UD();
        if ((cr4 & Cr4TSD) && cpl != 0) GP0();
        {
            uint64_t t = ReadTsc();

            g[EAX] = (uint32_t)t;
            g[EDX] = (uint32_t)(t >> 32);
        }
        return;

    case 0x32:
    {
        requireCpl0();

        uint64_t v = ReadMsr((uint32_t)g[ECX]);

        g[EAX] = (uint32_t)v;
        g[EDX] = (uint32_t)(v >> 32);
        return;
    }

    case 0x33: g[EAX] = 0; g[EDX] = 0; return;     // RDPMC

    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
    case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
    {
        Operand o = modrm(0);
        uint64_t v = rdOp(o, osz);

        if (cond(op & 15)) setR(osz, o.reg, v);
        else if (osz == 32) g[o.reg] = (uint32_t)g[o.reg];      // 32-битная форма всё равно обнуляет верх
        return;
    }

    case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8E: case 0x8F:
    {
        int64_t d = (int32_t)fetch(4);

        if (cond(op & 15)) jump(Rip() + (uint64_t)d);
        return;
    }

    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
    case 0x98: case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: case 0x9F:
    {
        Operand o = modrm(0);

        wrOp(o, 8, cond(op & 15) ? 1 : 0);
        return;
    }

    case 0xA0: push(seg[FS].sel, stackBytes); return;
    case 0xA8: push(seg[GS].sel, stackBytes); return;
    case 0xA1: loadSeg(FS, (uint16_t)pop(stackBytes)); return;
    case 0xA9: loadSeg(GS, (uint16_t)pop(stackBytes)); return;

    case 0xA2:      // CPUID
    {
        Cpuid();

        for (int i = 0; i < 4; i++)
        {
            g[i] = (uint32_t)g[i];
        }

        return;
    }

    case 0xA3: case 0xAB: case 0xB3: case 0xBB: case 0xBA:       // BT, BTS, BTR, BTC
    {
        Operand o = modrm(op == 0xBA ? 1 : 0);
        int kind;
        int64_t bit;

        if (op == 0xBA)
        {
            kind = (o.reg & 7) - 4;
            bit = (int64_t)(fetch(1) & (uint64_t)(osz - 1));

            if (kind < 0) UD();
        }
        else
        {
            kind = op == 0xA3 ? 0 : (op == 0xAB ? 1 : (op == 0xB3 ? 2 : 3));
            bit = Sext(getR(osz, o.reg), osz);
        }

        uint64_t lin = o.lin;

        if (!o.isReg && op != 0xBA)
        {
            // смещение бита за пределы слова — к другому адресу
            int64_t words = bit >= 0 ? bit / osz : -((-bit + osz - 1) / osz);

            lin += (uint64_t)(words * (osz / 8));
        }

        unsigned b = (unsigned)(bit & (osz - 1));
        uint64_t v = o.isReg ? getR(osz, o.rm) : rd(lin, osz);

        eflags = (eflags & ~CF) | (((v >> b) & 1) ? CF : 0u);

        if (kind == 0) return;

        v = kind == 1 ? (v | (1ull << b)) : (kind == 2 ? (v & ~(1ull << b)) : (v ^ (1ull << b)));

        if (o.isReg) setR(osz, o.rm, v); else wr(lin, osz, v);
        return;
    }

    case 0xA4: case 0xA5: case 0xAC: case 0xAD:       // SHLD, SHRD
    {
        Operand o = modrm((op & 1) ? 0 : 1);
        unsigned count = (unsigned)((op & 1) ? (g[ECX] & 0xFF) : fetch(1)) & (osz == 64 ? 63 : 31);

        // счёт 0: ничего не меняется, но 32-битный регистр всё равно обнуляет старшую половину
        if (count == 0)
        {
            if (o.isReg && osz == 32) setR(32, o.rm, rdOp(o, 32));
            return;
        }

        uint64_t dst = rdOp(o, osz), src = getR(osz, o.reg), res;
        bool left = op < 0xA8;

        if (left)
        {
            res = ((dst << count) | (count < (unsigned)osz ? (src >> (osz - count)) : 0)) & Mask(osz);
            eflags = (eflags & ~CF) | (((dst >> (osz - count)) & 1) ? CF : 0u);
        }
        else
        {
            res = ((dst >> count) | (src << (osz - count))) & Mask(osz);
            eflags = (eflags & ~CF) | (((dst >> (count - 1)) & 1) ? CF : 0u);
        }

        // OF (определён при счёте 1): изменился знаковый бит
        eflags = (eflags & ~OF) | ((((res ^ dst) >> (osz - 1)) & 1) ? OF : 0u);

        SZP(osz, res, eflags);
        wrOp(o, osz, res);
        return;
    }

    case 0xAE:      // FXSAVE, FXRSTOR, LDMXCSR, STMXCSR, барьеры
    {
        decode64 = true;

        ModRM mr;

        try
        {
            DecodeModRM64(mr);

            if (mr.isReg)
            {
                decode64 = false;
                return;     // LFENCE, MFENCE, SFENCE
            }

            switch (mr.reg & 7)
            {
            case 0: FxSave(mr); break;
            case 1: FxRestore(mr); break;
            case 2: mxcsr = Rd32(mr.seg, mr.off); break;
            case 3: Wr32(mr.seg, mr.off, mxcsr); break;
            case 7: break;
            default: UD();
            }
        }
        catch (...)
        {
            decode64 = false;
            throw;
        }

        decode64 = false;
        return;
    }

    case 0xAF:      // IMUL r, r/m
    {
        Operand o = modrm(0);
        int64_t a = Sext(getR(osz, o.reg), osz), b = Sext(rdOp(o, osz), osz);
        int64_t high;
        int64_t low = _mul128(a, b, &high);
        uint64_t res = (uint64_t)low & Mask(osz);
        bool overflow = osz == 64 ? (high != (low >> 63)) : (Sext(res, osz) != low);

        setR(osz, o.reg, res);
        eflags = (eflags & ~(CF | OF)) | (overflow ? (CF | OF) : 0u);
        return;
    }

    case 0xB0: case 0xB1:       // CMPXCHG
    {
        int bits = op == 0xB0 ? 8 : osz;
        Operand o = modrm(0);
        uint64_t dst = rdOp(o, bits);

        Alu64(7, bits, getR(bits, EAX), dst, eflags);

        // не равно: в регистр-приёмник ничего не пишется (как у Intel: старшие биты 64-битного регистра не обнуляются)
        if (eflags & ZF) wrOp(o, bits, getR(bits, o.reg));
        else { if (!o.isReg) wrOp(o, bits, dst); setR(bits, EAX, dst); }
        return;
    }

    case 0xB6: case 0xB7: case 0xBE: case 0xBF:       // MOVZX, MOVSX
    {
        int from = (op & 1) ? 16 : 8;
        Operand o = modrm(0);
        uint64_t v = rdOp(o, from);

        setR(osz, o.reg, op >= 0xBE ? (uint64_t)Sext(v, from) : v);
        return;
    }

    case 0xB8:      // POPCNT (F3)
    {
        if (repeat != 0xF3) UD();

        Operand o = modrm(0);
        uint64_t v = rdOp(o, osz);
        uint64_t n = 0;

        for (uint64_t t = v; t; t &= t - 1) n++;

        setR(osz, o.reg, n);
        eflags = (eflags & ~(CF | PF | AF | ZF | SF | OF)) | (v == 0 ? ZF : 0u);
        return;
    }

    case 0xBC: case 0xBD:       // BSF, BSR
    {
        Operand o = modrm(0);
        uint64_t v = rdOp(o, osz);

        if (v == 0)
        {
            eflags |= ZF;
            return;
        }

        unsigned long index;

        if (op == 0xBC) _BitScanForward64(&index, v); else _BitScanReverse64(&index, v);

        eflags &= ~ZF;
        setR(osz, o.reg, index);
        return;
    }

    case 0xC0: case 0xC1:       // XADD
    {
        int bits = op == 0xC0 ? 8 : osz;
        Operand o = modrm(0);
        uint64_t dst = rdOp(o, bits), src = getR(bits, o.reg);
        uint64_t sum = Alu64(0, bits, dst, src, eflags);

        setR(bits, o.reg, dst);
        wrOp(o, bits, sum);
        return;
    }

    case 0xC7:      // CMPXCHG8B / CMPXCHG16B
    {
        Operand o = modrm(0);

        if (o.isReg || (o.reg & 7) != 1) UD();

        // SMP: атомарно, одной операцией хоста
        if (smp)
        {
            lockTx = false;

            if (W)
            {
                if (o.lin & 15) GP0();

                const uint64_t expect[2] = { g[EAX], g[EDX] };
                const uint64_t value[2] = { g[EBX], g[ECX] };
                uint64_t old[2] = {};

                if (LockCmpxchg16(o.lin, expect, value, old))
                {
                    bool equal = old[0] == expect[0] && old[1] == expect[1];

                    if (!equal)
                    {
                        g[EAX] = old[0];
                        g[EDX] = old[1];
                    }

                    eflags = equal ? (eflags | ZF) : (eflags & ~ZF);
                    return;
                }
            }
            else
            {
                uint64_t expect = ((uint64_t)(uint32_t)g[EDX] << 32) | (uint32_t)g[EAX];
                uint64_t old = 0;

                if (LockCmpxchg8(o.lin, true, expect, ((uint64_t)(uint32_t)g[ECX] << 32) | (uint32_t)g[EBX], old))
                {
                    bool equal = old == expect;

                    if (!equal)
                    {
                        g[EAX] = (uint32_t)old;
                        g[EDX] = (uint32_t)(old >> 32);
                    }

                    eflags = equal ? (eflags | ZF) : (eflags & ~ZF);
                    return;
                }
            }
        }

        if (W)
        {
            if (o.lin & 15) GP0();

            uint64_t lo = rd(o.lin, 64), hi = rd(o.lin + 8, 64);

            if (lo == g[EAX] && hi == g[EDX])
            {
                wr(o.lin, 64, g[EBX]);
                wr(o.lin + 8, 64, g[ECX]);
                eflags |= ZF;
            }
            else
            {
                g[EAX] = lo;
                g[EDX] = hi;
                eflags &= ~ZF;
            }

            return;
        }

        uint64_t v = rd(o.lin, 64);
        uint64_t expect = ((uint64_t)(uint32_t)g[EDX] << 32) | (uint32_t)g[EAX];

        if (v == expect)
        {
            wr(o.lin, 64, ((uint64_t)(uint32_t)g[ECX] << 32) | (uint32_t)g[EBX]);
            eflags |= ZF;
        }
        else
        {
            g[EAX] = (uint32_t)v;
            g[EDX] = (uint32_t)(v >> 32);
            eflags &= ~ZF;
        }

        return;
    }

    case 0xC8: case 0xC9: case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCE: case 0xCF:       // BSWAP
    {
        int i = (op & 7) | ((rex & 1) ? 8 : 0);

        if (W) g[i] = _byteswap_uint64(g[i]); else g[i] = _byteswap_ulong((uint32_t)g[i]);
        return;
    }

    default:
        break;
    }

    // SSE / SSE2 / MMX — общий код; REX.W у MOVD/MOVQ и преобразований — здесь
    if (W && p66 && (op == 0x6E || op == 0x7E))
    {
        Operand o = modrm(0);

        if (op == 0x6E)
        {
            Xmm v{};

            v.q[0] = rdOp(o, 64);
            xmm[o.reg] = v;
        }
        else
        {
            wrOp(o, 64, xmm[o.reg].q[0]);
        }

        return;
    }

    if (W && !p66 && (op == 0x6E || op == 0x7E))
    {
        Operand o = modrm(0);

        if (op == 0x6E) mm[o.reg & 7] = rdOp(o, 64); else wrOp(o, 64, mm[o.reg & 7]);
        return;
    }

    if (W && (repeat == 0xF2 || repeat == 0xF3) && (op == 0x2A || op == 0x2C || op == 0x2D))
    {
        Operand o = modrm(0);
        bool sd = repeat == 0xF2;

        if (op == 0x2A)
        {
            int64_t v = (int64_t)rdOp(o, 64);

            if (sd) xmm[o.reg].r[0] = (double)v; else xmm[o.reg].f[0] = (float)v;
            return;
        }

        double v = o.isReg ? (sd ? xmm[o.rm].r[0] : (double)xmm[o.rm].f[0])
            : (sd ? [&] { uint64_t b = rd(o.lin, 64); double d; std::memcpy(&d, &b, 8); return d; }()
                : [&] { uint32_t b = (uint32_t)rd(o.lin, 32); float f; std::memcpy(&f, &b, 4); return (double)f; }());

        double rounded = op == 0x2C ? v : std::nearbyint(v);
        int64_t result = (rounded >= -9.2233720368547758e18 && rounded < 9.2233720368547758e18) ? (int64_t)rounded : INT64_MIN;

        g[o.reg] = (uint64_t)result;
        return;
    }

    // остальное — через общий исполнитель SSE с 64-битным ModRM
    {
        static const uint8_t withImm[] = { 0x70, 0x71, 0x72, 0x73, 0xC2, 0xC4, 0xC5, 0xC6 };

        int extra = 0;

        for (uint8_t i : withImm)
        {
            extra = op == i ? 1 : extra;
        }

        decode64 = true;
        ripExtra = extra;

        bool handled;

        try
        {
            handled = ExecuteSse(op);
        }
        catch (...)
        {
            decode64 = false;
            ripExtra = 0;
            throw;
        }

        decode64 = false;
        ripExtra = 0;

        if (!handled)
        {
            UD();
        }
    }
}
