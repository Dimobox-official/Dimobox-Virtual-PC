#include "PcGui.h"
#include "PcGuiFont.h"
#include "PcGuiText.h"
#include "PcMedia.h"
#include "Lang.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>


// Программы оболочки Dimobox Core, часть 3: «Фото», «Плеер» (в духе AIMP: плейлист, перемотка, громкость, спектр),
// «Видео» и обои рабочего стола (из «Фото» и из браузера). Звук — через Intel HD Audio машины.

namespace
{
    const uint32_t Black = 0x1C2430;
    const uint32_t White = 0xFFFFFF;
    const int CmdMedia = 4000;

    // фото 0..19, плеер 20..69 (строки плейлиста 100..399), видео 70..99
    enum
    {
        PhPrev = 0, PhNext, PhWall, PhOpen,
        PlPrev = 20, PlPlay, PlStop, PlNext, PlOpen, PlVolDown, PlVolUp, PlSeek,
        ViOpen = 70, ViStop,
        PlRow = 100,
    };

    const char* const ImageExt[] = { ".BMP", ".JPG", ".JPEG", ".PNG", ".GIF", ".TIF", ".TIFF", ".WEBP", ".ICO", nullptr };
    const char* const AudioExt[] = { ".WAV", ".MP3", ".WMA", ".AAC", ".M4A", ".OGG", ".FLAC", ".OPUS", nullptr };
    const char* const VideoExt[] = { ".MP4", ".AVI", ".MKV", ".WMV", ".MOV", ".M4V", ".3GP", ".WEBM", ".MPG", nullptr };

    uint64_t NowMs()
    {
        using namespace std::chrono;
        return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }

    std::string Upper(std::string s)
    {
        for (char& c : s)
        {
            c = (char)std::toupper((unsigned char)c);
        }

        return s;
    }

    std::string Ext(const std::string& name)
    {
        size_t dot = name.find_last_of('.');
        return dot == std::string::npos ? std::string() : name.substr(dot);
    }

    bool HasExt(const std::string& name, const char* const* list)
    {
        std::string e = Upper(Ext(name));

        for (int i = 0; list[i]; i++)
        {
            if (e == list[i])
            {
                return true;
            }
        }

        return false;
    }

    std::string Clock(int64_t ms)
    {
        char t[16];
        std::snprintf(t, sizeof(t), "%d:%02d", (int)(ms / 60000), (int)(ms / 1000 % 60));
        return t;
    }

    std::filesystem::path Utf8Path(const std::string& s)
    {
        return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
    }
}


struct PcCoreGui::AudioJob
{
    std::atomic<bool> done{ false };
    bool ok = false;
    std::vector<int16_t> pcm;
    int rate = 44100;
};


struct PcCoreGui::VideoJob
{
    struct Frame
    {
        int64_t time;
        int w, h;
        std::vector<uint32_t> px;
    };

    std::atomic<bool> stop{ false };
    std::atomic<bool> ready{ false };
    std::atomic<bool> failed{ false };
    std::atomic<bool> ended{ false };
    std::mutex lock;
    std::deque<Frame> frames;
    std::vector<int16_t> pcm;
    int rate = 44100;
    int64_t duration = 0;
    bool started = false;
};


// ============================================================
// Общее: файлы папки активной панели, картинка по размеру окна
// ============================================================

std::vector<PcCoreGui::MediaFile> PcCoreGui::FolderFiles(const char* const* extensions)
{
    std::vector<MediaFile> out;
    const Pane& p = panes[active];

    for (const PcFileEntry& e : p.entries)
    {
        if (!e.directory && HasExt(e.name, extensions))
        {
            out.push_back({ p.drive, FullPath(active, e.name), e.name });
        }
    }

    return out;
}


void PcCoreGui::DrawImageFit(const std::vector<uint32_t>& px, int iw, int ih, int x, int y, int w, int h, bool clip)
{
    if (px.empty() || iw <= 0 || ih <= 0 || w <= 0 || h <= 0)
    {
        return;
    }

    double k = std::min((double)w / iw, (double)h / ih);
    int dw = std::max(1, (int)(iw * k)), dh = std::max(1, (int)(ih * k));
    int ox = x + (w - dw) / 2, oy = y + (h - dh) / 2;
    uint32_t* fb = Frame();

    const int left = std::max(0, clip ? textClipX - ox : -ox);
    const int top = std::max(0, clip ? textClipY - oy : -oy);
    const int right = std::min(dw, (clip ? std::min(width, textClipX + textClipW) : width) - ox);
    const int bottom = std::min(dh, (clip ? std::min(height, textClipY + textClipH) : height) - oy);
    for (int yy = top; yy < bottom; yy++)
    {
        int fy = oy + yy;

        if (fy < 0 || fy >= height)
        {
            continue;
        }

        const uint32_t* row = px.data() + (size_t)std::min(ih - 1, (int)(yy / k)) * iw;

        for (int xx = left; xx < right; xx++)
        {
            int fx = ox + xx;

            if (fx >= 0 && fx < width)
            {
                fb[(size_t)fy * width + fx] = row[std::min(iw - 1, (int)(xx / k))];
            }
        }
    }
}


// ============================================================
// Обои
// ============================================================

void PcCoreGui::SetWallpaper(const std::vector<uint32_t>& px, int w, int h, bool save)
{
    customWallpaper = px;
    customWallW = w;
    customWallH = h;
    wallpaperW = wallpaperH = -1;       // пересчитать кадр обоев
    wallpaperChecked = true;
    dirty = true;

    std::string file = host.WallpaperFile();

    if (!save || file.empty() || px.empty())
    {
        return;
    }

    // BMP 32 бит, строки сверху вниз
    std::vector<uint8_t> bmp(54 + (size_t)w * h * 4, 0);
    auto put = [&](size_t at, uint32_t v) { for (int i = 0; i < 4; i++) bmp[at + i] = (uint8_t)(v >> (8 * i)); };

    bmp[0] = 'B';
    bmp[1] = 'M';
    put(2, (uint32_t)bmp.size());
    put(10, 54);
    put(14, 40);
    put(18, (uint32_t)w);
    put(22, (uint32_t)-h);
    bmp[26] = 1;
    bmp[28] = 32;
    std::memcpy(bmp.data() + 54, px.data(), (size_t)w * h * 4);

    std::ofstream(Utf8Path(file), std::ios::binary).write((const char*)bmp.data(), (std::streamsize)bmp.size());
}


