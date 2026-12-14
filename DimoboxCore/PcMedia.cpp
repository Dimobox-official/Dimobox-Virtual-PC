#include "PcMedia.h"

#include <algorithm>
#include <cstring>
#include <cstdio>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#endif


namespace
{
    PcMedia::ImageHook gImage = nullptr;
    PcMedia::AudioHook gAudio = nullptr;
    PcMedia::FrameHook gFrame = nullptr;
    std::string gTemp;

    uint32_t Le32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
    uint16_t Le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

    // BMP 24/32 бит без сжатия
    bool Bmp(const std::vector<uint8_t>& d, int& w, int& h, std::vector<uint32_t>& px)
    {
        if (d.size() < 54 || d[0] != 'B' || d[1] != 'M')
        {
            return false;
        }

        uint32_t offset = Le32(&d[10]);
        int width = (int)Le32(&d[18]);
        int height = (int)Le32(&d[22]);
        int bpp = Le16(&d[28]);
        bool flip = height > 0;

        height = std::abs(height);

        if ((bpp != 24 && bpp != 32) || Le32(&d[30]) != 0 && Le32(&d[30]) != 3 || width <= 0 || height <= 0 || width > 8192 || height > 8192)
        {
            return false;
        }

        size_t stride = ((size_t)width * (bpp / 8) + 3) & ~(size_t)3;

        if (offset + stride * height > d.size())
        {
            return false;
        }

        px.resize((size_t)width * height);

        for (int y = 0; y < height; y++)
        {
            const uint8_t* row = &d[offset + stride * (flip ? height - 1 - y : y)];

            for (int x = 0; x < width; x++)
            {
                const uint8_t* p = row + x * (bpp / 8);
                px[(size_t)y * width + x] = ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
            }
        }

        w = width;
        h = height;
        return true;
    }

    bool Wav(const std::vector<uint8_t>& d, std::vector<int16_t>& mono, int& rate)
    {
        if (d.size() < 44 || std::memcmp(d.data(), "RIFF", 4) != 0 || std::memcmp(d.data() + 8, "WAVE", 4) != 0)
        {
            return false;
        }

        int channels = 0, bits = 0;
        const uint8_t* samples = nullptr;
        size_t bytes = 0;

        for (size_t at = 12; at + 8 <= d.size();)
        {
            uint32_t size = Le32(&d[at + 4]);

            if (std::memcmp(&d[at], "fmt ", 4) == 0 && at + 24 <= d.size())
            {
                int format = Le16(&d[at + 8]);

                if (format != 1 && format != 0xFFFE)
                {
                    return false;
                }

                channels = Le16(&d[at + 10]);
                rate = (int)Le32(&d[at + 12]);
                bits = Le16(&d[at + 22]);
            }
            else if (std::memcmp(&d[at], "data", 4) == 0)
            {
                samples = &d[at + 8];
                bytes = std::min<size_t>(size, d.size() - at - 8);
            }

            at += 8 + (size_t)size + (size & 1);
        }

        if (!samples || channels < 1 || rate < 4000 || (bits != 8 && bits != 16))
        {
            return false;
        }

        size_t frame = (size_t)channels * (bits / 8);

        mono.resize(bytes / frame);

        for (size_t i = 0; i < mono.size(); i++)
        {
            int sum = 0;

            for (int c = 0; c < channels; c++)
            {
                const uint8_t* s = samples + i * frame + (size_t)c * (bits / 8);
                sum += bits == 8 ? ((int)s[0] - 128) << 8 : (int16_t)Le16(s);
            }

            mono[i] = (int16_t)(sum / channels);
        }

        return true;
    }

#ifndef _WIN32
    // данные во временный файл (для декодеров Android, которые читают файл)
    std::string TempFile(const std::vector<uint8_t>& data, const std::string& ext, const char* name)
    {
        std::string path = gTemp + "/" + name + ext;
        FILE* f = std::fopen(path.c_str(), "wb");

        if (!f)
        {
            return {};
        }

        std::fwrite(data.data(), 1, data.size(), f);
        std::fclose(f);
        return path;
    }
#endif

#ifdef _WIN32
    struct ComInit
    {
        bool ok;
        ComInit() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComInit() { if (ok) CoUninitialize(); }
    };

    struct MfInit
    {
        bool ok;
        MfInit()
        {
#ifdef DIMOBOX_OLDWIN
            // сборка для старых Windows: Media Foundation (Windows 7+) подключается отложенно, её может не быть
            if (!LoadLibraryW(L"mfplat.dll") || !LoadLibraryW(L"mfreadwrite.dll"))
            {
                ok = false;
                return;
            }
#endif
            ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
        }
        ~MfInit() { if (ok) MFShutdown(); }
    };

    template<class T> void Release(T*& p) { if (p) { p->Release(); p = nullptr; } }

