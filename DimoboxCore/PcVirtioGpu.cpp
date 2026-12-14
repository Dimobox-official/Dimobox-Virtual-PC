// virtio-gpu — см. PcVirtioGpu.h
#include "PcVirtioGpu.h"
#include "PcMachine.h"

#include <algorithm>
#include <cstdio>
#include <cstring>


namespace
{
    // команды и ответы (virtio_gpu.h)
    enum : uint32_t
    {
        CmdGetDisplayInfo = 0x0100,
        CmdResourceCreate2d = 0x0101,
        CmdResourceUnref = 0x0102,
        CmdSetScanout = 0x0103,
        CmdResourceFlush = 0x0104,
        CmdTransferToHost2d = 0x0105,
        CmdAttachBacking = 0x0106,
        CmdDetachBacking = 0x0107,
        CmdGetCapsetInfo = 0x0108,
        CmdGetCapset = 0x0109,
        CmdCtxCreate = 0x0200,
        CmdCtxDestroy = 0x0201,
        CmdCtxAttachResource = 0x0202,
        CmdCtxDetachResource = 0x0203,
        CmdResourceCreate3d = 0x0204,
        CmdTransferToHost3d = 0x0205,
        CmdTransferFromHost3d = 0x0206,
        CmdSubmit3d = 0x0207,
        CmdUpdateCursor = 0x0300,
        CmdMoveCursor = 0x0301,

        RespOkNoData = 0x1100,
        RespOkDisplayInfo = 0x1101,
        RespOkCapsetInfo = 0x1102,
        RespOkCapset = 0x1103,
        RespErrUnspec = 0x1200,
        RespErrInvalidResource = 0x1203,
    };

    const uint32_t HeaderSize = 24;

    uint32_t Get32(const std::vector<uint8_t>& v, size_t at) { uint32_t x = 0; if (at + 4 <= v.size()) std::memcpy(&x, v.data() + at, 4); return x; }
    uint64_t Get64(const std::vector<uint8_t>& v, size_t at) { uint64_t x = 0; if (at + 8 <= v.size()) std::memcpy(&x, v.data() + at, 8); return x; }
    void Put32(std::vector<uint8_t>& v, size_t at, uint32_t x) { if (at + 4 > v.size()) v.resize(at + 4); std::memcpy(v.data() + at, &x, 4); }
    void Put64(std::vector<uint8_t>& v, size_t at, uint64_t x) { if (at + 8 > v.size()) v.resize(at + 8); std::memcpy(v.data() + at, &x, 8); }

    // формат ресурса -> перестановка байтов в XRGB
    uint32_t ToXrgb(uint32_t format, uint32_t p)
    {
        switch (format)
        {
        case 1: case 2:                 // B8G8R8A8 / B8G8R8X8: байты B G R A = 0xAARRGGBB
            return p;
        case 3: case 4:                 // A8R8G8B8 / X8R8G8B8: байты A R G B
            return ((p >> 8) & 0xFFFFFF) | (p << 24);
        case 67: case 134:              // R8G8B8A8 / R8G8B8X8: байты R G B A
            return (p & 0xFF00FF00u) | ((p >> 16) & 0xFF) | ((p & 0xFF) << 16);
        case 68: case 121:              // X8B8G8R8 / A8B8G8R8: байты X B G R
            return ((p >> 24) & 0xFF) | ((p >> 8) & 0xFF00) | ((p << 8) & 0xFF0000) | (p << 24);
        default:
            return p;
        }
    }
}


void PcVirtioGpu::Reset()
{
    deviceFeatureSelect = 0;
    driverFeatureSelect = 0;
    driverFeatures = 0;
    msixConfig = 0xFFFF;
    status = 0;
    queueSelect = 0;
    isr = 0;

    for (Queue& q : queues)
    {
        q = Queue();
    }

    resources.clear();
    scanoutResource = 0;
    cursorResource = 0;

    // 3D: библиотека (и её контексты GL) — в потоке машины; сброс устройства — заново, без старых ресурсов
    gpu3d.reset();

    if (enabled && want3d)
    {
        gpu3d = PcCreateGpu3d();
    }
}


