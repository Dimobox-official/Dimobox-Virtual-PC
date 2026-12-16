#include "PcUsbDisk.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

#if defined(__linux__)
#include <cerrno>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif


namespace
{
    const uint32_t CbwSignature = 0x43425355;   // "USBC"
    const uint32_t CswSignature = 0x53425355;   // "USBS"

    void Put32(uint8_t* p, uint32_t v)
    {
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16);
        p[3] = (uint8_t)(v >> 24);
    }

    uint32_t Get32(const uint8_t* p)
    {
        return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
    }

    uint32_t Be32(const uint8_t* p)
    {
        return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
    }

    void PutBe32(uint8_t* p, uint32_t v)
    {
        p[0] = (uint8_t)(v >> 24);
        p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);
        p[3] = (uint8_t)v;
    }

    std::string Trim(const uint8_t* p, size_t n)
    {
        std::string s;

        for (size_t i = 0; i < n; i++)
        {
            s += (p[i] >= 0x20 && p[i] < 0x7F) ? (char)p[i] : ' ';
        }

        while (!s.empty() && s.back() == ' ')
        {
            s.pop_back();
        }

        while (!s.empty() && s.front() == ' ')
        {
            s.erase(s.begin());
        }

        return s;
    }


    // ---------------------------------------------------------------- диск поверх Bulk-Only Transport

    class UsbBotDisk : public PcImageFormat
    {

    public:

        UsbBotDisk(std::unique_ptr<UsbBulkTransport> t, bool canWrite) : transport(std::move(t)), writable(canWrite)
        {
        }

        const char* Name() const override { return "USB"; }

        uint64_t Size() const override { return blocks * blockSize; }

        // INQUIRY, ожидание готовности, ёмкость
        bool Init(std::string& error, std::string* product)
        {
            uint8_t inquiry[36] = {};
            uint8_t cdb[16] = { 0x12, 0, 0, 0, 36, 0 };

            if (Command(cdb, 6, 1, inquiry, 36) < 0 && Command(cdb, 6, 1, inquiry, 36) < 0)
            {
                error = "USB: the drive does not answer INQUIRY";
                return false;
            }

            if ((inquiry[0] & 0x1F) != 0x00 && (inquiry[0] & 0x1F) != 0x0E)
            {
                error = "USB: not a disk (SCSI type " + std::to_string(inquiry[0] & 0x1F) + ")";
                return false;
            }

            if (product)
            {
                *product = Trim(inquiry + 8, 8) + " " + Trim(inquiry + 16, 16);
            }

            // флешка после подключения может отвечать UNIT ATTENTION / NOT READY — до ~10 с
            bool ready = false;

            for (int i = 0; i < 50 && !ready; i++)
            {
                uint8_t tur[16] = { 0x00 };
                int r = Command(tur, 6, 0, nullptr, 0);

                if (r == 0)
                {
                    ready = true;
                    break;
                }

                if (r > 0)
                {
                    uint8_t key = Sense();

                    // нет носителя (кардридер без карты)
                    if (key == 0x02 && senseCode == 0x3A)
                    {
                        error = "USB: no medium in the drive";
                        return false;
                    }

                    if (key == 0x06)
                    {
                        continue;   // UNIT ATTENTION — сразу ещё раз
                    }
                }

                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }

            uint8_t cap[32] = {};
            uint8_t rc10[16] = { 0x25 };
            int r = -1;

            for (int i = 0; i < 3 && r != 0; i++)
            {
                r = Command(rc10, 10, 1, cap, 8);

                if (r > 0)
                {
                    Sense();
                }
            }

            if (r != 0)
            {
                error = "USB: READ CAPACITY failed";
                return false;
            }

            uint64_t last = Be32(cap);
            blockSize = Be32(cap + 4);

            if (last == 0xFFFFFFFF)
            {
                // больше 2 ТБ: READ CAPACITY(16)
                uint8_t rc16[16] = { 0x9E, 0x10 };
                PutBe32(rc16 + 10, 32);

                if (Command(rc16, 16, 1, cap, 32) != 0)
                {
                    error = "USB: READ CAPACITY(16) failed";
                    return false;
                }

                last = ((uint64_t)Be32(cap) << 32) | Be32(cap + 4);
                blockSize = Be32(cap + 8);
                use16 = true;
            }

            if (blockSize < 512 || blockSize > 65536 || (blockSize & 511) != 0)
            {
                error = "USB: unsupported block size " + std::to_string(blockSize);
                return false;
            }

            blocks = last + 1;
            use16 = use16 || blocks > 0xFFFFFFFFull;
            readOnly = false;

            return blocks > 0;
        }

        bool Read(uint64_t offset, uint8_t* buffer, uint32_t bytes) override
        {
            std::lock_guard<std::mutex> lock(mutex);

            return Access(offset, buffer, nullptr, bytes);
        }

        bool Write(uint64_t offset, const uint8_t* buffer, uint32_t bytes) override
        {
            if (!writable)
            {
                return false;
            }

            std::lock_guard<std::mutex> lock(mutex);

            return Access(offset, nullptr, buffer, bytes);
        }

        void Flush() override
        {
            if (!writable)
            {
                return;
            }

            std::lock_guard<std::mutex> lock(mutex);

            // SYNCHRONIZE CACHE(10); многие флешки не поддерживают — ошибка не важна
            uint8_t cdb[16] = { 0x35 };

            if (Command(cdb, 10, 0, nullptr, 0) > 0)
            {
                Sense();
            }
        }


    private:

        std::unique_ptr<UsbBulkTransport> transport;

        bool writable = false;

        std::mutex mutex;

        uint32_t tag = 1;

        uint64_t blocks = 0;

        uint32_t blockSize = 512;

        bool use16 = false;

        uint8_t senseCode = 0;

        // кусок одной передачи данных (одна команда READ/WRITE — до 64 КБ)
        static const uint32_t MaxCommandBytes = 65536;

        std::vector<uint8_t> scratch;

        void Recover()
        {
            transport->ResetRecovery();
        }

        // одна команда: dir 0 — без данных, 1 — данные от флешки, 2 — к флешке.
        // 0 — успех, 1 — CHECK CONDITION (подробности — REQUEST SENSE), -1 — сбой транспорта (выполнен сброс)
        int Command(const uint8_t* cdb, int length, int dir, uint8_t* data, uint32_t bytes)
        {
            uint8_t cbw[31] = {};
            uint32_t myTag = tag++;

            Put32(cbw, CbwSignature);
            Put32(cbw + 4, myTag);
            Put32(cbw + 8, bytes);
            cbw[12] = dir == 1 ? 0x80 : 0x00;
            cbw[13] = 0;
            cbw[14] = (uint8_t)length;
            std::memcpy(cbw + 15, cdb, (size_t)length);

            if (transport->BulkOut(cbw, 31) != 31)
            {
                Recover();
                return -1;
            }

            uint32_t moved = 0;

            while (dir != 0 && moved < bytes)
            {
                uint32_t piece = std::min<uint32_t>(bytes - moved, 16384);
                int r = dir == 1 ? transport->BulkIn(data + moved, piece) : transport->BulkOut(data + moved, piece);

                if (r == UsbBulkTransport::Stall)
                {
                    transport->ClearHalt(dir == 1);
                    break;
                }

                if (r < 0)
                {
                    Recover();
                    return -1;
                }

                moved += (uint32_t)r;

                if ((uint32_t)r < piece)
                {
                    break;      // короткий пакет — данных больше не будет
                }
            }

            uint8_t csw[13] = {};
            int r = transport->BulkIn(csw, 13);

            if (r == UsbBulkTransport::Stall)
            {
                transport->ClearHalt(true);
                r = transport->BulkIn(csw, 13);
            }

            if (r != 13 || Get32(csw) != CswSignature || Get32(csw + 4) != myTag)
            {
                Recover();
                return -1;
            }

            if (csw[12] == 0)
            {
                // флешка отдала меньше, чем просили
                return dir != 0 && moved < bytes ? 1 : 0;
            }

            if (csw[12] == 1)
            {
                return 1;
            }

            Recover();      // phase error
            return -1;
        }

        // REQUEST SENSE: ключ (0 — нет ошибки), senseCode — ASC
        uint8_t Sense()
        {
            uint8_t s[18] = {};
            uint8_t cdb[16] = { 0x03, 0, 0, 0, 18, 0 };

            if (Command(cdb, 6, 1, s, 18) < 0)
            {
                senseCode = 0;
                return 0;
            }

            senseCode = s[12];
            return s[2] & 0x0F;
        }

        // блоки флешки; повтор при сбое
        bool Blocks(uint64_t lba, uint32_t count, uint8_t* read, const uint8_t* write)
        {
            uint8_t cdb[16] = {};
            int length;

            if (use16)
            {
                cdb[0] = read ? 0x88 : 0x8A;
                PutBe32(cdb + 2, (uint32_t)(lba >> 32));
                PutBe32(cdb + 6, (uint32_t)lba);
                PutBe32(cdb + 10, count);
                length = 16;
            }
            else
            {
                cdb[0] = read ? 0x28 : 0x2A;
                PutBe32(cdb + 2, (uint32_t)lba);
                cdb[7] = (uint8_t)(count >> 8);
                cdb[8] = (uint8_t)count;
                length = 10;
            }

            for (int attempt = 0; attempt < 4; attempt++)
            {
                int r = Command(cdb, length, read ? 1 : 2, read ? read : const_cast<uint8_t*>(write), count * blockSize);

                if (r == 0)
                {
                    return true;
                }

                if (r > 0)
                {
                    uint8_t key = Sense();

                    // защита от записи (переключатель на флешке) — повторять бесполезно
                    if (key == 0x07)
                    {
                        return false;
                    }
                }
            }

            return false;
        }

        bool Access(uint64_t offset, uint8_t* read, const uint8_t* write, uint32_t bytes)
        {
            if (offset + bytes > Size())
            {
                return false;
            }

            uint32_t perCommand = std::max<uint32_t>(1, MaxCommandBytes / blockSize);

            while (bytes > 0)
            {
                uint64_t lba = offset / blockSize;
                uint32_t within = (uint32_t)(offset % blockSize);

                if (within == 0 && bytes >= blockSize)
                {
                    // целые блоки прямо в буфер
                    uint32_t count = std::min<uint32_t>(bytes / blockSize, perCommand);
                    uint32_t n = count * blockSize;

                    if (!Blocks(lba, count, read, write))
                    {
                        return false;
                    }

                    offset += n;
                    bytes -= n;

                    if (read) read += n;
                    if (write) write += n;
                    continue;
                }

                // часть блока (флешка с блоком 4 КБ): прочитать блок, поменять кусок, записать
                uint32_t n = std::min<uint32_t>(blockSize - within, bytes);

                scratch.resize(blockSize);

                if (!Blocks(lba, 1, scratch.data(), nullptr))
                {
                    return false;
                }

                if (read)
                {
                    std::memcpy(read, scratch.data() + within, n);
                    read += n;
                }
                else
                {
                    std::memcpy(scratch.data() + within, write, n);

                    if (!Blocks(lba, 1, nullptr, scratch.data()))
                    {
                        return false;
                    }

                    write += n;
                }

                offset += n;
                bytes -= n;
            }

            return true;
        }
    };


    // ---------------------------------------------------------------- флешка в памяти (для тестов)

    class UsbBotTestTransport : public UsbBulkTransport
    {

    public:

        UsbBotTestTransport(std::shared_ptr<std::vector<uint8_t>> m, uint32_t block) : media(std::move(m)), blockSize(block)
        {
        }

        int BulkOut(const uint8_t* data, uint32_t bytes) override
        {
            if (stalledOut)
            {
                return Stall;
            }

            if (state == State::Command)
            {
                if (bytes != 31 || Get32(data) != CbwSignature)
                {
                    stalledIn = stalledOut = true;
                    return Stall;
                }

                std::memcpy(cbw, data, 31);
                Execute();
                return 31;
            }

            if (state == State::DataOut)
            {
                uint32_t n = std::min<uint32_t>(bytes, (uint32_t)(outData.size() - outPos));

                std::memcpy(outData.data() + outPos, data, n);
                outPos += n;

                if (outPos >= outData.size())
                {
                    FinishWrite();
                }

                return (int)n;
            }

            stalledOut = true;
            return Stall;
        }

        int BulkIn(uint8_t* data, uint32_t bytes) override
        {
            if (stalledIn)
            {
                return Stall;
            }

            if (state == State::DataIn)
            {
                uint32_t n = std::min<uint32_t>(bytes, (uint32_t)(inData.size() - inPos));

                std::memcpy(data, inData.data() + inPos, n);
                inPos += n;

                if (inPos >= inData.size())
                {
                    // данных меньше, чем просил хост, — дальше STALL (как настоящая флешка)
                    if (inData.size() < expected)
                    {
                        stalledIn = true;
                    }

                    state = State::Status;
                }

                return (int)n;
            }

            if (state == State::Status && bytes >= 13)
            {
                Put32(data, CswSignature);
                std::memcpy(data + 4, cbw + 4, 4);
                Put32(data + 8, residue);
                data[12] = status;
                state = State::Command;
                return 13;
            }

            stalledIn = true;
            return Stall;
        }

        void ClearHalt(bool in) override
        {
            (in ? stalledIn : stalledOut) = false;
        }

        void ResetRecovery() override
        {
            stalledIn = stalledOut = false;
            state = State::Command;
            resets++;
        }

        int resets = 0;

        // первые команды отвечают UNIT ATTENTION (как после подключения)
        int unitAttention = 2;


    private:

        enum class State { Command, DataIn, DataOut, Status };

        std::shared_ptr<std::vector<uint8_t>> media;

        uint32_t blockSize;

        State state = State::Command;

        uint8_t cbw[31] = {};

        std::vector<uint8_t> inData, outData;

        size_t inPos = 0, outPos = 0;

        uint32_t expected = 0;

        uint32_t residue = 0;

        uint8_t status = 0;

        bool stalledIn = false, stalledOut = false;

        uint8_t senseKey = 0, senseAsc = 0;

        uint64_t writeLba = 0;

        void Fail(uint8_t key, uint8_t asc)
        {
            senseKey = key;
            senseAsc = asc;
            status = 1;
            residue = expected;

            if (expected)
            {
                // данные не передаются: STALL нужной точки
                ((cbw[12] & 0x80) ? stalledIn : stalledOut) = true;
            }

            state = State::Status;
        }

        void Reply(std::vector<uint8_t> data)
        {
            if (data.size() > expected)
            {
                data.resize(expected);
            }

            residue = expected - (uint32_t)data.size();
            status = 0;
            inData = std::move(data);
            inPos = 0;
            state = inData.empty() ? State::Status : State::DataIn;
        }

        void Execute()
        {
            const uint8_t* cdb = cbw + 15;
            uint64_t blocks = media->size() / blockSize;

            expected = Get32(cbw + 8);

            if (cdb[0] == 0x03)
            {
                std::vector<uint8_t> s(18, 0);
                s[0] = 0x70;
                s[2] = senseKey;
                s[7] = 10;
                s[12] = senseAsc;
                senseKey = senseAsc = 0;
                Reply(s);
                return;
            }

            if (cdb[0] == 0x12)
            {
                std::vector<uint8_t> s(36, 0);
                s[1] = 0x80;    // съёмный носитель
                s[4] = 31;
                std::memcpy(&s[8], "DIMOBOX ", 8);
                std::memcpy(&s[16], "Test Flash Disk ", 16);
                Reply(s);
                return;
            }

            if (unitAttention > 0)
            {
                unitAttention--;
                Fail(0x06, 0x28);
                return;
            }

            switch (cdb[0])
            {
            case 0x00:      // TEST UNIT READY
            case 0x35:      // SYNCHRONIZE CACHE
                Reply({});
                return;

            case 0x25:      // READ CAPACITY(10)
            {
                std::vector<uint8_t> s(8);
                PutBe32(&s[0], (uint32_t)(blocks - 1));
                PutBe32(&s[4], blockSize);
                Reply(s);
                return;
            }

            case 0x28:      // READ(10)
            case 0x2A:      // WRITE(10)
            {
                uint64_t lba = Be32(cdb + 2);
                uint32_t count = (cdb[7] << 8) | cdb[8];

                if (lba + count > blocks || count * blockSize != expected)
                {
                    Fail(0x05, 0x21);
                    return;
                }

                if (cdb[0] == 0x28)
                {
                    Reply(std::vector<uint8_t>(media->begin() + (size_t)(lba * blockSize), media->begin() + (size_t)((lba + count) * blockSize)));
                    return;
                }

                writeLba = lba;
                outData.assign(expected, 0);
                outPos = 0;
                residue = 0;
                status = 0;
                state = expected ? State::DataOut : State::Status;
                return;
            }

            default:
                Fail(0x05, 0x20);   // неизвестная команда
                return;
            }
        }

        void FinishWrite()
        {
            std::memcpy(media->data() + (size_t)(writeLba * blockSize), outData.data(), outData.size());
            state = State::Status;
        }
    };
}


