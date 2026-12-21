#include "PcDevices.h"
#include "PcMachine.h"
#include "PcDisk.h"
#include "PcScsiCd.h"

#include <cstring>
#include <vector>


// Канал IDE: жёсткие диски (ATA PIO) и CD-ROM (ATAPI, пакетные команды SCSI/MMC).


namespace
{

    // строки ATA: старший байт слова — первый символ
    void AtaString(uint16_t* id, int word, int words, const char* s)
    {
        for (int i = 0; i < words * 2; i++)
        {
            char ch = *s ? *s++ : ' ';

            if (i & 1)
            {
                id[word + i / 2] |= (uint8_t)ch;
            }
            else
            {
                id[word + i / 2] = (uint16_t)((uint8_t)ch << 8);
            }
        }
    }


    void Be16(uint8_t* p, uint32_t v)
    {
        p[0] = (uint8_t)(v >> 8);
        p[1] = (uint8_t)v;
    }


    void Be32(uint8_t* p, uint32_t v)
    {
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
    }


    // коды смысла (sense) SCSI
    const uint8_t SenseNotReady = 0x02;
    const uint8_t SenseIllegal = 0x05;
    const uint8_t SenseUnitAttention = 0x06;

}



void PcAta::Reset()
{
    state = State::Idle;
    bufPos = bufLen = 0;
    remaining = 0;
    controlReg = 0;
    feature = hobFeature = 0;
    head = 0;
    streaming = false;
    bmCommand = 0;
    bmStatus = 0x60;        // оба устройства умеют DMA
    bmPrd = 0;
    dmaPending = false;
    packetDma = false;

    for (Unit& u : unit)
    {
        u.heads = 16;
        u.sectorsPerTrack = 63;
        u.multiple = 16;
        u.transferMode = 0x42;
        u.senseKey = 0;
        u.asc = 0;
        u.ascq = 0;
    }

    ResetTaskFile(0);
    ResetTaskFile(1);
}


void PcAta::Attach(int index, PcDisk* disk)
{
    unit[index].disk = disk;
    unit[index].cd = nullptr;
    ResetTaskFile(index);
}


void PcAta::AttachCd(int index, PcCdrom* cd)
{
    unit[index].cd = cd;
    unit[index].disk = nullptr;
    ResetTaskFile(index);
}


void PcAta::ResetTaskFile(int index)
{
    if (index == ((head >> 4) & 1))
    {
        Signature();
        hobCount = hobSector = hobCylLow = hobCylHigh = 0;
        status = Current().disk ? 0x50 : 0;
        return;
    }

    other = {};
    other.status = unit[index].disk ? 0x50 : 0;
    if (unit[index].cd)
    {
        other.cylLow = 0x14;
        other.cylHigh = 0xEB;
    }
}


void PcAta::Select(uint8_t value)
{
    // Во время передачи DRQ/BSY данные принадлежат устройству, принявшему команду.
    // Смена адресата до конца PIO или старта DMA повредила бы чужой диск.
    if (state != State::Idle || dmaPending) return;

    if ((head ^ value) & 0x10)
    {
        std::swap(status, other.status);
        std::swap(error, other.error);
        std::swap(count, other.count);
        std::swap(sector, other.sector);
        std::swap(cylLow, other.cylLow);
        std::swap(cylHigh, other.cylHigh);
        std::swap(hobCount, other.hobCount);
        std::swap(hobSector, other.hobSector);
        std::swap(hobCylLow, other.hobCylLow);
        std::swap(hobCylHigh, other.hobCylHigh);
    }
    head = value;
}


void PcAta::Signature()
{
    // подпись после сброса: у ATAPI в регистрах цилиндра 14h EBh
    count = 1;
    sector = 1;

    bool cd = IsCd();

    cylLow = cd ? 0x14 : 0x00;
    cylHigh = cd ? 0xEB : 0x00;
    error = 1;
}


void PcAta::Irq()
{
    if (pcTrace)
    {
        std::fprintf(pcTrace, "ata irq %d%s\n", irq, (controlReg & 0x02) ? " (masked nIEN)" : "");
    }

    if (!(controlReg & 0x02))
    {
        m.RaiseIrq(irq);
    }
}


void PcAta::Abort()
{
    state = State::Idle;
    error = 0x04;
    status = 0x51;

    Irq();
}


uint64_t PcAta::Address48() const
{
    return ((uint64_t)hobCylHigh << 40) | ((uint64_t)hobCylLow << 32) | ((uint64_t)hobSector << 24) |
        ((uint64_t)cylHigh << 16) | ((uint64_t)cylLow << 8) | sector;
}


uint64_t PcAta::Address()
{
    if (head & 0x40)
    {
        return ((uint64_t)(head & 0x0F) << 24) | ((uint64_t)cylHigh << 16) | ((uint64_t)cylLow << 8) | sector;
    }

    Unit& u = Current();

    uint64_t cyl = ((uint64_t)cylHigh << 8) | cylLow;

    return (cyl * u.heads + (head & 0x0F)) * u.sectorsPerTrack + (sector ? sector - 1 : 0);
}


void PcAta::SetAddress(uint64_t value)
{
    if (head & 0x40)
    {
        sector = (uint8_t)value;
        cylLow = (uint8_t)(value >> 8);
        cylHigh = (uint8_t)(value >> 16);
        head = (uint8_t)((head & 0xF0) | ((value >> 24) & 0x0F));
        return;
    }

    Unit& u = Current();

    uint64_t perCyl = (uint64_t)u.heads * u.sectorsPerTrack;
    uint64_t cyl = value / perCyl;
    uint64_t rest = value % perCyl;

    cylLow = (uint8_t)cyl;
    cylHigh = (uint8_t)(cyl >> 8);
    head = (uint8_t)((head & 0xF0) | (rest / u.sectorsPerTrack));
    sector = (uint8_t)(rest % u.sectorsPerTrack + 1);
}