bool PcVirtioGpu::HostIov(const std::vector<std::pair<uint64_t, uint32_t>>& list, PcGpu3d::Iov& out)
{
    out.clear();

    for (auto& [addr, len] : list)
    {
        uint8_t* p = nullptr;

        if (addr + len <= m.ramSize && addr >= 0x100000)
        {
            p = m.ram + addr;
        }
        else if (addr >= 0x100000000ull)
        {
            p = m.HighPtr(addr);

            if (p && !m.HighPtr(addr + len - 1))
            {
                p = nullptr;
            }
        }

        if (!p)
        {
            return false;
        }

        out.push_back({ p, len });
    }

    return true;
}


void PcVirtioGpu::ReadBack(uint32_t id, Resource& r)
{
    if (r.width == 0 || r.height == 0)
    {
        return;
    }

    r.pixels.resize((size_t)r.width * r.height);

    if (gpu3d->ReadPixels(id, 0, 0, r.width, r.height, r.pixels.data()))
    {
        for (uint32_t& p : r.pixels)
        {
            p = ToXrgb(r.format, p);
        }
    }
}


bool PcVirtioGpu::Displaying() const
{
    if (!enabled || !scanoutResource || !(status & 4))
    {
        return false;
    }

    auto it = resources.find(scanoutResource);

    return it != resources.end() && !it->second.pixels.empty() && scanoutW > 0 && scanoutH > 0;
}


void PcVirtioGpu::Render(uint32_t* pixels, int& width, int& height) const
{
    const Resource& r = resources.at(scanoutResource);

    width = (int)std::min(scanoutW, r.width);
    height = (int)std::min(scanoutH, r.height);

    for (int y = 0; y < height; y++)
    {
        const uint32_t* src = r.pixels.data() + (size_t)(scanoutY + (uint32_t)y) * r.width + scanoutX;
        uint32_t* dst = pixels + (size_t)y * width;

        for (int x = 0; x < width; x++)
        {
            dst[x] = src[x] | 0xFF000000u;
        }
    }

    // курсор (ресурс 64x64 с альфой)
    auto cur = resources.find(cursorResource);

    if (cursorResource && cur != resources.end() && !cur->second.pixels.empty())
    {
        const Resource& c = cur->second;

        for (uint32_t cy = 0; cy < c.height; cy++)
        {
            int py = cursorY - cursorHotY + (int)cy;

            if (py < 0 || py >= height) continue;

            for (uint32_t cx = 0; cx < c.width; cx++)
            {
                int px = cursorX - cursorHotX + (int)cx;

                if (px < 0 || px >= width) continue;

                uint32_t s = c.pixels[(size_t)cy * c.width + cx];
                uint32_t a = s >> 24;

                if (a == 0) continue;

                uint32_t& d = pixels[(size_t)py * width + px];

                if (a == 255)
                {
                    d = s | 0xFF000000u;
                    continue;
                }

                uint32_t out = 0xFF000000u;

                for (int sh = 0; sh < 24; sh += 8)
                {
                    uint32_t sv = (s >> sh) & 0xFF, dv = (d >> sh) & 0xFF;
                    out |= ((sv * a + dv * (255 - a)) / 255) << sh;
                }

                d = out;
            }
        }
    }
}


// ---------------- регистры ----------------
// BAR0: 0000 общая конфигурация, 1000 ISR, 2000 конфигурация устройства, 3000 уведомления (шаг 4 на очередь)

