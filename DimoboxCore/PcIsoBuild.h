#pragma once

#include <string>


// Образ CD (ISO 9660 + Joliet: длинные и русские имена) из папки компьютера. Им папка «вставляется» в привод
// машины на ходу: так в гостевую систему передаются файлы и драйверы (мастер нового оборудования ищет на CD).
// Пути в UTF-8; message — что получилось или почему нет.
bool BuildFolderIso(const std::string& folder, const std::string& isoPath, std::string& message);
