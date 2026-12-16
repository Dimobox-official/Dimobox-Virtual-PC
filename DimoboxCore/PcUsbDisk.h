#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "PcDiskFormats.h"


// USB-флешка телефона как диск машины: свой драйвер USB Mass Storage (Bulk-Only Transport + команды SCSI:
// INQUIRY, TEST UNIT READY, REQUEST SENSE, READ CAPACITY(10/16), READ(10/16), WRITE(10/16)).
// Флешка открывается на Android через UsbManager (без root), ядро получает дескриптор usbfs и ходит в неё
// ioctl USBDEVFS_BULK. Для машины это обычный «виртуальный» образ (PcDisk::OpenVirtual).


// передача по bulk-конечным точкам; результат — передано байт, Stall (конечная точка остановлена) или Error
class UsbBulkTransport
{

public:

    static const int Stall = -1;
    static const int Error = -2;

    virtual ~UsbBulkTransport() = default;

    virtual int BulkOut(const uint8_t* data, uint32_t bytes) = 0;

    virtual int BulkIn(uint8_t* data, uint32_t bytes) = 0;

    // снять STALL с конечной точки (in — входная)
    virtual void ClearHalt(bool in) = 0;

    // Bulk-Only Mass Storage Reset (класс-запрос FFh) и снятие STALL с обеих точек
    virtual void ResetRecovery() = 0;

    // число логических устройств (GET MAX LUN + 1); 1 — если запрос не поддержан
    virtual int Luns() { return 1; }
};


// поверх готового транспорта; writable = false — запись отвергается (PcDisk тогда пишет в память)
std::unique_ptr<PcImageFormat> OpenUsbBotDisk(std::unique_ptr<UsbBulkTransport> transport, bool writable, std::string& error,
    std::string* product = nullptr);

// флешка по дескриптору usbfs (Android: UsbDeviceConnection.getFileDescriptor; дескриптор копируется).
// На Windows — nullptr (нужен WinUSB)
std::unique_ptr<PcImageFormat> OpenUsbStorageFd(int fd, bool writable, std::string& error, std::string* product = nullptr);

// для тестов: флешка в памяти (отвечает по протоколу BOT/SCSI как настоящая), blockSize — 512 или 4096
std::unique_ptr<UsbBulkTransport> CreateUsbBotTestTransport(std::shared_ptr<std::vector<uint8_t>> media, uint32_t blockSize);