bool PcAta::LoadBlock()
{
    uint32_t n = remaining < blockSize ? remaining : blockSize;

    if (!Current().disk->Read(lba, n, buffer))
    {
        return false;
    }

    bufPos = 0;
    bufLen = n * 512;

    return true;
}


// режимы DMA в IDENTIFY: multiword 0-2 (слово 63) и Ultra DMA 0-2, как у PIIX4 (слово 88); старшие байты — выбранный
static void DmaModes(uint16_t* id, uint8_t mode)
{
    id[63] = 0x0007;
    id[88] = 0x0007;

    if ((mode & 0xF8) == 0x20)
    {
        id[63] |= (uint16_t)(0x100 << (mode & 7));
    }
    else if ((mode & 0xF8) == 0x40)
    {
        id[88] |= (uint16_t)(0x100 << (mode & 7));
    }
}


void PcAta::Identify()
{
    uint16_t id[256] = {};

    PcDisk* disk = Current().disk;

    uint64_t total = disk->sectors;
    uint32_t cyl = (uint32_t)(total / (16 * 63));

    if (cyl > 16383)
    {
        cyl = 16383;
    }

    if (cyl == 0)
    {
        cyl = 1;
    }

    id[0] = 0x0040;
    id[1] = (uint16_t)cyl;
    id[3] = 16;
    id[4] = 512 * 63;
    id[5] = 512;
    id[6] = 63;
    // Системный диск и виртуальный диск общей папки не должны иметь один серийный номер.
    char serial[] = "DIMOBOX0000000000001";
    serial[19] += (base == 0x170 ? 2 : 0) + ((head >> 4) & 1);
    AtaString(id, 10, 10, serial);
    id[20] = 3;
    id[21] = 512;
    id[22] = 4;
    AtaString(id, 23, 4, "1.0");
    AtaString(id, 27, 20, "DIMOBOX HARDDISK");
    id[47] = 0x8010;
    id[49] = 0x0300;    // LBA и DMA
    id[51] = 0x0200;
    id[53] = 0x0007;    // слова 54-58, 64-70 и 88 действительны
    id[54] = (uint16_t)cyl;
    id[55] = (uint16_t)Current().heads;
    id[56] = (uint16_t)Current().sectorsPerTrack;

    uint32_t chsCapacity = cyl * Current().heads * Current().sectorsPerTrack;

    id[57] = (uint16_t)chsCapacity;
    id[58] = (uint16_t)(chsCapacity >> 16);
    id[59] = (uint16_t)(0x100 | Current().multiple);

    uint32_t lbaCapacity = total > 0x0FFFFFFF ? 0x0FFFFFFF : (uint32_t)total;

    id[60] = (uint16_t)lbaCapacity;
    id[61] = (uint16_t)(lbaCapacity >> 16);
    DmaModes(id, Current().transferMode);
    id[80] = 0x007E;
    id[82] = 0x4000;
    id[83] = 0x4400;    // LBA48
    id[84] = 0x4000;
    id[86] = 0x0400;
    id[100] = (uint16_t)total;
    id[101] = (uint16_t)(total >> 16);
    id[102] = (uint16_t)(total >> 32);
    id[103] = (uint16_t)(total >> 48);

    std::memcpy(buffer, id, 512);

    bufPos = 0;
    bufLen = 512;
    remaining = 0;
    state = State::Read;
    status = 0x58;

    Irq();
}


void PcAta::IdentifyPacket()
{
    uint16_t id[256] = {};

    // ATAPI, CD-ROM, съёмный носитель, пакеты по 12 байт
    id[0] = 0x85C0;
    AtaString(id, 10, 10, "DIMOBOXCD00000000001");
    AtaString(id, 23, 4, "1.0");
    AtaString(id, 27, 20, "DIMOBOX VIRTUAL CD-ROM");
    id[49] = 0x0300;
    id[51] = 0x0200;
    id[53] = 0x0007;
    DmaModes(id, Current().transferMode);
    id[64] = 0x0003;
    id[65] = 120;
    id[66] = 120;
    id[67] = 120;
    id[68] = 120;
    id[80] = 0x001E;
    id[82] = 0x4210;

    std::memcpy(buffer, id, 512);

    bufPos = 0;
    bufLen = 512;
    remaining = 0;
    state = State::Read;
    status = 0x58;

    Irq();
}


