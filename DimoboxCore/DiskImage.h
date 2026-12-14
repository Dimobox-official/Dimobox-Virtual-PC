#pragma once

#include <cstdint>
#include <string>


// Создание образов дисков. Общий модуль эмулятора и менеджера ВМ (без SDL и Windows UI).
//   .img / .hdd / .raw — «сырой» образ: файл нужного размера, сектора подряд
//   .vhd               — динамический VHD (Microsoft Virtual PC / Hyper-V / VirtualBox):
//                        растёт по мере записи, блоки по 2 МБ
// Пути в UTF-8.

bool CreateRawDisk(const std::string& path, uint32_t sizeMb);

bool CreateVhdDisk(const std::string& path, uint32_t sizeMb);

// .ddi — собственный формат Dimobox: блоки по 1 МБ, таблица 64-битных смещений,
// пустые блоки не занимают места, чтение и запись целыми кусками (быстрее VHD)
bool CreateDdiDisk(const std::string& path, uint32_t sizeMb);

// пустые разреженные образы других ВМ: VirtualBox (.vdi, блоки 1 МБ), VMware (.vmdk monolithicSparse, зёрна 64 КБ),
// QEMU (.qcow2 v3, кластеры 64 КБ)
bool CreateVdiDisk(const std::string& path, uint32_t sizeMb);

bool CreateVmdkDisk(const std::string& path, uint32_t sizeMb);

bool CreateQcow2Disk(const std::string& path, uint32_t sizeMb);

// по расширению: .vhd, .ddi, .vdi, .vmdk, .qcow2; иначе сырой образ
bool CreateDiskImage(const std::string& path, uint32_t sizeMb);

// заголовок DDI
const uint32_t DdiHeaderSize = 4096;
const uint32_t DdiBlockSize = 1024 * 1024;

// true, если у имени файла расширение ext (без учёта регистра, ext вида ".vhd")
bool HasExtension(const std::string& path, const char* ext);
