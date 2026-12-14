#pragma once

#include <string>


// Общая папка (как в VirtualBox, но без драйверов в гостевой системе): папка компьютера при включении машины
// превращается во второй жёсткий диск с FAT32 (D: в DOS, Windows 9x, XP...), при выключении новые и изменённые
// на нём файлы копируются обратно в папку. Удаления назад не переносятся (чтобы ошибка гостя не стёрла файлы).

// собрать образ imagePath из папки hostDir (пути в UTF-8); message — что получилось или почему нет
bool BuildSharedDisk(const std::string& hostDir, const std::string& imagePath, std::string& message);

// перенести новые и изменённые файлы с образа в папку; message — сколько файлов
bool SyncSharedDisk(const std::string& imagePath, const std::string& hostDir, std::string& message);

// то же с уже открытым диском (машина работает: синхронизация на ходу)
class PcDisk;
bool SyncSharedDisk(PcDisk& disk, const std::string& hostDir, std::string& message);