void PcAta::Command(uint8_t command)
{
    if (!Present())
    {
        // нет устройства: команда игнорируется
        return;
    }

    error = 0;

    if (IsCd())
    {
        switch (command)
        {
        case 0xA0:      // PACKET: ждём 12 байт команды; бит 0 Features — данные через DMA
            state = State::Packet;
            packetDma = (feature & 0x01) != 0;
            dmaPending = false;
            bufPos = 0;
            bufLen = 12;
            count = 0x01;       // CoD = 1, IO = 0
            status = 0x58;
            return;

        case 0xA1:
            IdentifyPacket();
            return;

        case 0x08:      // DEVICE RESET
        case 0x90:
            Signature();
            state = State::Idle;
            status = 0x00;
            return;

        case 0xEF:      // SET FEATURES (03h — режим передачи)
            if (feature == 0x03)
            {
                Current().transferMode = count;
            }

            status = 0x50;
            Irq();
            return;

        case 0xE7:
        case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE5:
            status = 0x50;
            Irq();
            return;

        default:
            // команды ATA (в том числе IDENTIFY DEVICE): отказ с подписью ATAPI
            Signature();
            Abort();
            return;
        }
    }

    switch (command)
    {
    case 0x20:      // READ SECTORS
    case 0x21:
    case 0xC4:      // READ MULTIPLE
    {
        if (command == 0xC4 && Current().multiple == 0)
        {
            Abort();
            return;
        }

        blockSize = command == 0xC4 ? Current().multiple : 1;
        remaining = count ? count : 256;
        lba = Address();

        if (lba + remaining > Current().disk->sectors || !LoadBlock())
        {
            error = 0x10;
            status = 0x51;
            state = State::Idle;
            Irq();
            return;
        }

        state = State::Read;
        status = 0x58;
        Irq();
        return;
    }

    case 0x30:      // WRITE SECTORS
    case 0x31:
    case 0xC5:      // WRITE MULTIPLE
    {
        if (command == 0xC5 && Current().multiple == 0)
        {
            Abort();
            return;
        }

        blockSize = command == 0xC5 ? Current().multiple : 1;
        remaining = count ? count : 256;
        lba = Address();

        if (lba + remaining > Current().disk->sectors)
        {
            error = 0x10;
            status = 0x51;
            Irq();
            return;
        }

        bufPos = 0;
        bufLen = (remaining < blockSize ? remaining : blockSize) * 512;
        state = State::Write;
        status = 0x58;
        return;
    }

    case 0x24:      // READ SECTORS EXT
    case 0x29:      // READ MULTIPLE EXT
    case 0x34:      // WRITE SECTORS EXT
    case 0x39:      // WRITE MULTIPLE EXT
    {
        bool write = command == 0x34 || command == 0x39;
        bool multiple = command == 0x29 || command == 0x39;

        if (multiple && Current().multiple == 0)
        {
            Abort();
            return;
        }

        uint32_t n = ((uint32_t)hobCount << 8) | count;

        blockSize = multiple ? Current().multiple : 1;
        remaining = n ? n : 65536;
        lba = Address48();

        if (lba + remaining > Current().disk->sectors || (!write && !LoadBlock()))
        {
            error = 0x10;
            status = 0x51;
            state = State::Idle;
            Irq();
            return;
        }

        if (write)
        {
            bufPos = 0;
            bufLen = (remaining < blockSize ? remaining : blockSize) * 512;
            state = State::Write;
            status = 0x58;
            return;
        }

        state = State::Read;
        status = 0x58;
        Irq();
        return;
    }

    case 0xC8:      // READ DMA
    case 0xC9:
    case 0xCA:      // WRITE DMA
    case 0xCB:
    case 0x25:      // READ DMA EXT
    case 0x35:      // WRITE DMA EXT
    {
        bool ext = command == 0x25 || command == 0x35;
        uint32_t n = ext ? (((uint32_t)hobCount << 8) | count) : count;

        remaining = n ? n : (ext ? 65536 : 256);
        lba = ext ? Address48() : Address();
        dmaWrite = command == 0xCA || command == 0xCB || command == 0x35;

        if (lba + remaining > Current().disk->sectors)
        {
            error = 0x10;
            status = 0x51;
            state = State::Idle;
            Irq();
            return;
        }

        // данные пойдут, когда драйвер запустит bus master
        state = State::Idle;
        status = 0xD0;          // BSY + DRDY
        dmaPending = true;

        if (bmCommand & 0x01)
        {
            DmaRun();
        }

        return;
    }

    case 0xEF:      // SET FEATURES (03h — режим передачи)
        if (feature == 0x03)
        {
            Current().transferMode = count;
        }

        status = 0x50;
        Irq();
        return;

    case 0x27:      // READ NATIVE MAX ADDRESS EXT
    {
        uint64_t max = Current().disk->sectors - 1;

        sector = (uint8_t)max;
        cylLow = (uint8_t)(max >> 8);
        cylHigh = (uint8_t)(max >> 16);
        hobSector = (uint8_t)(max >> 24);
        hobCylLow = (uint8_t)(max >> 32);
        hobCylHigh = (uint8_t)(max >> 40);
        status = 0x50;
        Irq();
        return;
    }

    case 0x40:      // READ VERIFY
    case 0x41:
    case 0x42:      // READ VERIFY EXT
    case 0xEA:      // FLUSH CACHE EXT
        status = 0x50;
        Irq();
        return;

    case 0xEC:      // IDENTIFY DEVICE
        Identify();
        return;

    case 0x91:      // INITIALIZE DEVICE PARAMETERS
        Current().heads = (uint32_t)(head & 0x0F) + 1;
        Current().sectorsPerTrack = count ? count : 1;
        status = 0x50;
        Irq();
        return;

    case 0xC6:      // SET MULTIPLE MODE
        if (count > 16 || (count & (count - 1)) != 0)
        {
            Abort();
            return;
        }

        Current().multiple = count;
        status = 0x50;
        Irq();
        return;

    case 0x90:      // EXECUTE DEVICE DIAGNOSTIC
        Signature();
        status = 0x50;
        Irq();
        return;

    case 0xF8:      // READ NATIVE MAX ADDRESS
    {
        uint64_t max = Current().disk->sectors - 1;

        head |= 0x40;
        SetAddress(max);
        status = 0x50;
        Irq();
        return;
    }

    case 0xE5:      // CHECK POWER MODE
        count = 0xFF;
        status = 0x50;
        Irq();
        return;

    case 0xA0:      // PACKET — это не ATAPI-устройство
    case 0xA1:      // IDENTIFY PACKET DEVICE
        Signature();
        Abort();
        return;

    default:
        if ((command & 0xF0) == 0x10 || command == 0x70 || command == 0xE7 || command == 0xEF ||
            (command >= 0xE0 && command <= 0xE3) || (command >= 0x94 && command <= 0x99) ||
            command == 0xDA || command == 0xDE || command == 0xDF)
        {
            status = 0x50;
            Irq();
            return;
        }

        Abort();
        return;
    }
}



