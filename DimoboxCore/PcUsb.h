#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class PcMachine;
class PcState;


// результат передачи USB
enum class UsbResult
{
    Ok,
    Stall,
    Error,
    Gone
};


// Устройство за портом USB-контроллера. Передачи — целиком (управляющая: 8 байт SETUP + данные), асинхронно:
// Submit ставит в очередь, Poll отдаёт готовые. Стандартные запросы, меняющие состояние устройства на хосте,
// идут отдельными вызовами (проброс: их нужно выполнить через ядро хоста, а не просто переслать).
class UsbDevice
{

public:

    virtual ~UsbDevice() {}

    virtual std::string Name() const = 0;

    // 1 — низкая, 2 — полная, 3 — высокая скорость (как enum usb_device_speed в Linux)
    virtual int Speed() const { return 3; }

    // ep: номер конечной точки | 0x80 для IN; type: 0 управление, 1 изохронная, 2 bulk, 3 прерывания.
    // Для управления setup — 8 байт, data — данные OUT или место под IN (размер = wLength)
    virtual bool Submit(uint64_t id, int ep, int type, const uint8_t* setup, const std::vector<uint8_t>& data) = 0;

    struct Done
    {
        uint64_t id = 0;
        UsbResult result = UsbResult::Ok;
        std::vector<uint8_t> data;      // для IN — принятые байты (ровно actual)
        size_t actual = 0;
    };

    virtual bool Poll(Done& done) = 0;

    virtual void Cancel(uint64_t id) = 0;

    virtual UsbResult SetConfiguration(int value) = 0;

    virtual UsbResult SetInterface(int iface, int alt) = 0;

    virtual UsbResult ClearHalt(int ep) = 0;

    // тип конечной точки по дескрипторам устройства (2 — bulk, если не нашли)
    virtual int EndpointType(int ep) = 0;
};


// Проброс настоящего устройства: файл usbfs (Linux/Android, дескриптор от UsbManager.openDevice).
// Дескриптор копируется (dup), исходный можно закрывать. nullptr — не удалось.
std::unique_ptr<UsbDevice> CreateUsbHostDevice(int fd, const std::string& name);

// проверочное устройство для тестов: дескриптор устройства, bulk IN 81h отдаёт «DIMOBOX», bulk OUT 02h принимает
std::unique_ptr<UsbDevice> CreateUsbTestDevice();

// Проверка без USB-оборудования, возвращает число ошибок.
int RunPcUsbPassthroughTests();


// Сенсорный экран и акселерометр: общие данные интерфейса (касания, датчик) и USB-устройства (отчёты HID).
// Касания и датчик — из любого потока; устройство читает под блокировкой.
class UsbInputState
{

public:

    static const int Contacts = 5;

    // палец id хоста (0..9), координаты 0..32767 по кадру гостя
    void Touch(int id, int x, int y, bool down);

    // ускорение в g по осям экрана гостя (X вправо, Y вверх, Z из экрана; лёжа экраном вверх Z = -1)
    void Accel(float x, float y, float z);

    // 0 — гость не опрашивает экран, 1 — мультитач, 2 — абсолютная мышь (система без мультитача)
    int State() const;

    struct Contact
    {
        int x = 0;
        int y = 0;
        int host = -1;          // id пальца у хоста, -1 — свободен
        bool down = false;
        bool live = false;      // ещё не сообщён гостю отрыв
    };

    std::mutex lock;
    Contact contact[Contacts];
    bool touchDirty = false;
    int16_t accel[3] = { 0, -100, 0 };
    bool accelDirty = true;

    // мультитач включил гость: Windows 7 и Linux пишут Device Mode = 2, Windows 8+ читают Contact Count Maximum
    std::atomic<bool> multitouch { false };
    std::atomic<int64_t> lastPollMs { 0 };
};

// USB-сенсорный экран (мультитач на 5 пальцев + абсолютная мышь) и акселерометр (датчик HID) — одно составное устройство
std::unique_ptr<UsbDevice> CreateUsbTouchDevice(std::shared_ptr<UsbInputState> state);


