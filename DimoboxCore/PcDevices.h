#pragma once

#include <cstdio>
#include <string>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>

class PcState;


class PcMachine;
class PcDisk;
class PcCdrom;


// Устройства PC-режима. Все, кроме очереди клавиш, работают только в потоке машины.


// ---- 8259A: два контроллера прерываний (ведущий 20h/21h, ведомый A0h/A1h на IRQ2) ----
class PcPic
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    void Reset();

    // фронт запроса IRQ 0..15
    void RaiseIrq(int irq);

    bool Pending() const { return pending; }

    // подтверждение прерывания процессором: номер вектора
    int Acknowledge();

    uint8_t Read(uint16_t port);

    void Write(uint16_t port, uint8_t value);

    uint8_t Mask(int chip) const { return c[chip].imr; }

    uint8_t VectorBase(int chip) const { return c[chip].base; }

    uint8_t Requests(int chip) const { return c[chip].irr; }

    uint8_t InService(int chip) const { return c[chip].isr; }


private:

    struct Chip
    {
        uint8_t irr = 0;
        uint8_t isr = 0;
        uint8_t imr = 0xFF;
        uint8_t base = 8;
        uint8_t step = 0;           // ожидаемое ICW (2, 3, 4) или 0
        uint8_t lowest = 7;         // самый низкий приоритет (для вращения)
        bool icw4 = false;
        bool single = false;
        bool readIsr = false;
        bool autoEoi = false;
        bool specialMask = false;
    };

    Chip c[2];

    bool pending = false;

    int Highest(const Chip& chip) const;

    void Update();

    void Eoi(Chip& chip, uint8_t value);
};


// ---- 8254: таймер (канал 0 — IRQ0, канал 2 — динамик) ----
class PcPit
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    static constexpr double Frequency = 1193182.0;

    void Reset();

    uint8_t Read(uint16_t port);

    void Write(uint16_t port, uint8_t value);

    // true, если канал 0 выдал очередной импульс (поднять IRQ0)
    bool Update();

    void SetGate2(bool on);

    bool Out2();

    // делитель канала (1..65536)
    uint32_t Reload(int channel) const { return ch[channel].reload; }

    uint8_t Mode(int channel) const { return ch[channel].mode; }

    // часы таймера (для сдвига отметок времени при восстановлении снимка)
    uint64_t Clock() const { return Now(); }


private:

    struct Channel
    {
        uint8_t mode = 3;
        uint8_t access = 3;
        uint32_t reload = 65536;
        uint64_t start = 0;
        uint64_t fired = 0;
        bool loaded = false;
        bool writeHigh = false;
        uint8_t lowByte = 0;
        bool latched = false;
        uint16_t latch = 0;
        bool readHigh = false;
        bool statusLatched = false;
        uint8_t status = 0;
    };

    Channel ch[3];

    bool gate2 = false;

    uint64_t Now() const;

    uint16_t Counter(int index, uint64_t now) const;

    bool Output(int index, uint64_t now) const;
};


// ---- 8042: контроллер клавиатуры (порты 60h и 64h), A20 и сброс ----
class PcKbc
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    explicit PcKbc(PcMachine& machine) : m(machine) {}
    std::string DebugState();

    void Reset();

    uint8_t ReadData();

    uint8_t ReadStatus();

    void WriteData(uint8_t value);

    void WriteCommand(uint8_t value);

    // перемещает следующий байт в выходной буфер и поднимает IRQ1/IRQ12
    void Update();

    // скан-коды набора 1 от окна (любой поток)
    void PushScancodes(const uint8_t* codes, int count);

    // мышь PS/2 (любой поток): смещение (dy > 0 — вверх), колесо, кнопки (1 — левая, 2 — правая, 4 — средняя)
    void MoveMouse(int dx, int dy, int wheel, uint8_t buttons);

    // гость включил передачу данных мыши
    bool MouseEnabled();

    // для BIOS (INT 15h C2): включить мышь, IRQ12 и порт мыши в контроллере
    // wheel — режим колеса IntelliMouse (пакеты по 4 байта: графическая оболочка Dimobox Core)
    void BiosMouse(bool on, bool wheel = false);

    void BiosMouseReset();

    uint8_t MouseId();