// ============================================================
// ATAPI
// ============================================================

uint32_t PcAta::ByteLimit() const
{
    uint32_t limit = ((uint32_t)cylHigh << 8) | cylLow;

    if (limit == 0 || limit == 0xFFFF)
    {
        limit = 0xFFFE;
    }

    return limit & ~1u;
}


void PcAta::PacketDone()
{
    state = State::Idle;
    streaming = false;
    count = 0x03;           // IO = 1, CoD = 1: команда завершена
    status = 0x50;

    if (pcTrace)
    {
        std::fprintf(pcTrace, "ATAPI PacketDone\n");
    }

    Irq();
}


void PcAta::PacketError(uint8_t key, uint8_t asc, uint8_t ascq)
{
    Unit& u = Current();

    u.senseKey = key;
    u.asc = asc;
    u.ascq = ascq;

    if (packetCount)
    {
        packetLog[(packetCount - 1) & 15].key = key;
        packetLog[(packetCount - 1) & 15].asc = asc;
    }

    if (pcTrace)
    {
        std::fprintf(pcTrace, "ATAPI PacketError: key=%02X asc=%02X ascq=%02X\n", key, asc, ascq);
    }

    state = State::Idle;
    streaming = false;
    error = (uint8_t)((key << 4) | 0x04);
    count = 0x03;
    status = 0x51;

    Irq();
}


void PcAta::StartChunk()
{
    // буфер уже содержит pendingBytes данных; отдаём его порцией не больше предела
    uint32_t chunk = bufLen;

    cylLow = (uint8_t)chunk;
    cylHigh = (uint8_t)(chunk >> 8);
    count = 0x02;           // IO = 1, CoD = 0: данные к хосту
    status = 0x58;
    bufPos = 0;
    state = State::PacketIn;

    // DMA: данные заберёт bus master (сразу, если он уже запущен)
    if (packetDma)
    {
        dmaPending = true;

        if (bmCommand & 0x01)
        {
            DmaRun();
        }

        return;
    }

    Irq();
}


void PcAta::SendData(const uint8_t* data, uint32_t length, uint32_t allocation)
{
    if (length > allocation)
    {
        length = allocation;
    }

    if (length == 0)
    {
        PacketDone();
        return;
    }

    uint32_t limit = ByteLimit();

    if (length > limit)
    {
        length = limit;
    }

    std::memcpy(buffer, data, length);

    bufLen = length;
    streaming = false;

    StartChunk();
}


