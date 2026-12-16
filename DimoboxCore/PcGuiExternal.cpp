#include "PcGui.h"
#include "PcDesktopWasm.h"
#include "PcDesktopGpu.h"
#include "PcGuiFont.h"
#include "PcGuiText.h"
#include "Lang.h"

#include <algorithm>
#include <cmath>
#include <cctype>

namespace
{
    bool ReadBounded(PcVolume* volume, const std::string& path, std::vector<uint8_t>& data, uint32_t limit)
    {
        if (!volume) return false;
        size_t slash = path.find_last_of("/\\");
        std::string folder = slash == std::string::npos ? "" : path.substr(0, slash + 1);
        std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
        auto upper = [](std::string s) { for (char& c : s) c = (char)std::toupper((unsigned char)c); return s; };
        std::vector<PcFileEntry> entries;
        if (!volume->List(folder, entries)) return false;
        for (const auto& entry : entries)
        {
            if (!entry.directory && upper(entry.name) == upper(name))
                return entry.size <= limit && volume->ReadFile(path, data) && data.size() <= limit;
        }
        return false;
    }
}

bool PcCoreGui::OpenExternal(char drive, const std::string& path)
{
    int slot = 0;
    while (slot < 4 && externalApps[slot]) slot++;
    if (slot == 4)
    {
        ShowMessage("Application", "Four applications are open. Save and close one first.");
        return false;
    }

    PcVolume* volume = VolumeOf(drive);
    std::vector<uint8_t> source;
    if (!ReadBounded(volume, path, source, 1024 * 1024))
    {
        ShowMessage("Application", "Cannot read " + path);
        return false;
    }
    auto app = std::make_unique<PcDesktopApp>();
    size_t separator = path.find_last_of("/\\");
    std::string folder = separator == std::string::npos ? "" : path.substr(0, separator + 1);
    // Том ищется заново при каждом обращении: перемонтирование не оставляет висячий указатель.
    app->read = [this, drive, folder](const std::string& name, std::vector<uint8_t>& bytes)
    {
        PcVolume* v = VolumeOf(drive);
        return ReadBounded(v, folder + name, bytes, 32 * 1024 * 1024);
    };
    app->write = [this, drive, folder](const std::string& name, const std::vector<uint8_t>& bytes)
    {
        PcVolume* v = VolumeOf(drive);
        bool ok = v && !v->ReadOnly() && v->WriteFile(folder + name, bytes);
        if (ok) { Load(0); Load(1); }
        return ok;
    };
    if (!app->Load(source))
    {
        ShowMessage("Application", app->error);
        return false;
    }
    externalApps[slot] = std::move(app);
    externalDrive[slot] = drive;
    externalPath[slot] = path;
    OpenApp((App)((int)App::External + slot));
    return true;
}

