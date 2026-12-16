#include "PcMachine.h"
#include "PcUsb.h"
#include "PcUsbDescriptors.h"

#include <algorithm>
#include <cstdio>
#include <deque>
#include <initializer_list>

// A USB 2.0 composite device model. No host file descriptor or physical USB traffic.
namespace
{
    class Model final : public UsbDevice
    {
    public:
        std::string Name() const override { return "USB passthrough test"; }

        UsbResult SetConfiguration(int v) override { config = v; return v == 1 ? UsbResult::Ok : UsbResult::Stall; }
        UsbResult SetInterface(int i, int a) override { iface = i; alt = a; return UsbResult::Ok; }
        UsbResult ClearHalt(int ep) override { cleared = ep; return UsbResult::Ok; }
        int EndpointType(int ep) override { return ep == 0x83 ? 3 : ep == 0x84 ? 1 : 2; }

        bool Submit(uint64_t id, int ep, int type, const uint8_t* setup, const std::vector<uint8_t>& data) override
        {
            ++submitted;
            last = id;
            if (wait) return true;
            Done d;
            d.id = id;
            d.result = result;
            if (type == 0) ++controls;
            if ((type == 0 ? setup[0] : ep) & 0x80)
            {
                d.data = input;
                d.actual = input.size();
            }
            else
            {
                output.push_back(data);
                d.actual = partial ? data.size() / 2 : data.size();
            }
            done.push_back(std::move(d));
            return true;
        }

        bool Poll(Done& d) override
        {
            if (done.empty()) return false;
            d = std::move(done.front());
            done.pop_front();
            return true;
        }

        void Cancel(uint64_t id) override { cancelled = id; }

        UsbResult result = UsbResult::Ok;
        int submitted = 0, controls = 0, config = 0, iface = -1, alt = -1, cleared = 0;
        bool wait = false, partial = false;
        uint64_t cancelled = 0, last = 0;
        std::vector<uint8_t> input;
        std::vector<std::vector<uint8_t>> output;
        std::deque<Done> done;
    };

    constexpr uint32_t Qh = 0x10000, Td = 0x10200, Setup = 0x11000, Data = 0x12FF0;
    constexpr uint32_t Active = 0x80, Halted = 0x40, Error = 8, Toggle = 1u << 31;

    class Bus
    {
    public:
        explicit Bus(PcMachine& machine) : m(machine), hc(machine.usb) {}

        PcMachine& m;
        PcEhci& hc;
        int address = 0;

        void Put(uint32_t at, uint32_t data) { m.MemWrite(at, &data, 4); }
        uint32_t Get(uint32_t at) { uint32_t data = 0; m.MemRead(at, &data, 4); return data; }

        void Start(int ep, uint32_t first = Td)
        {
            Put(Qh, Qh | 2);
            Put(Qh + 4, address | (ep << 8) | (2u << 12) | (ep ? 512u << 16 : (64u << 16) | (1u << 14)));
            Put(Qh + 8, 1u << 30);
            Put(Qh + 12, 0);
            Put(Qh + 16, first);
            Put(Qh + 20, 1);
            Put(Qh + 24, 0);
            hc.Write(0x38, Qh);
            hc.Write(0x24, 0x3F);
            hc.Write(0x20, 0x21);
        }

        void Descriptor(uint32_t at, int pid, uint32_t size, uint32_t data,
                        uint32_t next = 1, uint32_t alt = 1)
        {
            Put(at, next);
            Put(at + 4, alt);
            Put(at + 8, (size << 16) | (pid << 8) | Active | 0x8C00);
            Put(at + 12, data);
            for (int i = 1; i < 5; ++i) Put(at + 12 + i * 4, (data & ~4095u) + i * 4096);
        }

        uint32_t Run(uint32_t at = Td)
        {
            for (int i = 0; i < 6; ++i) hc.Update();
            return Get(at + 8);
        }

        uint32_t Control(std::initializer_list<uint8_t> setup)
        {
            m.MemWrite(Setup, setup.begin(), setup.size());
            Start(0);
            Descriptor(Td, 2, 8, Setup, Td + 32);
            Descriptor(Td + 32, 1, 0, 0);
            return Run(Td + 32);
        }

        uint32_t Bulk(int ep, uint32_t bytes)
        {
            Start(ep & 15);
            Descriptor(Td, ep >> 7, bytes, Data);
            return Run();
        }
    };
}