private:

    PcMachine& m;

    std::mutex hostMutex;

    // мышь: пакеты для порта 60h и состояние устройства (под hostMutex)
    std::deque<uint8_t> mouseQueue;
    // последний пакет движения ещё не начат гостем: новые смещения складываются в него, а не в очередь
    // (иначе, пока гость занят, движения копятся и потом проигрываются ускоренно)
    uint64_t mousePushed = 0;
    uint64_t mousePopped = 0;
    uint64_t mouseLastPacket = ~0ull;
    bool mouseReporting = false;
    uint8_t mouseId = 0;
    uint8_t mouseRate = 100;
    uint8_t mouseResolution = 2;
    uint8_t mouseArgument = 0;
    uint8_t rateHistory[3] = {};

    void MouseCommand(uint8_t value);

    std::deque<uint8_t> hostKeys;

    // ответы контроллера и клавиатуры: значение и флаг «от мыши»
    std::deque<std::pair<uint8_t, bool>> replies;

    uint8_t outByte = 0;
    bool outFull = false;
    bool outAux = false;
    uint64_t outSinceMs = 0;     // когда байт лёг в буфер: гость не забрал за 200 мс — повторить IRQ

    uint8_t commandByte = 0x45;
    uint8_t pendingCommand = 0;
    uint8_t keyboardCommand = 0;
    bool scanning = true;
    bool lastWasCommand = false;

    void Reply(uint8_t value, bool aux = false);

    void Load();
};


// ---- MC146818: часы реального времени и CMOS (порты 70h/71h) ----
class PcCmos
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    explicit PcCmos(PcMachine& machine) : m(machine) {}

    void Reset();

    uint8_t Read(uint16_t port);

    void Write(uint16_t port, uint8_t value);

    // периодическое прерывание RTC (IRQ8)
    void Update();

    uint8_t reg[128] = {};


private:

    PcMachine& m;

    uint8_t index = 0;

    uint64_t lastPeriodic = 0;

    uint8_t ToBcd(int value) const;

    uint8_t TimeRegister(int r) const;
};


// ---- VGA: регистры (3B0h..3DFh) и палитра; память — в ОЗУ машины A0000..BFFFF ----
class PcVga
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    void Reset();

    uint8_t Read(uint16_t port);

    void Write(uint16_t port, uint8_t value);

    // режим BIOS (3 — текст 80x25, 13h — 320x200x256), его читает окно
    std::atomic<int> mode{ 3 };

    std::atomic<int> textRows{ 25 };

    std::atomic<int> textColumns{ 80 };

    std::atomic<int> charHeight{ 16 };

    uint8_t crtc[32] = {};

    uint8_t seq[8] = {};

    uint8_t gc[16] = {};

    uint8_t attr[32] = {};

    uint8_t dac[256][3] = {};

    uint8_t misc = 0x67;

    uint8_t dacMask = 0xFF;

    uint32_t StartAddress() const { return ((uint32_t)crtc[0x0C] << 8) | crtc[0x0D]; }

    uint32_t CursorAddress() const { return ((uint32_t)crtc[0x0E] << 8) | crtc[0x0F]; }

    bool CursorVisible() const { return (crtc[0x0A] & 0x20) == 0; }

    bool BlinkEnabled() const { return (attr[0x10] & 0x08) != 0; }

    void SetDefaultPalette();

    // стандартные значения регистров для режима BIOS (3, 0Dh, 0Eh, 10h, 11h, 12h, 13h)
    void LoadModeRegisters(int biosMode);


    // ---- планарная память (режимы 16 цветов и «режим X») ----

    // 4 плоскости по 64 КБ: окно A0000..AFFFF, когда включена графика без chain-4
    uint8_t planes[4][65536] = {};

    bool Planar() const { return (gc[6] & 0x01) && !(seq[4] & 0x08); }

    // доступ к плоскостям в текстовом режиме (загрузка шрифта): A0000, без odd/even, без графики
    bool FontAccess() const { return !(gc[6] & 0x01) && (gc[6] & 0x08) == 0 && (seq[4] & 0x0C) == 0x04; }

    // шрифт в знакогенератор: плоскость 2, 32 байта на символ, блок 0..7 (как у регистра SEQ 3)
    void LoadFont(const uint8_t* font, int height, int first, int count, int block);

    // начало таблицы символов A (SEQ 3) в плоскости 2
    uint32_t FontBase(bool mapA = true) const;

    uint8_t ReadPlanar(uint32_t offset);

    void WritePlanar(uint32_t offset, uint8_t value);

    // экран по регистрам CRTC: ширина, высота, байт на строку
    int DisplayWidth() const;

    int DisplayHeight() const;

    uint32_t LineBytes() const { return (uint32_t)crtc[0x13] * 2; }


    // ---- VESA VBE: режимы выше 640x480 (видеопамять — PcMachine::vram) ----

    struct Vbe
    {
        bool enabled = false;
        uint16_t mode = 0;
        int width = 0;
        int height = 0;
        int bpp = 0;
        uint32_t pitch = 0;     // байт на строку
        uint32_t start = 0;     // смещение начала кадра в видеопамяти
        uint32_t bank = 0;      // окно 64 КБ в A0000
    };

    Vbe vbe;


