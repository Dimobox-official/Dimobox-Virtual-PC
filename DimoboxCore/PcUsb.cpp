#include "PcUsb.h"

#include "PcUsbDescriptors.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <set>

#include "PcMachine.h"
#include "PcState.h"

#if defined(__linux__)
#include <cerrno>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif


namespace
{
    double NowUs()
    {
        using namespace std::chrono;

        return (double)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    }


    // биты PORTSC
    const uint32_t Ccs = 1u << 0;
    const uint32_t Csc = 1u << 1;
    const uint32_t Ped = 1u << 2;
    const uint32_t Pedc = 1u << 3;
    const uint32_t Occ = 1u << 5;
    const uint32_t Fpr = 1u << 6;
    const uint32_t Susp = 1u << 7;
    const uint32_t Pr = 1u << 8;
    const uint32_t LineJ = 2u << 10;
    const uint32_t LineMask = 3u << 10;
    const uint32_t Pp = 1u << 12;
    const uint32_t Po = 1u << 13;
    const uint32_t PortMisc = 0x007FC000;       // индикатор, тест, пробуждение

    // биты USBSTS
    const uint32_t StsInt = 1u << 0;
    const uint32_t StsErr = 1u << 1;
    const uint32_t StsPcd = 1u << 2;
    const uint32_t StsFlr = 1u << 3;
    const uint32_t StsIaa = 1u << 5;
    const uint32_t StsHalted = 1u << 12;

    // токен qTD
    const uint32_t TokActive = 0x80;
    const uint32_t TokHalted = 0x40;
    const uint32_t TokXact = 0x08;
    const uint32_t TokIoc = 1u << 15;
    const uint32_t TokDt = 1u << 31;

    // ссылка «конец списка»
    const uint32_t LinkT = 1;

    // время, после которого незамеченная передача отменяется (очередь убрали)
    const double StaleUs = 2000000.0;

    // особый номер: управляющий запрос выполнен самим контроллером
    const uint64_t LocalUrb = ~0ull;
}


// ---------------------------------------------------------------- проверочное устройство

namespace
{
    class UsbTestDevice : public UsbDevice
    {

    public:

        std::string Name() const override { return "Dimobox USB Test"; }

        bool Submit(uint64_t id, int ep, int type, const uint8_t* setup, const std::vector<uint8_t>& data) override
        {
            Done d;

            d.id = id;

            if (type == 0)
            {
                static const uint8_t device[18] = { 18, 1, 0x00, 0x02, 0xFF, 0, 0, 64, 0xB0, 0xD1, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 1 };
                static const uint8_t config[32] = {
                    9, 2, 32, 0, 1, 1, 0, 0x80, 50,
                    9, 4, 0, 0, 2, 0xFF, 0, 0, 0,
                    7, 5, 0x81, 2, 0x00, 0x02, 0,
                    7, 5, 0x02, 2, 0x00, 0x02, 0 };

                uint16_t value = (uint16_t)(setup[2] | setup[3] << 8);
                size_t length = (size_t)(setup[6] | setup[7] << 8);

                if (setup[0] == 0x80 && setup[1] == 6 && (value >> 8) == 1)
                {
                    d.data.assign(device, device + std::min(length, sizeof(device)));
                }
                else if (setup[0] == 0x80 && setup[1] == 6 && (value >> 8) == 2)
                {
                    d.data.assign(config, config + std::min(length, sizeof(config)));
                }
                else if (setup[0] & 0x80)
                {
                    d.result = UsbResult::Stall;
                }

                d.actual = d.data.size();
            }
            else if (ep == 0x81)
            {
                static const char text[] = "DIMOBOX";

                d.data.assign(text, text + std::min(data.size(), sizeof(text) - 1));
                d.actual = d.data.size();
            }
            else if (ep == 0x02)
            {
                lastOut = data;
                d.actual = data.size();
            }
            else
            {
                d.result = UsbResult::Stall;
            }

            done.push_back(std::move(d));
            return true;
        }

        bool Poll(Done& d) override
        {
            if (done.empty())
            {
                return false;
            }

            d = std::move(done.front());
            done.pop_front();
            return true;
        }

        void Cancel(uint64_t id) override
        {
            done.erase(std::remove_if(done.begin(), done.end(), [&](const Done& d) { return d.id == id; }), done.end());
        }

        UsbResult SetConfiguration(int) override { return UsbResult::Ok; }

        UsbResult SetInterface(int, int) override { return UsbResult::Ok; }

        UsbResult ClearHalt(int) override { return UsbResult::Ok; }

        int EndpointType(int) override { return 2; }

        std::vector<uint8_t> lastOut;


    private:

        std::deque<Done> done;
    };
}


std::unique_ptr<UsbDevice> CreateUsbTestDevice()
{
    return std::make_unique<UsbTestDevice>();
}


// ---------------------------------------------------------------- сенсорный экран и акселерометр

namespace
{
    int64_t NowMs()
    {
        using namespace std::chrono;

        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }
}


void UsbInputState::Touch(int id, int x, int y, bool down)
{
    std::lock_guard<std::mutex> guard(lock);

    x = std::clamp(x, 0, 32767);
    y = std::clamp(y, 0, 32767);

    Contact* c = nullptr;

    for (Contact& e : contact)
    {
        if (e.host == id)
        {
            c = &e;
            break;
        }
    }

    if (!c)
    {
        if (!down)
        {
            return;
        }

        // новый палец: свободное место (отрыв прошлого пальца уже сообщён)
        for (Contact& e : contact)
        {
            if (e.host < 0 && !e.live)
            {
                c = &e;
                break;
            }
        }

        if (!c)
        {
            return;
        }
    }

    c->x = x;
    c->y = y;
    c->down = down;
    c->live = true;
    c->host = down ? id : -1;
    touchDirty = true;
}


void UsbInputState::Accel(float x, float y, float z)
{
    std::lock_guard<std::mutex> guard(lock);

    // в сотых долях g
    int16_t v[3] = { (int16_t)std::clamp((int)std::lround(x * 100), -32767, 32767),
        (int16_t)std::clamp((int)std::lround(y * 100), -32767, 32767),
        (int16_t)std::clamp((int)std::lround(z * 100), -32767, 32767) };

    for (int i = 0; i < 3; i++)
    {
        if (std::abs(v[i] - accel[i]) >= 2)
        {
            accelDirty = true;
        }
    }

    if (accelDirty)
    {
        std::memcpy(accel, v, sizeof(v));
    }
}


int UsbInputState::State() const
{
    if (NowMs() - lastPollMs.load() > 1500)
    {
        return 0;
    }

    return multitouch.load() ? 1 : 2;
}


namespace
{
    // Составное устройство HID: интерфейс 0 — сенсорный экран (отчёт 1 — абсолютная мышь, 2 — касания,
    // 3 — Contact Count Maximum, 4 — Device Mode), прерывания 81h; интерфейс 1 — акселерометр (датчик HID,
    // отчёт 1: свойства и данные), прерывания 82h. Драйверы встроены: мышь — любая Windows с USB и Linux,
    // мультитач — Windows 7+ и Linux, датчик — Windows 8+ и Linux (hid-sensor-hub)
    class UsbTouchDevice : public UsbDevice
    {

    public:

        explicit UsbTouchDevice(std::shared_ptr<UsbInputState> s) : state(std::move(s))
        {
            BuildTouchReport();
            BuildSensorReport();
        }

        std::string Name() const override { return "Dimobox Touch Screen"; }

        bool Submit(uint64_t id, int ep, int type, const uint8_t* setup, const std::vector<uint8_t>& data) override
        {
            if (type == 0)
            {
                Done d;

                d.id = id;
                d.result = Control(setup, data, d.data);
                d.actual = d.data.size();
                done.push_back(std::move(d));
                return true;
            }

            if (ep == 0x81)
            {
                state->lastPollMs = NowMs();
                touchWait.push_back({ id, data.size() });
                return true;
            }

            if (ep == 0x82)
            {
                sensorWait.push_back({ id, data.size() });
                return true;
            }

            Done d;

            d.id = id;
            d.result = UsbResult::Stall;
            done.push_back(std::move(d));
            return true;
        }