    bool WicImage(const std::vector<uint8_t>& data, int& w, int& h, std::vector<uint32_t>& px)
    {
        ComInit com;
        IWICImagingFactory* factory = nullptr;
        IWICStream* stream = nullptr;
        IWICBitmapDecoder* decoder = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICFormatConverter* converter = nullptr;
        bool ok = false;

        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromMemory((BYTE*)data.data(), (DWORD)data.size())) &&
            SUCCEEDED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) &&
            SUCCEEDED(decoder->GetFrame(0, &frame)) &&
            SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
            SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        {
            UINT cw = 0, ch = 0;

            converter->GetSize(&cw, &ch);

            if (cw > 0 && ch > 0 && cw <= 16384 && ch <= 16384)
            {
                px.resize((size_t)cw * ch);
                ok = SUCCEEDED(converter->CopyPixels(nullptr, cw * 4, (UINT)(px.size() * 4), (BYTE*)px.data()));

                for (uint32_t& c : px)
                {
                    c &= 0xFFFFFF;
                }

                w = (int)cw;
                h = (int)ch;
            }
        }

        Release(converter);
        Release(frame);
        Release(decoder);
        Release(stream);
        Release(factory);
        return ok;
    }

    IMFSourceReader* Reader(const std::vector<uint8_t>& data, IStream*& memory, IMFByteStream*& bytes, bool video)
    {
        memory = SHCreateMemStream(data.data(), (UINT)data.size());

        if (!memory || FAILED(MFCreateMFByteStreamOnStream(memory, &bytes)))
        {
            return nullptr;
        }

        IMFAttributes* attr = nullptr;

        MFCreateAttributes(&attr, 2);
        attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, video ? TRUE : FALSE);
        attr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, FALSE);

        IMFSourceReader* reader = nullptr;

        MFCreateSourceReaderFromByteStream(bytes, attr, &reader);
        Release(attr);
        return reader;
    }

    bool MfAudio(const std::vector<uint8_t>& data, std::vector<int16_t>& mono, int& rate)
    {
        ComInit com;
        MfInit mf;
        IStream* memory = nullptr;
        IMFByteStream* bytes = nullptr;
        IMFSourceReader* reader = Reader(data, memory, bytes, false);
        bool ok = false;

        if (reader)
        {
            IMFMediaType* type = nullptr;

            MFCreateMediaType(&type);
            type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
            reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

            IMFMediaType* actual = nullptr;

            if (SUCCEEDED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, type)) &&
                SUCCEEDED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &actual)))
            {
                UINT32 channels = MFGetAttributeUINT32(actual, MF_MT_AUDIO_NUM_CHANNELS, 2);
                rate = (int)MFGetAttributeUINT32(actual, MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);

                for (;;)
                {
                    DWORD flags = 0;
                    IMFSample* sample = nullptr;

                    if (FAILED(reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, nullptr, &sample)) ||
                        (flags & MF_SOURCE_READERF_ENDOFSTREAM))
                    {
                        Release(sample);
                        break;
                    }

                    IMFMediaBuffer* buffer = nullptr;

                    if (sample && SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)))
                    {
                        BYTE* p = nullptr;
                        DWORD len = 0;

                        buffer->Lock(&p, nullptr, &len);

                        const int16_t* s = (const int16_t*)p;
                        size_t frames = len / (2 * std::max<UINT32>(1, channels));

                        for (size_t i = 0; i < frames; i++)
                        {
                            int sum = 0;

                            for (UINT32 c = 0; c < channels; c++)
                            {
                                sum += s[i * channels + c];
                            }

                            mono.push_back((int16_t)(sum / (int)std::max<UINT32>(1, channels)));
                        }

                        buffer->Unlock();
                    }

                    Release(buffer);
                    Release(sample);

                    if (mono.size() > (size_t)rate * 60 * 20)
                    {
                        break;      // не больше 20 минут
                    }
                }

                ok = !mono.empty();
            }

            Release(actual);
            Release(type);
            Release(reader);
        }

        Release(bytes);
        Release(memory);
        return ok;
    }

    class MfVideo : public PcMedia::Video
    {
    public:
        MfVideo(const std::vector<uint8_t>& data, int maxWidth) : copy(data), limit(maxWidth)
        {
            reader = Reader(copy, memory, bytes, true);

            if (!reader)
            {
                return;
            }

            IMFMediaType* type = nullptr;

            MFCreateMediaType(&type);
            type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
            reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

            if (FAILED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, type)))
            {
                Release(reader);
            }
            else
            {
                IMFMediaType* actual = nullptr;

                reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &actual);
                MFGetAttributeSize(actual, MF_MT_FRAME_SIZE, &fw, &fh);
                Release(actual);

                PROPVARIANT v;
                PropVariantInit(&v);

                if (SUCCEEDED(reader->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &v)))
                {
                    duration = (int64_t)(v.uhVal.QuadPart / 10000);
                }

                PropVariantClear(&v);
            }

            Release(type);
        }

        ~MfVideo() override
        {
            Release(reader);
            Release(bytes);
            Release(memory);
        }

        bool Ok() const { return reader != nullptr && fw > 0 && fh > 0; }

        int64_t DurationMs() override { return duration; }

        bool Next(int64_t& timeMs, int& w, int& h, std::vector<uint32_t>& px) override
        {
            if (!reader)
            {
                return false;
            }

            for (int guard = 0; guard < 64; guard++)
            {
                DWORD flags = 0;
                LONGLONG ts = 0;
                IMFSample* sample = nullptr;

                if (FAILED(reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample)) ||
                    (flags & MF_SOURCE_READERF_ENDOFSTREAM))
                {
                    Release(sample);
                    return false;
                }

                if (!sample)
                {
                    continue;
                }

                IMFMediaBuffer* buffer = nullptr;
                bool got = false;

                if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)))
                {
                    BYTE* p = nullptr;
                    DWORD len = 0;

                    buffer->Lock(&p, nullptr, &len);

                    // уменьшение до limit по ширине (ближайший пиксель)
                    int step = std::max(1, (int)(fw + limit - 1) / limit);
                    w = (int)fw / step;
                    h = (int)fh / step;
                    px.resize((size_t)w * h);

                    if (len >= fw * fh * 4)
                    {
                        const uint32_t* src = (const uint32_t*)p;

                        for (int y = 0; y < h; y++)
                        {
                            for (int x = 0; x < w; x++)
                            {
                                px[(size_t)y * w + x] = src[(size_t)y * step * fw + (size_t)x * step] & 0xFFFFFF;
                            }
                        }

                        got = true;
                    }

                    buffer->Unlock();
                }

                Release(buffer);
                Release(sample);

                if (got)
                {
                    timeMs = ts / 10000;
                    return true;
                }
            }

            return false;
        }

    private:
        ComInit com;
        MfInit mf;
        std::vector<uint8_t> copy;
        int limit;
        IStream* memory = nullptr;
        IMFByteStream* bytes = nullptr;
        IMFSourceReader* reader = nullptr;
        UINT32 fw = 0, fh = 0;
        int64_t duration = 0;
    };