void PcCoreGui::DrawExternal(int index, int x, int y, int w, int h)
{
    auto& externalApp = externalApps[index - (int)App::External];
    Fill(x, y, w, h, 0x182333);
    if (!externalApp)
    {
        Text(x + 12, y + 12, "Open a .DAPP file from Files.", 0xFFFFFF);
        return;
    }
    externalApp->Draw(w, h, externalFrameMs);
    if (!externalApp->error.empty())
    {
        Text(x + 8, y + 8, "Application stopped:", 0xFFB9A9);
        Text(x + 8, y + 32, externalApp->error, 0xFFFFFF);
        return;
    }
    if (externalApp->gpu) externalApp->gpu->vertices.clear();
    uint64_t work = 0;
    for (const auto& cmd : externalApp->commands)
    {
        uint64_t cost = 0;
        if (cmd.kind == 0 || cmd.kind == 4 || cmd.kind == 6) cost = (uint64_t)w * h;
        if (cmd.kind == 1) cost = (uint64_t)std::min(w, std::max(0, cmd.w)) * std::min(h, std::max(0, cmd.h));
        if (cmd.kind == 5)
        {
            int left = std::min({ cmd.x, cmd.w, cmd.x2 }), right = std::max({ cmd.x, cmd.w, cmd.x2 });
            int top = std::min({ cmd.y, cmd.h, cmd.y2 }), bottom = std::max({ cmd.y, cmd.h, cmd.y2 });
            cost = (uint64_t)std::min(w, right - left) * std::min(h, bottom - top);
        }
        work += cost;
        if (work > 16000000)
        {
            externalApp->error = "Graphics work limit exceeded";
            break;
        }
        if (cmd.kind == 0) Fill(x, y, w, h, cmd.color);
        else if (cmd.kind == 1)
        {
            int left = std::clamp(cmd.x, 0, w), top = std::clamp(cmd.y, 0, h);
            int right = std::clamp(cmd.x + std::max(0, cmd.w), 0, w);
            int bottom = std::clamp(cmd.y + std::max(0, cmd.h), 0, h);
            if (right > left && bottom > top) Fill(x + left, y + top, right - left, bottom - top, cmd.color);
        }
        else if (cmd.kind == 4 && externalApp->wasm && !externalApp->wasm->pixels.empty())
        {
            const auto& engine = *externalApp->wasm;
            for (int yy = 0; yy < h; yy++)
            {
                int sy = yy * engine.height / h;
                for (int xx = 0; xx < w; xx++)
                    Frame()[(size_t)(y + yy) * width + x + xx] = engine.pixels[(size_t)sy * engine.width + xx * engine.width / w];
            }
        }
        else if (cmd.kind == 5)
        {
            if (!externalApp->gpu) externalApp->gpu = std::make_unique<PcDesktopGpu>();
            auto& vertices = externalApp->gpu->vertices;
            if (vertices.size() < 12288)
            {
                vertices.push_back({ (float)cmd.x, (float)cmd.y, 0.5f, 1, cmd.color });
                vertices.push_back({ (float)cmd.w, (float)cmd.h, 0.5f, 1, cmd.color });
                vertices.push_back({ (float)cmd.x2, (float)cmd.y2, 0.5f, 1, cmd.color });
            }
        }
        else if (cmd.kind == 6 && externalApp->gpu)
        {
            auto& gpu = *externalApp->gpu;
            if (gpu.Render(w, h))
            {
                for (int yy = 0; yy < h; yy++)
                    for (int xx = 0; xx < w; xx++)
                        Frame()[(size_t)(y + yy) * width + x + xx] = gpu.pixels[(size_t)(yy * gpu.height / h) * gpu.width + xx * gpu.width / w];
            }
        }
        else if (cmd.kind == 3)
        {
            PcGuiText::Utf8Scope plain;
            Text(x + cmd.x, y + cmd.y, cmd.text, cmd.color);
        }
        else if (w > 0 && h > 0)
        {
            // Сначала отсечь отрезок: время рисования не зависит от огромных координат приложения.
            double t0 = 0, t1 = 1;
            double dx = cmd.w - cmd.x, dy = cmd.h - cmd.y;
            auto clip = [&](double p, double q)
            {
                if (p == 0) return q >= 0;
                double t = q / p;
                if (p < 0) { if (t > t1) return false; t0 = std::max(t0, t); }
                else { if (t < t0) return false; t1 = std::min(t1, t); }
                return true;
            };
            if (!clip(-dx, cmd.x) || !clip(dx, w - 1 - cmd.x) ||
                !clip(-dy, cmd.y) || !clip(dy, h - 1 - cmd.y)) continue;
            int ax = (int)std::lround(cmd.x + t0 * dx), ay = (int)std::lround(cmd.y + t0 * dy);
            int bx = (int)std::lround(cmd.x + t1 * dx), by = (int)std::lround(cmd.y + t1 * dy);
            int sx = ax < bx ? 1 : -1, sy = ay < by ? 1 : -1;
            int ddx = std::abs(bx - ax), ddy = -std::abs(by - ay), err = ddx + ddy;
            for (;;)
            {
                Fill(x + ax, y + ay, 1, 1, cmd.color);
                if (ax == bx && ay == by) break;
                int e = 2 * err;
                if (e >= ddy) { err += ddy; ax += sx; }
                if (e <= ddx) { err += ddx; ay += sy; }
            }
        }
    }
}