        bool Poll(Done& d) override
        {
            if (!touchWait.empty())
            {
                // гость держит запрос прерывания — значит, пользуется экраном
                state->lastPollMs = NowMs();

                std::vector<uint8_t> report;

                if (TouchReport(report))
                {
                    Complete(touchWait, report);
                }
            }

            if (!sensorWait.empty())
            {
                std::vector<uint8_t> report;

                if (SensorReport(report, false))
                {
                    Complete(sensorWait, report);
                }
            }

            if (done.empty())
            {
                return false;
            }

            d = std::move(done.front());
            done.pop_front();
            return true;
        }

        void Cancel(uint64_t id) override
        {
            auto drop = [&](std::deque<std::pair<uint64_t, size_t>>& q)
            {
                q.erase(std::remove_if(q.begin(), q.end(), [&](const std::pair<uint64_t, size_t>& e) { return e.first == id; }), q.end());
            };

            drop(touchWait);
            drop(sensorWait);
            done.erase(std::remove_if(done.begin(), done.end(), [&](const Done& e) { return e.id == id; }), done.end());
        }

        UsbResult SetConfiguration(int value) override
        {
            configured = value != 0;
            return UsbResult::Ok;
        }

        UsbResult SetInterface(int, int alt) override { return alt == 0 ? UsbResult::Ok : UsbResult::Stall; }

        UsbResult ClearHalt(int) override { return UsbResult::Ok; }

        int EndpointType(int ep) override { return ep == 0x81 || ep == 0x82 ? 3 : 2; }


    private:

        std::shared_ptr<UsbInputState> state;
        std::deque<Done> done;
        std::deque<std::pair<uint64_t, size_t>> touchWait;
        std::deque<std::pair<uint64_t, size_t>> sensorWait;
        std::vector<uint8_t> touchDesc;
        std::vector<uint8_t> sensorDesc;
        bool configured = false;
        uint8_t deviceMode = 0;
        int lastX = 16384;
        int lastY = 16384;

        // свойства датчика (отчёт свойств): тип подключения, режим отчётов, питание, состояние, интервал (мс), порог
        uint8_t sensorReporting = 1;        // «все события»
        uint8_t sensorPower = 1;            // D0
        uint32_t sensorInterval = 100;
        uint16_t sensorSensitivity = 0;
        int64_t sensorLastMs = 0;

        void Complete(std::deque<std::pair<uint64_t, size_t>>& q, std::vector<uint8_t>& report)
        {
            Done d;

            d.id = q.front().first;

            if (report.size() > q.front().second)
            {
                report.resize(q.front().second);
            }

            d.data = std::move(report);
            d.actual = d.data.size();
            q.pop_front();
            done.push_back(std::move(d));
        }

        static void Add(std::vector<uint8_t>& v, std::initializer_list<uint8_t> b)
        {
            v.insert(v.end(), b);
        }

        static void Put16(std::vector<uint8_t>& v, int x)
        {
            v.push_back((uint8_t)x);
            v.push_back((uint8_t)(x >> 8));
        }

        void BuildTouchReport()
        {
            std::vector<uint8_t>& d = touchDesc;

            // отчёт 1: абсолютная мышь (3 кнопки, X/Y 0..32767, колесо)
            Add(d, { 0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x01, 0x09, 0x01, 0xA1, 0x00,
                0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
                0x95, 0x01, 0x75, 0x05, 0x81, 0x03,
                0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
                0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
                0xC0, 0xC0 });

            // отчёт 2: сенсорный экран, 5 пальцев сразу (у каждого: касание, в зоне, номер, X, Y)
            Add(d, { 0x05, 0x0D, 0x09, 0x04, 0xA1, 0x01, 0x85, 0x02 });

            for (int i = 0; i < UsbInputState::Contacts; i++)
            {
                Add(d, { 0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02,
                    0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
                    0x09, 0x32, 0x81, 0x02,
                    0x95, 0x06, 0x81, 0x03,
                    0x09, 0x51, 0x25, 0x0F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
                    // размер экрана 25,6 x 14,4 см (единицы — сотые доли см)
                    0x05, 0x01, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x55, 0x0E, 0x65, 0x11,
                    0x35, 0x00, 0x46, 0x00, 0x0A, 0x09, 0x30, 0x81, 0x02,
                    0x46, 0xA0, 0x05, 0x09, 0x31, 0x81, 0x02,
                    0x55, 0x00, 0x65, 0x00, 0x45, 0x00,
                    0xC0 });
            }

            Add(d, { 0x05, 0x0D, 0x09, 0x54, 0x15, 0x00, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
                // отчёт 3 (свойство): сколько пальцев умеет экран
                0x85, 0x03, 0x09, 0x55, 0x25, 0x05, 0xB1, 0x02,
                0xC0 });

            // отчёт 4 (свойство): режим устройства (Windows 7, Linux): 0 — мышь, 2 — мультитач
            Add(d, { 0x05, 0x0D, 0x09, 0x0E, 0xA1, 0x01, 0x85, 0x04, 0x09, 0x23, 0xA1, 0x02,
                0x09, 0x52, 0x09, 0x53, 0x15, 0x00, 0x25, 0x0A, 0x75, 0x08, 0x95, 0x02, 0xB1, 0x02,
                0xC0, 0xC0 });
        }

        void BuildSensorReport()
        {
            std::vector<uint8_t>& d = sensorDesc;

            // датчик «Акселерометр 3D» (страница Sensors 20h), как в образцах Microsoft
            Add(d, { 0x05, 0x20, 0x09, 0x73, 0xA1, 0x00, 0x85, 0x01 });

            auto list = [&](uint16_t usage, int first, int count, uint8_t main)
            {
                Add(d, { 0x0A, (uint8_t)usage, (uint8_t)(usage >> 8), 0x15, 0x00, 0x25, (uint8_t)(count - 1),
                    0x75, 0x08, 0x95, 0x01, 0xA1, 0x02 });

                for (int i = 0; i < count; i++)
                {
                    Add(d, { 0x0A, (uint8_t)(first + i), (uint8_t)((first + i) >> 8) });
                }

                Add(d, { main, 0x00, 0xC0 });
            };

            // свойства: подключение (встроен), режим отчётов, питание, состояние, интервал, порог изменения
            list(0x0309, 0x0830, 3, 0xB1);
            list(0x0316, 0x0840, 6, 0xB1);
            list(0x0319, 0x0850, 6, 0xB1);
            list(0x0201, 0x0800, 7, 0xB1);
            Add(d, { 0x0A, 0x0E, 0x03, 0x15, 0x00, 0x27, 0xFF, 0xFF, 0xFF, 0xFF, 0x75, 0x20, 0x95, 0x01, 0x55, 0x00, 0xB1, 0x02 });
            Add(d, { 0x0A, 0x52, 0x14, 0x15, 0x00, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x01, 0x55, 0x0E, 0xB1, 0x02 });

            // данные: состояние, событие, ускорение X/Y/Z в сотых долях g
            Add(d, { 0x55, 0x00 });
            list(0x0201, 0x0800, 7, 0x81);
            list(0x0202, 0x0810, 6, 0x81);
            Add(d, { 0x0A, 0x53, 0x04, 0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x01, 0x55, 0x0E, 0x81, 0x02,
                0x0A, 0x54, 0x04, 0x81, 0x02,
                0x0A, 0x55, 0x04, 0x81, 0x02,
                0xC0 });
        }