uint32_t PcVirtioGpu::ReadCommon(uint32_t offset)
{
    const Queue& q = queues[queueSelect < 2 ? queueSelect : 0];
    bool valid = queueSelect < 2;

    switch (offset)
    {
    case 0x00: return deviceFeatureSelect;
    // слова признаков: 0 — VIRGL (бит 0), 1 — VIRTIO_F_VERSION_1 (бит 32), остальные — 0
    case 0x04: return deviceFeatureSelect == 1 ? 1u : (deviceFeatureSelect == 0 && gpu3d ? 1u : 0u);
    case 0x08: return driverFeatureSelect;
    case 0x0C: return driverFeatureSelect > 1 ? 0u : (uint32_t)(driverFeatures >> (driverFeatureSelect == 1 ? 32 : 0));
    case 0x10: return msixConfig;
    case 0x12: return 2;                                        // очереди: управление, курсор
    case 0x14: return status;
    case 0x15: return generation;
    case 0x16: return queueSelect;
    case 0x18: return valid ? q.size : 0;
    case 0x1A: return valid ? q.msix : 0xFFFF;
    case 0x1C: return valid ? q.enable : 0;
    case 0x1E: return valid ? queueSelect : 0;                  // queue_notify_off
    case 0x20: return (uint32_t)q.desc;
    case 0x24: return (uint32_t)(q.desc >> 32);
    case 0x28: return (uint32_t)q.avail;
    case 0x2C: return (uint32_t)(q.avail >> 32);
    case 0x30: return (uint32_t)q.used;
    case 0x34: return (uint32_t)(q.used >> 32);
    default: return 0;
    }
}


uint32_t PcVirtioGpu::Read(uint32_t offset, int bytes)
{
    uint32_t value = 0;

    if (offset < 0x1000)
    {
        // поля 8/16/32 бит: читаем выровненное слово поля и сдвигаем
        static const uint8_t starts[] = { 0x00, 0x04, 0x08, 0x0C, 0x10, 0x12, 0x14, 0x15, 0x16, 0x18, 0x1A, 0x1C, 0x1E, 0x20, 0x24, 0x28, 0x2C, 0x30, 0x34 };
        uint32_t base = 0;

        for (uint8_t st : starts)
        {
            if (st <= offset) base = st;
        }

        value = ReadCommon(base) >> (8 * (offset - base));
    }
    else if (offset < 0x2000)
    {
        value = isr;
        isr = 0;            // чтение ISR сбрасывает
    }
    else if (offset < 0x3000)
    {
        // virtio_gpu_config: events_read, events_clear, num_scanouts, num_capsets
        uint32_t cfg[4] = { 0, 0, 1, gpu3d ? gpu3d->CapsetCount() : 0u };
        uint32_t at = offset - 0x2000;

        if (at < 16)
        {
            uint32_t word = cfg[at / 4];
            value = word >> (8 * (at & 3));
        }
    }

    if (bytes == 1) value &= 0xFF;
    else if (bytes == 2) value &= 0xFFFF;

    return value;
}


void PcVirtioGpu::WriteCommon(uint32_t offset, uint32_t value, int bytes)
{
    Queue* q = queueSelect < 2 ? &queues[queueSelect] : nullptr;

    auto set64 = [&](uint64_t& field, bool high) { field = high ? ((field & 0xFFFFFFFFull) | ((uint64_t)value << 32)) : ((field & ~0xFFFFFFFFull) | value); };

    switch (offset)
    {
    case 0x00: deviceFeatureSelect = value; break;
    case 0x08: driverFeatureSelect = value; break;
    case 0x0C:
        // Linux пишет и слова 2, 3 (признаки 64-127) — их не храним, иначе затирается слово 0 (VIRGL)
        if (driverFeatureSelect == 1) driverFeatures = (driverFeatures & 0xFFFFFFFFull) | ((uint64_t)value << 32);
        else if (driverFeatureSelect == 0) driverFeatures = (driverFeatures & ~0xFFFFFFFFull) | value;
        break;
    case 0x10: msixConfig = (uint16_t)value; break;
    case 0x14:
        status = (uint8_t)value;

        if (status == 0)
        {
            Reset();
        }
        break;
    case 0x16: queueSelect = (uint16_t)value; break;
    case 0x18: if (q) q->size = (uint16_t)std::clamp<uint32_t>(value, 1, 1024); break;
    case 0x1A: if (q) q->msix = (uint16_t)value; break;
    case 0x1C: if (q) { q->enable = (uint16_t)value; q->lastAvail = 0; } break;
    case 0x20: if (q) set64(q->desc, false); break;
    case 0x24: if (q) set64(q->desc, true); break;
    case 0x28: if (q) set64(q->avail, false); break;
    case 0x2C: if (q) set64(q->avail, true); break;
    case 0x30: if (q) set64(q->used, false); break;
    case 0x34: if (q) set64(q->used, true); break;
    default: break;
    }

    (void)bytes;
}