// значки рабочего стола: файл рядом с обоями (<обои>.icons): «size N», «sort N», «pos app x y»
void PcCoreGui::LoadIcons()
{
    if (iconsLoaded)
    {
        return;
    }

    iconsLoaded = true;

    for (auto& p : iconPos)
    {
        p[0] = p[1] = -1;
    }

    std::string file = host.WallpaperFile();

    if (file.empty())
    {
        return;
    }

    std::ifstream in(Utf8Path(file + ".icons"));
    std::string key;

    while (in >> key)
    {
        if (key == "size") { in >> iconSize; iconSize = iconSize <= 24 ? 24 : (iconSize >= 48 ? 48 : 32); }
        else if (key == "sort") in >> iconSort;
        else if (key == "pos")
        {
            int app = 0, x = -1, y = -1;
            in >> app >> x >> y;
            if (app >= 0 && app < 96) { iconPos[app][0] = x; iconPos[app][1] = y; }
        }
    }
}


void PcCoreGui::SaveIcons()
{
    dirty = true;

    std::string file = host.WallpaperFile();

    if (file.empty())
    {
        return;
    }

    std::ofstream out(Utf8Path(file + ".icons"));

    out << "size " << iconSize << "\nsort " << iconSort << "\n";

    for (int app = 0; app < 96; app++)
    {
        if (iconPos[app][0] >= 0)
        {
            out << "pos " << app << " " << iconPos[app][0] << " " << iconPos[app][1] << "\n";
        }
    }
}


void PcCoreGui::LoadSavedWallpaper()
{
    if (wallpaperChecked)
    {
        return;
    }

    wallpaperChecked = true;

    std::string file = host.WallpaperFile();

    if (file.empty())
    {
        return;
    }

    std::ifstream in(Utf8Path(file), std::ios::binary);
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    int w = 0, h = 0;
    std::vector<uint32_t> px;

    if (!data.empty() && PcMedia::DecodeImage(data, w, h, px))
    {
        customWallpaper = std::move(px);
        customWallW = w;
        customWallH = h;
    }
}



// ============================================================
// Фото
// ============================================================

void PcCoreGui::PhotoShow(int index)
{
    if (photoFiles.empty())
    {
        photoStatus = "No pictures in the folder of the active panel";
        return;
    }

    photoIndex = (index % (int)photoFiles.size() + (int)photoFiles.size()) % (int)photoFiles.size();

    const MediaFile& f = photoFiles[(size_t)photoIndex];
    PcVolume* volume = VolumeOf(f.drive);
    std::vector<uint8_t> data;

    photoPx.clear();
    photoW = photoH = 0;

    if (!volume || !volume->ReadFile(f.path, data) || !PcMedia::DecodeImage(data, photoW, photoH, photoPx))
    {
        photoStatus = f.name + ": cannot open";
        return;
    }

    photoStatus = f.name + "   " + std::to_string(photoW) + " x " + std::to_string(photoH) + "   (" +
        std::to_string(photoIndex + 1) + "/" + std::to_string(photoFiles.size()) + ")";
    dirty = true;
}


void PcCoreGui::DrawPhotos(int x, int y, int w, int h)
{
    struct B { const char* label; int cmd; int width; };
    const B buttons[] = { { "<", PhPrev, 34 }, { ">", PhNext, 34 }, { "Open folder", PhOpen, 0 }, { "Set as wallpaper", PhWall, 0 } };
    int bx = x + 2;

    for (const B& b : buttons)
    {
        int bw = b.width ? b.width : TextWidth(b.label) + 20;

        DrawButton(bx, y + 2, bw, 24, b.label, false);
        appButtons.push_back({ bx, y + 2, bw, 24, CmdMedia + b.cmd, b.label });
        bx += bw + 6;
    }

    Fill(x, y + 30, w, h - 30 - 20, 0x101418);

    if (photoPx.empty())
    {
        const char* hint = "Select a picture (BMP, JPG, PNG, GIF) in Files and press Open folder";
        Text(x + w / 2 - TextWidth(hint) / 2, y + h / 2 - 8, hint, 0xC8D2E0);
    }
    else
    {
        DrawImageFit(photoPx, photoW, photoH, x, y + 30, w, h - 30 - 20);
    }

    PcGuiFont::PlainScope plain;
    Text(x + 4, y + h - 18, Lang::ToScreen(photoStatus), Black);
}



// ============================================================
// Плеер
// ============================================================

size_t PcCoreGui::PlayerPosition() const
{
    if (!trackPlaying)
    {
        return trackOffset;
    }

    size_t played = (size_t)((NowMs() - trackStartMs) * (uint64_t)trackRate / 1000);

    return std::min(trackPcm.size(), trackOffset + played);
}


void PcCoreGui::PlayerPush(size_t from)
{
    host.StopPcm();

    trackOffset = std::min(from, trackPcm.size());
    trackStartMs = NowMs();
    trackPlaying = trackOffset < trackPcm.size();

    if (!trackPlaying)
    {
        return;
    }

    // громкость — масштаб отсчётов (кусками по 10 с, чтобы не держать копию всей песни)
    std::vector<int16_t> chunk;
    double gain = volume / 100.0;

    for (size_t at = trackOffset; at < trackPcm.size(); at += chunk.size())
    {
        size_t n = std::min<size_t>(trackPcm.size() - at, (size_t)trackRate * 10);

        chunk.resize(n);

        for (size_t i = 0; i < n; i++)
        {
            chunk[i] = (int16_t)std::clamp((int)(trackPcm[at + i] * gain), -32767, 32767);
        }

        host.PlayPcm(chunk.data(), chunk.size(), trackRate);
    }
}