std::unique_ptr<PcImageFormat> OpenUsbBotDisk(std::unique_ptr<UsbBulkTransport> transport, bool writable, std::string& error,
    std::string* product)
{
    if (!transport)
    {
        error = "USB: no transport";
        return nullptr;
    }

    auto disk = std::make_unique<UsbBotDisk>(std::move(transport), writable);

    if (!disk->Init(error, product))
    {
        return nullptr;
    }

    return disk;
}


std::unique_ptr<UsbBulkTransport> CreateUsbBotTestTransport(std::shared_ptr<std::vector<uint8_t>> media, uint32_t blockSize)
{
    return std::make_unique<UsbBotTestTransport>(std::move(media), blockSize);
}


// ---------------------------------------------------------------- usbfs (Linux, Android)

#if defined(__linux__)

namespace
{
    class UsbfsTransport : public UsbBulkTransport
    {

    public:

        UsbfsTransport(int file, int number, uint8_t in, uint8_t out) : fd(file), iface(number), epIn(in), epOut(out)
        {
        }

        ~UsbfsTransport() override
        {
            unsigned int n = (unsigned int)iface;

            ioctl(fd, USBDEVFS_RELEASEINTERFACE, &n);

            // вернуть флешку драйверу Android (снова появится в «Файлах»)
            usbdevfs_ioctl command = { iface, USBDEVFS_CONNECT, nullptr };

            ioctl(fd, USBDEVFS_IOCTL, &command);
            close(fd);
        }