void PcVirtioGpu::Write(uint32_t offset, uint32_t value, int bytes)
{
    if (offset < 0x1000)
    {
        // однобайтовая запись в 16/32-битное поле: собираем слово из текущего значения
        if (bytes < 4 && offset != 0x14)
        {
            static const uint8_t starts[] = { 0x00, 0x04, 0x08, 0x0C, 0x10, 0x12, 0x14, 0x15, 0x16, 0x18, 0x1A, 0x1C, 0x1E, 0x20, 0x24, 0x28, 0x2C, 0x30, 0x34 };
            uint32_t base = 0;

            for (uint8_t st : starts)
            {
                if (st <= offset) base = st;
            }

            if (base != offset || bytes == 1)
            {
                uint32_t shift = 8 * (offset - base);
                uint32_t mask = (bytes == 1 ? 0xFFu : 0xFFFFu) << shift;
                uint32_t merged = (ReadCommon(base) & ~mask) | ((value << shift) & mask);

                WriteCommon(base, merged, 4);
                return;
            }
        }

        WriteCommon(offset, value, bytes);
        return;
    }

    if (offset >= 0x3000 && offset < 0x3010)
    {
        // уведомление: номер очереди
        ProcessQueue((int)((offset - 0x3000) / 4));
    }
}


// ---------------- очереди ----------------

void PcVirtioGpu::ProcessQueue(int index)
{
    if (index < 0 || index > 1 || !(status & 4))
    {
        return;
    }

    Queue& q = queues[index];

    if (!q.enable || !q.desc || !q.avail || !q.used)
    {
        return;
    }

    bool any = false;

    for (int guard = 0; guard < 4096; guard++)
    {
        uint16_t availIdx = 0;
        m.MemRead(q.avail + 2, &availIdx, 2);

        if (q.lastAvail == availIdx)
        {
            break;
        }

        uint16_t head = 0;
        m.MemRead(q.avail + 4 + (uint64_t)(q.lastAvail % q.size) * 2, &head, 2);
        q.lastAvail++;

        // цепочка дескрипторов: сначала читаемые (запрос), потом записываемые (ответ)
        std::vector<uint8_t> request;
        std::vector<std::pair<uint64_t, uint32_t>> writable;
        uint16_t d = head;

        for (int n = 0; n < 64; n++)
        {
            uint8_t raw[16];
            m.MemRead(q.desc + (uint64_t)(d % q.size) * 16, raw, 16);

            uint64_t addr;
            uint32_t len;
            uint16_t flags, next;
            std::memcpy(&addr, raw, 8);
            std::memcpy(&len, raw + 8, 4);
            std::memcpy(&flags, raw + 12, 2);
            std::memcpy(&next, raw + 14, 2);

            if (flags & 2)
            {
                writable.push_back({ addr, len });
            }
            else if (len <= (1u << 20))
            {
                size_t at = request.size();
                request.resize(at + len);
                m.MemRead(addr, request.data() + at, len);
            }

            if (!(flags & 1))
            {
                break;
            }

            d = next;
        }

        std::vector<uint8_t> response;
        uint32_t length = Command(request, response);

        // ответ — в записываемые буферы
        uint32_t written = 0;

        for (auto& [addr, len] : writable)
        {
            uint32_t part = std::min(len, length - written);

            if (part == 0) break;

            m.MemWrite(addr, response.data() + written, part);
            written += part;
        }

        uint16_t usedIdx = 0;
        m.MemRead(q.used + 2, &usedIdx, 2);

        uint32_t elem[2] = { head, written };
        m.MemWrite(q.used + 4 + (uint64_t)(usedIdx % q.size) * 8, elem, 8);
        usedIdx++;
        m.MemWrite(q.used + 2, &usedIdx, 2);
        any = true;
    }

    if (any)
    {
        uint16_t availFlags = 0;
        m.MemRead(q.avail, &availFlags, 2);

        if (!(availFlags & 1))
        {
            isr |= 1;
            m.RaiseIrq(Irq);
        }
    }
}