void PcCoreGui::PlayerPause()
{
    if (trackPlaying)
    {
        trackOffset = PlayerPosition();
        trackPlaying = false;
        host.StopPcm();
    }
    else if (!trackPcm.empty())
    {
        PlayerPush(trackOffset);
    }

    dirty = true;
}


void PcCoreGui::PlayerOpen()
{
    playlist = FolderFiles(AudioExt);
    playerStatus = playlist.empty() ? "No music in the folder of the active panel (WAV, MP3, OGG, FLAC, M4A, WMA)" :
        std::to_string(playlist.size()) + " tracks";

    // выбранный файл — сразу играть
    const Pane& p = panes[active];

    if (p.selected >= 0 && p.selected < (int)p.entries.size())
    {
        for (size_t i = 0; i < playlist.size(); i++)
        {
            if (playlist[i].name == p.entries[(size_t)p.selected].name)
            {
                PlayerPlay((int)i);
                return;
            }
        }
    }

    dirty = true;
}


void PcCoreGui::PlayerPlay(int index)
{
    if (playlist.empty())
    {
        return;
    }

    if (!host.HasPcm())
    {
        playerStatus = "Intel HD Audio is off: turn it on in the VM settings";
        return;
    }

    trackIndex = (index % (int)playlist.size() + (int)playlist.size()) % (int)playlist.size();

    const MediaFile& f = playlist[(size_t)trackIndex];
    PcVolume* volume = VolumeOf(f.drive);
    auto data = std::make_shared<std::vector<uint8_t>>();

    host.StopPcm();
    trackPlaying = false;
    trackPcm.clear();

    if (!volume || !volume->ReadFile(f.path, *data))
    {
        playerStatus = f.name + ": cannot read";
        return;
    }

    playerStatus = Lang::Tr("Loading...") + std::string("  ") + f.name;

    // декодирование MP3 и т. п. — в отдельном потоке
    auto job = std::make_shared<AudioJob>();
    std::string ext = Ext(f.name);

    audioJob = job;

    std::thread([job, data, ext]
        {
            job->ok = PcMedia::DecodeAudio(*data, ext, job->pcm, job->rate);
            job->done = true;
        }).detach();

    dirty = true;
}


void PcCoreGui::DrawPlayer(int x, int y, int w, int h)
{
    // тёмная «шкурка»: дисплей с названием, временем и спектром
    Fill(x, y, w, h, Dk(0x1B1F27));
    Fill(x + 6, y + 6, w - 12, 96, Dk(0x0B0E13));
    Fill(x + 6, y + 6, w - 12, 1, Dk(0x3A4658));

    PcGuiFont::PlainScope plain;

    std::string title = trackIndex >= 0 && trackIndex < (int)playlist.size() ? playlist[(size_t)trackIndex].name : std::string("Dimobox Player");
    size_t pos = PlayerPosition();
    int64_t posMs = trackRate ? (int64_t)pos * 1000 / trackRate : 0;
    int64_t lenMs = trackRate ? (int64_t)trackPcm.size() * 1000 / trackRate : 0;

    TextStyle(x + 14, y + 12, Lang::ToScreen(title).substr(0, (size_t)std::max(0, (w - 120) / 7)), Dk(0x7CE0FF), 1);
    TextStyle(x + w - 20 - TextWidth(Clock(posMs), 3), y + 10, Clock(posMs), Dk(0xFFB13B), 3);
    Text(x + 14, y + 32, std::string(trackPlaying ? "\x10 " : "\xDE ") + Clock(lenMs) + "   " + std::to_string(trackRate) + " Hz   vol " + std::to_string(volume) + "%",
        Dk(0x8FA3BF));

    // спектр: 24 полосы, ДПФ по 512 отсчётам у текущей позиции
    const int bars = 24;
    int bw = (w - 28) / bars;

    for (int b = 0; b < bars; b++)
    {
        double level = 0;

        if (trackPlaying && pos + 512 < trackPcm.size())
        {
            double freq = 60.0 * std::pow(12000.0 / 60.0, (double)b / (bars - 1));
            double re = 0, im = 0, step = 2 * 3.14159265 * freq / trackRate;

            for (int i = 0; i < 512; i += 2)
            {
                double s = trackPcm[pos + (size_t)i] / 32768.0;
                re += s * std::cos(step * i);
                im += s * std::sin(step * i);
            }

            level = std::min(1.0, std::sqrt(re * re + im * im) / 40.0 * (1 + b / 8.0));
        }

        int bh = (int)(level * 46);

        for (int k = 0; k < bh; k += 3)
        {
            uint32_t c = k < 20 ? 0x2ECC71 : k < 34 ? 0xF1C40F : 0xE74C3C;
            Fill(x + 14 + b * bw, y + 96 - k, bw - 2, 2, Dk(c));
        }
    }

    // полоса перемотки
    int sy = y + 108;

    Fill(x + 6, sy, w - 12, 8, Dk(0x2A3140));

    if (lenMs > 0)
    {
        Fill(x + 6, sy, (int)((w - 12) * posMs / lenMs), 8, Dk(0xFF8A2A));
    }

    appButtons.push_back({ x + 6, sy - 2, w - 12, 12, CmdMedia + PlSeek, "seek" });

    // кнопки
    struct B { const char* label; int cmd; };
    const B buttons[] = { { "|<", PlPrev }, { trackPlaying ? "||" : "\x10", PlPlay }, { "\xFE", PlStop }, { ">|", PlNext },
        { "-", PlVolDown }, { "+", PlVolUp }, { "Open folder", PlOpen } };
    int bx = x + 6;

    for (const B& b : buttons)
    {
        int bwid = b.cmd == PlOpen ? TextWidth(b.label) + 20 : 36;

        DrawButton(bx, y + 124, bwid, 24, b.label, false);
        appButtons.push_back({ bx, y + 124, bwid, 24, CmdMedia + b.cmd, b.label });
        bx += bwid + 4;
    }

    // плейлист
    int ly = y + 156;
    int rows = std::max(0, (y + h - 22 - ly) / 18);
    int first = std::clamp(trackIndex - rows / 2, 0, std::max(0, (int)playlist.size() - rows));

    Fill(x + 6, ly, w - 12, rows * 18, Dk(0x12161D));

    for (int r = 0; r < rows && first + r < (int)playlist.size(); r++)
    {
        int i = first + r;

        if (i == trackIndex)
        {
            Fill(x + 6, ly + r * 18, w - 12, 18, Dk(0x24406E));
        }

        std::string line = std::to_string(i + 1) + ". " + Lang::ToScreen(playlist[(size_t)i].name);

        Text(x + 12, ly + r * 18 + 1, line.substr(0, (size_t)std::max(0, (w - 30) / 7)), i == trackIndex ? Dk(White) : Dk(0xB8C4D6));
        appButtons.push_back({ x + 6, ly + r * 18, w - 12, 18, CmdMedia + PlRow + i, "track" });
    }

    Text(x + 8, y + h - 18, Lang::ToScreen(playerStatus).substr(0, (size_t)std::max(0, w / 7)), Dk(0x8FA3BF));
}



