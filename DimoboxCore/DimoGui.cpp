#include "DimoGui.h"

#include "Bus.h"
#include "PcGui.h"
#include "PcVolume.h"
#include "SDLWindow.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>


// из PcBios.cpp и PcFrontend.cpp: SDL -> скан-код набора 1 -> клавиша INT 16h
uint16_t PcBiosKeyCode(uint8_t scan, bool extended, bool shift, bool ctrl, bool alt, bool caps);

bool PcMapScancode(SDL_Scancode s, uint8_t& code, bool& extended);


namespace
{

    // Хост графической оболочки в DimoboxOS: диск DimoFS, команды DIMO>, динамик (порты 80h/81h)
    class DimoHost : public PcGuiHost
    {

    public:

        explicit DimoHost(Bus& owner)
            : bus(owner), volume(OpenDimoVolume(owner.disk, owner.fs))
        {
        }

        bool leave = false;

        void SetMode(int& width, int& height) override
        {
            const PcGuiResolution& r = PcGuiFindResolution(width, height);

            width = r.width;
            height = r.height;

            frame.assign((size_t)width * height, 0);
        }

        uint32_t* Frame() override { return frame.data(); }

        bool TakeKey(uint16_t& key) override
        {
            std::lock_guard<std::mutex> guard(bus.guiLink.lock);

            if (bus.guiLink.keys.empty())
            {
                return false;
            }

            key = bus.guiLink.keys.front();
            bus.guiLink.keys.pop_front();
            return true;
        }

        bool Active() override { return !leave && !bus.guiLink.quit; }

        std::vector<Drive> Drives() override
        {
            std::vector<Drive> out;

            if (volume)
            {
                out.push_back({ 'C', "DimoFS", volume.get() });
            }

            return out;
        }

        // программы DimoboxOS выполняет окно консоли (вывод — туда же)
        bool RunProgram(const std::string& fullPath) override
        {
            (void)fullPath;
            return false;
        }

        std::string Prompt() override { return "DIMO> "; }

        bool Command(const std::string& line, std::string& output) override
        {
            output = bus.shell.RunCaptured(bus, line);

            // убрать пустые строки в начале (команды DimoboxOS начинают вывод с перевода строки)
            while (!output.empty() && output.front() == '\n')
            {
                output.erase(0, 1);
            }

            while (!output.empty() && output.back() == '\n')
            {
                output.pop_back();
            }

            return Active();
        }

        void FullConsole() override { leave = true; }

        void Reset() override { leave = true; }

        std::string ConsoleLabel() override { return "DIMO> command line"; }

        std::string ResetLabel() override { return "Exit to DIMO>"; }

        std::string MenuTitle() override { return "DimoboxOS"; }

        std::string MenuSubtitle() override { return "Dimobox Virtual CPU"; }

        bool Monochrome() override { return true; }

        bool SoundOn() override { return bus.audioAvailable; }

        int Volume() const override { return bus.sound.Volume(); }

        void SetVolume(int percent) override { bus.sound.SetVolume(percent); }

        void Tone(int freq) override
        {
            if (freq > 0)
            {
                bus.sound.Write(SoundDevice::PortFrequency, (unsigned int)freq);
            }

            bus.sound.Write(SoundDevice::PortControl, freq > 0 ? 1 : 0);
        }

        std::string SystemTitle() override { return "DimoboxOS"; }

        std::string SystemSubtitle() override { return "DimoboxOS v0.1  -  Dimobox Virtual CPU"; }

        std::vector<std::pair<std::string, std::string>> SystemInfo(int width, int height) override
        {
            size_t files = bus.fs.ListFiles().size();

            return
            {
                { "Processor", "Dimobox Virtual CPU (own instruction set, DEXE v1 and IA-32 v2 programs)" },
                { "Memory", "1 KB (OS) + " + std::to_string(bus.ramSizeMb) + " MB extended" },
                { "BIOS POST", bus.lastPost.memoryOk ? "RAM " + std::to_string(bus.ramSizeMb) + " MB OK" : "not run" },
                { "Video", "DIMOVGA text 80x25, desktop " + std::to_string(width) + "x" + std::to_string(height) },
                { "Disk C:", "DMB virtual disk, DimoFS, " + std::to_string(files) + " files (up to 512 bytes each)" },
                { "Sound", bus.audioAvailable ? "Dimobox speaker (ports 80h, 81h)" : "no audio device" },
                { "Input", "Keyboard (IRQ 1), mouse of the host window" },
                { "Timer", std::to_string(bus.timer.GetTicks()) + " ticks" },
            };
        }