        int BulkOut(const uint8_t* data, uint32_t bytes) override
        {
            return Bulk(epOut, const_cast<uint8_t*>(data), bytes);
        }

        int BulkIn(uint8_t* data, uint32_t bytes) override
        {
            return Bulk(epIn, data, bytes);
        }

        void ClearHalt(bool in) override
        {
            unsigned int ep = in ? epIn : epOut;

            ioctl(fd, USBDEVFS_CLEAR_HALT, &ep);
        }

        void ResetRecovery() override
        {
            usbdevfs_ctrltransfer c = {};

            c.bRequestType = 0x21;
            c.bRequest = 0xFF;
            c.wIndex = (uint16_t)iface;
            c.timeout = 5000;

            ioctl(fd, USBDEVFS_CONTROL, &c);
            ClearHalt(true);
            ClearHalt(false);
        }

        int Luns() override
        {
            uint8_t max = 0;
            usbdevfs_ctrltransfer c = {};

            c.bRequestType = 0xA1;
            c.bRequest = 0xFE;
            c.wIndex = (uint16_t)iface;
            c.wLength = 1;
            c.timeout = 2000;
            c.data = &max;

            if (ioctl(fd, USBDEVFS_CONTROL, &c) != 1)
            {
                ClearHalt(false);
                return 1;
            }

            return max + 1;
        }