int RunPcUsbPassthroughTests()
{
    int failures = 0, checks = 0;
    auto check = [&](bool ok, const char* name)
    {
        ++checks;
        if (!ok) { ++failures; std::printf("[FAIL] usb passthrough: %s\n", name); }
    };

    // Same endpoint number reused across configurations, including an alternate
    // setting that activates an interrupt endpoint on a composite device.
    PcUsbDescriptors descriptors;
    std::vector<uint8_t> raw = {
        18,1,0,2,0,0,0,64, 0xB0,0xD1,1,0,0,1,0,0,0,2,
        9,2,48,0,1,1,0,0x80,50,
        9,4,0,0,2,0xff,0x42,3,0, 7,5,0x81,2,0,2,0, 7,5,2,2,0,2,0,
        9,4,0,1,1,0xff,0,0,0, 7,5,0x81,3,64,0,1,
        9,2,25,0,1,2,0,0x80,50,
        9,4,2,0,1,1,0,0,0, 7,5,0x81,1,64,0,1
    };
    check(descriptors.Parse(raw) && descriptors.Select(1) && descriptors.Type(0x81) == 2 &&
          descriptors.Type(2) == 2 && descriptors.Supports(0, 1), "fastboot-style bulk pair");
    descriptors.settings[0] = 1;
    check(descriptors.Type(0x81) == 3 && descriptors.Type(2) < 0 && descriptors.Select(2) &&
          descriptors.Type(0x81) == 1 && !descriptors.Select(3) && descriptors.Select(0) &&
          descriptors.Type(0x81) < 0, "configuration and alternate endpoint selection");
    raw.pop_back();
    check(!descriptors.Parse(raw), "truncated descriptor rejected");

    PcConfig cfg;
    cfg.ramMb = 16;
    cfg.postDelayMs = 0;
    cfg.usb = true;
    cfg.touch = false;
    auto m = std::make_unique<PcMachine>(cfg);
    m->PowerOn();
    Bus b(*m);
    auto device = std::make_unique<Model>();
    Model& model = *device;
    int id = b.hc.Attach(std::move(device));
    if (id <= 0) return failures + 1;
    b.hc.Update();
    b.hc.Write(0x60, 1);
    b.hc.Write(0x64, 0x102);
    b.hc.Write(0x64, 0);
    check((b.hc.Read(0x64) & 5) == 5, "high speed reset");
    check(!(b.Control({0,5,7,0,0,0,0,0}) & 0xC0) && !model.controls, "SET_ADDRESS stays local");
    b.address = 7;
    check(!(b.Control({0,9,1,0,0,0,0,0}) & 0xC0) && model.config == 1 &&
          !(b.Control({1,11,1,0,3,0,0,0}) & 0xC0) && model.iface == 3 && model.alt == 1 &&
          !(b.Control({2,1,0,0,0x81,0,0,0}) & 0xC0) && model.cleared == 0x81, "standard requests");
    check((b.Control({0,9,2,0,0,0,0,0}) & 0xC8) == Halted, "failed configuration returns STALL");

    uint8_t command[8] = {0x40,1,0,0,0,0,64,0};
    std::vector<uint8_t> data(16384);
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i ^ (i >> 8));
    m->MemWrite(Setup, command, sizeof(command));
    m->MemWrite(Data, data.data(), data.size());
    b.Start(0);
    b.Descriptor(Td, 2, 8, Setup, Td+32);
    b.Descriptor(Td+32, 0, 16, Data, Td+64);
    b.Descriptor(Td+64, 0, 48, Data+16, Td+96);
    b.Descriptor(Td+96, 1, 0, 0);
    check(!(b.Run(Td+96) & 0xC0) && model.controls == 1 && model.output.size() == 1 &&
          model.output.front() == std::vector<uint8_t>(data.begin(), data.begin()+64), "split control OUT across qTDs");
    b.Start(0);
    b.Descriptor(Td, 2, 8, Setup, Td+32);
    b.Descriptor(Td+32, 0, 16, Data, Td+64);
    b.Descriptor(Td+64, 1, 0, 0);
    check((b.Run(Td+64) & 0xC8) == (Halted | Error) && model.controls == 1, "truncated control OUT is never padded");

    command[0] = 0xC0;
    model.input = {0xAA, 0xBB, 0xCC, 0xDD};
    m->MemWrite(Setup, command, sizeof(command));
    b.Start(0);
    b.Descriptor(Td, 2, 8, Setup, Td+32);
    b.Descriptor(Td+32, 1, 64, Data, Td+64, Td+64);
    b.Descriptor(Td+64, 0, 0, 0);
    check(!(b.Run(Td+64) & 0xC0) && model.controls == 2 && b.Get(Data) == 0xDDCCBBAA &&
          ((b.Get(Td+40) >> 16) & 0x7fff) == 60, "short control IN and OUT status");
    m->MemWrite(Data, data.data(), data.size());
    b.Start(0);
    b.Descriptor(Td, 2, 7, Setup);
    check((b.Run() & 0xC8) == (Halted | Error) && model.controls == 2, "truncated setup cannot reach host");

    model.output.clear();
    b.Start(2);
    b.Descriptor(Td, 0, (uint32_t)data.size(), Data, Td+32);
    b.Descriptor(Td+32, 0, 0, 0);
    check((b.Run(Td+32) & (Toggle | 0xC0)) == Toggle && model.output.size() == 2 &&
          model.output[0] == data && model.output[1].empty(), "bulk OUT over five pages followed by one ZLP");
    model.partial = true;
    uint32_t token = b.Bulk(2, 512);
    check((token & 0xC8) == (Halted | Error) && ((token >> 16) & 0x7fff) == 256,
          "partial OUT cannot report complete success");
    model.partial = false;
    model.input.assign(512, 0xBA);
    b.Start(1);
    b.Descriptor(Td, 1, 1024, Data, Td+32, Td+64);
    b.Descriptor(Td+32, 1, 1024, Data+1024);
    b.Descriptor(Td+64, 1, 512, Data+2048);
    b.Run(Td+64);
    token = b.Get(Td+8);
    check(!(token & (Toggle | 0xC0)) && ((token >> 16) & 0x7fff) == 512 &&
          (b.Get(Td+40) & Active) && !(b.Get(Td+72) & 0xC0) && b.Get(Data) == 0xBABABABA &&
          b.Get(Data+508) == 0xBABABABA && b.Get(Data+512) != 0xBABABABA,
          "full packet plus ZLP preserves toggle, residual and alternate link");
    model.input.clear();
    check((b.Bulk(0x81, 64) & (Toggle | 0x7FFF00C0u)) == (Toggle | (64u << 16)), "zero-length IN");
    model.input = {'O','K','A','Y'};
    check((b.Bulk(0x81, 64) & 0x7FFF00C0u) == (60u << 16) && b.Get(Data) == 0x59414B4Fu,
          "short bulk status reply");
    model.result = UsbResult::Stall;
    check((b.Bulk(0x81, 64) & (Toggle | 0xC8)) == Halted, "STALL keeps data toggle");
    model.result = UsbResult::Ok;
    model.input.assign(65, 0xAB);
    check((b.Bulk(0x81, 64) & 0xC8) == (Halted | Error) && b.Get(Data) == 0x59414B4Fu,
          "overlong IN reply is not written to guest memory");
    int before = model.submitted;
    check((b.Bulk(0x84, 64) & 0xC8) == Halted && model.submitted == before, "iso endpoint never forwarded as bulk");
    check((b.Bulk(2, 0x5000) & 0xC8) == (Halted | Error) && model.submitted == before, "qTD page overflow");
    model.wait = true;
    b.Control({0x40,2,0,0,0,0,0,0});
    b.hc.Write(0x38, 0);
    b.hc.Write(0x20, 0x61);
    b.hc.Update();
    check(model.cancelled == model.last && (b.hc.Read(0x24) & 0x20), "unlink cancels pending control");
    b.Bulk(0x81, 512);
    auto pending = model.last;
    b.Start(3);
    b.Descriptor(Td, 1, 512, Data);
    b.hc.Update();
    check(model.cancelled == pending && model.last != pending, "qTD reused on another endpoint");
    b.hc.Write(0x38, 0);
    UsbDevice::Done gone;
    gone.result = UsbResult::Gone;
    model.done.push_back(gone);
    b.hc.Update();
    check(b.hc.List().empty() && (b.hc.Read(0x64) & 7) == 2 && (b.hc.Read(0x24) & 4), "unplug during input");

    b.hc.Write(0x64, 0x0A);
    int first = b.hc.Attach(CreateUsbTestDevice());
    for (int i = 1; i < PcEhci::Ports; ++i) b.hc.Attach(CreateUsbTestDevice());
    b.hc.Update();
    b.hc.Detach(first);
    int next = b.hc.Attach(CreateUsbTestDevice());
    b.hc.Update();
    bool sawDisconnect = (b.hc.Read(0x64) & 3) == 2;
    b.hc.Write(0x64, 0x0A);
    b.hc.Update();
    check(first > 0 && next > first && sawDisconnect && (b.hc.Read(0x64) & 7) == 3 &&
          b.hc.List().size() == PcEhci::Ports, "immediate replacement with all ports in use");
    std::printf("USB passthrough model: %d passed, %d failed\n", checks - failures, failures);
    return failures;
}