void PcVirtioGpu::ReadBacking(const Resource& r, uint64_t offset, uint8_t* out, uint32_t length)
{
    uint64_t pos = 0;

    for (auto& [addr, len] : r.backing)
    {
        if (length == 0) break;

        if (offset < pos + len)
        {
            uint64_t inside = offset - pos;
            uint32_t part = (uint32_t)std::min<uint64_t>(len - inside, length);

            m.MemRead(addr + inside, out, part);
            out += part;
            offset += part;
            length -= part;
        }

        pos += len;
    }

    if (length)
    {
        std::memset(out, 0, length);
    }
}


uint32_t PcVirtioGpu::Command(const std::vector<uint8_t>& req, std::vector<uint8_t>& resp)
{
    commands++;

    uint32_t type = Get32(req, 0);
    uint32_t flags = Get32(req, 4);
    uint64_t fence = Get64(req, 8);

    resp.assign(HeaderSize, 0);

    auto reply = [&](uint32_t code) -> uint32_t
    {
        Put32(resp, 0, code);

        // забор (fence): вернуть тот же номер
        if (flags & 1)
        {
            Put32(resp, 4, 1);
            Put64(resp, 8, fence);
        }

        return (uint32_t)std::max<size_t>(resp.size(), HeaderSize);
    };

    switch (type)
    {
    case CmdGetDisplayInfo:
    {
        // 16 режимов по 24 байта: x, y, w, h, enabled, flags
        resp.resize(HeaderSize + 16 * 24, 0);
        Put32(resp, HeaderSize + 8, displayWidth);
        Put32(resp, HeaderSize + 12, displayHeight);
        Put32(resp, HeaderSize + 16, 1);
        return reply(RespOkDisplayInfo);
    }

    case CmdResourceCreate2d:
    {
        uint32_t id = Get32(req, 24), format = Get32(req, 28), w = Get32(req, 32), h = Get32(req, 36);

        if (!id || w == 0 || h == 0 || (uint64_t)w * h > (16384ull * 16384ull))
        {
            return reply(RespErrUnspec);
        }

        Resource& r = resources[id];
        r.format = format;
        r.width = w;
        r.height = h;
        r.pixels.assign((size_t)w * h, 0);
        r.backing.clear();

        if (Virgl())
        {
            // как у QEMU: 2D-текстура, цель рисования, строка 0 — сверху
            PcGpu3d::ResourceArgs a;
            a.handle = id;
            a.target = 2;
            a.format = format;
            a.bind = 1u << 1;
            a.width = w;
            a.height = h;
            a.flags = 1;
            gpu3d->ResourceCreate(a);
        }

        return reply(RespOkNoData);
    }

    case CmdResourceUnref:
    {
        uint32_t id = Get32(req, 24);

        if (id == scanoutResource) scanoutResource = 0;
        if (id == cursorResource) cursorResource = 0;

        resources.erase(id);

        if (Virgl())
        {
            gpu3d->ResourceUnref(id);
        }

        return reply(RespOkNoData);
    }

    case CmdSetScanout:
    {
        uint32_t x = Get32(req, 24), y = Get32(req, 28), w = Get32(req, 32), h = Get32(req, 36);
        uint32_t id = Get32(req, 44);

        if (id && !resources.count(id))
        {
            return reply(RespErrInvalidResource);
        }

        scanoutResource = id;
        scanoutX = x;
        scanoutY = y;
        scanoutW = w;
        scanoutH = h;
        return reply(RespOkNoData);
    }

    case CmdResourceFlush:
    {
        // virgl: кадр — в текстуре хоста, прочитать для экрана; 2D — рисуется прямо из ресурса
        uint32_t id = Get32(req, 40);
        auto it = resources.find(id);

        if (Virgl() && it != resources.end() && id == scanoutResource)
        {
            ReadBack(id, it->second);
        }

        return reply(RespOkNoData);
    }

    case CmdTransferToHost2d:
    {
        uint32_t x = Get32(req, 24), y = Get32(req, 28), w = Get32(req, 32), h = Get32(req, 36);
        uint64_t offset = Get64(req, 40);
        uint32_t id = Get32(req, 48);

        auto it = resources.find(id);

        if (it == resources.end())
        {
            return reply(RespErrInvalidResource);
        }

        Resource& r = it->second;

        if (Virgl())
        {
            PcGpu3d::Box box;
            box.x = x;
            box.y = y;
            box.w = w;
            box.h = h;
            box.d = 1;
            gpu3d->TransferToHost(id, 0, 0, 0, 0, box, offset);
            return reply(RespOkNoData);
        }

        if (x >= r.width || y >= r.height)
        {
            return reply(RespOkNoData);
        }

        w = std::min(w, r.width - x);
        h = std::min(h, r.height - y);

        uint64_t stride = (uint64_t)r.width * 4;
        std::vector<uint8_t> line((size_t)w * 4);

        for (uint32_t row = 0; row < h; row++)
        {
            ReadBacking(r, offset + stride * row, line.data(), w * 4);

            uint32_t* dst = r.pixels.data() + (size_t)(y + row) * r.width + x;

            for (uint32_t i = 0; i < w; i++)
            {
                uint32_t p;
                std::memcpy(&p, line.data() + (size_t)i * 4, 4);
                dst[i] = ToXrgb(r.format, p);
            }
        }

        return reply(RespOkNoData);
    }

    case CmdAttachBacking:
    {
        uint32_t id = Get32(req, 24), count = Get32(req, 28);
        auto it = resources.find(id);

        if (it == resources.end())
        {
            return reply(RespErrInvalidResource);
        }

        it->second.backing.clear();

        for (uint32_t i = 0; i < count && i < 65536; i++)
        {
            size_t at = 32 + (size_t)i * 16;

            if (at + 12 > req.size()) break;

            it->second.backing.push_back({ Get64(req, at), Get32(req, at + 8) });
        }

        if (Virgl())
        {
            PcGpu3d::Iov iov;

            if (!HostIov(it->second.backing, iov) || !gpu3d->AttachBacking(id, iov))
            {
                return reply(RespErrUnspec);
            }
        }

        return reply(RespOkNoData);
    }

    case CmdDetachBacking:
    {
        auto it = resources.find(Get32(req, 24));

        if (it != resources.end())
        {
            it->second.backing.clear();
        }

        if (Virgl())
        {
            gpu3d->DetachBacking(Get32(req, 24));
        }

        return reply(RespOkNoData);
    }

    case CmdUpdateCursor:
    case CmdMoveCursor:
    {
        // pos: scanout_id, x, y; resource_id, hot_x, hot_y
        cursorX = (int)Get32(req, 28);
        cursorY = (int)Get32(req, 32);

        if (type == CmdUpdateCursor)
        {
            cursorResource = Get32(req, 40);
            cursorHotX = (int)Get32(req, 44);
            cursorHotY = (int)Get32(req, 48);

            // virgl: картинка курсора — в текстуре хоста
            auto it = resources.find(cursorResource);

            if (Virgl() && cursorResource && it != resources.end())
            {
                ReadBack(cursorResource, it->second);
            }
        }

        return reply(RespOkNoData);
    }

    case CmdGetCapsetInfo:
    {
        uint32_t id = 0, maxVersion = 0, maxSize = 0;

        if (!gpu3d || !gpu3d->CapsetInfo(Get32(req, 24), id, maxVersion, maxSize))
        {
            return reply(RespErrUnspec);
        }

        resp.resize(HeaderSize + 16, 0);
        Put32(resp, HeaderSize, id);
        Put32(resp, HeaderSize + 4, maxVersion);
        Put32(resp, HeaderSize + 8, maxSize);
        return reply(RespOkCapsetInfo);
    }

    case CmdGetCapset:
    {
        std::vector<uint8_t> caps;

        if (!gpu3d || !gpu3d->Capset(Get32(req, 24), Get32(req, 28), caps))
        {
            return reply(RespErrUnspec);
        }

        resp.resize(HeaderSize, 0);
        resp.insert(resp.end(), caps.begin(), caps.end());
        return reply(RespOkCapset);
    }

    default:
        break;
    }

    // ---- 3D (virgl): контекст — в заголовке (ctx_id, смещение 16) ----
    if (!Virgl())
    {
        static int warned = 0;

        if (warned++ < 3)
        {
            std::fprintf(stderr, "virtio-gpu: 3D command %X refused: lib %d, driver features %llX\n", type, gpu3d ? 1 : 0, (unsigned long long)driverFeatures);
        }

        return reply(RespErrUnspec);
    }

    uint32_t ctx = Get32(req, 16);

    commands3d++;

    if (type == CmdCtxCreate) contexts3d++;

    switch (type)
    {
    case CmdCtxCreate:
    {
        // nlen, context_init, debug_name[64]
        uint32_t nlen = std::min<uint32_t>(Get32(req, 24), 64);
        char name[65] = {};

        if (req.size() >= 32 + nlen) std::memcpy(name, req.data() + 32, nlen);

        return reply(gpu3d->ContextCreate(ctx, name, nlen) ? RespOkNoData : RespErrUnspec);
    }

    case CmdCtxDestroy:
        gpu3d->ContextDestroy(ctx);
        return reply(RespOkNoData);

    case CmdCtxAttachResource:
        gpu3d->ContextAttach(ctx, Get32(req, 24));
        return reply(RespOkNoData);

    case CmdCtxDetachResource:
        gpu3d->ContextDetach(ctx, Get32(req, 24));
        return reply(RespOkNoData);

    case CmdResourceCreate3d:
    {
        PcGpu3d::ResourceArgs a;
        a.handle = Get32(req, 24);
        a.target = Get32(req, 28);
        a.format = Get32(req, 32);
        a.bind = Get32(req, 36);
        a.width = Get32(req, 40);
        a.height = Get32(req, 44);
        a.depth = Get32(req, 48);
        a.arraySize = Get32(req, 52);
        a.lastLevel = Get32(req, 56);
        a.samples = Get32(req, 60);
        a.flags = Get32(req, 64);

        if (!a.handle || !gpu3d->ResourceCreate(a))
        {
            return reply(RespErrUnspec);
        }

        Resource& r = resources[a.handle];
        r.format = a.format;
        r.width = a.width;
        r.height = a.height;
        r.pixels.clear();
        r.backing.clear();
        return reply(RespOkNoData);
    }

    case CmdTransferToHost3d:
    case CmdTransferFromHost3d:
    {
        // box (x y z w h d), offset (8), resource_id, level, stride, layer_stride
        PcGpu3d::Box box;
        box.x = Get32(req, 24);
        box.y = Get32(req, 28);
        box.z = Get32(req, 32);
        box.w = Get32(req, 36);
        box.h = Get32(req, 40);
        box.d = Get32(req, 44);
        uint64_t offset = Get64(req, 48);
        uint32_t id = Get32(req, 56), level = Get32(req, 60), stride = Get32(req, 64), layerStride = Get32(req, 68);

        bool ok = type == CmdTransferToHost3d ? gpu3d->TransferToHost(id, ctx, level, stride, layerStride, box, offset)
            : gpu3d->TransferFromHost(id, ctx, level, stride, layerStride, box, offset);

        if (ok && (flags & 1))
        {
            gpu3d->Finish(fence, ctx);
        }

        return reply(ok ? RespOkNoData : RespErrUnspec);
    }

    case CmdSubmit3d:
    {
        // size, padding, затем команды
        uint32_t size = Get32(req, 24);

        if (32 + (size_t)size > req.size())
        {
            return reply(RespErrUnspec);
        }

        bool ok = gpu3d->Submit(ctx, req.data() + 32, size);

        if (flags & 1)
        {
            gpu3d->Finish(fence, ctx);
        }

        return reply(ok ? RespOkNoData : RespErrUnspec);
    }

    default:
        return reply(RespErrUnspec);
    }
}