void PcAta::ExecutePacket()
{
    const uint8_t* cdb = packet;

    Unit& u = Current();
    PcCdrom* cd = u.cd;

    bool media = cd && cd->IsOpen();

    uint8_t op = cdb[0];

    {
        PacketLog& rec = packetLog[packetCount++ & 15];
        rec.op = op;
        rec.key = 0;
        rec.asc = 0;
        rec.cdb4 = cdb[4];
    }

    // после смены диска первая команда получает UNIT ATTENTION. Кроме INQUIRY, REQUEST SENSE и, по MMC, опроса
    // событий (GET EVENT STATUS NOTIFICATION) и GET CONFIGURATION: на ошибку опроса Windows (cdrom.sys) перестаёт
    // следить за носителем — диск, вставленный на ходу (дополнения на телефоне), не появлялся
    if (media && cd->changed && op != 0x12 && op != 0x03 && op != 0x4A && op != 0x46)
    {
        cd->changed = false;

        PacketError(SenseUnitAttention, 0x28);
        return;
    }

    uint8_t response[96] = {};

    switch (op)
    {
    case 0x00:      // TEST UNIT READY
        if (!media)
        {
            PacketError(SenseNotReady, 0x3A);
            return;
        }

        PacketDone();
        return;

    case 0x03:      // REQUEST SENSE
    {
        response[0] = 0x70;
        response[2] = u.senseKey;
        response[7] = 10;
        response[12] = u.asc;
        response[13] = u.ascq;

        u.senseKey = 0;
        u.asc = 0;
        u.ascq = 0;

        SendData(response, 18, cdb[4]);
        return;
    }

    case 0x12:      // INQUIRY
    {
        response[0] = 0x05;     // CD/DVD
        response[1] = 0x80;     // съёмный
        response[2] = 0x00;
        response[3] = 0x21;
        response[4] = 31;
        std::memcpy(response + 8, "DIMOBOX ", 8);
        std::memcpy(response + 16, "VIRTUAL CD-ROM  ", 16);
        std::memcpy(response + 32, "1.0 ", 4);

        SendData(response, 36, cdb[4]);
        return;
    }

    case 0x1A:      // MODE SENSE (6)
    case 0x5A:      // MODE SENSE (10)
    {
        uint32_t n = PcScsiCd::ModeSense(cdb, response);
        SendData(response, n, PcScsiCd::Allocation(cdb));
        return;
    }

    case 0x15:      // MODE SELECT (6)
    case 0x55:      // MODE SELECT (10)
    {
        uint32_t length = op == 0x55 ? (((uint32_t)cdb[7] << 8) | cdb[8]) : cdb[4];

        if (length == 0)
        {
            PacketDone();
            return;
        }

        // данные от хоста просто принимаем
        bufPos = 0;
        bufLen = length > sizeof(buffer) ? sizeof(buffer) : length;
        cylLow = (uint8_t)bufLen;
        cylHigh = (uint8_t)(bufLen >> 8);
        count = 0x00;
        status = 0x58;
        state = State::PacketOut;

        if (packetDma)
        {
            dmaPending = true;

            if (bmCommand & 0x01)
            {
                DmaRun();
            }

            return;
        }

        Irq();
        return;
    }

    case 0x1B:      // START STOP UNIT
    case 0x1E:      // PREVENT ALLOW MEDIUM REMOVAL
    case 0x2B:      // SEEK
    case 0xBB:      // SET CD SPEED
        PacketDone();
        return;

    case 0x25:      // READ CAPACITY
    {
        if (!media)
        {
            PacketError(SenseNotReady, 0x3A);
            return;
        }

        Be32(response, (uint32_t)cd->sectors - 1);
        Be32(response + 4, 2048);

        SendData(response, 8, 8);
        return;
    }

    case 0x28:      // READ (10)
    case 0xA8:      // READ (12)
    case 0xBE:      // READ CD
    {
        if (!media)
        {
            PacketError(SenseNotReady, 0x3A);
            return;
        }

        uint32_t start = ((uint32_t)cdb[2] << 24) | ((uint32_t)cdb[3] << 16) | ((uint32_t)cdb[4] << 8) | cdb[5];
        uint32_t blocks;

        if (op == 0x28)
        {
            blocks = ((uint32_t)cdb[7] << 8) | cdb[8];
        }
        else if (op == 0xA8)
        {
            blocks = ((uint32_t)cdb[6] << 24) | ((uint32_t)cdb[7] << 16) | ((uint32_t)cdb[8] << 8) | cdb[9];
        }
        else
        {
            blocks = ((uint32_t)cdb[6] << 16) | ((uint32_t)cdb[7] << 8) | cdb[8];

            // READ CD без пользовательских данных — нечего отдавать
            if (!(cdb[9] & 0x10))
            {
                PacketDone();
                return;
            }
        }

        if (pcTrace)
        {
            std::fprintf(pcTrace, "ATAPI READ: start=%u blocks=%u cd_sectors=%llu limit=%llu\n",
                start, blocks, cd ? (unsigned long long)cd->sectors : 0, (cd ? (unsigned long long)cd->sectors - start : 0));
        }

        if ((uint64_t)start + blocks > cd->sectors)
        {
            if (pcTrace)
            {
                std::fprintf(pcTrace, "ATAPI READ ERROR: LBA out of range (start=%u + blocks=%u > %llu)\n", start, blocks, cd ? (unsigned long long)cd->sectors : 0);
            }
            PacketError(SenseIllegal, 0x21);
            return;
        }

        if (blocks == 0)
        {
            PacketDone();
            return;
        }

        cdLba = start;
        cdBlocks = blocks;
        streaming = true;

        // порция: сколько целых секторов помещается в предел и буфер
        uint32_t perChunk = ByteLimit() / 2048;

        if (perChunk == 0)
        {
            perChunk = 1;
        }

        if (perChunk > sizeof(buffer) / 2048)
        {
            perChunk = sizeof(buffer) / 2048;
        }

        uint32_t n = cdBlocks < perChunk ? cdBlocks : perChunk;

        if (pcTrace)
        {
            std::fprintf(pcTrace, "ATAPI READ: reading cdLba=%llu n=%d perChunk=%u\n", (unsigned long long)cdLba, n, perChunk);
        }

        if (!cd->Read(cdLba, n, buffer))
        {
            if (pcTrace)
            {
                std::fprintf(pcTrace, "ATAPI READ: cd->Read FAILED\n");
            }
            PacketError(0x03, 0x11);
            return;
        }

        cdLba += n;
        cdBlocks -= n;
        bufLen = n * 2048;

        if (pcTrace)
        {
            std::fprintf(pcTrace, "ATAPI READ: cd->Read OK, cdLba now=%llu cdBlocks left=%u bufLen=%u\n", (unsigned long long)cdLba, cdBlocks, bufLen);
        }

        StartChunk();
        return;
    }

    case 0x43:      // READ TOC
    {
        if (!media)
        {
            PacketError(SenseNotReady, 0x3A);
            return;
        }

        uint32_t n = PcScsiCd::ReadToc(cdb, (uint32_t)cd->sectors, response);
        if (!n) PacketError(SenseIllegal, 0x24);
        else SendData(response, n, PcScsiCd::Allocation(cdb));
        return;
    }

    case 0x42:      // READ SUB-CHANNEL
    {
        response[1] = 0x15;     // нет воспроизведения аудио
        SendData(response, 4, ((uint32_t)cdb[7] << 8) | cdb[8]);
        return;
    }

    case 0x46:      // GET CONFIGURATION
    {
        // текущий профиль: DVD-ROM для дисков больше CD (установщики Windows 7 и новее), иначе CD-ROM
        bool dvd = media && cd->sectors > 900ull * 1024 * 1024 / 2048;
        uint16_t profile = !media ? 0x0000 : (dvd ? 0x0010 : 0x0008);

        uint8_t* p = response + 8;

        // 0000h — список профилей
        Be16(p, 0x0000); p[2] = 0x03; p[3] = 8;
        Be16(p + 4, 0x0010); p[6] = profile == 0x0010 ? 1 : 0;
        Be16(p + 8, 0x0008); p[10] = profile == 0x0008 ? 1 : 0;
        p += 12;

        // 0001h — ядро: интерфейс ATAPI
        Be16(p, 0x0001); p[2] = 0x0B; p[3] = 8;
        Be32(p + 4, 2);
        p += 12;

        // 0003h — съёмный носитель с лотком
        Be16(p, 0x0003); p[2] = 0x03; p[3] = 4;
        p[4] = 0x29;
        p += 8;

        // 001Fh — чтение DVD
        Be16(p, 0x001F); p[2] = (uint8_t)(dvd ? 0x01 : 0x00); p[3] = 0;
        p += 4;

        uint32_t total = (uint32_t)(p - response);

        Be32(response, total - 4);
        Be16(response + 6, profile);
        SendData(response, total, ((uint32_t)cdb[7] << 8) | cdb[8]);
        return;
    }

    case 0xAD:      // READ DVD STRUCTURE
    {
        if (!media)
        {
            PacketError(SenseNotReady, 0x3A);
            return;
        }

        uint32_t allocation = ((uint32_t)cdb[8] << 8) | cdb[9];

        if (cdb[7] == 0x00)
        {
            // физический формат: DVD-ROM, 120 мм, один слой
            std::vector<uint8_t> data(2052, 0);

            Be16(data.data(), 2050);
            data[4] = 0x01;
            data[5] = 0x02;
            data[6] = 0x01;
            data[7] = 0x10;

            uint32_t start = 0x030000;
            uint32_t end = start + (uint32_t)cd->sectors - 1;

            data[9] = (uint8_t)(start >> 16); data[10] = (uint8_t)(start >> 8); data[11] = (uint8_t)start;
            data[13] = (uint8_t)(end >> 16); data[14] = (uint8_t)(end >> 8); data[15] = (uint8_t)end;

            SendData(data.data(), 2052, allocation);
            return;
        }

        if (cdb[7] == 0x01)
        {
            // защита от копирования: нет
            Be16(response, 6);
            SendData(response, 8, allocation);
            return;
        }

        PacketError(SenseIllegal, 0x24);
        return;
    }

    case 0xA4:      // REPORT KEY
    {
        if ((cdb[10] & 0x3F) == 0x08)
        {
            // состояние RPC: регион не задан, схема RPC II
            Be16(response, 6);
            response[4] = 0x00;
            response[5] = 0xFF;
            response[6] = 0x01;
            SendData(response, 8, ((uint32_t)cdb[8] << 8) | cdb[9]);
            return;
        }

        PacketError(SenseIllegal, 0x24);
        return;
    }

    case 0x52:      // READ TRACK INFORMATION
    {
        if (!media)
        {
            PacketError(SenseNotReady, 0x3A);
            return;
        }

        Be16(response, 34);
        response[2] = 1;            // дорожка 1
        response[3] = 1;            // сессия 1
        response[5] = 0x04;         // данные
        response[6] = 0x01;         // режим 1
        Be32(response + 8, 0);
        Be32(response + 24, (uint32_t)cd->sectors);

        SendData(response, 36, ((uint32_t)cdb[7] << 8) | cdb[8]);
        return;
    }

    case 0x4A:      // GET EVENT STATUS NOTIFICATION
    {
        // поддерживаем класс «носитель» (4): Windows (cdrom.sys) по нему узнаёт, вставлен ли диск; без него
        // считает привод пустым и не читает его
        if (!(cdb[1] & 0x01))
        {
            PacketError(SenseIllegal, 0x24);        // только опрос (polled)
            return;
        }

        if (cdb[4] & 0x10)
        {
            Be16(response, 6);
            response[2] = 0x04;                     // класс: носитель
            response[3] = 0x10;                     // поддерживаемые классы
            response[4] = (media && cd->mediaEvent) ? 0x02 : 0x00;     // новый носитель / без изменений
            response[5] = media ? 0x02 : 0x00;      // носитель есть, лоток закрыт
            response[6] = 0;
            response[7] = 0;

            if (media)
            {
                cd->mediaEvent = false;
            }

            SendData(response, 8, ((uint32_t)cdb[7] << 8) | cdb[8]);
            return;
        }

        Be16(response, 2);
        response[2] = 0x80;     // запрошенных классов нет
        response[3] = 0x10;
        SendData(response, 4, ((uint32_t)cdb[7] << 8) | cdb[8]);
        return;
    }

    case 0x51:      // READ DISC INFORMATION
    {
        if (!media)
        {
            PacketError(SenseNotReady, 0x3A);
            return;
        }

        Be16(response, 32);
        response[2] = 0x0E;
        response[3] = 1;
        response[4] = 1;
        response[5] = 1;
        response[6] = 1;
        response[7] = 0x20;

        SendData(response, 34, ((uint32_t)cdb[7] << 8) | cdb[8]);
        return;
    }

    case 0xBD:      // MECHANISM STATUS
        SendData(response, 8, ((uint32_t)cdb[8] << 8) | cdb[9]);
        return;

    default:
        PacketError(SenseIllegal, 0x20);
        return;
    }
}