private:

    uint8_t crtcIndex = 0;
    uint8_t seqIndex = 0;
    uint8_t gcIndex = 0;
    uint8_t attrIndex = 0;
    bool attrFlip = false;
    uint8_t dacWrite = 0;
    uint8_t dacRead = 0;
    uint8_t dacComponent = 0;
    uint32_t statusReads = 0;

    uint8_t latch[4] = {};
};


// ---- IDE: канал ATA (жёсткий диск) и ATAPI (CD-ROM) ----
// первичный канал 1F0h..1F7h, 3F6h, IRQ14; вторичный 170h..177h, 376h, IRQ15
class PcAta
{

public:


    // снимок состояния (PcSnapshot.cpp): сохранить или восстановить поля
    void Snapshot(PcState& s);
    PcAta(PcMachine& machine, uint16_t basePort, uint16_t controlPort, int irqLine)
        : m(machine), base(basePort), control(controlPort), irq(irqLine) {}

    void Reset();
    void SnapshotOther(PcState& s);

    void Attach(int unit, PcDisk* disk);

    void AttachCd(int unit, PcCdrom* cd);

    bool Handles(uint16_t port) const { return (port >= base && port <= base + 7) || port == control; }

    bool IsDataPort(uint16_t port) const { return port == base; }

    // Ускорение REP INS только после обычного чтения с этого же порта.
    uint32_t PioPosition() const { return bufPos; }
    uint32_t CopyPioAfter(uint32_t before, uint8_t* dst, uint32_t width, uint32_t elements);

    uint32_t Read(uint16_t port, int bytes);

    void Write(uint16_t port, uint32_t value, int bytes);

    // bus master DMA (PIIX4, BAR4): регистры канала 0..7 — команда, состояние, адрес таблицы PRD
    uint32_t BmRead(int reg, int bytes);

    // для отладки: регистры и состояние
    std::string Debug() const
    {
        char t[160];
        std::snprintf(t, sizeof(t), "st %02X err %02X ctl %02X state %d dma %d/%d bmc %02X bms %02X cnt %02X pkt %02X",
            status, error, controlReg, (int)state, dmaPending ? 1 : 0, packetDma ? 1 : 0, bmCommand, bmStatus, count, packet[0]);
        return t;
    }

    void BmWrite(int reg, uint32_t value, int bytes);

    // счётчики для замеров (dimocli): записи в порты канала, команды, последняя команда
    uint64_t portWrites = 0;
    uint64_t commands = 0;
    uint8_t lastCommand = 0;

    // журнал пакетов ATAPI (dimocli): код и ответ (0 — успех, иначе ключ/ASC)
    struct PacketLog { uint8_t op; uint8_t key; uint8_t asc; uint8_t cdb4; };
    PacketLog packetLog[16] = {};
    uint32_t packetCount = 0;


private:

    PcMachine& m;

    uint16_t base;
    uint16_t control;
    int irq;

    // bus master: команда (бит 0 — пуск, бит 3 — в память), состояние (0 — идёт, 1 — ошибка, 2 — прерывание)
    uint8_t bmCommand = 0;
    uint8_t bmStatus = 0;
    uint32_t bmPrd = 0;

    // команда DMA ждёт пуска bus master; у ATAPI — флаг DMA в регистре Features у PACKET
    bool dmaPending = false;
    bool dmaWrite = false;
    bool packetDma = false;

    void DmaRun();

    // данные по таблице PRD: в память (toMemory) или из памяти; false — таблица кончилась раньше
    bool DmaTransfer(uint8_t* data, uint32_t length, bool toMemory, uint32_t& prd, uint32_t& entryAddress,
        uint32_t& entryLeft, bool& last);

    void DmaDone(bool ok);

    struct Unit
    {
        PcDisk* disk = nullptr;
        PcCdrom* cd = nullptr;
        uint32_t heads = 16;
        uint32_t sectorsPerTrack = 63;
        uint8_t multiple = 16;
        uint8_t transferMode = 0x42;    // SET FEATURES 03h: 40h + n — Ultra DMA n, 20h + n — multiword DMA
        uint8_t senseKey = 0;
        uint8_t asc = 0;
        uint8_t ascq = 0;
    };

    Unit unit[2];

    // Устройства на шлейфе видят одни и те же записи в порты, но возвращают каждый
    // свои результаты команд. Здесь храним регистры невыбранного устройства.
    struct TaskFile
    {
        uint8_t count = 1, sector = 1, cylLow = 0, cylHigh = 0;
        uint8_t status = 0x50, error = 1;
        uint8_t hobCount = 0, hobSector = 0, hobCylLow = 0, hobCylHigh = 0;
    } other;

    void ResetTaskFile(int index);
    void Select(uint8_t value);

    uint8_t feature = 0;
    uint8_t count = 1;
    uint8_t sector = 1;
    uint8_t cylLow = 0;
    uint8_t cylHigh = 0;
    uint8_t head = 0;
    uint8_t status = 0x50;
    uint8_t error = 1;
    uint8_t controlReg = 0;

    // LBA48: предыдущие значения регистров (High Order Byte)
    uint8_t hobFeature = 0;
    uint8_t hobCount = 0;
    uint8_t hobSector = 0;
    uint8_t hobCylLow = 0;
    uint8_t hobCylHigh = 0;

    uint64_t Address48() const;

    enum class State { Idle, Read, Write, Packet, PacketIn, PacketOut };

    State state = State::Idle;

    uint8_t buffer[512 * 256] = {};
    uint32_t bufPos = 0;
    uint32_t bufLen = 0;
    uint32_t remaining = 0;
    uint32_t blockSize = 1;
    uint64_t lba = 0;

    // ATAPI: пакет команды и потоковое чтение блоков CD
    uint8_t packet[12] = {};
    uint64_t cdLba = 0;
    uint32_t cdBlocks = 0;
    uint32_t pendingBytes = 0;
    bool streaming = false;

    Unit& Current() { return unit[(head >> 4) & 1]; }

    bool Present() { return Current().disk != nullptr || Current().cd != nullptr; }

    bool IsCd() { return Current().cd != nullptr; }

    uint64_t Address();

    void SetAddress(uint64_t value);

    void Command(uint8_t command);

    void Abort();

    void Irq();

    void Identify();

    void IdentifyPacket();

    bool LoadBlock();

    uint16_t ReadData16();

    void WriteData16(uint16_t value);

    void Signature();

    // ATAPI
    void ExecutePacket();

    void PacketDone();

    void PacketError(uint8_t key, uint8_t asc, uint8_t ascq = 0);

    void SendData(const uint8_t* data, uint32_t length, uint32_t allocation);

    void StartChunk();

    uint32_t ByteLimit() const;
};