#endif

    // видео через хост (Android): кадр по времени, 12 кадров в секунду
    class HookVideo : public PcMedia::Video
    {
    public:
        HookVideo(const std::string& file, int maxWidth) : path(file), limit(maxWidth)
        {
            int w, h;
            std::vector<uint32_t> px;

            ok = gFrame(path, 0, 16, w, h, px, duration);
        }

        bool ok = false;

        int64_t DurationMs() override { return duration; }

        bool Next(int64_t& timeMs, int& w, int& h, std::vector<uint32_t>& px) override
        {
            if (at > duration)
            {
                return false;
            }

            int64_t d = 0;

            timeMs = at;
            at += 83;
            return gFrame(path, timeMs, limit, w, h, px, d);
        }

    private:
        std::string path;
        int limit;
        int64_t duration = 0;
        int64_t at = 0;
    };
}


void PcMedia::SetHooks(ImageHook image, AudioHook audio, FrameHook frame, const std::string& tempFolder)
{
    gImage = image;
    gAudio = audio;
    gFrame = frame;
    gTemp = tempFolder;
}


bool PcMedia::DecodeImage(const std::vector<uint8_t>& data, int& w, int& h, std::vector<uint32_t>& px)
{
    if (Bmp(data, w, h, px))
    {
        return true;
    }

#ifdef _WIN32
    return WicImage(data, w, h, px);
#else
    if (!gImage)
    {
        return false;
    }

    std::string path = TempFile(data, ".img", "dimobox_image");
    return !path.empty() && gImage(path, w, h, px);
#endif
}


bool PcMedia::DecodeAudio(const std::vector<uint8_t>& data, const std::string& ext, std::vector<int16_t>& mono, int& rate)
{
    if (Wav(data, mono, rate))
    {
        return true;
    }

#ifdef _WIN32
    (void)ext;
    return MfAudio(data, mono, rate);
#else
    if (!gAudio)
    {
        return false;
    }

    std::string path = TempFile(data, ext, "dimobox_audio");
    return !path.empty() && gAudio(path, mono, rate);
#endif
}


std::unique_ptr<PcMedia::Video> PcMedia::OpenVideo(const std::vector<uint8_t>& data, const std::string& ext, int maxWidth)
{
#ifdef _WIN32
    (void)ext;
    auto v = std::make_unique<MfVideo>(data, std::max(64, maxWidth));

    if (v->Ok())
    {
        return v;
    }

    return nullptr;
#else
    if (!gFrame)
    {
        return nullptr;
    }

    std::string path = TempFile(data, ext, "dimobox_video");
    auto v = std::make_unique<HookVideo>(path, std::max(64, maxWidth));

    if (v->ok)
    {
        return v;
    }

    return nullptr;
#endif
}