// ============================================================
// Порт данных
// ============================================================

// Первый элемент уже прошёл IoRead: если сработало другое устройство с тем
// же адресом порта, буфер не продвинулся и ускорять передачу нельзя.
uint32_t PcAta::CopyPioAfter(uint32_t before, uint8_t* dst, uint32_t width, uint32_t elements)
{
    if ((width != 2 && width != 4) || dmaPending ||
        (state != State::Read && !(state == State::PacketIn && !packetDma)) ||
        before >= sizeof(buffer) || bufPos != before + width || bufPos >= bufLen || bufLen > sizeof(buffer))
    {
        return 0;
    }

    // Последнее обращение (обе половины INSD) оставляем ReadData16:
    // там меняются LBA, статус, IRQ и может подгружаться следующая порция.
    const uint32_t available = (bufLen - bufPos - 1) / width;
    const uint32_t n = elements < available ? elements : available;
    if (n)
    {
        std::memcpy(dst, buffer + bufPos, n * width);
        bufPos += n * width;
    }
    return n;
}


uint16_t PcAta::ReadData16()
{
    if (state == State::PacketIn)
    {
        if (bufPos >= bufLen)
        {
            return 0xFFFF;
        }

        uint16_t value = (uint16_t)(buffer[bufPos] | (buffer[bufPos + 1] << 8));

        bufPos += 2;

        if (bufPos < bufLen)
        {
            return value;
        }

        // порция прочитана: следующая порция чтения CD или конец команды
        if (streaming && cdBlocks > 0)
        {
            uint32_t perChunk = ByteLimit() / 2048;

            if (perChunk == 0)
            {
                perChunk = 1;
            }

            if (perChunk > sizeof(buffer) / 2048)
            {
                perChunk = sizeof(buffer) / 2048;
            }

            uint32_t n = cdBlocks < perChunk ? cdBlocks : perChunk;

            if (!Current().cd || !Current().cd->Read(cdLba, n, buffer))
            {
                PacketError(0x03, 0x11);
                return value;
            }

            cdLba += n;
            cdBlocks -= n;
            bufLen = n * 2048;

            StartChunk();
            return value;
        }

        PacketDone();
        return value;
    }

    if (state != State::Read || bufPos >= bufLen)
    {
        return 0xFFFF;
    }

    uint16_t value = (uint16_t)(buffer[bufPos] | (buffer[bufPos + 1] << 8));

    bufPos += 2;

    if (bufPos >= bufLen)
    {
        uint32_t done = bufLen / 512;

        if (remaining > done)
        {
            remaining -= done;
            lba += done;

            if (!LoadBlock())
            {
                error = 0x10;
                status = 0x51;
                state = State::Idle;
                Irq();
                return value;
            }

            SetAddress(lba);
            status = 0x58;
            Irq();
        }
        else
        {
            // IDENTIFY также передаёт 512 байт, но не сдвигает LBA.
            if (remaining && !IsCd())
            {
                lba += done;
                SetAddress(lba - 1);
            }

            remaining = 0;
            state = State::Idle;
            status = 0x50;
        }
    }

    return value;
}


