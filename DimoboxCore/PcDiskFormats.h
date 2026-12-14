#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>


// Образы дисков других виртуальных машин: QEMU (QCOW2, QED), VMware (VMDK: разреженный и «плоский» с описателем),
// VirtualBox (VDI), Parallels (HDD). Виртуальный диск -> места в файле; невыделенные блоки читаются нулями,
// запись выделяет новые блоки в конце файла (как это делают сами программы).
class PcImageFormat
{

public:

    virtual ~PcImageFormat() = default;

    virtual const char* Name() const = 0;

    // размер виртуального диска в байтах
    virtual uint64_t Size() const = 0;

    // смещение и длина кратны 512
    virtual bool Read(uint64_t offset, uint8_t* buffer, uint32_t bytes) = 0;

    virtual bool Write(uint64_t offset, const uint8_t* buffer, uint32_t bytes) = 0;

    virtual void Flush() {}

    // запись невозможна (сжатые или зашифрованные части, снимки) — диск только для чтения
    bool readOnly = false;
};


// Определить формат по содержимому файла (и расширению — для текстового описателя VMDK).
// nullptr и пустой error — файл не из этих форматов (сырой образ, VHD, DDI);
// nullptr и непустой error — формат узнан, но такой вариант не поддерживается.
// Файл после успешного открытия принадлежит обработчику (закрывает его сам).
std::unique_ptr<PcImageFormat> OpenImageFormat(FILE* file, const std::string& path, bool readOnly, std::string& error);
