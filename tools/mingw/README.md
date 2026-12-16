# Сборка Dimobox для Windows x64

Проверено с PowerShell 7, w64devkit 2.12.1 (GCC 16.2.0), CMake 3.22.1, Ninja и SDL2-devel 2.32.10 для MinGW. Нужен стандартный компилятор x64 из w64devkit с его штатной библиотекой C++. Не задавайте `-mcrtdll=ucrt` для комплекта, собранного под MSVCRT.

Запустите из каталога, где находятся `DimoboxCore.slnx` и `tools`. В примере все инструменты распакованы в `C:\Dev`. Укажите свои пути. Если CMake и Ninja уже в PATH, параметр `-CMakeBin` можно опустить.

```powershell
.\tools\build-windows.ps1 -Toolchain C:\Dev\w64devkit -SDL2 C:\Dev\SDL2-2.32.10\x86_64-w64-mingw32 -CMakeBin C:\Dev\cmake\bin -Test
```

Файлы `DimoboxCore.exe`, `DimoboxManager.exe` и `SDL2.dll` будут рядом в `$env:TEMP\Dimobox-WinBuild\build`. Для другого каталога укажите `-Work`. При смене компилятора выберите новый каталог. Сборка включает интерфейс SDL2 и поддержку Windows Hypervisor Platform. Необязательный VirGL в эту конфигурацию не входит.

Ключ `-Test` запускает отдельные проверки устройств, параметров машины, сети и процессора. Тесты работают во временной папке со своими дисками. Время синтетического теста CPU не показывает, сколько загружается Windows.

Для обычного запуска откройте `DimoboxManager.exe`. Для автоматической проверки загрузки используйте одноразовую копию ВМ и пустой каталог вывода.

```powershell
$bin = "$env:TEMP\Dimobox-WinBuild\build"
& "$bin\DimoboxCore.exe" --vm "C:\Test\VmCopy" --pc-headless "C:\Test\Output"
```

Ход загрузки виден в `state.txt` и `screen.png`. Для завершения создайте файл `stop` в каталоге вывода. Поскольку при таком завершении Windows не проходит штатное выключение, не используйте рабочий диск для этого прогона.