        // отчёт касаний (мультитач) или мыши; false — нечего сообщать
        bool TouchReport(std::vector<uint8_t>& r)
        {
            std::lock_guard<std::mutex> guard(state->lock);

            if (!state->touchDirty)
            {
                return false;
            }

            state->touchDirty = false;

            if (state->multitouch.load())
            {
                r.assign(32, 0);
                r[0] = 2;

                int n = 0;

                for (int i = 0; i < UsbInputState::Contacts; i++)
                {
                    UsbInputState::Contact& c = state->contact[i];

                    if (!c.live)
                    {
                        continue;
                    }

                    uint8_t* p = &r[1 + n * 6];

                    p[0] = c.down ? 3 : 0;
                    p[1] = (uint8_t)i;
                    p[2] = (uint8_t)c.x;
                    p[3] = (uint8_t)(c.x >> 8);
                    p[4] = (uint8_t)c.y;
                    p[5] = (uint8_t)(c.y >> 8);
                    n++;

                    if (!c.down)
                    {
                        c.live = false;
                    }
                }

                r[31] = (uint8_t)n;
                return true;
            }

            // система без мультитача: первый палец — указатель с левой кнопкой
            bool pressed = false;

            for (int i = 0; i < UsbInputState::Contacts; i++)
            {
                UsbInputState::Contact& c = state->contact[i];

                if (!c.live)
                {
                    continue;
                }

                if (!pressed)
                {
                    lastX = c.x;
                    lastY = c.y;
                    pressed = c.down;
                }

                if (!c.down)
                {
                    c.live = false;
                }
            }

            r.clear();
            r.push_back(1);
            r.push_back(pressed ? 1 : 0);
            Put16(r, lastX);
            Put16(r, lastY);
            r.push_back(0);
            return true;
        }

        // отчёт данных датчика; force — по запросу гостя (GET_REPORT)
        bool SensorReport(std::vector<uint8_t>& r, bool force)
        {
            std::lock_guard<std::mutex> guard(state->lock);
            int64_t now = NowMs();

            if (!force)
            {
                // режим «без событий» (0, 3) или датчик выключен гостем
                if (sensorReporting == 0 || sensorReporting == 3 || sensorPower > 1)
                {
                    return false;
                }

                if (!state->accelDirty || now - sensorLastMs < (int64_t)std::max<uint32_t>(sensorInterval, 16))
                {
                    return false;
                }

                state->accelDirty = false;
                sensorLastMs = now;
            }

            r.clear();
            r.push_back(1);
            r.push_back(1);                 // готов
            r.push_back(force ? 4 : 3);     // ответ на опрос / новые данные

            for (int i = 0; i < 3; i++)
            {
                Put16(r, state->accel[i]);
            }

            return true;
        }

        void SensorFeature(std::vector<uint8_t>& r)
        {
            r = { 1, 0, sensorReporting, sensorPower, 1,
                (uint8_t)sensorInterval, (uint8_t)(sensorInterval >> 8), (uint8_t)(sensorInterval >> 16), (uint8_t)(sensorInterval >> 24),
                (uint8_t)sensorSensitivity, (uint8_t)(sensorSensitivity >> 8) };
        }

        static void Text(std::vector<uint8_t>& r, const char* s)
        {
            r.push_back((uint8_t)(2 + 2 * std::strlen(s)));
            r.push_back(3);

            for (; *s; s++)
            {
                r.push_back((uint8_t)*s);
                r.push_back(0);
            }
        }

        UsbResult Control(const uint8_t* setup, const std::vector<uint8_t>& data, std::vector<uint8_t>& out)
        {
            uint8_t type = setup[0];
            uint8_t request = setup[1];
            uint16_t value = (uint16_t)(setup[2] | setup[3] << 8);
            uint16_t index = (uint16_t)(setup[4] | setup[5] << 8);
            size_t length = (size_t)(setup[6] | setup[7] << 8);
            UsbResult result = UsbResult::Ok;

            if (type == 0x80 && request == 6)
            {
                int kind = value >> 8;

                if (kind == 1)
                {
                    out = { 18, 1, 0x00, 0x02, 0, 0, 0, 64, 0xB0, 0xD1, 0x10, 0x00, 0x00, 0x01, 1, 2, 3, 1 };
                }
                else if (kind == 2)
                {
                    out = { 9, 2, 59, 0, 2, 1, 0, 0xA0, 50,
                        9, 4, 0, 0, 1, 3, 0, 0, 0,
                        9, 0x21, 0x11, 0x01, 0, 1, 0x22, (uint8_t)touchDesc.size(), (uint8_t)(touchDesc.size() >> 8),
                        7, 5, 0x81, 3, 64, 0, 4,
                        9, 4, 1, 0, 1, 3, 0, 0, 0,
                        9, 0x21, 0x11, 0x01, 0, 1, 0x22, (uint8_t)sensorDesc.size(), (uint8_t)(sensorDesc.size() >> 8),
                        7, 5, 0x82, 3, 64, 0, 7 };
                }
                else if (kind == 3)
                {
                    switch (value & 0xFF)
                    {
                    case 0: out = { 4, 3, 0x09, 0x04 }; break;
                    case 1: Text(out, "Dimobox"); break;
                    case 2: Text(out, "Dimobox Touch Screen"); break;
                    case 3: Text(out, "DIMO0001"); break;
                    default: result = UsbResult::Stall; break;
                    }
                }
                else
                {
                    result = UsbResult::Stall;
                }
            }
            else if (type == 0x81 && request == 6)
            {
                // дескрипторы класса HID: 21h — HID, 22h — описание отчётов
                const std::vector<uint8_t>& desc = index == 0 ? touchDesc : sensorDesc;

                if ((value >> 8) == 0x22)
                {
                    out = desc;
                }
                else if ((value >> 8) == 0x21)
                {
                    out = { 9, 0x21, 0x11, 0x01, 0, 1, 0x22, (uint8_t)desc.size(), (uint8_t)(desc.size() >> 8) };
                }
                else
                {
                    result = UsbResult::Stall;
                }
            }
            else if ((type & 0x9F) == 0x80 && request == 0)
            {
                out = { 0, 0 };                 // GET_STATUS
            }
            else if (type == 0x80 && request == 8)
            {
                out = { (uint8_t)(configured ? 1 : 0) };
            }
            else if (type == 0x81 && request == 10)
            {
                out = { 0 };                    // GET_INTERFACE
            }
            else if (type == 0xA1 && request == 1)
            {
                // GET_REPORT: тип (1 — данные, 3 — свойство) и номер отчёта
                int kind = value >> 8, id = value & 0xFF;

                if (index == 1)
                {
                    if (kind == 3)
                    {
                        SensorFeature(out);
                    }
                    else
                    {
                        SensorReport(out, true);
                    }
                }
                else if (kind == 3 && id == 3)
                {
                    // Windows 8+ спрашивает это только у своего драйвера мультитача — значит, касания он понимает
                    state->multitouch = true;
                    out = { 3, (uint8_t)UsbInputState::Contacts };
                }
                else if (kind == 3 && id == 4)
                {
                    out = { 4, deviceMode, 0 };
                }
                else if (kind == 1 && id == 2)
                {
                    out.assign(32, 0);
                    out[0] = 2;
                }
                else if (kind == 1 && id == 1)
                {
                    out = { 1, 0, (uint8_t)lastX, (uint8_t)(lastX >> 8), (uint8_t)lastY, (uint8_t)(lastY >> 8), 0 };
                }
                else
                {
                    result = UsbResult::Stall;
                }
            }
            else if (type == 0x21 && request == 9)
            {
                // SET_REPORT
                int id = value & 0xFF;

                if (index == 1 && data.size() >= 11)
                {
                    sensorReporting = data[2] <= 5 ? data[2] : 1;
                    sensorPower = data[3] <= 5 ? data[3] : 1;
                    sensorInterval = (uint32_t)(data[5] | data[6] << 8 | data[7] << 16 | (uint32_t)data[8] << 24);
                    sensorSensitivity = (uint16_t)(data[9] | data[10] << 8);

                    // после включения — сразу текущие данные
                    std::lock_guard<std::mutex> guard(state->lock);
                    state->accelDirty = true;
                    sensorLastMs = 0;
                }
                else if (index == 0 && id == 4 && data.size() >= 2)
                {
                    deviceMode = data[1];
                    state->multitouch = deviceMode == 2;
                }
            }
            else if (type & 0x80)
            {
                // GET_IDLE / GET_PROTOCOL и прочее чтение
                if (type == 0xA1 && (request == 2 || request == 3))
                {
                    out = { (uint8_t)(request == 3 ? 1 : 0) };
                }
                else
                {
                    result = UsbResult::Stall;
                }
            }

            // остальные запросы без данных (SET_IDLE, SET_PROTOCOL, SET/CLEAR_FEATURE) — просто «готово»
            if (out.size() > length)
            {
                out.resize(length);
            }

            return result;
        }
    };
}


