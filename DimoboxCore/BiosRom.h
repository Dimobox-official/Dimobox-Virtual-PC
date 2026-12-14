#pragma once

#include <string>
#include <vector>


class Bus;


// Образ BIOS ROM (64 КБ, MemoryMap::BiosStart..BiosEnd).
// Код генерируется из байтов IA-32, которые исполняет тот же декодер, что и
// программы DEXE версии 2. Образ начинается с POST, остальное — нули.
// ramBytes — размер RAM машины: POST проверяет её последнее слово (ExtRamStart + ramBytes - 4)
std::vector<unsigned char> BuildBiosImage(unsigned int ramBytes);


// Результат POST: завершился ли код BIOS штатно и прошла ли проверка RAM
struct PostResult
{
    bool finished = false;

    bool memoryOk = false;
};


// POST: выводит баннер через INT 10h, проверяет запись и чтение в начале и
// в конце расширенной RAM (512 МБ) и останавливается. Вызывается до загрузки ОС.
PostResult RunBiosPost(Bus& bus);
