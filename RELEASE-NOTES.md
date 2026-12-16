# Dimobox 2.9.3 GPU Test

Предварительная версия для Android и Windows x64. Перед обновлением полностью выключите гостевую систему и сохраните копию виртуальной машины.

## Загрузки

- [Android APK](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.3-gpu-test/Dimobox-GPU-Android.apk) — ARM64, ARM32, x86 и x86-64. Пакет `com.dimobox`, код версии 293. Использована тестовая подпись Android Debug. Если подпись установленной версии отличается, сохраните данные перед удалением приложения.
- [Windows x64 ZIP](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.3-gpu-test/Dimobox-GPU-Windows-x64.zip) — распакуйте в отдельную папку и запустите `DimoboxManager.exe`.
- [Исходники 2.9.3](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.3-gpu-test/Dimobox-GPU-sources.zip) · [SHA-256](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.3-gpu-test/SHA256SUMS.txt) · [Сторонние компоненты](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.3-gpu-test/THIRD-PARTY-NOTICES.txt)

## Изменения

- Исправили обработку шейдеров Direct3D 9, тени в тестовой сцене, передачу текстур DXT и цвета на 16-битных поверхностях.
- Ускорили программную отрисовку и передачу кадров через OpenGL ES. При частичных изменениях экрана Android обновляет нужные полосы текстуры.
- Добавили в Android отдельный счётчик команд показа 3D рядом с FPS, MIPS и разрешением.
- Включили изменения Plus Test для холодного запуска, сети NAT, виртуального модема для Windows 9x и USB. Обе сборки содержат диск гостевых дополнений. На диске есть сторонние драйверы, а часть драйверов Dimobox имеет тестовую подпись.

## Проверки и ограничения

На Adreno 840 пройдены 13 проверок OpenGL ES, 13 проверок программного режима и три теста копирования. На Windows x64 прошла 261 проверка эмулятора ПК. Сборки подготовлены и проверены локально.

В двух запусках Half-Life 2 2003 Mappack на карте `alyx` в окне 800×600 под Windows 7 x64 ядро обработало в среднем 28,48 и 62,00 команды показа в секунду. Тест проводился без звука, сети и вывода на экран Android. Стабильные 60 FPS и прирост скорости в игре пока не подтверждены.

[Методика и результаты](https://github.com/Dimobox-official/Dimobox-Virtual-PC/blob/v2.9.3-gpu-test/GPU-TEST.md) · [Исходники тега](https://github.com/Dimobox-official/Dimobox-Virtual-PC/tree/v2.9.3-gpu-test) · [Список пакетов драйверов из Microsoft Update Catalog](https://github.com/Dimobox-official/Dimobox-Virtual-PC/blob/v2.9.3-gpu-test/guest/additions/PACKAGES.CSV)