std::unique_ptr<UsbDevice> CreateUsbTouchDevice(std::shared_ptr<UsbInputState> state)
{
    return std::make_unique<UsbTouchDevice>(std::move(state));
}


bool PcMachine::SetTouch(bool on)
{
    if (on == (usbInput != nullptr))
    {
        return true;
    }

    if (!on)
    {
        usb.Detach(touchId);
        usbInput.reset();
        touchId = 0;
        return true;
    }

    auto s = std::make_shared<UsbInputState>();
    int id = usb.Attach(CreateUsbTouchDevice(s));

    if (id <= 0)
    {
        return false;
    }

    usbInput = s;
    touchId = id;
    return true;
}


// ---------------------------------------------------------------- проброс через usbfs (Linux, Android)

#if defined(__linux__)

namespace
{
    class UsbHostDevice : public UsbDevice
    {

    public:

        UsbHostDevice(int source, const std::string& title) : name(title)
        {
            fd = fcntl(source, F_DUPFD_CLOEXEC, 3);

            if (fd < 0)
            {
                return;
            }

            // дескрипторы устройства и всех конфигураций подряд
            std::vector<uint8_t> raw(256 * 1024);
            lseek(fd, 0, SEEK_SET);
            ssize_t n;
            do { n = read(fd, raw.data(), raw.size()); } while (n < 0 && errno == EINTR);
            raw.resize(n > 0 ? (size_t)n : 0);
            if (!descriptors.Parse(raw))
            {
                close(fd);
                fd = -1;
                return;
            }

#ifdef USBDEVFS_GET_SPEED
            int s = ioctl(fd, USBDEVFS_GET_SPEED);

            if (s > 0)
            {
                speed = s;
            }
#endif

            // Android уже выбрал конфигурацию. Не перезапускать устройство
            // повторным SET_CONFIGURATION во время перечисления гостем.
            int active = CurrentConfiguration();
            if (active > 0 && descriptors.Select(active))
            {
                for (const auto& iface : descriptors.configurations.at(active))
                    Claim(iface.first);
            }
        }

        ~UsbHostDevice() override
        {
            if (fd < 0)
            {
                return;
            }

            for (auto& u : urbs)
            {
                ioctl(fd, USBDEVFS_DISCARDURB, &u.second->u);
            }

            ReleaseInterfaces();
            // Вернуть только драйверы, которые действительно отключили.
            for (int i : disconnected)
            {
                usbdevfs_ioctl command = { i, USBDEVFS_CONNECT, nullptr };
                ioctl(fd, USBDEVFS_IOCTL, &command);
            }

            close(fd);

            // после close ядро освободило свои буферы: наши можно удалять
            for (auto& u : urbs)
            {
                delete u.second;
            }
        }

        bool Ok() const { return fd >= 0; }

        std::string Name() const override { return name; }

        int Speed() const override { return speed; }

        bool Submit(uint64_t id, int ep, int type, const uint8_t* setup, const std::vector<uint8_t>& data) override
        {
            if (gone || urbs.count(id) || (type == 0 && (!setup || data.size() != size_t(setup[6] | setup[7] << 8))) ||
                (type != 0 && (type < 2 || type > 3 || descriptors.Type(ep) != type)))
                return false;
            Urb* r = new Urb;

            r->id = id;

            if (type == 0)
            {
                r->control = true;
                r->buffer.assign(setup, setup + 8);
                r->buffer.insert(r->buffer.end(), data.begin(), data.end());
                r->u.type = USBDEVFS_URB_TYPE_CONTROL;
                r->u.endpoint = 0;
            }
            else
            {
                r->buffer = data;
                r->u.type = type == 3 ? USBDEVFS_URB_TYPE_INTERRUPT : USBDEVFS_URB_TYPE_BULK;
                r->u.endpoint = (unsigned char)ep;
            }

            // Для ZLP нужен корректный адрес с нулевой длиной, без лишних данных.
            r->input = ((type == 0 ? setup[0] : ep) & 0x80) != 0;
            r->u.buffer = r->buffer.empty() ? &r->empty : r->buffer.data();
            r->u.buffer_length = (int)r->buffer.size();
            if (ioctl(fd, USBDEVFS_SUBMITURB, &r->u) < 0)
            {
                gone = errno == ENODEV || errno == ESHUTDOWN;
                delete r;
                return false;
            }

            urbs[id] = r;
            return true;
        }

        bool Poll(Done& d) override
        {
            for (;;)
            {
                void* p = nullptr;

                if (ioctl(fd, USBDEVFS_REAPURBNDELAY, &p) < 0)
                {
                    if (errno == EINTR) continue;
                    if (errno == ENODEV || errno == ESHUTDOWN || gone)
                    {
                        if (reportedGone)
                        {
                            return false;
                        }

                        reportedGone = true;
                        d = Done();
                        d.result = UsbResult::Gone;
                        return true;
                    }

                    return false;
                }

                // REAP returns the submitted usbdevfs_urb pointer. The duplicated
                // descriptor shares a queue, so never cast an unknown completion.
                auto it = std::find_if(urbs.begin(), urbs.end(),
                    [p](const auto& entry) { return &entry.second->u == p; });
                if (it == urbs.end()) continue;
                Urb* r = it->second;
                urbs.erase(it);

                if (r->cancelled)
                {
                    delete r;
                    continue;
                }

                d = Done();
                d.id = r->id;

                int status = r->u.status;

                if (status == 0)
                {
                    d.result = UsbResult::Ok;
                }
                else if (status == -EPIPE)
                {
                    d.result = UsbResult::Stall;
                }
                else if (status == -ENODEV || status == -ESHUTDOWN)
                {
                    d.result = UsbResult::Gone;
                }
                else
                {
                    d.result = UsbResult::Error;
                }

                size_t offset = r->control ? 8 : 0;
                size_t actual = (size_t)std::max(0, r->u.actual_length);

                if (offset + actual > r->buffer.size())
                {
                    actual = r->buffer.size() > offset ? r->buffer.size() - offset : 0;
                }

                d.actual = actual;
                if (r->input)
                {
                    if (r->control)
                        d.data.assign(r->buffer.begin() + offset, r->buffer.begin() + offset + actual);
                    else
                    {
                        r->buffer.resize(actual);
                        d.data = std::move(r->buffer);
                    }
                }
                delete r;
                return true;
            }
        }

        void Cancel(uint64_t id) override
        {
            auto it = urbs.find(id);

            if (it != urbs.end())
            {
                it->second->cancelled = true;
                ioctl(fd, USBDEVFS_DISCARDURB, &it->second->u);
            }
        }

        UsbResult SetConfiguration(int value) override
        {
            if (value && !descriptors.configurations.count(value)) return UsbResult::Stall;
            if (value != descriptors.active || !value || !descriptors.settings.empty())
            {
                ReleaseInterfaces();
                unsigned int v = (unsigned int)value;
                if (ioctl(fd, USBDEVFS_SETCONFIGURATION, &v) < 0)
                {
                    int error = errno;
                    // EBUSY alone does not establish which configuration is active.
                    if (error != EBUSY || !descriptors.settings.empty() || CurrentConfiguration() != value)
                        return Failure(error);
                }
                descriptors.Select(value);
            }

            if (value)
            {
                for (const auto& iface : descriptors.configurations.at(value))
                {
                    UsbResult result = Claim(iface.first);
                    if (result != UsbResult::Ok) return result;
                }
            }
            return UsbResult::Ok;
        }