void PcAta::WriteData16(uint16_t value)
{
    if (state == State::Packet || state == State::PacketOut)
    {
        if (bufPos + 1 < sizeof(buffer))
        {
            buffer[bufPos] = (uint8_t)value;
            buffer[bufPos + 1] = (uint8_t)(value >> 8);
        }

        bufPos += 2;

        if (bufPos < bufLen)
        {
            return;
        }

        if (state == State::Packet)
        {
            std::memcpy(packet, buffer, 12);

            ExecutePacket();
        }
        else
        {
            PacketDone();
        }

        return;
    }

    if (state != State::Write || bufPos >= bufLen)
    {
        return;
    }

    buffer[bufPos] = (uint8_t)value;
    buffer[bufPos + 1] = (uint8_t)(value >> 8);

    bufPos += 2;

    if (bufPos < bufLen)
    {
        return;
    }

    uint32_t done = bufLen / 512;

    if (!Current().disk->Write(lba, done, buffer))
    {
        error = 0x10;
        status = 0x51;
        state = State::Idle;
        Irq();
        return;
    }

    remaining -= done;
    lba += done;

    if (remaining > 0)
    {
        bufPos = 0;
        bufLen = (remaining < blockSize ? remaining : blockSize) * 512;
        status = 0x58;
    }
    else
    {
        SetAddress(lba - 1);
        state = State::Idle;
        status = 0x50;
    }

    Irq();
}


uint32_t PcAta::Read(uint16_t port, int bytes)
{
    if (port == control)
    {
        return Present() ? status : 0x00;
    }

    switch (port - base)
    {
    case 0:
        if (bytes == 4)
        {
            uint32_t lo = ReadData16();

            return lo | ((uint32_t)ReadData16() << 16);
        }

        return ReadData16();

    case 1: return Present() ? error : 0;
    case 2: return (controlReg & 0x80) ? hobCount : count;
    case 3: return (controlReg & 0x80) ? hobSector : sector;
    case 4: return (controlReg & 0x80) ? hobCylLow : cylLow;
    case 5: return (controlReg & 0x80) ? hobCylHigh : cylHigh;
    case 6: return head | 0xA0;
    default: return Present() ? status : 0x00;
    }
}


void PcAta::Write(uint16_t port, uint32_t value, int bytes)
{
    portWrites++;

    if (port == base + 7)
    {
        lastCommand = (uint8_t)value;
        commands++;
    }

    if (port == control)
    {
        bool reset = (value & 0x04) != 0 && !(controlReg & 0x04);

        controlReg = (uint8_t)value;

        if (reset)
        {
            state = State::Idle;
            streaming = false;
            dmaPending = packetDma = false;
            feature = hobFeature = 0;
            head = 0;
            ResetTaskFile(0);
            ResetTaskFile(1);
        }

        return;
    }

    switch (port - base)
    {
    case 0:
        WriteData16((uint16_t)value);

        if (bytes == 4)
        {
            WriteData16((uint16_t)(value >> 16));
        }
        break;

    case 1: hobFeature = feature; feature = (uint8_t)value; break;
    // Драйверы могут записать адрес до выбора устройства. Параметры принимают оба.
    case 2:
        hobCount = count; other.hobCount = other.count;
        count = other.count = (uint8_t)value; break;
    case 3:
        hobSector = sector; other.hobSector = other.sector;
        sector = other.sector = (uint8_t)value; break;
    case 4:
        hobCylLow = cylLow; other.hobCylLow = other.cylLow;
        cylLow = other.cylLow = (uint8_t)value; break;
    case 5:
        hobCylHigh = cylHigh; other.hobCylHigh = other.cylHigh;
        cylHigh = other.cylHigh = (uint8_t)value; break;
    case 6: Select((uint8_t)value); break;
    default: Command((uint8_t)value); break;
    }
}



// ============================================================
// Bus master DMA (PIIX4)
// ============================================================

