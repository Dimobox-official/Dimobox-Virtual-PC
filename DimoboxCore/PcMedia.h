#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>


// Картинки, звук и видео для программ оболочки Dimobox Core (фото, плеер, видеоплеер, обои).
// BMP и WAV разбираются сами; JPG/PNG/GIF, MP3/AAC/OGG/FLAC, MP4/AVI/MKV — декодерами системы хоста:
// Windows — WIC и Media Foundation, Android — BitmapFactory, MediaCodec, MediaMetadataRetriever (через JNI).
namespace PcMedia
{
    // пиксели 0x00RRGGBB
    bool DecodeImage(const std::vector<uint8_t>& data, int& width, int& height, std::vector<uint32_t>& pixels);

    // звук 16 бит моно; rate — частота
    bool DecodeAudio(const std::vector<uint8_t>& data, const std::string& extension, std::vector<int16_t>& mono, int& rate);

    // видео: кадры по порядку
    class Video
    {
    public:
        virtual ~Video() = default;

        // следующий кадр не меньше maxWidth по ширине (уменьшается); false — конец
        virtual bool Next(int64_t& timeMs, int& width, int& height, std::vector<uint32_t>& pixels) = 0;

        virtual int64_t DurationMs() = 0;
    };

    std::unique_ptr<Video> OpenVideo(const std::vector<uint8_t>& data, const std::string& extension, int maxWidth);

    // ---- хост без Windows (Android) задаёт свои декодеры ----
    // файл с данными уже записан по path
    using ImageHook = bool (*)(const std::string& path, int& width, int& height, std::vector<uint32_t>& pixels);
    using AudioHook = bool (*)(const std::string& path, std::vector<int16_t>& mono, int& rate);
    using FrameHook = bool (*)(const std::string& path, int64_t timeMs, int maxWidth, int& width, int& height, std::vector<uint32_t>& pixels,
        int64_t& durationMs);

    void SetHooks(ImageHook image, AudioHook audio, FrameHook frame, const std::string& tempFolder);
}