        UsbResult SetInterface(int iface, int alt) override
        {
            if (!descriptors.Supports(iface, alt)) return UsbResult::Stall;
            UsbResult claimedInterface = Claim(iface);
            if (claimedInterface != UsbResult::Ok) return claimedInterface;
            usbdevfs_setinterface s = { (unsigned int)iface, (unsigned int)alt };
            if (ioctl(fd, USBDEVFS_SETINTERFACE, &s) < 0)
            {
                // Устройство с единственной настройкой вправе отвергнуть запрос к alt 0.
                if (errno != EPIPE || alt != 0 || descriptors.configurations.at(descriptors.active).at(iface).size() != 1)
                    return Failure(errno);
            }
            descriptors.settings[iface] = alt;
            return UsbResult::Ok;
        }

        UsbResult ClearHalt(int ep) override
        {
            unsigned int e = (unsigned int)ep;

            if (ioctl(fd, USBDEVFS_CLEAR_HALT, &e) < 0) return Failure(errno);

            return UsbResult::Ok;
        }

        int EndpointType(int ep) override
        {
            return descriptors.Type(ep);
        }


    private:

        struct Urb
        {
            uint64_t id = 0;
            std::vector<uint8_t> buffer;
            bool control = false;
            bool cancelled = false;
            bool input = false;
            uint8_t empty = 0;
            usbdevfs_urb u = {}; // последним из-за переменной длины iso_frame_desc
        };

        int fd = -1;
        std::string name;
        int speed = 3;
        bool gone = false;
        bool reportedGone = false;
        std::map<uint64_t, Urb*> urbs;
        PcUsbDescriptors descriptors;
        std::set<int> claimed;
        std::set<int> disconnected;

        int CurrentConfiguration()
        {
            uint8_t active = 0;
            usbdevfs_ctrltransfer get = { 0x80, 8, 0, 0, 1, 200, &active };
            return ioctl(fd, USBDEVFS_CONTROL, &get) == 1 ? active : -1;
        }

        UsbResult Failure(int error)
        {
            if (error == ENODEV || error == ESHUTDOWN)
            {
                gone = true;
                return UsbResult::Gone;
            }
            return error == EPIPE || error == EINVAL ? UsbResult::Stall : UsbResult::Error;
        }

        void ReleaseInterfaces()
        {
            for (unsigned int i : claimed)
                ioctl(fd, USBDEVFS_RELEASEINTERFACE, &i);
            claimed.clear();
        }

        UsbResult Claim(int i)
        {
            if (claimed.count(i)) return UsbResult::Ok;
            unsigned int n = (unsigned int)i;
            if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &n) < 0)
            {
                if (errno != EBUSY) return Failure(errno);
                usbdevfs_ioctl command = { i, USBDEVFS_DISCONNECT, nullptr };
                if (ioctl(fd, USBDEVFS_IOCTL, &command) < 0) return Failure(errno);
                disconnected.insert(i);
                if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &n) < 0) return Failure(errno);
            }
            claimed.insert(i);
            return UsbResult::Ok;
        }
    };
}


std::unique_ptr<UsbDevice> CreateUsbHostDevice(int fd, const std::string& name)
{
    auto device = std::make_unique<UsbHostDevice>(fd, name);

    if (!device->Ok())
    {
        return nullptr;
    }

    return device;
}

#else

std::unique_ptr<UsbDevice> CreateUsbHostDevice(int, const std::string&)
{
    // на Windows проброс пока не сделан (нужен WinUSB)
    return nullptr;
}

#endif


// ---------------------------------------------------------------- контроллер EHCI

PcEhci::~PcEhci()
{
    CancelAll();
}


uint32_t PcEhci::Rd(uint32_t a)
{
    uint32_t v = 0;

    m.MemRead(a, &v, 4);
    return v;
}


void PcEhci::Wr(uint32_t a, uint32_t v)
{
    m.MemWrite(a, &v, 4);
}


void PcEhci::Reset()
{
    HcReset();
}


void PcEhci::HcReset()
{
    CancelAll();

    usbcmd = 0x00080000;
    usbsts = StsHalted;
    usbintr = 0;
    frindex = 0;
    ctrlSegment = 0;
    periodicBase = 0;
    asyncAddr = 0;
    configFlag = 0;
    lastFrame = 0;

    for (int i = 0; i < Ports; i++)
    {
        Port& p = port[i];

        portsc[i] = Pp | Po;

        if (p.device)
        {
            portsc[i] |= Ccs | Csc | LineJ;
        }

        p.address = 0;
        p.pendingAddress = -1;
        p.setupValid = false;
        p.controlUrb = 0;
    }
}


void PcEhci::PortChanged(int)
{
    usbsts |= StsPcd;
}


uint32_t PcEhci::Read(uint32_t offset)
{
    std::lock_guard<std::mutex> guard(lock);

    switch (offset & ~3u)
    {
    case 0x00: return 0x01000020;       // CAPLENGTH 20h, HCIVERSION 1.00
    case 0x04: return Ports;            // HCSPARAMS: порты без компаньонов и управления питанием
    case 0x08: return 0;                // HCCPARAMS: 32-битные адреса, список кадров 1024
    case 0x0C: return 0;
    case 0x20: return usbcmd;
    case 0x24: return (usbsts & ~0xC000u) | ((usbcmd & 0x10) ? 0x4000 : 0) | ((usbcmd & 0x20) ? 0x8000 : 0);
    case 0x28: return usbintr;
    case 0x2C: return frindex;
    case 0x30: return ctrlSegment;
    case 0x34: return periodicBase;
    case 0x38: return asyncAddr;
    case 0x60: return configFlag;
    }

    if (offset >= 0x64 && offset < 0x64 + Ports * 4)
    {
        return portsc[(offset - 0x64) / 4];
    }

    return 0;
}


void PcEhci::Write(uint32_t offset, uint32_t value)
{
    std::lock_guard<std::mutex> guard(lock);

    switch (offset & ~3u)
    {
    case 0x20:
        if (value & 2)
        {
            HcReset();
            return;
        }

        if ((value & 1) && !(usbcmd & 1))
        {
            frameUs = NowUs();
            lastFrame = frindex >> 3;
        }

        if (!(value & 1) && (usbcmd & 1))
        {
            CancelAll();
        }

        // звонок IAAD держится до обработки в Update
        usbcmd = (value & 0x00FF0B75) | (usbcmd & 0x40);

        if (value & 0x40)
        {
            usbcmd |= 0x40;
        }

        usbsts = (usbcmd & 1) ? (usbsts & ~StsHalted) : (usbsts | StsHalted);
        return;

    case 0x24:
        usbsts &= ~(value & 0x3F);
        return;

    case 0x28:
        usbintr = value & 0x3F;
        return;

    case 0x2C:
        if (!(usbcmd & 1))
        {
            frindex = value & 0x3FFF;
        }

        return;

    case 0x30:
        ctrlSegment = value;
        return;

    case 0x34:
        periodicBase = value & ~0xFFFu;
        return;

    case 0x38:
        asyncAddr = value & ~0x1Fu;
        return;

    case 0x60:
        configFlag = value & 1;

        for (int i = 0; i < Ports; i++)
        {
            if (configFlag)
            {
                portsc[i] &= ~Po;

                if (port[i].device)
                {
                    portsc[i] |= Csc;
                }
            }
            else
            {
                portsc[i] |= Po;
            }
        }

        PortChanged(0);
        return;
    }

    if (offset >= 0x64 && offset < 0x64 + Ports * 4)
    {
        int i = (int)(offset - 0x64) / 4;
        uint32_t sc = portsc[i];

        sc &= ~(value & (Csc | Pedc | Occ));

        if (!(value & Ped))
        {
            sc &= ~Ped;
        }

        sc = (sc & ~(PortMisc | Po)) | (value & (PortMisc | Po));

        if ((value & Susp) && (sc & Ped))
        {
            sc |= Susp;
        }

        if (value & Fpr)
        {
            sc |= Fpr;
        }
        else if (sc & Fpr)
        {
            sc &= ~(Fpr | Susp);
        }

        if ((value & Pr) && !(sc & Pr))
        {
            // начало сброса порта: устройство снова по адресу 0
            sc |= Pr;
            sc &= ~(Ped | Susp);
            port[i].address = 0;
            port[i].pendingAddress = -1;
            port[i].setupValid = false;
            CancelPort(i);
        }
        else if (!(value & Pr) && (sc & Pr))
        {
            // конец сброса: устройство высокой скорости сразу включено
            sc &= ~Pr;

            if ((sc & Ccs) && !(sc & Po))
            {
                sc |= Ped;
            }
        }

        portsc[i] = sc;
    }
}