        std::vector<uint32_t> frame;


    private:

        Bus& bus;
        std::unique_ptr<PcVolume> volume;
    };


    // Зелёный «люминофор» DimoboxOS: яркость инвертируется (светлые окна — тёмные), оттенок — зелёный.
    // Тёмный текст на светлом становится ярко-зелёным на чёрном, как командная строка DIMO>.
    void Phosphor(const uint32_t* in, uint32_t* out, size_t count)
    {
        static uint32_t table[256];
        static bool ready = false;

        if (!ready)
        {
            for (int v = 0; v < 256; v++)
            {
                int level = 255 - v;
                int g = 12 + level * 243 / 255;
                int r = level * 60 / 255;
                int b = level * 90 / 255;

                table[v] = (uint32_t)((r << 16) | (g << 8) | b);
            }

            ready = true;
        }

        for (size_t i = 0; i < count; i++)
        {
            uint32_t c = in[i];
            uint32_t lum = (((c >> 16) & 0xFF) * 77 + ((c >> 8) & 0xFF) * 150 + (c & 0xFF) * 29) >> 8;

            out[i] = table[lum];
        }
    }


    void Publish(DimoGuiLink& link, DimoHost& host, int width, int height)
    {
        std::lock_guard<std::mutex> guard(link.lock);

        link.frame.resize((size_t)width * height);
        Phosphor(host.frame.data(), link.frame.data(), link.frame.size());
        link.width = width;
        link.height = height;
        link.serial++;
    }
}



