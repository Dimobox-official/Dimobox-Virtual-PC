#include "PcScsi.h"
#include "PcScsiCd.h"
#include "PcState.h"
#include <algorithm>
#include <cstring>

namespace
{
    uint32_t Be24(const uint8_t* p) { return (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2]; }
    uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
    void Put24(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 16); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v); }
    void Put32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); Put24(p + 1, v); }
}

void PcScsi::Reset()
{
    status = 0x30; interrupts = 0; command = 0; mailboxes = incoming = wanted = 0;
    mailboxBase = 0; commandPending = scanning = mboInterrupt = false;
    params.clear(); reply.clear(); sense = {};
}

void PcScsi::Interrupt(uint8_t bits)
{
    const bool was = (interrupts & 0x80) != 0;
    interrupts |= bits | 0x80;
    if (!was) raiseIrq();
}

uint8_t PcScsi::Read(uint16_t port)
{
    if (!enabled) return 0xFF;
    if (port == 0x330) return status | (reply.empty() ? 0 : 0x04);
    if (port == 0x332) return interrupts;
    if (port != 0x331 || reply.empty()) return 0;
    uint8_t v = reply.front(); reply.pop_front();
    return v;
}

void PcScsi::Write(uint16_t port, uint8_t value)
{
    if (!enabled) return;
    if (port == 0x330)
    {
        if (value & 0xC0) Reset();
        else
        {
            if (value & 0x20) interrupts = 0;
            if (value & 0x10) Interrupt(0x08);
        }
        return;
    }
    if (port != 0x331) return;
    if (commandPending)
    {
        params.push_back(value);
        if (params.size() == wanted) Execute();
        return;
    }
    command = value; params.clear(); status &= ~0x01;
    switch (command)
    {
    case 0x01: case 0x06: wanted = 4; break;
    case 0x05: case 0x07: case 0x08: case 0x09: case 0x0D: case 0x1F: wanted = 1; break;
    default: wanted = 0; break;
    }
    commandPending = wanted != 0;
    if (!commandPending) Execute();
}

void PcScsi::Execute()
{
    commandPending = false;
    switch (command)
    {
    case 0x00: break;
    case 0x01:
    {
        uint32_t base = Be24(params.data() + 1);
        std::vector<uint8_t> check(size_t(params[0]) * 8);
        if (!params[0] || !readMemory(base, check.data(), check.size())) status |= 1;
        else { mailboxes = params[0]; mailboxBase = base; incoming = 0; status &= ~0x20; }
        break;
    }
    case 0x02:
        if (mailboxes) { scanning = true; Update(); }
        else { status |= 1; Interrupt(4); }
        return;
    case 0x04: reply = { 0x41, 0x00, '1', '0' }; break;
    case 0x05: mboInterrupt = params[0] != 0; break;
    case 0x06: case 0x07: case 0x08: case 0x09: break;
    case 0x0A:
        for (const auto& t : targets) reply.push_back(t.read ? 1 : 0);
        reply.push_back(0); break;
    case 0x0B: reply = { 0x40, 0x04, 0x07 }; break;
    case 0x0D:
    {
        std::vector<uint8_t> setup(params[0] ? params[0] : 256, 0);
        uint8_t fixed[8] = { 2, 0, 11, 4, mailboxes, 0, 0, 0 };
        Put24(fixed + 5, mailboxBase);
        std::copy_n(fixed, std::min(setup.size(), sizeof(fixed)), setup.begin());
        reply.insert(reply.end(), setup.begin(), setup.end()); break;
    }
    case 0x1F: reply.push_back(params[0]); break;
    default: status |= 1; break;
    }
    Interrupt(4);
}

// Таблица scatter/gather содержит трёхбайтовые длины и адреса; сначала проверяется вся таблица.
bool PcScsi::Transfer(uint32_t, const uint8_t* ccb, std::vector<uint8_t>& data, bool toGuest)
{
    struct Span { uint32_t at, size; };
    std::vector<Span> spans;
    uint32_t length = Be24(ccb + 4), pointer = Be24(ccb + 7);
    if (ccb[0] == 2)
    {
        if (length % 6 || length > 6 * 256) return false;
        std::vector<uint8_t> list(length);
        if (!readMemory(pointer, list.data(), length)) return false;
        for (size_t i = 0; i < length; i += 6) spans.push_back({ Be24(list.data() + i + 3), Be24(list.data() + i) });
    }
    else spans.push_back({ pointer, length });
    uint64_t total = 0;
    for (const auto& span : spans)
    {
        total += span.size;
        if (total > 0xFFFFFF || uint64_t(span.at) + span.size > 0x1000000) return false;
        // На запись диска все данные сначала считываются в data: вторая проверка
        // не нужна. На чтение проверяем адреса до изменения памяти гостя, без
        // выделения ещё одного буфера размером до 16 МиБ.
        if (toGuest)
        {
            uint8_t probe[4096];
            for (size_t offset = 0; offset < span.size; offset += sizeof(probe))
            {
                size_t n = std::min<size_t>(span.size - offset, sizeof(probe));
                if (!readMemory(span.at + uint32_t(offset), probe, n)) return false;
            }
        }
    }
    if (toGuest && total < data.size()) return false;
    if (!toGuest) data.resize(size_t(total));
    size_t done = 0;
    for (const auto& span : spans)
    {
        size_t count = std::min<size_t>(span.size, data.size() - done);
        if (count && !(toGuest ? writeMemory(span.at, data.data() + done, count) : readMemory(span.at, data.data() + done, count))) return false;
        done += count;
        if (done == data.size()) break;
    }
    return !toGuest || done == data.size();
}