int PcEhci::Attach(std::unique_ptr<UsbDevice> device)
{
    std::lock_guard<std::mutex> guard(lock);

    if (!enabled || !device)
    {
        return -1;
    }

    // listing уже учитывает ожидающие отключения и ещё не применённые подключения.
    if (listing.size() >= Ports)
    {
        return -1;
    }

    int id = nextId++;

    listing.emplace_back(id, device->Name());
    attachQueue.emplace_back(id, std::move(device));
    return id;
}


void PcEhci::Detach(int id)
{
    std::lock_guard<std::mutex> guard(lock);

    if (std::none_of(listing.begin(), listing.end(), [&](const auto& entry) { return entry.first == id; })) return;
    detachQueue.push_back(id);
    listing.erase(std::remove_if(listing.begin(), listing.end(), [&](const std::pair<int, std::string>& e) { return e.first == id; }),
        listing.end());
}


std::vector<std::pair<int, std::string>> PcEhci::List()
{
    std::lock_guard<std::mutex> guard(lock);

    return listing;
}


void PcEhci::ApplyQueues()
{
    for (int id : detachQueue)
    {
        attachQueue.erase(std::remove_if(attachQueue.begin(), attachQueue.end(),
            [&](const std::pair<int, std::unique_ptr<UsbDevice>>& e) { return e.first == id; }), attachQueue.end());

        for (int i = 0; i < Ports; i++)
        {
            Port& p = port[i];

            if (p.device && p.id == id)
            {
                CancelPort(i);
                p.device.reset();
                p.id = 0;

                uint32_t sc = portsc[i];

                portsc[i] = (sc & ~(Ccs | Ped | LineMask | Susp | Fpr | Pr)) | Csc | ((sc & Ped) ? Pedc : 0);
                p.disconnectedUs = nowUs;
                PortChanged(i);
            }
        }
    }

    detachQueue.clear();

    for (auto& e : attachQueue)
    {
        for (int i = 0; i < Ports; i++)
        {
            Port& p = port[i];

            // Дать гостю увидеть отключение до повторного занятия того же порта.
            if (!p.device && !((usbcmd & 1) && (portsc[i] & Csc) && nowUs - p.disconnectedUs < 100000))
            {
                p.device = std::move(e.second);
                p.id = e.first;
                p.address = 0;
                p.pendingAddress = -1;
                p.setupValid = false;
                p.controlUrb = 0;
                portsc[i] = (portsc[i] & ~(Ped | LineMask)) | Ccs | Csc | LineJ;
                PortChanged(i);
                break;
            }
        }
    }

    attachQueue.erase(std::remove_if(attachQueue.begin(), attachQueue.end(),
        [](const auto& e) { return !e.second; }), attachQueue.end());
}


void PcEhci::CancelPort(int i)
{
    Port& p = port[i];

    for (auto it = transfers.begin(); it != transfers.end();)
    {
        if (it->second.port == i)
        {
            if (p.device && !it->second.done)
            {
                p.device->Cancel(it->second.id);
            }

            it = transfers.erase(it);
        }
        else
        {
            ++it;
        }
    }

    CancelControl(p);
}

void PcEhci::CancelControl(Port& p)
{
    if (p.device && p.controlUrb && p.controlUrb != LocalUrb && !p.controlDone)
    {
        p.device->Cancel(p.controlUrb);
    }

    p.controlUrb = 0;
    p.controlDone = false;
    p.controlQh = 0;
    p.setupValid = false;
    p.pendingAddress = -1;
    p.controlData.clear();
    p.controlPos = 0;
}


void PcEhci::CancelAll()
{
    for (int i = 0; i < Ports; i++)
    {
        CancelPort(i);
        port[i].setupValid = false;
    }

    transfers.clear();
}


int PcEhci::FindPort(int address)
{
    for (int i = 0; i < Ports; i++)
    {
        if (port[i].device && (portsc[i] & Ped) && !(portsc[i] & Po) && port[i].address == address)
        {
            return i;
        }
    }

    return -1;
}


void PcEhci::PollDevices()
{
    for (int i = 0; i < Ports; i++)
    {
        Port& p = port[i];
        UsbDevice::Done d;

        while (p.device && p.device->Poll(d))
        {
            if (d.result == UsbResult::Gone)
            {
                // устройство вынули из телефона
                detachQueue.push_back(p.id);
                int id = p.id;

                listing.erase(std::remove_if(listing.begin(), listing.end(),
                    [&](const std::pair<int, std::string>& e) { return e.first == id; }), listing.end());
                break;
            }

            if (p.controlUrb && d.id == p.controlUrb && !p.controlDone)
            {
                p.controlDone = true;
                p.controlResult = d.result;

                if (p.setup[0] & 0x80)
                {
                    if (d.actual > d.data.size() || d.actual > size_t(p.setup[6] | p.setup[7] << 8))
                        p.controlResult = UsbResult::Error;
                    else
                    {
                        d.data.resize(d.actual);
                        p.controlData = std::move(d.data);
                    }
                }

                continue;
            }

            for (auto& t : transfers)
            {
                if (t.second.id == d.id && t.second.port == i)
                {
                    t.second.done = true;
                    t.second.result = d.result;
                    t.second.actual = d.actual;
                    t.second.data = std::move(d.data);
                    break;
                }
            }
        }
    }
}


void PcEhci::Gather(uint32_t qh, uint8_t* data, uint32_t bytes)
{
    uint32_t token = Rd(qh + 0x18);
    int page = (token >> 12) & 7;
    uint32_t offset = Rd(qh + 0x1C) & 0xFFF;

    while (bytes && page < 5)
    {
        uint32_t base = Rd(qh + 0x1C + page * 4) & ~0xFFFu;
        uint32_t n = std::min(bytes, 0x1000 - offset);

        m.MemRead(base + offset, data, n);
        data += n;
        bytes -= n;
        offset = 0;
        page++;
    }
}


void PcEhci::Scatter(uint32_t qh, const uint8_t* data, uint32_t bytes)
{
    uint32_t token = Rd(qh + 0x18);
    int page = (token >> 12) & 7;
    uint32_t offset = Rd(qh + 0x1C) & 0xFFF;

    while (bytes && page < 5)
    {
        uint32_t base = Rd(qh + 0x1C + page * 4) & ~0xFFFu;
        uint32_t n = std::min(bytes, 0x1000 - offset);

        m.MemWrite(base + offset, data, n);
        data += n;
        bytes -= n;
        offset = 0;
        page++;
    }
}