void RunDimoGui(Bus& bus)
{
    DimoGuiLink& link = bus.guiLink;

    DimoHost host(bus);
    PcCoreGui gui(host);

    gui.width = 1024;
    gui.height = 768;

    {
        std::lock_guard<std::mutex> guard(link.lock);

        link.keys.clear();
        link.mouse.clear();
    }

    gui.Start();

    link.active = true;

    uint64_t shown = ~0ull;

    while (host.Active())
    {
        std::deque<DimoGuiLink::Mouse> events;

        {
            std::lock_guard<std::mutex> guard(link.lock);

            events.swap(link.mouse);
        }

        // каждое состояние мыши — свой такт (нажатие и отпускание по отдельности)
        for (const DimoGuiLink::Mouse& e : events)
        {
            gui.MouseAt(e.x, e.y, e.buttons);
            gui.Tick();

            if (!host.Active())
            {
                break;
            }
        }

        gui.Tick();

        if (gui.Frames() != shown)
        {
            shown = gui.Frames();
            Publish(link, host, gui.ScreenWidth(), gui.ScreenHeight());
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    host.Tone(0);

    link.active = false;
}



bool PumpDimoGui(SDLWindow& screen, DimoGuiLink& link)
{
    if (!link.active)
    {
        // оболочку закрыли: обратно текстовый экран DIMO>
        if (link.shown)
        {
            link.shown = false;
            screen.SetRawKeyboard(false);
            screen.ResetView();
        }

        return false;
    }

    if (!link.shown)
    {
        link.shown = true;
        link.shownSerial = 0;
        link.lastMouse = { -1, -1, 0 };
        link.clicked = 0;
        screen.SetRawKeyboard(true);

        // щелчок не захватывает мышь (как в PC-режиме): указатель остаётся у оболочки
        screen.onUiClick = [&link](int, int, int button)
        {
            link.clicked |= button == SDL_BUTTON_LEFT ? 1 : (button == SDL_BUTTON_RIGHT ? 2 : 0);
            return link.active.load();
        };
    }

    // клавиши -> INT 16h
    SDLWindow::RawKey raw;

    while (screen.PopRawKey(raw))
    {
        uint8_t code = 0;
        bool extended = false;

        if (!raw.down || !PcMapScancode(raw.scancode, code, extended))
        {
            continue;
        }

        SDL_Keymod mod = SDL_GetModState();

        uint16_t key = PcBiosKeyCode(code, extended, (mod & KMOD_SHIFT) != 0, raw.ctrl, raw.alt, (mod & KMOD_CAPS) != 0);

        if (key)
        {
            std::lock_guard<std::mutex> guard(link.lock);

            link.keys.push_back(key);
        }
    }

    // указатель без захвата: свой курсор рисует оболочка
    int x = 0;
    int y = 0;

    if (screen.Pointer(x, y))
    {
        Uint32 state = SDL_GetMouseState(nullptr, nullptr);
        uint8_t buttons = (uint8_t)(((state & SDL_BUTTON_LMASK) ? 1 : 0) | ((state & SDL_BUTTON_RMASK) ? 2 : 0));

        std::lock_guard<std::mutex> guard(link.lock);

        // щелчок уже закончился до этого прохода: нажатие, затем отпускание
        uint8_t missed = (uint8_t)(link.clicked & ~buttons & ~link.lastMouse.buttons);

        link.clicked = 0;

        if (missed)
        {
            link.mouse.push_back({ x, y, (uint8_t)(buttons | missed) });
            link.lastMouse = link.mouse.back();
        }

        if (x != link.lastMouse.x || y != link.lastMouse.y || buttons != link.lastMouse.buttons)
        {
            link.mouse.push_back({ x, y, buttons });
            link.lastMouse = link.mouse.back();
        }

        while (link.mouse.size() > 64)
        {
            link.mouse.pop_front();
        }

        SDL_ShowCursor(SDL_DISABLE);
    }
    else
    {
        SDL_ShowCursor(SDL_ENABLE);
    }

    // новый кадр; старый — заново раз в 250 мс (окно могли перекрыть или растянуть)
    bool fresh = false;

    {
        std::lock_guard<std::mutex> guard(link.lock);

        if (link.serial != link.shownSerial && !link.frame.empty())
        {
            link.shownSerial = link.serial;
            link.shownFrame = link.frame;
            link.shownWidth = link.width;
            link.shownHeight = link.height;
            fresh = true;
        }
    }

    uint64_t now = SDL_GetTicks64();

    if (!link.shownFrame.empty() && (fresh || now - link.shownTicks >= 250))
    {
        link.shownTicks = now;
        screen.PresentPixels(link.shownFrame.data(), link.shownWidth, link.shownHeight);
    }

    return true;
}



int SaveDimoGuiShot(const std::string& dmb, const std::string& bmp)
{
    auto bus = std::make_unique<Bus>();

    if (!bus->disk.Load(dmb.c_str()) || bus->fs.Mount(bus->disk) != FsResult::Ok)
    {
        return 1;
    }

    DimoHost host(*bus);
    PcCoreGui gui(host);

    gui.width = 1024;
    gui.height = 768;

    gui.Start();
    gui.OpenApp(PcCoreGui::App::Console);
    gui.ConsoleCommand("help");
    gui.Tick();

    int width = gui.ScreenWidth();
    int height = gui.ScreenHeight();

    std::vector<uint32_t> pixels((size_t)width * height);

    Phosphor(host.frame.data(), pixels.data(), pixels.size());

    // BMP 32 бита, строки снизу вверх
    FILE* f = nullptr;

    if (fopen_s(&f, bmp.c_str(), "wb") != 0 || !f)
    {
        return 1;
    }

    uint32_t imageSize = (uint32_t)(width * height * 4);
    uint8_t header[54] = { 'B', 'M' };
    uint32_t fileSize = 54 + imageSize;

    std::memcpy(header + 2, &fileSize, 4);
    header[10] = 54;
    header[14] = 40;
    std::memcpy(header + 18, &width, 4);
    std::memcpy(header + 22, &height, 4);
    header[26] = 1;
    header[28] = 32;
    std::memcpy(header + 34, &imageSize, 4);

    fwrite(header, 1, 54, f);

    for (int y = height - 1; y >= 0; y--)
    {
        fwrite(pixels.data() + (size_t)y * width, 4, (size_t)width, f);
    }

    fclose(f);

    return gui.Frames() > 0 ? 0 : 1;
}



std::vector<std::string> DimoGuiConsole(Bus& bus, const std::string& command, std::vector<std::string>* files)
{
    DimoHost host(bus);
    PcCoreGui gui(host);

    gui.width = 640;
    gui.height = 480;

    gui.Start();
    gui.ConsoleCommand(command);

    if (files)
    {
        files->clear();

        for (const PcGuiHost::Drive& d : host.Drives())
        {
            std::vector<PcFileEntry> entries;

            if (d.volume->List("\\", entries))
            {
                for (const PcFileEntry& e : entries)
                {
                    files->push_back(e.name);
                }
            }
        }
    }

    return gui.ConsoleText();
}