// Контроллер USB 2.0 EHCI (как Intel ICH4, PCI 8086:24CD, класс 0C0320), 4 порта высокой скорости без
// компаньонов. Регистры в памяти (BAR0, 4 КБ), очереди: асинхронная (QH + qTD, управление и bulk)
// и периодическая (список кадров, QH прерываний). Изохронные iTD/siTD пропускаются.
// Встроенные драйверы: Windows XP SP1+, Vista, 7, 8, 10, 11, Linux (ehci-hcd).
class PcEhci
{

public:

    explicit PcEhci(PcMachine& machine) : m(machine) {}

    ~PcEhci();

    void Snapshot(PcState& s);

    void Reset();

    uint32_t Read(uint32_t offset);

    void Write(uint32_t offset, uint32_t value);

    // из цикла устройств: очереди, готовые передачи, прерывание
    void Update();

    // из любого потока: подключить устройство к свободному порту -> номер устройства (>0) или -1 (нет портов)
    int Attach(std::unique_ptr<UsbDevice> device);

    // из любого потока: отключить устройство по номеру
    void Detach(int id);

    // подключённые устройства: номер и имя (из любого потока)
    std::vector<std::pair<int, std::string>> List();

    bool enabled = false;

    static const int Irq = 11;

    static const int Ports = 4;

    static const uint32_t Size = 0x1000;

    // PCI 00:0A.0
    static const int Devfn = 0x50;

    static const uint32_t DefaultBase = 0xFEB40000;


private:

    PcMachine& m;

    // операционные регистры
    uint32_t usbcmd = 0x00080000;
    uint32_t usbsts = 0x1000;
    uint32_t usbintr = 0;
    uint32_t frindex = 0;
    uint32_t ctrlSegment = 0;
    uint32_t periodicBase = 0;
    uint32_t asyncAddr = 0;
    uint32_t configFlag = 0;
    uint32_t portsc[Ports] = {};

    double frameUs = 0;
    uint32_t lastFrame = 0;

    // запросы из других потоков
    std::mutex lock;
    std::vector<std::pair<int, std::unique_ptr<UsbDevice>>> attachQueue;
    std::vector<int> detachQueue;
    std::vector<std::pair<int, std::string>> listing;
    int nextId = 1;

    struct Port
    {
        std::unique_ptr<UsbDevice> device;
        int id = 0;
        int address = 0;
        int pendingAddress = -1;
        double disconnectedUs = 0;

        // управляющая передача
        uint8_t setup[8] = {};
        bool setupValid = false;
        std::vector<uint8_t> controlData;
        size_t controlPos = 0;
        uint64_t controlUrb = 0;        // 0 — не отправлена
        uint32_t controlQh = 0;
        bool controlDone = false;
        UsbResult controlResult = UsbResult::Ok;
    };

    Port port[Ports];

    // передачи bulk/прерываний в работе: по адресу qTD
    struct Transfer
    {
        uint64_t id = 0;
        int port = 0;
        uint32_t qh = 0;
        uint32_t token = 0;
        uint32_t buffer = 0;
        int endpoint = 0;
        bool periodic = false;
        bool done = false;
        UsbResult result = UsbResult::Ok;
        std::vector<uint8_t> data;
        size_t actual = 0;
        double seenUs = 0;
    };

    std::map<uint32_t, Transfer> transfers;
    uint64_t nextUrb = 1;
    double nowUs = 0;

    uint32_t Rd(uint32_t a);

    void Wr(uint32_t a, uint32_t v);

    void HcReset();

    void PortChanged(int i);

    // Update под блокировкой: true — нужно прерывание
    bool Step();

    void ApplyQueues();

    void PollDevices();

    void CancelPort(int i);

    void CancelControl(Port& p);

    void CancelAll();

    int FindPort(int address);

    void ProcessAsync();

    void ProcessPeriodic();

    // одна очередь (QH): выполнить готовые qTD
    void ProcessQh(uint32_t qh, bool periodic);

    // выполнить qTD из копии в QH; true — завершён (можно брать следующий)
    bool Execute(uint32_t qh, bool periodic);

    bool Control(Port& p, int pid, uint32_t qh, uint32_t bytes, uint32_t& done, UsbResult& result);

    void Finish(uint32_t qh, uint32_t done, UsbResult result);

    // данные qTD: копия из QH (буферы с позиции C_Page)
    void Gather(uint32_t qh, uint8_t* data, uint32_t bytes);

    void Scatter(uint32_t qh, const uint8_t* data, uint32_t bytes);
};