uint8_t PcScsi::Scsi(unsigned id, const uint8_t* cdb, uint8_t length, std::vector<uint8_t>& data, bool& toGuest)
{
    Target& t = targets[id];
    auto error = [&](uint8_t key, uint8_t asc)
    {
        sense[id] = {}; sense[id][0] = 0x70; sense[id][2] = key; sense[id][7] = 10; sense[id][12] = asc;
        data.clear(); return uint8_t(2);
    };
    auto result = [&](size_t n) { data.assign(n, 0); toGuest = true; };
    if (length < 6) return error(5, 0x24);
    switch (cdb[0])
    {
    case 0x00: case 0x01: case 0x1B: case 0x1E: case 0x2B: return 0;
    case 0x35: if (t.flush) t.flush(); return 0;
    case 0x03:
        result(std::min<size_t>(cdb[4], 18));
        std::copy_n(sense[id].begin(), data.size(), data.begin());
        if (!data.empty() && !data[0]) { data[0] = 0x70; if (data.size() > 7) data[7] = 10; }
        sense[id] = {}; return 0;
    case 0x12:
        if (cdb[1] & 1) return error(5, 0x24);
        result(36); data[0] = t.cd ? 5 : 0; data[1] = t.cd ? 0x80 : 0;
        data[2] = 2; data[3] = 2; data[4] = 31;
        std::memcpy(data.data() + 8, "DIMOBOX ", 8);
        std::memcpy(data.data() + 16, t.cd ? "SCSI CD-ROM     " : "SCSI DISK       ", 16);
        std::memcpy(data.data() + 32, "1.00", 4);
        data.resize(std::min<size_t>(cdb[4], data.size())); return 0;
    case 0x43: // READ TOC
    {
        if (!t.cd) return error(5, 0x20);
        if (length < 10) return error(5, 0x24);
        result(20);
        uint32_t n = PcScsiCd::ReadToc(cdb, uint32_t(t.blocks), data.data());
        if (!n) return error(5, 0x24);
        data.resize(std::min(n, PcScsiCd::Allocation(cdb)));
        return 0;
    }
    case 0x1A: case 0x5A:
    {
        bool ten = cdb[0] == 0x5A;
        if (ten && length < 10) return error(5, 0x24);
        uint8_t page = cdb[2] & 0x3F;
        if (t.cd)
        {
            if (page != 0 && page != 1 && page != 0x2A && page != 0x3F) return error(5, 0x24);
            result(40);
            uint32_t n = PcScsiCd::ModeSense(cdb, data.data());
            data.resize(std::min(n, PcScsiCd::Allocation(cdb)));
            return 0;
        }
        if (page != 0 && page != 3 && page != 4 && page != 0x3F) return error(5, 0x24);
        size_t header = ten ? 8 : 4;
        bool descriptor = !(cdb[1] & 8);
        result(header + (descriptor ? 8 : 0));
        data[ten ? 3 : 2] = t.readOnly ? 0x80 : 0;
        if (descriptor)
        {
            data[header - 1] = 8;
            Put24(data.data() + header + 1, uint32_t(std::min<uint64_t>(t.blocks, 0xFFFFFF)));
            Put24(data.data() + header + 5, t.blockSize);
        }
        if (page == 3 || page == 0x3F)
        {
            size_t p = data.size(); data.resize(p + 24); data[p] = 3; data[p + 1] = 22;
            data[p + 11] = 32; data[p + 12] = uint8_t(t.blockSize >> 8); data[p + 13] = uint8_t(t.blockSize);
        }
        if (page == 4 || page == 0x3F)
        {
            size_t p = data.size(); data.resize(p + 24); data[p] = 4; data[p + 1] = 22;
            Put24(data.data() + p + 2, uint32_t(std::min<uint64_t>(t.blocks / (64 * 32), 0xFFFFFF))); data[p + 5] = 64;
        }
        data[ten ? 1 : 0] = uint8_t(data.size() - (ten ? 2 : 1));
        data.resize(std::min<size_t>(PcScsiCd::Allocation(cdb), data.size()));
        return 0;
    }
    case 0x25:
        if (length < 10) return error(5, 0x24);
        result(8); Put32(data.data(), uint32_t(std::min<uint64_t>(t.blocks - 1, 0xFFFFFFFF)));
        Put32(data.data() + 4, t.blockSize); return 0;
    case 0x08: case 0x0A: case 0x28: case 0x2A: case 0x2F: case 0xA8: case 0xAA:
    {
        bool twelve = cdb[0] >= 0xA0;
        bool ten = cdb[0] >= 0x20;
        if ((twelve && length < 12) || (ten && length < 10)) return error(5, 0x24);
        uint64_t lba = ten ? Be32(cdb + 2) : ((uint32_t(cdb[1] & 31) << 16) | (uint32_t(cdb[2]) << 8) | cdb[3]);
        uint32_t count = twelve ? Be32(cdb + 6) : ten ? ((uint32_t(cdb[7]) << 8) | cdb[8]) : (cdb[4] ? cdb[4] : 256);
        if (lba > t.blocks || count > t.blocks - lba) return error(5, 0x21);
        if (cdb[0] == 0x2F) return 0;
        uint64_t bytes = uint64_t(count) * t.blockSize;
        if (bytes > 0xFFFFFF) return error(5, 0x24);
        if (cdb[0] == 0x08 || cdb[0] == 0x28 || cdb[0] == 0xA8)
        {
            result(size_t(bytes));
            if (count && !t.read(lba, count, data.data())) return error(3, 0x11);
        }
        else
        {
            if (t.readOnly || !t.write) return error(7, 0x27);
            if (data.size() < bytes) return error(5, 0x24);
            if (count && !t.write(lba, count, data.data())) return error(3, 0x0C);
        }
        return 0;
    }
    default: return error(5, 0x20);
    }
}