// ============================================================
// Видео
// ============================================================

void PcCoreGui::VideoStop()
{
    if (videoJob)
    {
        videoJob->stop = true;
        videoJob.reset();
    }

    host.StopPcm();
    dirty = true;
}


void PcCoreGui::VideoOpen()
{
    VideoStop();

    const Pane& p = panes[active];
    std::vector<MediaFile> files = FolderFiles(VideoExt);
    const MediaFile* f = nullptr;

    for (const MediaFile& m : files)
    {
        if (p.selected >= 0 && p.selected < (int)p.entries.size() && m.name == p.entries[(size_t)p.selected].name)
        {
            f = &m;
        }
    }

    if (!f && !files.empty())
    {
        f = &files[0];
    }

    if (!f)
    {
        videoStatus = "Select a video (MP4, AVI, MKV, WMV) in Files";
        return;
    }

    PcVolume* volume = VolumeOf(f->drive);
    auto data = std::make_shared<std::vector<uint8_t>>();

    if (!volume || !volume->ReadFile(f->path, *data))
    {
        videoStatus = f->name + ": cannot read";
        return;
    }

    auto job = std::make_shared<VideoJob>();
    std::string ext = Ext(f->name);
    bool sound = host.HasPcm();
    int maxWidth = std::max(160, windows[(int)App::Video].w);

    videoJob = job;
    videoStatus = f->name;
    videoPx.clear();

    // поток: звук целиком, затем кадры по порядку (очередь до 6 кадров)
    std::thread([job, data, ext, sound, maxWidth]
        {
            if (sound)
            {
                PcMedia::DecodeAudio(*data, ext, job->pcm, job->rate);
            }

            std::unique_ptr<PcMedia::Video> video = PcMedia::OpenVideo(*data, ext, maxWidth);

            if (!video)
            {
                job->failed = true;
                return;
            }

            job->duration = video->DurationMs();
            job->ready = true;

            while (!job->stop)
            {
                {
                    std::lock_guard<std::mutex> lock(job->lock);

                    if (job->frames.size() >= 6)
                    {
                        goto wait;
                    }
                }

                {
                    VideoJob::Frame f;

                    if (!video->Next(f.time, f.w, f.h, f.px))
                    {
                        job->ended = true;
                        return;
                    }

                    std::lock_guard<std::mutex> lock(job->lock);
                    job->frames.push_back(std::move(f));
                    continue;
                }

            wait:
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
        }).detach();

    dirty = true;
}


void PcCoreGui::DrawVideo(int x, int y, int w, int h)
{
    DrawButton(x + 2, y + 2, TextWidth("Open selected") + 20, 24, "Open selected", false);
    appButtons.push_back({ x + 2, y + 2, TextWidth("Open selected") + 20, 24, CmdMedia + ViOpen, "Open" });
    DrawButton(x + TextWidth("Open selected") + 28, y + 2, 60, 24, "Stop", false);
    appButtons.push_back({ x + TextWidth("Open selected") + 28, y + 2, 60, 24, CmdMedia + ViStop, "Stop" });

    Fill(x, y + 30, w, h - 30 - 20, 0x000000);

    if (!videoPx.empty())
    {
        DrawImageFit(videoPx, videoW, videoH, x, y + 30, w, h - 30 - 20);
    }

    std::string state = videoStatus;

    if (videoJob && videoJob->ready && videoJob->started)
    {
        state += "   " + Clock((int64_t)(NowMs() - videoStartMs)) + " / " + Clock(videoJob->duration);
    }
    else if (videoJob && !videoJob->failed)
    {
        state += "   " + std::string(Lang::Tr("Loading..."));
    }

    PcGuiFont::PlainScope plain;
    Text(x + 4, y + h - 18, Lang::ToScreen(state).substr(0, (size_t)std::max(0, w / 7)), Black);
}



// ============================================================
// Команды, клавиши, такт
// ============================================================

void PcCoreGui::MediaCommand(int command)
{
    dirty = true;

    switch (command)
    {
    case PhOpen:
    {
        photoFiles = FolderFiles(ImageExt);

        int start = 0;
        const Pane& p = panes[active];

        for (size_t i = 0; i < photoFiles.size(); i++)
        {
            if (p.selected >= 0 && p.selected < (int)p.entries.size() && photoFiles[i].name == p.entries[(size_t)p.selected].name)
            {
                start = (int)i;
            }
        }

        PhotoShow(start);
        return;
    }

    case PhPrev: PhotoShow(photoIndex - 1); return;
    case PhNext: PhotoShow(photoIndex + 1); return;

    case PhWall:
        if (!photoPx.empty())
        {
            SetWallpaper(photoPx, photoW, photoH, true);
            photoStatus = "Desktop wallpaper changed";
        }
        return;

    case PlOpen: PlayerOpen(); return;
    case PlPlay: if (trackPcm.empty() && !playlist.empty()) PlayerPlay(std::max(0, trackIndex)); else PlayerPause(); return;
    case PlStop: host.StopPcm(); trackPlaying = false; trackOffset = 0; return;
    case PlPrev: PlayerPlay(trackIndex - 1); return;
    case PlNext: PlayerPlay(trackIndex + 1); return;

    case PlVolDown:
    case PlVolUp:
        volume = std::clamp(volume + (command == PlVolUp ? 10 : -10), 0, 150);

        if (trackPlaying)
        {
            PlayerPush(PlayerPosition());
        }
        return;

    case PlSeek:
        MediaClick(App::Player, mouseX, mouseY);
        return;

    case ViOpen: VideoOpen(); return;
    case ViStop: VideoStop(); videoStatus.clear(); return;

    default:
        break;
    }

    if (command >= PlRow && command < PlRow + 300)
    {
        PlayerPlay(command - PlRow);
    }
}


void PcCoreGui::MediaClick(App app, int x, int y)
{
    // перемотка: щелчок по полосе плеера
    if (app != App::Player)
    {
        return;
    }

    for (const Button& b : appButtons)
    {
        if (b.command == CmdMedia + PlSeek && x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h && !trackPcm.empty())
        {
            PlayerPush((size_t)((double)(x - b.x) / b.w * trackPcm.size()));
            dirty = true;
        }
    }
}


bool PcCoreGui::MediaKey(App app, uint16_t key)
{
    uint8_t ascii = (uint8_t)key;
    uint8_t scan = (uint8_t)(key >> 8);

    if (app == App::Photos)
    {
        if (scan == 0x4B || scan == 0x49) MediaCommand(PhPrev);
        else if (scan == 0x4D || scan == 0x51 || ascii == ' ') MediaCommand(PhNext);
        else if (ascii == 13 || ascii == 'o' || ascii == 'O') MediaCommand(PhOpen);
        else if (ascii == 'w' || ascii == 'W') MediaCommand(PhWall);
    }
    else if (app == App::Player)
    {
        if (ascii == ' ' || ascii == 13) MediaCommand(PlPlay);
        else if (scan == 0x4D) PlayerPush(PlayerPosition() + (size_t)trackRate * 5);
        else if (scan == 0x4B) PlayerPush(PlayerPosition() > (size_t)trackRate * 5 ? PlayerPosition() - (size_t)trackRate * 5 : 0);
        else if (scan == 0x48 || ascii == '+') MediaCommand(PlVolUp);
        else if (scan == 0x50 || ascii == '-') MediaCommand(PlVolDown);
        else if (scan == 0x51 || ascii == 'n' || ascii == 'N') MediaCommand(PlNext);
        else if (scan == 0x49 || ascii == 'p' || ascii == 'P') MediaCommand(PlPrev);
        else if (ascii == 'o' || ascii == 'O') MediaCommand(PlOpen);
    }
    else if (app == App::Video)
    {
        if (ascii == 13 || ascii == 'o' || ascii == 'O') MediaCommand(ViOpen);
        else if (ascii == ' ' || ascii == 's' || ascii == 'S') MediaCommand(ViStop);
    }

    dirty = true;
    return true;
}


void PcCoreGui::MediaTick()
{
    uint64_t now = NowMs();

    // плеер: готов звук — играть; песня кончилась — следующая
    if (audioJob && audioJob->done)
    {
        std::shared_ptr<AudioJob> job = std::move(audioJob);

        if (job->ok && !job->pcm.empty())
        {
            trackPcm = std::move(job->pcm);
            trackRate = job->rate;
            playerStatus = playlist[(size_t)trackIndex].name;
            PlayerPush(0);
        }
        else
        {
            playerStatus = playlist.empty() ? "" : playlist[(size_t)trackIndex].name + ": format not supported";
        }

        dirty = true;
    }

    if (trackPlaying && !trackPcm.empty())
    {
        if (PlayerPosition() >= trackPcm.size())
        {
            trackPlaying = false;

            if ((int)playlist.size() > 1)
            {
                PlayerPlay(trackIndex + 1);
            }
        }

        // спектр и время — 15 раз в секунду, если окно видно
        if (now - lastVisualMs >= 66 && std::find(zorder.begin(), zorder.end(), (int)App::Player) != zorder.end())
        {
            lastVisualMs = now;
            dirty = true;
        }
    }

    // видео
    if (videoJob)
    {
        VideoJob& job = *videoJob;

        if (job.failed)
        {
            videoStatus += "  - format not supported";
            videoJob.reset();
            dirty = true;
            return;
        }

        if (job.ready && !job.started)
        {
            job.started = true;
            videoStartMs = now;

            if (!job.pcm.empty())
            {
                host.StopPcm();
                host.PlayPcm(job.pcm.data(), job.pcm.size(), job.rate);
            }
        }

        if (job.started)
        {
            int64_t clock = (int64_t)(now - videoStartMs);
            std::lock_guard<std::mutex> lock(job.lock);

            // последний кадр, время которого уже наступило
            while (!job.frames.empty() && job.frames.front().time <= clock)
            {
                VideoJob::Frame& f = job.frames.front();

                videoPx = std::move(f.px);
                videoW = f.w;
                videoH = f.h;
                job.frames.pop_front();
                dirty = true;
            }

            if (job.ended && job.frames.empty() && clock > job.duration)
            {
                videoJob->stop = true;
                videoJob.reset();
            }
        }
    }
}



// ============================================================
// Параметры оболочки (gui.cfg в папке ВМ)
// ============================================================

namespace
{
    const uint32_t Accents[6][2] =
    {
        { 0x4A88E6, 0x2F6FD0 }, { 0x7C5CFF, 0x5536D6 }, { 0x26A69A, 0x00796B },
        { 0xF4734A, 0xD84315 }, { 0xEC407A, 0xC2185B }, { 0x546E7A, 0x37474F },
    };
}


void PcCoreGui::ApplyAccent()
{
    accentIndex = std::clamp(accentIndex, 0, 5);
    accentTop = Accents[accentIndex][0];
    accentBottom = Accents[accentIndex][1];
    dirty = true;
}


void PcCoreGui::LoadGuiSettings()
{
    if (guiSettingsLoaded)
    {
        return;
    }

    guiSettingsLoaded = true;

    std::string file = host.SettingsFile();

    if (file.empty())
    {
        return;
    }

    std::ifstream in(Utf8Path(file));
    std::string line;

    while (std::getline(in, line))
    {
        size_t eq = line.find('=');

        if (eq == std::string::npos)
        {
            continue;
        }

        std::string key = line.substr(0, eq);
        int v = std::atoi(line.c_str() + eq + 1);

        if (key == "accent") accentIndex = v;
        else if (key == "font") fontFamily = std::clamp(v, 0, 2);
        else if (key == "mouse") mouseSpeed = std::clamp(v, 25, 400);
        else if (key == "startupSound") startupSound = v != 0;
        else if (key == "dpi") uiScale = std::clamp(v / 25 * 25, 100, 300);
    }

    ApplyAccent();
}


void PcCoreGui::SaveGuiSettings()
{
    std::string file = host.SettingsFile();

    if (!file.empty())
    {
        std::ofstream(Utf8Path(file)) << "font=" << fontFamily << "\naccent=" << accentIndex << "\nmouse=" << mouseSpeed << "\nstartupSound=" << (startupSound ? 1 : 0) << "\ndpi=" << uiScale << "\n";
    }
}


void PcCoreGui::DrawSettings(int x, int y, int w, int h)
{
    (void)h;

    auto title = [&](int ty, const char* text) { TextStyle(x + 8, ty, text, Black, 1); };
    int cy = y + 6;

    // Масштаб применяется ко всему интерфейсу, включая курсор и области нажатий.
    title(cy, "Interface scale (DPI)");
    cy += 24;
    DrawButton(x + 8, cy, 30, 24, "-", false);
    if (uiScale > 100)
    {
        appButtons.push_back({ x + 8, cy, 30, 24, CmdMedia + 490, "-" });
    }
    Text(x + 48, cy + 4, std::to_string(uiScale) + "%  (" + std::to_string(uiScale * 96 / 100) + " DPI)", Black);
    DrawButton(x + w - 38, cy, 30, 24, "+", false);
    if (uiScale < MaxUiScale())
    {
        appButtons.push_back({ x + w - 38, cy, 30, 24, CmdMedia + 491, "+" });
    }
    cy += 36;

    title(cy, "Interface font");
    cy += 22;
    const char* fontNames[] = { "Sans serif", "Serif", "Monospace" };
    int fx = x + 8;
    for (int i = 0; i < 3; i++)
    {
        int fw = TextWidth(fontNames[i]) + 16;
        DrawButton(fx, cy, fw, 24, fontNames[i], fontFamily == i);
        appButtons.push_back({ fx, cy, fw, 24, CmdMedia + 480 + i, fontNames[i] });
        fx += fw + 6;
    }
    cy += 36;

    // разрешение экрана
    title(cy, "Screen resolution");
    cy += 22;

    int bx = x + 8;
    const int count = (int)(sizeof(PcGuiResolutions) / sizeof(PcGuiResolutions[0]));

    for (int i = 0; i < count; i++)
    {
        std::string label = std::to_string(PcGuiResolutions[i].width) + "x" + std::to_string(PcGuiResolutions[i].height);
        int bw = TextWidth(label) + 16;

        if (bx + bw > x + w - 8)
        {
            bx = x + 8;
            cy += 28;
        }

        bool current = PcGuiResolutions[i].width == ScreenWidth() && PcGuiResolutions[i].height == ScreenHeight();

        DrawButton(bx, cy, bw, 24, label, current);
        appButtons.push_back({ bx, cy, bw, 24, CmdMedia + 400 + i, label });
        bx += bw + 6;
    }

    cy += 36;

    // цвет оформления
    title(cy, "Accent color");
    cy += 22;

    for (int i = 0; i < 6; i++)
    {
        int sx = x + 8 + i * 40;

        Fill(sx - 2, cy - 2, 36, 28, i == accentIndex ? Black : 0xDDE2EA);
        Gradient(sx, cy, 32, 24, Accents[i][0], Accents[i][1]);
        appButtons.push_back({ sx, cy, 32, 24, CmdMedia + 430 + i, "accent" });
    }

    cy += 38;

    // мышь и звук
    title(cy, "Mouse speed");
    DrawButton(x + w - 120, cy - 2, 30, 22, "-", false);
    appButtons.push_back({ x + w - 120, cy - 2, 30, 22, CmdMedia + 440, "-" });
    Text(x + w - 84, cy, std::to_string(mouseSpeed) + "%", Black);
    DrawButton(x + w - 38, cy - 2, 30, 22, "+", false);
    appButtons.push_back({ x + w - 38, cy - 2, 30, 22, CmdMedia + 441, "+" });
    cy += 30;

    title(cy, "Startup sound");
    DrawButton(x + w - 120, cy - 2, 112, 22, startupSound ? "On" : "Off", startupSound);
    appButtons.push_back({ x + w - 120, cy - 2, 112, 22, CmdMedia + 450, "sound" });
    cy += 30;

    // обои
    title(cy, "Wallpaper");
    int ww = TextWidth("Default") + 20;

    DrawButton(x + w - ww - 8 - TextWidth("Photos...") - 26, cy - 2, TextWidth("Photos...") + 20, 22, "Photos...", false);
    appButtons.push_back({ x + w - ww - 8 - TextWidth("Photos...") - 26, cy - 2, TextWidth("Photos...") + 20, 22, CmdMedia + 461, "photos" });
    DrawButton(x + w - ww - 8, cy - 2, ww, 22, "Default", false);
    appButtons.push_back({ x + w - ww - 8, cy - 2, ww, 22, CmdMedia + 460, "default" });
    cy += 34;

    // язык
    title(cy, "Language");
    cy += 22;
    bx = x + 8;

    for (int i = 0; i < Lang::Count; i++)
    {
        std::string code = Lang::Code(i);
        int bw = 40;

        if (bx + bw > x + w - 8)
        {
            bx = x + 8;
            cy += 28;
        }

        DrawButton(bx, cy, bw, 24, code, Lang::Current() == i);
        appButtons.push_back({ bx, cy, bw, 24, CmdMedia + 470 + i, code });
        bx += bw + 4;
    }
}


void PcCoreGui::SettingsCommand(int command)
{
    const int count = (int)(sizeof(PcGuiResolutions) / sizeof(PcGuiResolutions[0]));

    if (command >= 0 && command < count)
    {
        SetScreenSize(PcGuiResolutions[command].width, PcGuiResolutions[command].height);
        Start();

        // окна остаются на экране
        for (Window& win : windows)
        {
            win.w = std::min(win.w, width);
            win.h = std::min(win.h, Bottom());
            win.x = std::clamp(win.x, 0, std::max(0, width - win.w));
            win.y = std::clamp(win.y, 0, std::max(0, Bottom() - win.h));
        }

        EnsureFilesWindow();
    }
    else if (command >= 30 && command < 36)
    {
        accentIndex = command - 30;
        ApplyAccent();
    }
    else if (command == 40 || command == 41)
    {
        mouseSpeed = std::clamp(mouseSpeed + (command == 41 ? 25 : -25), 25, 400);
    }
    else if (command == 50)
    {
        startupSound = !startupSound;

        if (startupSound)
        {
            PlayStartupSound();
        }
    }
    else if (command == 60)
    {
        customWallpaper.clear();
        wallpaperW = wallpaperH = -1;

        std::error_code ec;
        std::string file = host.WallpaperFile();

        if (!file.empty())
        {
            std::filesystem::remove(Utf8Path(file), ec);
        }
    }
    else if (command == 61)
    {
        OpenApp(App::Photos);
    }
    else if (command >= 80 && command <= 82)
    {
        fontFamily = command - 80;
        PcGuiText::SetFamily(fontFamily);
        webLayoutWidth = -1;
    }
    else if (command == 90 || command == 91)
    {
        SetUiScale(uiScale + (command == 91 ? 25 : -25));
    }
    else if (command >= 70 && command < 70 + Lang::Count)
    {
        Lang::Set(command - 70);
        webLayoutWidth = -1;
    }

    SaveGuiSettings();
    dirty = true;
}



// ============================================================
// Звук запуска: фирменный «кубический» аккорд Dimobox
// ============================================================

void PcCoreGui::PlayStartupSound()
{
    if (!host.HasPcm())
    {
        PlayMelody(0);
        return;
    }

    const int rate = 44100;
    const double length = 2.8;
    const double pi2 = 6.283185307179586;
    std::vector<double> mix((size_t)(rate * length), 0.0);

    // колокольчики (FM) по квартам: C4 G4 D5 A5 E6 — «раскрывающийся куб»
    const double notes[5] = { 261.63, 392.00, 587.33, 880.00, 1318.51 };

    for (int n = 0; n < 5; n++)
    {
        double start = 0.09 * n;

        for (size_t i = (size_t)(start * rate); i < mix.size(); i++)
        {
            double t = (double)i / rate - start;
            double f = notes[n];
            double index = 2.2 * std::exp(-t * 5.0);
            double env = std::min(1.0, t / 0.004) * std::exp(-t * (1.6 + n * 0.25));

            mix[i] += std::sin(pi2 * f * t + index * std::sin(pi2 * f * 2.0 * t)) * env * (0.34 - n * 0.035);
        }
    }

    // мягкий «пэд» снизу (C3 + G3, чуть расстроенные), нарастает и гаснет
    for (size_t i = 0; i < mix.size(); i++)
    {
        double t = (double)i / rate;
        double env = std::min(1.0, t / 0.7) * std::min(1.0, (length - t) / 0.9);
        double pad = 0;

        for (int k = 1; k <= 5; k++)
        {
            pad += (std::sin(pi2 * 130.81 * k * t) + std::sin(pi2 * 131.2 * k * t) + std::sin(pi2 * 196.0 * k * 1.002 * t)) / (k * k);
        }

        // «мерцание» сверху
        double shimmer = std::sin(pi2 * 1760.0 * t) * (0.5 + 0.5 * std::sin(pi2 * 6.0 * t)) * std::min(1.0, std::max(0.0, t - 0.45) / 0.4);

        mix[i] += pad * env * 0.07 + shimmer * env * 0.025;
    }

    // эхо (две задержки)
    std::vector<double> wet(mix);

    for (size_t i = 0; i < wet.size(); i++)
    {
        if (i >= (size_t)(0.21 * rate)) wet[i] += mix[i - (size_t)(0.21 * rate)] * 0.32;
        if (i >= (size_t)(0.42 * rate)) wet[i] += mix[i - (size_t)(0.42 * rate)] * 0.16;
    }

    double peak = 0.0001;

    for (double v : wet)
    {
        peak = std::max(peak, std::abs(v));
    }

    std::vector<int16_t> pcm(wet.size());

    for (size_t i = 0; i < wet.size(); i++)
    {
        pcm[i] = (int16_t)(wet[i] / peak * 0.55 * 32767);
    }

    host.PlayPcm(pcm.data(), pcm.size(), rate);
}



// ============================================================
// Контекстное меню (правая кнопка мыши)
// ============================================================

void PcCoreGui::OpenContextMenu(int x, int y)
{
    contextItems.clear();
    contextX = x;
    contextY = y;
    startOpen = false;

    auto add = [&](const char* label, std::function<void()> action) { contextItems.push_back({ label, std::move(action) }); };
    auto line = [&]() { contextItems.push_back({ "-", nullptr }); };

    int win = WindowAt(x, y);

    if (y >= Bottom())
    {
        add("Show desktop", [this] { filesVisible = false; zorder.clear(); filesZ = 0; focus = -1; });
        add("Files", [this] { FocusFiles(); });
        add("System", [this] { OpenApp(App::System); });
        line();
        add("Settings", [this] { OpenApp(App::Settings); });
    }
    else if (win >= 0)
    {
        bool maximized = windows[win].maximized;

        if (win == (int)App::Browser)
        {
            add("Back", [this] { BrowserCommand(0); });
            add("Reload", [this] { BrowserCommand(2); });
            add("Home", [this] { BrowserCommand(1); });
            line();
        }
        else if (win == (int)App::Photos && !photoPx.empty())
        {
            add("Set as wallpaper", [this] { MediaCommand(2); });
            line();
        }
        else if (win == (int)App::Notepad)
        {
            add("Save", [this] { NoteSave(); });
            line();
        }

        FocusApp(win);
        add("Minimize", [this, win] { MinimizeApp(win); });
        add(maximized ? "Restore" : "Maximize", [this, win] { ToggleMaximize(win); });
        add("Close", [this, win] { CloseApp(win); });
    }
    else if (InFiles(x, y))
    {
        FocusFiles();

        int row = -1;

        for (int index = 0; index < 2; index++)
        {
            int px = PaneX(index);

            if (x >= px && x < px + PaneWidth() && y >= ListTop() + 2)
            {
                int r = panes[index].scroll + (y - ListTop() - 2) / RowHeight();

                active = index;

                if (r < (int)panes[index].entries.size())
                {
                    panes[index].selected = r;
                    row = r;
                }
            }
        }

        // номера команд проводника (PcGui.cpp): 1 копировать, 2 перенести, 3 папка, 4 удалить, 8 консоль, 11 правка
        if (row >= 0)
        {
            const PcFileEntry e = panes[active].entries[(size_t)row];

            add("Open", [this, row] { Navigate(active, row); });

            if (!e.directory)
            {
                add("Edit", [this] { Execute(11); });
            }

            line();
            add("Copy", [this] { Execute(1); });
            add("Move", [this] { Execute(2); });
            add("Delete", [this] { Execute(4); });
            line();
            add("New folder", [this] { Execute(3); });
            add("Properties", [this, e]
                {
                    ShowMessage(e.name, e.directory ? std::string("Folder") : std::to_string(e.size) + " bytes");
                });
        }
        else
        {
            add("New folder", [this] { Execute(3); });
            add("Refresh", [this] { Load(0); Load(1); });
            add("Console", [this] { Execute(8); });
        }
    }
    else
    {
        add("Files", [this] { FocusFiles(); });
        add("Browser", [this] { OpenApp(App::Browser); });
        add("Notepad", [this] { OpenApp(App::Notepad); });
        line();
        add("Sort icons by name", [this] { iconSort = 1; for (auto& p : iconPos) p[0] = p[1] = -1; SaveIcons(); });
        add("Auto arrange icons", [this] { iconSort = 0; for (auto& p : iconPos) p[0] = p[1] = -1; SaveIcons(); });
        add(iconSize == 24 ? "> Small icons" : "Small icons", [this] { iconSize = 24; SaveIcons(); });
        add(iconSize == 32 ? "> Medium icons" : "Medium icons", [this] { iconSize = 32; SaveIcons(); });
        add(iconSize == 48 ? "> Large icons" : "Large icons", [this] { iconSize = 48; SaveIcons(); });
        line();
        add("Change wallpaper...", [this] { OpenApp(App::Photos); });
        add("Default wallpaper", [this] { SettingsCommand(60); });
        add("Screen resolution...", [this] { OpenApp(App::Settings); });
        add("Settings", [this] { OpenApp(App::Settings); });
        line();
        add("Refresh", [this] { wallpaperW = wallpaperH = -1; });
    }

    contextOpen = !contextItems.empty();
    dirty = true;
}


void PcCoreGui::DrawContextMenu()
{
    if (!contextOpen)
    {
        return;
    }

    int w = 120;

    for (const ContextItem& it : contextItems)
    {
        w = std::max(w, TextWidth(it.label) + 44);
    }

    int h = 6;

    for (const ContextItem& it : contextItems)
    {
        h += it.label == "-" ? 9 : 24;
    }

    contextX = std::clamp(contextX, 0, std::max(0, width - w - 2));
    contextY = std::clamp(contextY, 0, std::max(0, height - h - 2));

    // тень, фон, рамка
    for (int s = 1; s <= 4; s++)
    {
        Fill(contextX + s, contextY + h + s - 1, w, 1, 0x30384A + 0x0E0E0E * s);
        Fill(contextX + w + s - 1, contextY + s, 1, h, 0x30384A + 0x0E0E0E * s);
    }

    Fill(contextX, contextY, w, h, 0xFBFCFE);
    Fill(contextX, contextY, w, 1, 0xB4BCC8);
    Fill(contextX, contextY + h - 1, w, 1, 0xB4BCC8);
    Fill(contextX, contextY, 1, h, 0xB4BCC8);
    Fill(contextX + w - 1, contextY, 1, h, 0xB4BCC8);

    int iy = contextY + 3;

    for (const ContextItem& it : contextItems)
    {
        if (it.label == "-")
        {
            Fill(contextX + 10, iy + 4, w - 20, 1, 0xD5DBE3);
            iy += 9;
            continue;
        }

        if (mouseX >= contextX && mouseX < contextX + w && mouseY >= iy && mouseY < iy + 24)
        {
            Fill(contextX + 3, iy, w - 6, 24, accentTop);
            Text(contextX + 28, iy + 4, it.label, White);
        }
        else
        {
            Text(contextX + 28, iy + 4, it.label, Black);
        }

        iy += 24;
    }
}


void PcCoreGui::ContextClick(int x, int y)
{
    contextOpen = false;
    dirty = true;

    int iy = contextY + 3;
    int w = 120;

    for (const ContextItem& it : contextItems)
    {
        w = std::max(w, TextWidth(it.label) + 44);
    }

    for (const ContextItem& it : contextItems)
    {
        int ih = it.label == "-" ? 9 : 24;

        if (it.action && x >= contextX && x < contextX + w && y >= iy && y < iy + ih)
        {
            std::function<void()> action = it.action;

            action();
            return;
        }

        iy += ih;
    }
}