void PcEhci::Finish(uint32_t qh, uint32_t done, UsbResult result)
{
    uint32_t token = Rd(qh + 0x18);
    uint32_t bytes = (token >> 16) & 0x7FFF;
    uint32_t remain = bytes > done ? bytes - done : 0;
    int pid = (token >> 8) & 3;

    token &= ~(0x7FFF0000u | 0xFFu);
    token |= remain << 16;

    if (result == UsbResult::Stall)
    {
        token |= TokHalted;
    }
    else if (result != UsbResult::Ok)
    {
        token |= TokHalted | TokXact;
    }

    // переключатель DATA0/DATA1: по числу пакетов
    uint32_t maxPacket = (Rd(qh + 4) >> 16) & 0x7FF;

    if (maxPacket && pid != 2 && result == UsbResult::Ok)
    {
        uint32_t packets = (done + maxPacket - 1) / maxPacket;
        // Ровно N полных пакетов при коротком чтении означают ещё один ZLP.
        if (!done || (pid == 1 && remain && done % maxPacket == 0)) ++packets;

        if (packets & 1)
        {
            token ^= TokDt;
        }
    }

    Wr(qh + 0x18, token);
    Wr(Rd(qh + 0x0C) + 8, token);

    // короткий пакет IN: дальше по запасной ссылке
    if (pid == 1 && remain && result == UsbResult::Ok)
    {
        uint32_t alt = Rd(qh + 0x14);

        if (!(alt & LinkT))
        {
            Wr(qh + 0x10, alt & ~0x1Fu);
        }
    }

    if (token & TokIoc)
    {
        usbsts |= StsInt;
    }

    if (result != UsbResult::Ok)
    {
        usbsts |= StsErr;
    }
}


bool PcEhci::Control(Port& p, int pid, uint32_t qh, uint32_t bytes, uint32_t& done, UsbResult& result)
{
    done = 0;
    result = UsbResult::Ok;

    if (pid == 2)
    {
        CancelControl(p);
        if (bytes != 8)
        {
            result = UsbResult::Error;
            return true;
        }

        Gather(qh, p.setup, 8);
        p.setupValid = true;
        p.controlQh = qh;
        p.controlResult = UsbResult::Ok;

        uint8_t type = p.setup[0];
        uint8_t request = p.setup[1];
        uint16_t value = (uint16_t)(p.setup[2] | p.setup[3] << 8);
        uint16_t index = (uint16_t)(p.setup[4] | p.setup[5] << 8);
        uint16_t length = (uint16_t)(p.setup[6] | p.setup[7] << 8);

        auto local = [&](UsbResult r)
        {
            p.controlUrb = LocalUrb;
            p.controlDone = true;
            p.controlResult = r;
        };

        if (type == 0x00 && request == 5)
        {
            if (value > 127 || index || length) local(UsbResult::Stall);
            else
            {
                p.pendingAddress = value;
                local(UsbResult::Ok);
            }
        }
        else if (type == 0x00 && request == 9)
        {
            local(value > 255 || index || length ? UsbResult::Stall : p.device->SetConfiguration(value));
        }
        else if (type == 0x01 && request == 11)
        {
            local(index > 255 || value > 255 || length ? UsbResult::Stall : p.device->SetInterface(index, value));
        }
        else if (type == 0x02 && request == 1 && value == 0)
        {
            local(index > 255 || length ? UsbResult::Stall : p.device->ClearHalt(index));
        }
        else if ((type & 0x80) || length == 0)
        {
            p.controlUrb = nextUrb++;

            if (!p.device->Submit(p.controlUrb, 0, 0, p.setup, std::vector<uint8_t>((type & 0x80) ? length : 0)))
            {
                local(UsbResult::Error);
            }
        }

        done = 8;
        return true;
    }

    if (!p.setupValid || p.controlQh != qh)
    {
        result = UsbResult::Stall;
        return true;
    }

    bool in = (p.setup[0] & 0x80) != 0;
    uint16_t length = (uint16_t)(p.setup[6] | p.setup[7] << 8);
    bool status = (in && length) ? pid == 0 : pid == 1;
    if ((status && bytes) || (!status && !length))
    {
        CancelControl(p);
        result = UsbResult::Error;
        return true;
    }

    if (!status && in)
    {
        if (!p.controlDone)
        {
            return false;
        }

        if (p.controlResult != UsbResult::Ok)
        {
            result = p.controlResult;
            return true;
        }

        uint32_t n = (uint32_t)std::min<size_t>(bytes, p.controlData.size() - std::min(p.controlPos, p.controlData.size()));

        if (n) Scatter(qh, p.controlData.data() + p.controlPos, n);
        p.controlPos += n;
        done = n;
        return true;
    }

    if (!status)
    {
        // данные OUT: собрать, отправить, когда пришло всё
        if (p.controlUrb || p.controlData.size() + bytes > length)
        {
            CancelControl(p);
            result = UsbResult::Error;
            return true;
        }

        const size_t offset = p.controlData.size();
        p.controlData.resize(offset + bytes);
        if (bytes) Gather(qh, p.controlData.data() + offset, bytes);
        done = bytes;

        if (p.controlData.size() == length)
        {
            p.controlUrb = nextUrb++;

            if (!p.device->Submit(p.controlUrb, 0, 0, p.setup, p.controlData))
            {
                p.controlUrb = LocalUrb;
                p.controlDone = true;
                p.controlResult = UsbResult::Error;
            }
        }

        return true;
    }

    // стадия состояния
    if (!p.controlUrb)
    {
        // Недостающую часть управляющей записи нельзя заменять нулями.
        CancelControl(p);
        result = UsbResult::Error;
        return true;
    }

    if (!p.controlDone)
    {
        return false;
    }

    result = p.controlResult;

    if (result == UsbResult::Ok && p.pendingAddress >= 0)
    {
        p.address = p.pendingAddress;
    }

    CancelControl(p);
    return true;
}


bool PcEhci::Execute(uint32_t qh, bool periodic)
{
    uint32_t character = Rd(qh + 4);
    uint32_t token = Rd(qh + 0x18);
    int address = character & 0x7F;
    int ep = (character >> 8) & 0xF;
    int pid = (token >> 8) & 3;
    uint32_t bytes = (token >> 16) & 0x7FFF;
    int pi = FindPort(address);

    // У qTD пять указателей на страницы. Не отправлять на устройство
    // остаток нулями, если гость задал длину за концом списка.
    uint32_t firstPage = (token >> 12) & 7;
    if (pi < 0 || pid == 3 || (ep && pid == 2) ||
        (bytes && (firstPage >= 5 || bytes + (Rd(qh + 0x1C) & 4095) > (5 - firstPage) * 4096)))
    {
        Finish(qh, 0, UsbResult::Error);
        return false;
    }

    Port& p = port[pi];
    uint32_t done = 0;
    UsbResult result = UsbResult::Ok;

    if (ep == 0)
    {
        if (!Control(p, pid, qh, bytes, done, result))
        {
            return false;
        }

        Finish(qh, done, result);
        return result == UsbResult::Ok;
    }

    uint32_t qtd = Rd(qh + 0x0C);
    uint32_t buffer = Rd(qh + 0x1C);
    int epAddress = ep | (pid == 1 ? 0x80 : 0);
    auto it = transfers.find(qtd);

    if (it != transfers.end() && (it->second.token != token || it->second.buffer != buffer || it->second.port != pi ||
        it->second.endpoint != epAddress || it->second.qh != qh || it->second.periodic != periodic))
    {
        // на этом месте уже другой qTD: старую передачу отменить
        if (!it->second.done && port[it->second.port].device)
        {
            port[it->second.port].device->Cancel(it->second.id);
        }

        transfers.erase(it);
        it = transfers.end();
    }

    if (it == transfers.end())
    {
        Transfer t;

        t.id = nextUrb++;
        t.port = pi;
        t.qh = qh;
        t.token = token;
        t.buffer = buffer;
        t.endpoint = epAddress;
        t.periodic = periodic;
        t.seenUs = nowUs;
        std::vector<uint8_t> payload(bytes);

        if (pid == 0)
        {
            Gather(qh, payload.data(), bytes);
        }

        int type = p.device->EndpointType(epAddress);

        if (type != 2 && type != 3)
        {
            // Изохронные конечные точки не поддерживаются очередями QH.
            Finish(qh, 0, UsbResult::Stall);
            return false;
        }

        if (!p.device->Submit(t.id, epAddress, type, nullptr, payload))
        {
            Finish(qh, 0, UsbResult::Error);
            return false;
        }

        transfers.emplace(qtd, std::move(t));
        return false;
    }

    Transfer& t = it->second;

    t.seenUs = nowUs;

    if (!t.done)
    {
        return false;
    }

    result = t.result;

    if (result == UsbResult::Ok)
    {
        if (t.actual > bytes || (pid == 1 && t.actual > t.data.size()))
        {
            result = UsbResult::Error;
        }
        else
        {
            done = (uint32_t)t.actual;
            if (pid == 1 && done) Scatter(qh, t.data.data(), done);
            // Укороченная запись не является успешной передачей всего qTD.
            if (pid == 0 && done != bytes) result = UsbResult::Error;
        }
    }

    transfers.erase(it);
    Finish(qh, done, result);
    return result == UsbResult::Ok;
}