uint8_t PcScsi::Ccb(uint32_t address)
{
    uint8_t ccb[30] = {};
    uint8_t host = 0, targetStatus = 0;
    if (!readMemory(address, ccb, sizeof(ccb))) return 4;
    unsigned id = ccb[1] >> 5;
    if (id >= targets.size() || !targets[id].read) host = 0x11;
    else if (ccb[1] & 7) host = 0x11;
    else if (ccb[0] == 0x81) sense[id] = {};
    else if ((ccb[0] != 0 && ccb[0] != 2) || ccb[2] < 6 || ccb[2] > 12 || Be24(ccb + 10)) host = 0x16;
    else
    {
        std::vector<uint8_t> data;
        bool toGuest = false;
        const uint8_t op = ccb[18];
        const bool write = op == 0x0A || op == 0x2A || op == 0xAA;
        if (write && !Transfer(address, ccb, data, false)) host = 0x12;
        else
        {
            targetStatus = Scsi(id, ccb + 18, ccb[2], data, toGuest);
            if (!targetStatus && toGuest && !Transfer(address, ccb, data, true)) host = 0x12;
            if (targetStatus == 2 && ccb[3] != 1)
            {
                size_t n = ccb[3] ? std::min<size_t>(ccb[3], 18) : 14;
                if (!writeMemory(address + 18 + ccb[2], sense[id].data(), n)) host = 0x12;
            }
        }
    }
    uint8_t completed[2] = { host, targetStatus };
    if (!writeMemory(address + 14, completed, 2)) return 4;
    return host || targetStatus ? 4 : 1;
}

void PcScsi::Update()
{
    if (!enabled || !scanning || !mailboxes) return;
    for (unsigned out = 0; out < mailboxes; out++)
    {
        uint8_t mbo[4], mbi[4];
        if (!readMemory(mailboxBase + out * 4, mbo, 4) || !mbo[0]) continue;
        unsigned slot = 0;
        for (; slot < mailboxes; slot++)
        {
            unsigned i = (incoming + slot) % mailboxes;
            if (readMemory(mailboxBase + (mailboxes + i) * 4, mbi, 4) && !mbi[0]) break;
        }
        if (slot == mailboxes) return;
        incoming = uint8_t((incoming + slot) % mailboxes);
        uint32_t ccb = Be24(mbo + 1);
        mbi[0] = mbo[0] == 1 ? Ccb(ccb) : (mbo[0] == 2 ? 3 : 4);
        Put24(mbi + 1, ccb);
        if (!writeMemory(mailboxBase + (mailboxes + incoming) * 4, mbi, 4)) return;
        uint8_t free = 0; writeMemory(mailboxBase + out * 4, &free, 1);
        incoming = uint8_t((incoming + 1) % mailboxes);
        Interrupt(uint8_t(1 | (mboInterrupt ? 2 : 0)));
    }
    // Весь список обработан. Следующий START SCSI снова запустит опрос.
    // При заполненном входном списке выходим выше, оставляя повтор включённым.
    scanning = false;
}

void PcScsi::Snapshot(PcState& s)
{
    s.Tag(0x53435349);
    s.Pod(status); s.Pod(interrupts); s.Pod(command); s.Pod(mailboxes); s.Pod(incoming);
    s.Pod(wanted); s.Pod(mailboxBase); s.Pod(commandPending); s.Pod(scanning); s.Pod(mboInterrupt);
    s.Vec(params); s.Deque(reply); s.Pod(sense);
    if (!s.saving && (params.size() > 4 || reply.size() > 256 || wanted > 4 ||
        (mailboxes && incoming >= mailboxes) || mailboxBase > 0xFFFFFF)) s.ok = false;
}