    private:

        int fd;

        int iface;

        uint8_t epIn, epOut;

        int Bulk(uint8_t ep, uint8_t* data, uint32_t bytes)
        {
            usbdevfs_bulktransfer b = {};

            b.ep = ep;
            b.len = bytes;
            b.timeout = 20000;
            b.data = data;

            int r = ioctl(fd, USBDEVFS_BULK, &b);

            if (r < 0)
            {
                return errno == EPIPE ? Stall : Error;
            }

            return r;
        }
    };
}


std::unique_ptr<PcImageFormat> OpenUsbStorageFd(int source, bool writable, std::string& error, std::string* product)
{
    int fd = fcntl(source, F_DUPFD_CLOEXEC, 3);

    if (fd < 0)
    {
        error = "USB: bad descriptor";
        return nullptr;
    }

    // дескрипторы устройства и конфигураций: интерфейс класса 08h (Mass Storage), протокол 50h (Bulk-Only)
    std::vector<uint8_t> raw(65536);

    lseek(fd, 0, SEEK_SET);

    ssize_t n = read(fd, raw.data(), raw.size());
    int iface = -1;
    bool inside = false;
    uint8_t epIn = 0, epOut = 0;

    for (ssize_t pos = 0; n > 0 && pos + 2 <= n;)
    {
        int length = raw[(size_t)pos];
        int type = raw[(size_t)pos + 1];

        if (length < 2 || pos + length > n)
        {
            break;
        }

        if (type == 4 && length >= 9)
        {
            if (iface >= 0 && epIn && epOut)
            {
                break;      // нужный интерфейс уже найден
            }

            const uint8_t* d = &raw[(size_t)pos];

            inside = d[5] == 0x08 && d[7] == 0x50;
            iface = inside ? d[2] : -1;
            epIn = epOut = 0;
        }
        else if (type == 5 && length >= 7 && inside)
        {
            const uint8_t* d = &raw[(size_t)pos];

            if ((d[3] & 3) == 2)
            {
                ((d[2] & 0x80) ? epIn : epOut) = d[2];
            }
        }

        pos += length;
    }

    if (iface < 0 || !epIn || !epOut)
    {
        close(fd);
        error = "USB: the device is not a USB flash drive (Mass Storage, Bulk-Only)";
        return nullptr;
    }

    // забрать интерфейс у драйвера Android (usb-storage)
    usbdevfs_ioctl command = { iface, USBDEVFS_DISCONNECT, nullptr };

    ioctl(fd, USBDEVFS_IOCTL, &command);

    unsigned int number = (unsigned int)iface;

    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &number) != 0)
    {
        close(fd);
        error = "USB: cannot claim the flash drive (busy)";
        return nullptr;
    }

    auto transport = std::make_unique<UsbfsTransport>(fd, iface, epIn, epOut);

    transport->Luns();

    return OpenUsbBotDisk(std::move(transport), writable, error, product);
}

#else

std::unique_ptr<PcImageFormat> OpenUsbStorageFd(int, bool, std::string& error, std::string*)
{
    error = "USB flash drives are supported on Android only";
    return nullptr;
}

#endif