void PcEhci::ProcessQh(uint32_t qh, bool periodic)
{
    for (int n = 0; n < 32; n++)
    {
        uint32_t token = Rd(qh + 0x18);

        if (token & TokActive)
        {
            if (!Execute(qh, periodic))
            {
                return;
            }

            continue;
        }

        if (token & TokHalted)
        {
            return;
        }

        uint32_t next = Rd(qh + 0x10);

        if (next & LinkT)
        {
            return;
        }

        next &= ~0x1Fu;

        uint32_t qtdToken = Rd(next + 8);

        if (!(qtdToken & TokActive))
        {
            return;
        }

        // загрузить qTD в копию QH; переключатель — из QH, если DTC = 0
        bool dtc = (Rd(qh + 4) & (1u << 14)) != 0;

        Wr(qh + 0x0C, next);

        for (int i = 0; i < 8; i++)
        {
            uint32_t v = Rd(next + i * 4);

            if (i == 2 && !dtc)
            {
                v = (v & ~TokDt) | (token & TokDt);
            }

            Wr(qh + 0x10 + i * 4, v);
        }
    }
}


void PcEhci::ProcessAsync()
{
    if (!(usbcmd & 1) || !(usbcmd & 0x20) || !asyncAddr)
    {
        return;
    }

    uint32_t qh = asyncAddr;

    for (int n = 0; n < 128; n++)
    {
        ProcessQh(qh, false);

        uint32_t link = Rd(qh);

        if ((link & LinkT) || ((link >> 1) & 3) != 1)
        {
            break;
        }

        qh = link & ~0x1Fu;

        if (qh == asyncAddr)
        {
            break;
        }
    }
}


void PcEhci::ProcessPeriodic()
{
    uint32_t frame = (frindex >> 3) & 1023;

    if (!(usbcmd & 1) || !(usbcmd & 0x10) || !periodicBase)
    {
        lastFrame = frame;
        return;
    }

    uint32_t count = (frame - lastFrame) & 1023;

    if (count == 0)
    {
        count = 1;
    }

    std::set<uint32_t> seen;

    for (uint32_t k = 0; k < count; k++)
    {
        uint32_t link = Rd(periodicBase + ((lastFrame + 1 + k) & 1023) * 4);

        for (int n = 0; n < 64 && !(link & LinkT); n++)
        {
            uint32_t type = (link >> 1) & 3;
            uint32_t a = link & ~0x1Fu;

            if (type == 1)
            {
                // дальше по дереву уже прошли в этом проходе
                if (!seen.insert(a).second)
                {
                    break;
                }

                if (Rd(a + 8) & 0xFF)
                {
                    ProcessQh(a, true);
                }
            }

            link = Rd(a);
        }
    }

    lastFrame = frame;
}


void PcEhci::Update()
{
    bool irq = false;

    {
        std::lock_guard<std::mutex> guard(lock);

        irq = Step();
    }

    // прерывание — вне своей блокировки (RaiseIrq берёт общую блокировку устройств)
    if (irq)
    {
        m.RaiseIrq(Irq);
    }
}


bool PcEhci::Step()
{
    nowUs = NowUs();
    ApplyQueues();

    if (!enabled)
    {
        return false;
    }

    PollDevices();
    // ENODEV из usbfs должен выключить порт до обработки очередей этого шага.
    if (!detachQueue.empty()) ApplyQueues();

    if (usbcmd & 1)
    {
        double elapsed = nowUs - frameUs;

        if (elapsed > 1e6)
        {
            frameUs = nowUs - 125;
            elapsed = 125;
        }

        uint32_t micro = (uint32_t)(elapsed / 125.0);

        if (micro)
        {
            uint32_t old = frindex;

            frindex = (frindex + micro) & 0x3FFF;
            frameUs += micro * 125.0;

            if (((old ^ frindex) & 0x2000) || micro >= 8192)
            {
                usbsts |= StsFlr;
            }
        }

        ProcessAsync();
        ProcessPeriodic();

        // звонок «очередь убрана»: отменить передачи асинхронных очередей, которых больше нет в списке
        if (usbcmd & 0x40)
        {
            std::set<uint32_t> live;
            uint32_t qh = asyncAddr;

            for (int n = 0; qh && n < 128; n++)
            {
                live.insert(qh);

                uint32_t link = Rd(qh);

                if ((link & LinkT) || ((link >> 1) & 3) != 1 || (link & ~0x1Fu) == asyncAddr)
                {
                    break;
                }

                qh = link & ~0x1Fu;
            }

            for (auto& p : port)
            {
                if (p.setupValid && (!(usbcmd & 0x20) || !live.count(p.controlQh)))
                    CancelControl(p);
            }

            for (auto it = transfers.begin(); it != transfers.end();)
            {
                if (!it->second.periodic && (!(usbcmd & 0x20) || !live.count(it->second.qh)))
                {
                    if (!it->second.done && port[it->second.port].device)
                    {
                        port[it->second.port].device->Cancel(it->second.id);
                    }

                    it = transfers.erase(it);
                }
                else
                {
                    ++it;
                }
            }

            usbcmd &= ~0x40u;
            usbsts |= StsIaa;
        }

        // передачи, до которых драйвер больше не доходит
        for (auto it = transfers.begin(); it != transfers.end();)
        {
            if (nowUs - it->second.seenUs > StaleUs)
            {
                if (!it->second.done && port[it->second.port].device)
                {
                    port[it->second.port].device->Cancel(it->second.id);
                }

                it = transfers.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }
    return (usbsts & usbintr & 0x3F) != 0;
}


void PcEhci::Snapshot(PcState& s)
{
    std::lock_guard<std::mutex> guard(lock);

    s.Tag(0x55534231);
    s.Pod(usbcmd);
    s.Pod(usbsts);
    s.Pod(usbintr);
    s.Pod(frindex);
    s.Pod(ctrlSegment);
    s.Pod(periodicBase);
    s.Pod(asyncAddr);
    s.Pod(configFlag);

    for (int i = 0; i < Ports; i++)
    {
        s.Pod(portsc[i]);
    }

    if (s.saving)
    {
        return;
    }

    // проброшенные устройства снимок не переживают: порты как после отключения или нового подключения
    CancelAll();
    frameUs = NowUs();
    lastFrame = frindex >> 3;

    for (int i = 0; i < Ports; i++)
    {
        uint32_t sc = portsc[i];

        if (port[i].device)
        {
            sc = (sc & ~(Ped | LineMask)) | Ccs | Csc | LineJ;
        }
        else if (sc & Ccs)
        {
            sc = (sc & ~(Ccs | Ped | LineMask)) | Csc | Pedc;
        }

        portsc[i] = sc;
        port[i].address = 0;
        port[i].pendingAddress = -1;
    }

    usbsts |= StsPcd;
}