uint32_t PcAta::BmRead(int reg, int bytes)
{
    switch (reg)
    {
    case 0:
        return bmCommand;

    case 2:
        return bmStatus;

    case 4:
        return bytes == 4 ? bmPrd : (bmPrd & 0xFFFF);

    case 6:
        return bmPrd >> 16;

    default:
        return 0;
    }
}


void PcAta::BmWrite(int reg, uint32_t value, int bytes)
{
    switch (reg)
    {
    case 0:
    {
        bool start = (value & 0x01) && !(bmCommand & 0x01);

        bmCommand = (uint8_t)(value & 0x09);

        if (!(value & 0x01))
        {
            bmStatus &= (uint8_t)~0x01;
        }
        else if (start)
        {
            bmStatus |= 0x01;

            if (dmaPending)
            {
                DmaRun();
            }
        }

        return;
    }

    case 2:
        // биты 1 и 2 сбрасываются записью единицы, 5 и 6 — флаги «устройство умеет DMA»
        bmStatus = (uint8_t)((bmStatus & ~(value & 0x06)) & ~0x60);
        bmStatus |= (uint8_t)(value & 0x60);
        return;

    case 4:
        if (bytes == 4)
        {
            bmPrd = value & ~3u;
        }
        else
        {
            bmPrd = (bmPrd & 0xFFFF0000u) | (value & 0xFFFC);
        }
        return;

    case 6:
        bmPrd = (bmPrd & 0xFFFF) | ((value & 0xFFFF) << 16);
        return;

    default:
        return;
    }
}


bool PcAta::DmaTransfer(uint8_t* data, uint32_t length, bool toMemory, uint32_t& prd, uint32_t& entryAddress,
    uint32_t& entryLeft, bool& last)
{
    while (length > 0)
    {
        if (entryLeft == 0)
        {
            // PRD находится в обычной физической RAM. Проверка через `prd + 8`
            // могла переполнить uint32_t и разрешить чтение за концом m.ram.
            if (last || prd > m.ramSize || m.ramSize - prd < 8)
            {
                return false;
            }

            // запись PRD: физический адрес, размер (0 — 64 КБ), бит 31 — последняя
            uint32_t address;
            uint32_t size;

            std::memcpy(&address, m.ram + prd, 4);
            std::memcpy(&size, m.ram + prd + 4, 4);

            entryAddress = address & ~1u;
            entryLeft = (size & 0xFFFE) ? (size & 0xFFFE) : 0x10000;
            last = (size & 0x80000000u) != 0;
            prd += 8;
        }

        uint32_t n = length < entryLeft ? length : entryLeft;

        // Некорректный диапазон памяти завершает DMA с ошибкой, а не молча
        // отбрасывает часть передачи.
        if (entryAddress > m.ramSize || n > m.ramSize - entryAddress)
        {
            return false;
        }

        if (toMemory)
        {
            std::memcpy(m.ram + entryAddress, data, n);
            m.CodeWritten(entryAddress, n);
        }
        else
        {
            std::memcpy(data, m.ram + entryAddress, n);
        }

        data += n;
        length -= n;
        entryAddress += n;
        entryLeft -= n;
    }

    return true;
}


void PcAta::DmaDone(bool ok)
{
    dmaPending = false;

    // bus master остановился: прерывание, ошибка — если таблица PRD кончилась раньше данных
    bmStatus = (uint8_t)((bmStatus & ~0x01) | 0x04 | (ok ? 0 : 0x02));
}


void PcAta::DmaRun()
{
    uint32_t prd = bmPrd;
    uint32_t entryAddress = 0;
    uint32_t entryLeft = 0;
    bool last = false;

    // направление bus master должно совпадать с командой: бит 3 — запись в память
    bool toMemory = (bmCommand & 0x08) != 0;

    if (IsCd())
    {
        bool ok = true;

        if (state == State::PacketOut)
        {
            ok = DmaTransfer(buffer, bufLen, false, prd, entryAddress, entryLeft, last);
        }
        else if (state == State::PacketIn)
        {
            ok = toMemory && DmaTransfer(buffer, bufLen, true, prd, entryAddress, entryLeft, last);

            // остальные блоки чтения CD — прямо в память, порциями по размеру буфера
            while (ok && streaming && cdBlocks > 0)
            {
                uint32_t n = cdBlocks < sizeof(buffer) / 2048 ? cdBlocks : (uint32_t)(sizeof(buffer) / 2048);

                if (!Current().cd || !Current().cd->Read(cdLba, n, buffer))
                {
                    DmaDone(true);
                    PacketError(0x03, 0x11);
                    return;
                }

                cdLba += n;
                cdBlocks -= n;

                ok = DmaTransfer(buffer, n * 2048, true, prd, entryAddress, entryLeft, last);
            }
        }

        DmaDone(ok);
        PacketDone();
        return;
    }

    PcDisk* disk = Current().disk;
    bool ok = toMemory != dmaWrite;
    const uint32_t perChunk = sizeof(buffer) / 512;

    while (ok && remaining > 0)
    {
        uint32_t n = remaining < perChunk ? remaining : perChunk;

        if (dmaWrite)
        {
            ok = DmaTransfer(buffer, n * 512, false, prd, entryAddress, entryLeft, last) && disk->Write(lba, n, buffer);
        }
        else
        {
            ok = disk->Read(lba, n, buffer) && DmaTransfer(buffer, n * 512, true, prd, entryAddress, entryLeft, last);
        }

        if (ok)
        {
            lba += n;
            remaining -= n;
        }
    }

    if (lba > 0)
    {
        SetAddress(lba - 1);
    }

    DmaDone(ok);

    state = State::Idle;
    error = ok ? 0 : 0x84;      // ICRC + ABRT: передача оборвалась
    status = ok ? 0x50 : 0x51;

    Irq();
}
