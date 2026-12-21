# Dimobox 2.9.7 Speed Test

Предварительная сборка для Android и Windows x64. Перед обновлением полностью выключите гостевую ОС и сделайте резервную копию ВМ.

## Скачать

- [Android APK](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.7-speed-test/Dimobox-Speed-Android.apk) — Android 5.0+, ARM32, ARM64, x86 и x86-64. Тестовая подпись совпадает с 2.9.3 GPU Test.
- [Windows x64 ZIP](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.7-speed-test/Dimobox-Speed-Windows-x64.zip) — распакуйте в отдельную папку и запустите `DimoboxManager.exe`.
- [Исходники 2.9.7](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.7-speed-test/Dimobox-Speed-sources.zip) · [SHA-256](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.7-speed-test/SHA256SUMS.txt) · [Лицензии](https://github.com/Dimobox-official/Dimobox-Virtual-PC/releases/download/v2.9.7-speed-test/THIRD-PARTY-NOTICES.txt)

Обе сборки включают ISO гостевых дополнений.

## Что изменилось с 2.9.3

- Ускорили поиск и сброс блоков JIT, чтение инструкций x64 и копирование данных. Экспериментальный режим HLE ускоряет отдельные операции при холодном запуске без снимка ВМ.
- В Android добавили **Процессор → Профиль быстрого старта с нуля**. Профиль выбирает одно гостевое ядро, лимит 100%, JIT при поддержке, быстрый режим и HLE. Сохраните изменения. Для сравнения с обычным запуском отключите **Ускорение загрузки (HLE)**.
- Уменьшили объём данных, передаваемых в текстуру при движении курсора и прокрутке узких окон. Обновили обработку внешней мыши.
- В Android добавили **Диски и носители → Настроить старый ПК** для DOS и Windows 95/98. Доступны ISA с IDE и вариант с экспериментальным SCSI AHA-1542A на семь устройств. Для установленной ОС проверяйте смену оборудования на копии ВМ. Профиль отключает PCI и USB. Для SB16 и SCSI требуются гостевые драйверы.
- Сократили выделение памяти в микшере SB16. Системный проводник Android теперь позволяет копировать папку выключенной ВМ целиком. Внешние образы за пределами этой папки нужно сохранить отдельно.

## Проверки и ограничения

На ПК при загрузке Windows 10 с нуля время выполнения первых 1,25 млрд гостевых инструкций сократилось в среднем с 33,40 до 31,36 с относительно 2.9.6. Это ранний этап загрузки. Время до рабочего стола и FPS на Android в этой сборке не измерялись.

Прошли 268 проверок ядра ПК, 57 тестов HLE и 16 модульных тестов Android. Запуск на физических устройствах Android пока не проверен.

[Настройки, методика и результаты](https://github.com/Dimobox-official/Dimobox-Virtual-PC/blob/v2.9.7-speed-test/SPEED-TEST.md)
