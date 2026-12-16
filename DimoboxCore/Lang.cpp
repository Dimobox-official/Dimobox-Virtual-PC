// строки таблицы — в UTF-8 независимо от кодировки системы
#pragma execution_character_set("utf-8")

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "Lang.h"

#include <map>
#include <mutex>
#include <string>
#include <unordered_map>


namespace
{
    const char* Codes[Lang::Count] = { "en", "ru", "uk", "de", "fr", "es", "pt", "pl", "tr", "zh" };

    const wchar_t* Names[Lang::Count] =
    {
        L"English", L"Русский", L"Українська", L"Deutsch", L"Français", L"Español", L"Português", L"Polski", L"Türkçe", L"中文"
    };

    // en, ru, uk, de, fr, es, pt, pl, tr, zh (nullptr — английский)
    struct Entry
    {
        const char* text[Lang::Count];
    };

    const Entry Table[] =
    {
        // ---- менеджер: меню ----
        { "File", "Файл", "Файл", "Datei", "Fichier", "Archivo", "Arquivo", "Plik", "Dosya", "文件" },
        { "Machine", "Машина", "Машина", "Maschine", "Machine", "Máquina", "Máquina", "Maszyna", "Makine", "虚拟机" },
        { "Tools", "Сервис", "Сервіс", "Extras", "Outils", "Herramientas", "Ferramentas", "Narzędzia", "Araçlar", "工具" },
        { "Help", "Справка", "Довідка", "Hilfe", "Aide", "Ayuda", "Ajuda", "Pomoc", "Yardım", "帮助" },
        { "Language", "Язык", "Мова", "Sprache", "Langue", "Idioma", "Idioma", "Język", "Dil", "语言" },
        { "New virtual machine...", "Новая виртуальная машина...", "Нова віртуальна машина...", "Neue virtuelle Maschine...", "Nouvelle machine virtuelle...", "Nueva máquina virtual...", "Nova máquina virtual...", "Nowa maszyna wirtualna...", "Yeni sanal makine...", "新建虚拟机..." },
        { "Clone", "Клонировать", "Клонувати", "Klonen", "Cloner", "Clonar", "Clonar", "Klonuj", "Klonla", "克隆" },
        { "Delete", "Удалить", "Видалити", "Löschen", "Supprimer", "Eliminar", "Excluir", "Usuń", "Sil", "删除" },
        { "Refresh", "Обновить", "Оновити", "Aktualisieren", "Actualiser", "Actualizar", "Atualizar", "Odśwież", "Yenile", "刷新" },
        { "Exit", "Выход", "Вихід", "Beenden", "Quitter", "Salir", "Sair", "Zakończ", "Çıkış", "退出" },
        { "Start", "Запустить", "Запустити", "Starten", "Démarrer", "Iniciar", "Iniciar", "Uruchom", "Başlat", "启动" },
        { "Pause / resume", "Пауза / продолжить", "Пауза / продовжити", "Pause / Fortsetzen", "Pause / reprendre", "Pausa / reanudar", "Pausar / retomar", "Wstrzymaj / wznów", "Duraklat / sürdür", "暂停 / 继续" },
        { "Reset", "Сброс", "Скидання", "Zurücksetzen", "Réinitialiser", "Reiniciar", "Reiniciar", "Reset", "Sıfırla", "重置" },
        { "ACPI shutdown (power button)", "Завершение работы ACPI (кнопка питания)", "Завершення роботи ACPI (кнопка живлення)", "ACPI-Herunterfahren (Netzschalter)", "Arrêt ACPI (bouton d'alimentation)", "Apagado ACPI (botón de encendido)", "Desligar ACPI (botão de energia)", "Zamknięcie ACPI (przycisk zasilania)", "ACPI kapatma (güç düğmesi)", "ACPI 关机（电源按钮）" },
        { "Power off", "Выключить", "Вимкнути", "Ausschalten", "Éteindre", "Apagar", "Desligar", "Wyłącz", "Kapat", "关闭电源" },
        { "Settings (disks, CD, memory)...", "Настройки (диски, CD, память)...", "Налаштування (диски, CD, пам'ять)...", "Einstellungen (Laufwerke, CD, Speicher)...", "Paramètres (disques, CD, mémoire)...", "Configuración (discos, CD, memoria)...", "Configurações (discos, CD, memória)...", "Ustawienia (dyski, CD, pamięć)...", "Ayarlar (diskler, CD, bellek)...", "设置（磁盘、光盘、内存）..." },
        { "Open VM folder", "Открыть папку ВМ", "Відкрити теку ВМ", "VM-Ordner öffnen", "Ouvrir le dossier de la VM", "Abrir carpeta de la VM", "Abrir pasta da VM", "Otwórz folder maszyny", "VM klasörünü aç", "打开虚拟机文件夹" },
        { "Create disk image (DDI / VHD / IMG, MBR / GPT)...", "Создать образ диска (DDI / VHD / IMG, MBR / GPT)...", "Створити образ диска (DDI / VHD / IMG, MBR / GPT)...", "Disk-Image erstellen (DDI / VHD / IMG, MBR / GPT)...", "Créer une image disque (DDI / VHD / IMG, MBR / GPT)...", "Crear imagen de disco (DDI / VHD / IMG, MBR / GPT)...", "Criar imagem de disco (DDI / VHD / IMG, MBR / GPT)...", "Utwórz obraz dysku (DDI / VHD / IMG, MBR / GPT)...", "Disk görüntüsü oluştur (DDI / VHD / IMG, MBR / GPT)...", "创建磁盘映像（DDI / VHD / IMG，MBR / GPT）..." },
        { "Run emulator self-tests", "Самопроверка эмулятора", "Самоперевірка емулятора", "Selbsttests des Emulators", "Autotests de l'émulateur", "Autopruebas del emulador", "Autotestes do emulador", "Autotesty emulatora", "Emülatör öz testleri", "运行模拟器自检" },
        { "User guide (installing an OS, Dimobox Core)", "Руководство (установка ОС, Dimobox Core)", "Посібник (встановлення ОС, Dimobox Core)", "Handbuch (Betriebssystem installieren, Dimobox Core)", "Guide (installer un OS, Dimobox Core)", "Guía (instalar un SO, Dimobox Core)", "Guia (instalar um SO, Dimobox Core)", "Podręcznik (instalacja systemu, Dimobox Core)", "Kılavuz (işletim sistemi kurulumu, Dimobox Core)", "用户指南（安装操作系统、Dimobox Core）" },
        { "Keyboard shortcuts", "Сочетания клавиш", "Сполучення клавіш", "Tastenkürzel", "Raccourcis clavier", "Atajos de teclado", "Atalhos de teclado", "Skróty klawiszowe", "Klavye kısayolları", "键盘快捷键" },
        { "About", "О программе", "Про програму", "Über", "À propos", "Acerca de", "Sobre", "O programie", "Hakkında", "关于" },

        // ---- менеджер: панель кнопок, вкладки, состояние ----
        { "New", "Создать", "Створити", "Neu", "Nouvelle", "Nueva", "Nova", "Nowa", "Yeni", "新建" },
        { "Settings", "Настройки", "Налаштування", "Einstellungen", "Paramètres", "Configuración", "Configurações", "Ustawienia", "Ayarlar", "设置" },
        { "Pause", "Пауза", "Пауза", "Pause", "Pause", "Pausa", "Pausar", "Pauza", "Duraklat", "暂停" },
        { "No", "Нет", "Ні", "Nein", "Non", "No", "Não", "Nie", "Hayır", "否" },
        { "Low battery", "Мало заряда", "Мало заряду", "Akku schwach", "Batterie faible", "Batería baja", "Bateria fraca", "Słaba bateria", "Düşük pil", "电量低" },
        { "Limit the emulator speed to save battery?", "Ограничить скорость эмулятора, чтобы сберечь батарею?", "Обмежити швидкість емулятора, щоб зберегти батарею?", "Emulator verlangsamen, um Akku zu sparen?", "Limiter la vitesse pour économiser la batterie ?", "¿Limitar la velocidad para ahorrar batería?", "Limitar a velocidade para poupar bateria?", "Ograniczyć szybkość, aby oszczędzać baterię?", "Pil için hız sınırlansın mı?", "限制速度以节省电量？" },
        { "Limit speed (50%)", "Ограничить (50 %)", "Обмежити (50 %)", "Begrenzen (50 %)", "Limiter (50 %)", "Limitar (50 %)", "Limitar (50 %)", "Ogranicz (50 %)", "Sınırla (%50)", "限制 (50%)" },
        { "New disk", "Новый диск", "Новий диск", "Neue Disk", "Nouveau disque", "Disco nuevo", "Novo disco", "Nowy dysk", "Yeni disk", "新建磁盘" },
        { "General", "Общие", "Загальні", "Allgemein", "Général", "General", "Geral", "Ogólne", "Genel", "常规" },
        { "System", "Система", "Система", "System", "Système", "Sistema", "Sistema", "System", "Sistem", "系统" },
        { "Display", "Дисплей", "Дисплей", "Anzeige", "Affichage", "Pantalla", "Tela", "Ekran", "Ekran", "显示" },
        { "Storage", "Носители", "Носії", "Speicher", "Stockage", "Almacenamiento", "Armazenamento", "Pamięć masowa", "Depolama", "存储" },
        { "Network", "Сеть", "Мережа", "Netzwerk", "Réseau", "Red", "Rede", "Sieć", "Ağ", "网络" },
        { "Sound", "Звук", "Звук", "Audio", "Son", "Sonido", "Som", "Dźwięk", "Ses", "声音" },
        { "Running", "Работает", "Працює", "Läuft", "En cours", "En ejecución", "Em execução", "Uruchomiona", "Çalışıyor", "运行中" },
        { "Click to capture mouse", "Щёлкните, чтобы захватить мышь", "Клацніть, щоб захопити мишу", "Klicken, um die Maus zu fangen", "Cliquez pour capturer la souris", "Haga clic para capturar el ratón", "Clique para capturar o mouse", "Kliknij, aby przechwycić mysz", "Fareyi yakalamak için tıklayın", "单击以捕获鼠标" },
        { "Ctrl+Alt: release mouse", "Ctrl+Alt — отпустить мышь", "Ctrl+Alt — відпустити мишу", "Strg+Alt: Maus freigeben", "Ctrl+Alt : libérer la souris", "Ctrl+Alt: liberar el ratón", "Ctrl+Alt: soltar o mouse", "Ctrl+Alt: zwolnij mysz", "Ctrl+Alt: fareyi bırak", "Ctrl+Alt：释放鼠标" },
        { "Save the machine state for a fast start next time?", "Сохранить состояние машины? В следующий раз она продолжит с того же места за секунды (быстрый старт).", "Зберегти стан машини? Наступного разу вона продовжить з того ж місця за секунди (швидкий старт).", "Maschinenzustand für einen Schnellstart speichern?", "Enregistrer l'état de la machine pour un démarrage rapide ?", "¿Guardar el estado de la máquina para un inicio rápido?", "Salvar o estado da máquina para um início rápido?", "Zapisać stan maszyny dla szybkiego startu?", "Hızlı başlatma için makine durumu kaydedilsin mi?", "保存虚拟机状态以便下次快速启动？" },
        { "Paused", "Пауза", "Пауза", "Angehalten", "En pause", "En pausa", "Pausada", "Wstrzymana", "Duraklatıldı", "已暂停" },
        { "Powered off", "Выключена", "Вимкнена", "Ausgeschaltet", "Éteinte", "Apagada", "Desligada", "Wyłączona", "Kapalı", "已关机" },
        { "Welcome to DimoboxManager", "Добро пожаловать в DimoboxManager", "Ласкаво просимо до DimoboxManager", "Willkommen bei DimoboxManager", "Bienvenue dans DimoboxManager", "Bienvenido a DimoboxManager", "Bem-vindo ao DimoboxManager", "Witamy w DimoboxManager", "DimoboxManager'a hoş geldiniz", "欢迎使用 DimoboxManager" },
        { "Select a virtual machine", "Выберите виртуальную машину", "Виберіть віртуальну машину", "Wählen Sie eine virtuelle Maschine", "Sélectionnez une machine virtuelle", "Seleccione una máquina virtual", "Selecione uma máquina virtual", "Wybierz maszynę wirtualną", "Bir sanal makine seçin", "请选择虚拟机" },
        { "OK", "ОК", "ОК", "OK", "OK", "Aceptar", "OK", "OK", "Tamam", "确定" },
        { "Cancel", "Отмена", "Скасувати", "Abbrechen", "Annuler", "Cancelar", "Cancelar", "Anuluj", "İptal", "取消" },
        { "Name", "Имя", "Ім'я", "Name", "Nom", "Nombre", "Nome", "Nazwa", "Ad", "名称" },
        { "Name:", "Имя:", "Ім'я:", "Name:", "Nom :", "Nombre:", "Nome:", "Nazwa:", "Ad:", "名称：" },
        { "Type", "Тип", "Тип", "Typ", "Type", "Tipo", "Tipo", "Typ", "Tür", "类型" },
        { "Type:", "Тип:", "Тип:", "Typ:", "Type :", "Tipo:", "Tipo:", "Typ:", "Tür:", "类型：" },
        { "Folder", "Папка", "Тека", "Ordner", "Dossier", "Carpeta", "Pasta", "Folder", "Klasör", "文件夹" },

        // ---- менеджер: подписи (русский и украинский) ----
        { "Base memory:", "Оперативная память:", "Оперативна пам'ять:" },
        { "Video memory:", "Видеопамять:", "Відеопам'ять:" },
        { "Video memory", "Видеопамять", "Відеопам'ять" },
        { "Boot order:", "Порядок загрузки:", "Порядок завантаження:" },
        { "Controller:", "Контроллер:", "Контролер:" },
        { "Controller", "Контроллер", "Контролер" },
        { "Firmware:", "Прошивка:", "Прошивка:" },
        { "Processor", "Процессор", "Процесор" },
        { "Memory", "Память", "Пам'ять" },
        { "Size", "Размер", "Розмір" },
        { "Size:", "Размер:", "Розмір:" },
        { "Format", "Формат", "Формат" },
        { "Partitions", "Разделы", "Розділи" },
        { "Partitions:", "Разделы:", "Розділи:" },
        { "File system", "Файловая система", "Файлова система" },
        { "File system:", "Файловая система:", "Файлова система:" },
        { "Delay:", "Задержка:", "Затримка:" },
        { "Floppy A:", "Дискета A:", "Дискета A:" },
        { "Floppy A: (.img, .ima, .vfd):", "Дискета A: (.img, .ima, .vfd):", "Дискета A: (.img, .ima, .vfd):" },
        { "IDE primary master - hard disk (.ddi, .vhd, .img):", "IDE первичный ведущий — жёсткий диск (.ddi, .vhd, .img):", "IDE первинний ведучий — жорсткий диск (.ddi, .vhd, .img):" },
        { "IDE secondary master - CD/DVD (.iso):", "IDE вторичный ведущий — CD/DVD (.iso):", "IDE вторинний ведучий — CD/DVD (.iso):" },
        { "Shared folder of this computer (disk D: in the VM; changes are copied back while it runs):",
            "Общая папка этого компьютера (диск D: в машине; изменения копируются обратно во время работы):",
            "Спільна тека цього комп'ютера (диск D: у машині; зміни копіюються назад під час роботи):" },
        { "Report SSE/SSE2 in CPUID (needed by Windows 8/10 and by Windows 7 installers built on them)",
            "Сообщать SSE/SSE2 в CPUID (нужно Windows 8/10 и установщикам Windows 7 на их основе)",
            "Повідомляти SSE/SSE2 у CPUID (потрібно Windows 8/10 та інсталяторам Windows 7 на їх основі)" },
        { "Shared folder", "Общая папка", "Спільна тека" },
        { "JIT: fast processor (turn off if the VM crashes; 3-4 times slower)", "JIT: быстрый процессор (выключите, если ВМ вылетает; в 3-4 раза медленнее)",
            "JIT: швидкий процесор (вимкніть, якщо ВМ вилітає; у 3-4 рази повільніше)" },
        { "Hardware virtualization VT-x / AMD-V (as fast as VMware)", "Аппаратная виртуализация VT-x / AMD-V (скорость как у VMware)",
            "Апаратна віртуалізація VT-x / AMD-V (швидкість як у VMware)" },
        { "Windows: ready", "Windows: готово", "Windows: готово" },
        { "Turn on in Windows...", "Включить в Windows...", "Увімкнути у Windows..." },
        { "Hardware virtualization", "Аппаратная виртуализация", "Апаратна віртуалізація" },
        { "Dimobox will turn on the Windows component \"Windows Hypervisor Platform\" so that virtual machines run on the real processor (as fast as VMware).\n\n- Windows will ask for administrator rights.\n- The computer must be restarted afterwards.\n- Windows itself will then run on the Hyper-V hypervisor: very old VMware (before 15.5) and VirtualBox (before 6.0) stop working, some games with anti-cheat may refuse to start.\n- It can be turned off the same way: \"Turn Windows features on or off\".\n\nContinue?",
            "Dimobox включит компонент Windows «Платформа низкоуровневой оболочки Windows», чтобы виртуальные машины работали на настоящем процессоре (скорость как у VMware).\n\n- Windows попросит права администратора.\n- После этого нужно перезагрузить компьютер.\n- Сама Windows будет работать поверх гипервизора Hyper-V: очень старые VMware (до 15.5) и VirtualBox (до 6.0) перестанут запускаться, некоторые игры с античитом могут отказаться работать.\n- Выключить можно там же: «Включение или отключение компонентов Windows».\n\nПродолжить?",
            "Dimobox увімкне компонент Windows «Платформа низькорівневої оболонки Windows», щоб віртуальні машини працювали на справжньому процесорі (швидкість як у VMware).\n\n- Windows попросить права адміністратора.\n- Після цього треба перезавантажити комп'ютер.\n- Сама Windows працюватиме поверх гіпервізора Hyper-V: дуже старі VMware (до 15.5) і VirtualBox (до 6.0) перестануть запускатися, деякі ігри з античитом можуть не запуститися.\n- Вимкнути можна там само: «Увімкнення або вимкнення компонентів Windows».\n\nПродовжити?" },
        { "Windows could not turn on the component. Turn it on by hand: Start - \"Turn Windows features on or off\" - \"Windows Hypervisor Platform\".",
            "Windows не смогла включить компонент. Включите его вручную: Пуск - «Включение или отключение компонентов Windows» - «Платформа низкоуровневой оболочки Windows».",
            "Windows не змогла увімкнути компонент. Увімкніть вручну: Пуск - «Увімкнення або вимкнення компонентів Windows» - «Платформа низькорівневої оболонки Windows»." },
        { "The component is on. It starts working after the computer restarts. Restart now?",
            "Компонент включён. Он заработает после перезагрузки компьютера. Перезагрузить сейчас?",
            "Компонент увімкнено. Він запрацює після перезавантаження комп'ютера. Перезавантажити зараз?" },
        { "This machine can run many times faster with hardware virtualization (as in VMware), but the Windows component \"Windows Hypervisor Platform\" is off.\n\nYes - turn it on now (administrator rights and a restart are needed; the machine starts now without it).\nNo - start without it this time.\nCancel - start without it and do not ask again.",
            "Эта машина может работать во много раз быстрее с аппаратной виртуализацией (как в VMware), но компонент Windows «Платформа низкоуровневой оболочки Windows» выключен.\n\nДа - включить сейчас (нужны права администратора и перезагрузка; машина сейчас запустится без него).\nНет - запустить без него в этот раз.\nОтмена - запустить без него и больше не спрашивать.",
            "Ця машина може працювати в рази швидше з апаратною віртуалізацією (як у VMware), але компонент Windows «Платформа низькорівневої оболонки Windows» вимкнено.\n\nТак - увімкнути зараз (потрібні права адміністратора і перезавантаження; машина зараз запуститься без нього).\nНі - запустити без нього цього разу.\nСкасувати - запустити без нього і більше не питати." },
        { "Sound card: Intel HD Audio (Windows Vista/7/8/10, Linux)", "Звуковая карта: Intel HD Audio (Windows Vista/7/8/10, Linux)",
            "Звукова карта: Intel HD Audio (Windows Vista/7/8/10, Linux)" },
        { "Sound card: Sound Blaster 16 + AdLib (DOS, Windows 95/98/XP)", "Звуковая карта: Sound Blaster 16 + AdLib (DOS, Windows 95/98/XP)",
            "Звукова карта: Sound Blaster 16 + AdLib (DOS, Windows 95/98/XP)" },
        { "Network: Realtek RTL8139 with NAT (internet of this computer)", "Сеть: Realtek RTL8139 с NAT (интернет этого компьютера)",
            "Мережа: Realtek RTL8139 з NAT (інтернет цього комп'ютера)" },
        { "Folder to insert as CD", "Папка, которая станет CD", "Тека, яка стане CD" },
        { "Open the shared folder on this computer", "Открыть общую папку на компьютере", "Відкрити спільну теку на комп'ютері" },
        { "Copy changes from the machine now", "Скопировать изменения из машины сейчас", "Скопіювати зміни з машини зараз" },
        { "Insert a folder of this computer as CD (right now)...", "Вставить папку компьютера как CD (сразу)...",
            "Вставити теку комп'ютера як CD (одразу)..." },
        { "Choose the shared folder (disk D:, after restart)...", "Выбрать общую папку (диск D:, после перезапуска)...",
            "Вибрати спільну теку (диск D:, після перезапуску)..." },
        { "Disconnect the shared folder (after restart)", "Отключить общую папку (после перезапуска)", "Від'єднати спільну теку (після перезапуску)" },
        { "The shared folder changes after the machine is restarted (Power off, then Start).",
            "Общая папка сменится после перезапуска машины (выключить, затем запустить).",
            "Спільна тека зміниться після перезапуску машини (вимкнути, потім запустити)." },
        { "Press the power button? The guest OS shuts down normally (ACPI).",
            "Нажать кнопку питания? Гостевая система штатно завершит работу (ACPI).",
            "Натиснути кнопку живлення? Гостьова система штатно завершить роботу (ACPI)." },
        { "Power button", "Кнопка питания", "Кнопка живлення" },
        { "Insert CD/DVD image (.iso)...", "Вставить образ CD/DVD (.iso)...", "Вставити образ CD/DVD (.iso)..." },
        { "Insert a folder of this computer as CD...", "Вставить папку компьютера как CD...", "Вставити теку комп'ютера як CD..." },
        { "Eject", "Извлечь", "Вийняти" },
        { "Insert floppy image...", "Вставить образ дискеты...", "Вставити образ дискети..." },
        { "Hard disk C:", "Жёсткий диск C:", "Жорсткий диск C:" },
        { "CD/DVD: insert an image or a folder", "CD/DVD: вставить образ или папку", "CD/DVD: вставити образ або теку" },
        { "Shared folder (disk D:), changes go to the computer every 3 s", "Общая папка (диск D:), изменения уходят на компьютер каждые 3 с",
            "Спільна тека (диск D:), зміни йдуть на комп'ютер кожні 3 с" },
        { "Shared folder: not connected", "Общая папка: не подключена", "Спільна тека: не під'єднана" },
        { "Network: connected (click to unplug the cable)", "Сеть: подключена (щелчок — отключить кабель)",
            "Мережа: під'єднана (клацання — від'єднати кабель)" },
        { "Network: cable unplugged (click to connect)", "Сеть: кабель отключён (щелчок — подключить)",
            "Мережа: кабель від'єднано (клацання — під'єднати)" },
        { "Sound on", "Звук включён", "Звук увімкнено" },
        { "Sound off", "Звук выключен", "Звук вимкнено" },
        { "Resume", "Продолжить", "Продовжити" },
        { "Reset the machine", "Перезагрузить машину", "Перезавантажити машину" },
        { "Send Ctrl+Alt+Del", "Отправить Ctrl+Alt+Del", "Надіслати Ctrl+Alt+Del" },
        { "Power button (ACPI shutdown)", "Кнопка питания (штатное выключение)", "Кнопка живлення (штатне вимкнення)" },
        { "Snapshot in progress...", "Снимок сохраняется...", "Знімок зберігається..." },
        { "Snapshots", "Снимки состояния", "Знімки стану" },
        { "Screenshot (screenshotN.bmp in the machine folder)", "Снимок экрана (screenshotN.bmp в папке машины)",
            "Знімок екрана (screenshotN.bmp у теці машини)" },
        { "Full screen (Ctrl+Alt+F)", "Во весь экран (Ctrl+Alt+F)", "На весь екран (Ctrl+Alt+F)" },
        { "CRT scanlines (Ctrl+Alt+C)", "Строки CRT (Ctrl+Alt+C)", "Рядки CRT (Ctrl+Alt+C)" },
        { "None", "Нет", "Немає" },
        { "1366 x 768 (16:9)", "1366 x 768 (16:9)", "1366 x 768 (16:9)" },
        { "IDE primary master", "IDE первичный ведущий", "IDE первинний ведучий" },
        { "IDE secondary master", "IDE вторичный ведущий", "IDE вторинний ведучий" },
        { "Create a new hard disk (replaces the field above):", "Создать новый жёсткий диск (заменит поле выше):", "Створити новий жорсткий диск (замінить поле вище):" },
        { "Guest OS template (fills System, Display, Storage and BIOS):", "Шаблон гостевой ОС (заполняет Система, Дисплей, Носители и BIOS):", "Шаблон гостьової ОС (заповнює Система, Дисплей, Носії та BIOS):" },
        { "Real-time clock of the VM (CMOS):", "Часы ВМ (CMOS):", "Годинник ВМ (CMOS):" },
        { "Adapter", "Адаптер", "Адаптер" },
        { "Attached to", "Подключение", "Підключення" },
        { "Console", "Консоль", "Консоль" },
        { "File Manager", "Диспетчер файлов", "Диспетчер файлів" },
        { "(keep my settings)", "(оставить мои настройки)", "(залишити мої налаштування)" },
        { "Audio: PC speaker (beeps, File Manager music)", "Звук: PC-динамик (сигналы, музыка Диспетчера файлов)", "Звук: PC-динамік (сигнали, музика Диспетчера файлів)" },
        { "PC (x86): IBM PC compatible machine with BIOS, for DOS, Windows and Linux.", "PC (x86): совместимый с IBM PC компьютер с BIOS, для DOS, Windows и Linux.", "PC (x86): сумісний з IBM PC комп'ютер з BIOS, для DOS, Windows і Linux." },
        { "DimoboxOS: the own processor and operating system of Dimobox.", "DimoboxOS: собственный процессор и система Dimobox.", "DimoboxOS: власний процесор і система Dimobox." },
        { "The VM is running: floppy and CD change now, other settings after restart.", "ВМ работает: дискета и CD меняются сразу, остальное — после перезапуска.", "ВМ працює: дискета і CD змінюються одразу, решта — після перезапуску." },
        { "Floppy and CD can also be changed while the VM is running.", "Дискету и CD можно менять и во время работы ВМ.", "Дискету і CD можна змінювати і під час роботи ВМ." },
        { "Second network card (own NAT):", "Вторая сетевая карта (свой NAT):", "Друга мережева карта (свій NAT):" },
        { "none", "нет", "немає" },
        { "Processor:  Dimobox x86, P6 family (CPUID 652h)", "Процессор: Dimobox x86, семейство P6 (CPUID 652h)", "Процесор: Dimobox x86, сімейство P6 (CPUID 652h)" },
        { "PAE (36-bit, RAM above 4 GB), NX, SYSENTER, FXSAVE, CMOV, x87; up to 16 GB RAM.", "PAE (память выше 4 ГБ), NX, SYSENTER, FXSAVE, CMOV, x87; до 16 ГБ памяти.", "PAE (пам'ять понад 4 ГБ), NX, SYSENTER, FXSAVE, CMOV, x87; до 16 ГБ пам'яті." },
        { "Floppy", "Дискета", "Дискета" },
        { "Hard disk", "Жёсткий диск", "Жорсткий диск" },
        { "Processor features:", "Возможности процессора:", "Можливості процесора:" },
        { "Enable PAE/NX", "Включить PAE/NX", "Увімкнути PAE/NX" },
        { "Enable I/O APIC", "Включить I/O APIC", "Увімкнути I/O APIC" },
        { "Execution cap:", "Предел нагрузки:", "Межа навантаження:" },
        { "ACPI + APIC (needed by Windows Vista, 7, 8, 10; turn off for very old OSes)", "ACPI + APIC (нужно Windows Vista, 7, 8, 10; для очень старых систем выключить)", "ACPI + APIC (потрібно Windows Vista, 7, 8, 10; для дуже старих систем вимкнути)" },
        { "x86-64 processor (long mode: 64-bit Windows 7/10, Linux x64)", "Процессор x86-64 (64-битные Windows 7/10, Linux x64)", "Процесор x86-64 (64-бітні Windows 7/10, Linux x64)" },
        { "Video card:", "Видеокарта:", "Відеокарта:" },
        { "Standard VGA / VESA (Windows 7+, Linux, DOS)", "Обычная VGA / VESA (Windows 7+, Linux, DOS)", "Звичайна VGA / VESA (Windows 7+, Linux, DOS)" },
        { "virtio-gpu (Linux: any resolution; 3D later)", "virtio-gpu (Linux: любое разрешение)", "virtio-gpu (Linux: будь-яка роздільна здатність)" },
        { "VMware SVGA II (Windows 95/98: driver on Guest Additions CD; Linux)", "VMware SVGA II (Windows 95/98: драйвер на диске дополнений; Linux)", "VMware SVGA II (Windows 95/98: драйвер на диску доповнень; Linux)" },
        { "VMware SVGA 3D (Windows Vista/7/8/10: run DimoboxTools from the Guest Additions CD; Direct3D 9 games on Windows 7)", "VMware SVGA 3D (Windows Vista/7/8/10: DimoboxTools с диска дополнений; игры Direct3D 9 на Windows 7)", "VMware SVGA 3D (Windows Vista/7/8/10: DimoboxTools з диска доповнень; ігри Direct3D 9 на Windows 7)" },
        { "Dimobox GPU (own video card, early version: 2D; guest driver later)", "Dimobox GPU (своя видеокарта, ранняя версия: 2D; драйвер гостя позже)", "Dimobox GPU (власна відеокарта, рання версія: 2D; драйвер гостя пізніше)" },
        { "3dfx Voodoo (3D for Windows 95/98 games)", "3dfx Voodoo (3D для игр Windows 95/98)", "3dfx Voodoo (3D для ігор Windows 95/98)" },
        { "Dimobox Core File Manager resolution (32-bit color):", "Разрешение Диспетчера файлов Dimobox Core (32 бита):", "Роздільна здатність Диспетчера файлів Dimobox Core (32 біти):" },
        { "Dimobox Core console text mode:", "Текстовый режим консоли Dimobox Core:", "Текстовий режим консолі Dimobox Core:" },
        { "Both can also be changed inside the VM with the mode command.", "Оба можно поменять и внутри ВМ командой mode.", "Обидва можна змінити і всередині ВМ командою mode." },
        { "Boot splash picture (.bmp 24/32 bit; empty = Dimobox logo; logo.bmp in the VM folder works too):", "Картинка загрузки (.bmp 24/32 бита; пусто — логотип Dimobox; можно logo.bmp в папке ВМ):", "Картинка завантаження (.bmp 24/32 біти; порожньо — логотип Dimobox; можна logo.bmp у теці ВМ):" },
        { "IDE (PIIX4, all OSes)", "IDE (PIIX4, все системы)", "IDE (PIIX4, усі системи)" },
        { "Hard disk (.ddi .vhd .img .vmdk .vdi .qcow2 .qed .hdd):", "Жёсткий диск (.ddi .vhd .img .vmdk .vdi .qcow2 .qed .hdd):", "Жорсткий диск (.ddi .vhd .img .vmdk .vdi .qcow2 .qed .hdd):" },
        { "DDI (fastest)", "DDI (быстрый)", "DDI (найшвидший)" },
        { "VHD (dynamic)", "VHD (растущий)", "VHD (динамічний)" },
        { "None (empty)", "Нет (пустой)", "Немає (порожній)" },
        { "Unformatted", "Без форматирования", "Без форматування" },
        { "Windows 7/8/10/11: MBR or GPT + \"NTFS (Setup)\" - Windows Setup formats the partition.", "Windows 7/8/10/11: MBR или GPT + «NTFS (Setup)» — раздел отформатирует установщик.", "Windows 7/8/10/11: MBR або GPT + «NTFS (Setup)» — розділ відформатує інсталятор." },
        { "DDI: own Dimobox format, 1 MB blocks, grows as data is written, up to 2 TB.", "DDI: свой формат Dimobox, блоки 1 МБ, растёт по мере записи, до 2 ТБ.", "DDI: власний формат Dimobox, блоки 1 МБ, росте під час запису, до 2 ТБ." },
        { "BIOS ROM (64/128/256 KB image, like 86Box; empty = built-in Dimobox BIOS):", "Образ BIOS (64/128/256 КБ; пусто — встроенный BIOS Dimobox):", "Образ BIOS (64/128/256 КБ; порожньо — вбудований BIOS Dimobox):" },
        { "Built-in", "Встроенный", "Вбудований" },
        { "Secure Boot (only enrolled boot loaders start)", "Secure Boot (только известные загрузчики)", "Secure Boot (лише відомі завантажувачі)" },
        { "Boot logo (off: text POST screen)", "Логотип при загрузке (выкл.: текстовый экран)", "Логотип під час завантаження (вимк.: текстовий екран)" },
        { "Num Lock on at boot", "Num Lock включён при загрузке", "Num Lock увімкнено під час завантаження" },
        { "Use host time", "Время этого ПК", "Час цього ПК" },
        { "The guest can also change its clock (DOS TIME, Windows); the host clock never changes.", "Гость может менять свои часы (DOS TIME, Windows); часы этого ПК не меняются.", "Гість може змінювати свій годинник; годинник цього ПК не змінюється." },
        { "Dimobox PC BIOS (legacy)", "BIOS Dimobox (обычный)", "BIOS Dimobox (звичайний)" },
        { "External BIOS ROM (field above)", "Внешний образ BIOS (поле выше)", "Зовнішній образ BIOS (поле вище)" },
        { "UEFI (OVMF image, experimental)", "UEFI (образ OVMF, опытно)", "UEFI (образ OVMF, дослідно)" },
        { "UEFI image (OVMF .fd, 32-bit IA32 build):", "Образ UEFI (OVMF .fd, 32-битная сборка IA32):", "Образ UEFI (OVMF .fd, 32-бітна збірка IA32):" },
        { "Virtual machine settings", "Настройки виртуальной машины", "Налаштування віртуальної машини" },
        { "New virtual machine", "Новая виртуальная машина", "Нова віртуальна машина" },
        { "Browse...", "Обзор...", "Огляд..." },

        // ---- BIOS Dimobox (русский и украинский) ----
        { "Boot order:", "Порядок загрузки:", "Порядок завантаження:" },
        { "No bootable device.", "Нет загрузочного устройства.", "Немає завантажувального пристрою." },
        { "Insert a boot disk or attach one in DimoboxManager -> Settings -> Storage.", "Вставьте загрузочный диск (DimoboxManager -> Настройки -> Носители).", "Вставте завантажувальний диск (DimoboxManager -> Налаштування -> Носії)." },
        { "Hard Disk", "Жёсткий диск", "Жорсткий диск" },
        { "[Not Detected]", "[Не найден]", "[Не знайдено]" },
        { "[Empty]", "[Пусто]", "[Порожньо]" },
        { "ATAPI CD/DVD (empty)", "ATAPI CD/DVD (пусто)", "ATAPI CD/DVD (порожньо)" },
        { "Enabled", "Включено", "Увімкнено" },
        { "Disabled", "Выключено", "Вимкнено" },
        { "+/- or Enter: change. PgUp/PgDn: by 10. The clock of this virtual machine only; the host clock is not changed.",
            "+/- или Enter: изменить. PgUp/PgDn: на 10. Часы только этой машины; часы компьютера не меняются.",
            "+/- або Enter: змінити. PgUp/PgDn: на 10. Годинник лише цієї машини; годинник комп'ютера не змінюється." },
        { "F1     Enter Dimobox Core", "F1     Войти в Dimobox Core", "F1     Увійти в Dimobox Core" },
        { "DEL    Enter BIOS Setup", "DEL    Войти в BIOS Setup", "DEL    Увійти в BIOS Setup" },
        { "F2     Dimobox Core File Manager", "F2     Диспетчер файлов Dimobox Core", "F2     Диспетчер файлів Dimobox Core" },
        { "Enter  Try to boot again", "Enter  Попробовать загрузиться снова", "Enter  Спробувати завантажитися знову" },
        { "Ctrl+Alt+End: restart the machine", "Ctrl+Alt+End: перезапуск машины", "Ctrl+Alt+End: перезапуск машини" },
        { "CD/DVD:", "CD/DVD:", "CD/DVD:" },
        { "not attached", "не подключён", "не підключено" },
        { "empty", "пусто", "порожньо" },
        { "no operating system", "нет операционной системы", "немає операційної системи" },
        { "not bootable", "не загрузочный", "не завантажувальний" },
        { "no boot sector", "нет загрузочного сектора", "немає завантажувального сектора" },
        { "Main", "Главная", "Головна" },

        // ---- оболочка Dimobox Core (рабочий стол) ----
        { "Files", "Файлы", "Файли" },
        { "Run", "Запуск", "Запуск" },
        { "Reboot", "Перезагр.", "Перезавант." },
        { "Tab: other panel", "Tab: другая панель", "Tab: інша панель" },
        { "Esc: console", "Esc: консоль", "Esc: консоль" },
        { "Files - Dimobox Core", "Файлы - Dimobox Core", "Файли - Dimobox Core" },
        { "DIMO> command line", "Командная строка DIMO>", "Командний рядок DIMO>" },
        { "Exit to DIMO>", "Выход в DIMO>", "Вихід до DIMO>" },
        { "Click a file, double-click to open. F5 copy, F6 move, F7 new folder, F8 delete, F3 view.",
            "Щелчок — выбрать, двойной — открыть. F5 копия, F6 перенос, F7 папка, F8 удалить, F3 просмотр.",
            "Клацання — вибрати, подвійне — відкрити. F5 копія, F6 перенос, F7 тека, F8 видалити, F3 перегляд." },
        { "Notepad", "Блокнот", "Блокнот" },
        { "Minesweeper", "Сапёр", "Сапер" },
        { "Music", "Музыка", "Музика" },
        { "Calculator", "Калькулятор", "Калькулятор" },
        { "Paging", "Страничная память", "Сторінкова пам'ять" },
        { "Video", "Видео", "Відео" },
        { "Disk C:", "Диск C:", "Диск C:" },
        { "Features", "Возможности", "Можливості" },
        { "Copy", "Копировать", "Копіювати" },
        { "Move", "Переместить", "Перемістити" },
        { "Rename", "Переименовать", "Перейменувати" },
        { "New folder", "Новая папка", "Нова тека" },
        { "View", "Вид", "Вигляд" },
        { "Edit", "Правка", "Редагування" },
        { "Open", "Открыть", "Відкрити" },
        { "Save", "Сохранить", "Зберегти" },
        { "Close", "Закрыть", "Закрити" },
        { "BIOS Vendor", "Производитель BIOS", "Виробник BIOS" },
        { "Total Memory", "Всего памяти", "Усього пам'яті" },
        { "System Time", "Время", "Час" },
        { "System Date", "Дата", "Дата" },
        { "Hour", "Часы", "Години" },
        { "Minute", "Минуты", "Хвилини" },
        { "Second", "Секунды", "Секунди" },
        { "Day", "День", "День" },
        { "Month", "Месяц", "Місяць" },
        { "Year", "Год", "Рік" },
        { "IDE Primary Master", "IDE первичный ведущий", "IDE первинний ведучий" },
        { "IDE Primary Slave", "IDE первичный ведомый", "IDE первинний ведений" },
        { "IDE Secondary Master", "IDE вторичный ведущий", "IDE вторинний ведучий" },
        { "Advanced", "Дополнительно", "Додатково" },
        { "Boot", "Загрузка", "Завантаження" },
        { "Security", "Безопасность", "Безпека" },
        { "Item Specific Help", "Справка по пункту", "Довідка щодо пункту" },
        { "Select Screen", "Выбор вкладки", "Вибір вкладки" },
        { "Select Item", "Выбор пункта", "Вибір пункту" },
        { "Change Value", "Изменить", "Змінити" },
        { "Save and Exit", "Сохр. и выйти", "Зберегти й вийти" },
        { "Enter: select", "Enter: выбор", "Enter: вибір" },
        { "+/-: change", "+/-: изменить", "+/-: змінити" },
        { "F9: defaults", "F9: станд.", "F9: типові" },
        { "F10: save", "F10: сохр.", "F10: збер." },
        { "Press DEL to enter Setup, F1 for Dimobox Core, F2 for File Manager",
            "DEL — BIOS Setup, F1 — Dimobox Core, F2 — диспетчер файлов",
            "DEL — BIOS Setup, F1 — Dimobox Core, F2 — диспетчер файлів" },

        // ---- 1.9.0: сеть e1000, новые программы оболочки ----
        { "Network: Intel PRO/1000 (e1000) with NAT - Windows 7/8/10/11, Linux", "Сеть: Intel PRO/1000 (e1000) с NAT - Windows 7/8/10/11, Linux", "Мережа: Intel PRO/1000 (e1000) з NAT - Windows 7/8/10/11, Linux" },
        { "Browser", "Браузер", "Браузер" },
        { "Paint", "Рисование", "Малювання" },
        { "Clock", "Часы", "Годинник" },
        { "Snake", "Змейка", "Змійка" },
        { "Go", "Перейти", "Перейти" },
        { "Back", "Назад", "Назад" },
        { "Home", "Домой", "Додому" },
        { "Loading...", "Загрузка...", "Завантаження..." },
        { "Clear", "Очистить", "Очистити" },
        { "Score", "Очки", "Очки" },
        { "Best", "Рекорд", "Рекорд" },
        { "Search", "Найти", "Знайти" },
        { "Game over - press N", "Игра окончена - нажмите N", "Гру закінчено - натисніть N" },
        { "Arrows: move, N: new game", "Стрелки: движение, N: новая игра", "Стрілки: рух, N: нова гра" },
        { "Sound: Intel HD Audio", "Звук: Intel HD Audio", "Звук: Intel HD Audio" },
        { "Sound: PC speaker", "Звук: динамик PC", "Звук: динамік PC" },
        { "Photos", "Фото", "Фото" },
        { "Sound card: AC'97 (Windows XP - built-in driver, Windows 98, Linux)", "Звуковая карта: AC'97 (Windows XP — драйвер встроен, Windows 98, Linux)", "Звукова карта: AC'97 (Windows XP — драйвер вбудований, Windows 98, Linux)" },
        { "Screen resolution", "Разрешение экрана", "Роздільна здатність" },
        { "Interface scale (DPI)", "Масштаб интерфейса (DPI)", "Масштаб інтерфейсу (DPI)" },
        { "Screen resolution...", "Разрешение экрана...", "Роздільна здатність..." },
        { "Accent color", "Цвет оформления", "Колір оформлення" },
        { "Mouse speed", "Скорость мыши", "Швидкість миші" },
        { "Startup sound", "Звук запуска", "Звук запуску" },
        { "Wallpaper", "Обои", "Шпалери" },
        { "Default", "Стандартные", "Стандартні" },
        { "Photos...", "Из фото...", "З фото..." },
        { "On", "Вкл", "Увімк" },
        { "Off", "Выкл", "Вимк" },
        { "Show desktop", "Показать рабочий стол", "Показати робочий стіл" },
        { "Minimize", "Свернуть", "Згорнути" },
        { "Maximize", "Развернуть", "Розгорнути" },
        { "Restore", "Восстановить", "Відновити" },
        { "Reload", "Обновить", "Оновити" },
        { "Properties", "Свойства", "Властивості" },
        { "Change wallpaper...", "Сменить обои...", "Змінити шпалери..." },
        { "Default wallpaper", "Стандартные обои", "Стандартні шпалери" },
        { "Folder", "Папка", "Тека" },
        { "Player", "Плеер", "Плеєр" },
        { "Video", "Видео", "Відео" },
        { "Set as wallpaper", "Сделать обоями", "Зробити шпалерами" },
        { "Open folder", "Открыть папку", "Відкрити теку" },
        { "Open selected", "Открыть выбранное", "Відкрити вибране" },
        { "Stop", "Стоп", "Стоп" },
        { "Play selected .WAV", "Играть выбранный .WAV", "Грати вибраний .WAV" },
        { "Desktop wallpaper changed", "Обои рабочего стола изменены", "Шпалери робочого столу змінено" },
        { "Select a picture (BMP, JPG, PNG, GIF) in Files and press Open folder", "Выберите картинку (BMP, JPG, PNG, GIF) в проводнике и нажмите «Открыть папку»", "Виберіть картинку в провіднику й натисніть «Відкрити теку»" },
    };

    // de, fr, es, pt, pl, tr, zh для строк, где в Table есть только ru и uk (LangExtra.inc)
    struct ExtraEntry
    {
        const char* text[8];
    };

    const ExtraEntry Extra[] =
    {
#include "LangExtra.inc"
    };

    // строки на всех 10 языках сразу (добавлены 14.11.2026: менеджер, оболочка, BIOS); порядок как в Table
    const Entry More[] =
    {
#include "LangMore.inc"
    };

    const std::map<std::string, const Entry*>& MoreIndex()
    {
        static std::map<std::string, const Entry*> index = []
        {
            std::map<std::string, const Entry*> m;

            for (const Entry& e : More)
            {
                m.emplace(e.text[0], &e);
            }

            return m;
        }();

        return index;
    }

    int current = -1;

    std::mutex wideLock;
    std::unordered_map<std::wstring, std::wstring> wideCache;

    std::string Utf8(const std::wstring& w)
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? n - 1 : 0, '\0');

        if (n > 1)
        {
            WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
        }

        return s;
    }

    std::wstring Wide(const std::string& s)
    {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(n > 0 ? n - 1 : 0, L'\0');

        if (n > 1)
        {
            MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
        }

        return w;
    }

    const std::map<std::string, const ExtraEntry*>& ExtraIndex()
    {
        static std::map<std::string, const ExtraEntry*> index = []
        {
            std::map<std::string, const ExtraEntry*> m;

            for (const ExtraEntry& e : Extra)
            {
                m.emplace(e.text[0], &e);
            }

            return m;
        }();

        return index;
    }

    // латиница с диакритикой -> CP437 (шрифт экрана BIOS); чего нет в CP437 — ближайшая буква без знака
    int Cp437Code(wchar_t c)
    {
        static const wchar_t upper[] = L"ÇüéâäàåçêëèïîìÄÅÉæÆôöòûùÿÖÜ¢£¥₧ƒáíóúñÑªº¿";

        for (int i = 0; upper[i]; i++)
        {
            if (upper[i] == c)
            {
                return 0x80 + i;
            }
        }

        switch (c)
        {
        case 0xA1: return 0xAD;     // ¡
        case 0xAB: return 0xAE;     // «
        case 0xBB: return 0xAF;     // »
        case 0xDF: return 0xE1;     // ß
        case 0xB0: return 0xF8;     // °
        default: return -1;
        }
    }

    char PlainLetter(wchar_t c)
    {
        static const struct { wchar_t from; char to; } map[] =
        {
            { 0x105, 'a' }, { 0x107, 'c' }, { 0x119, 'e' }, { 0x142, 'l' }, { 0x144, 'n' }, { 0x15B, 's' }, { 0x17A, 'z' }, { 0x17C, 'z' },
            { 0x104, 'A' }, { 0x106, 'C' }, { 0x118, 'E' }, { 0x141, 'L' }, { 0x143, 'N' }, { 0x15A, 'S' }, { 0x179, 'Z' }, { 0x17B, 'Z' },
            { 0x15F, 's' }, { 0x15E, 'S' }, { 0x11F, 'g' }, { 0x11E, 'G' }, { 0x131, 'i' }, { 0x130, 'I' },
            { 0xE3, 'a' }, { 0xF5, 'o' }, { 0xC3, 'A' }, { 0xD5, 'O' }, { 0xC0, 'A' }, { 0xC1, 'A' }, { 0xC2, 'A' },
            { 0xC8, 'E' }, { 0xCA, 'E' }, { 0xCB, 'E' }, { 0xCC, 'I' }, { 0xCD, 'I' }, { 0xCE, 'I' }, { 0xCF, 'I' },
            { 0xD2, 'O' }, { 0xD3, 'O' }, { 0xD4, 'O' }, { 0xD9, 'U' }, { 0xDA, 'U' }, { 0xDB, 'U' }, { 0x153, 'o' }, { 0x152, 'O' },
            { 0x178, 'Y' }, { 0xFD, 'y' }, { 0xDD, 'Y' }, { 0x2019, '\'' }, { 0x2018, '\'' }, { 0x201C, '"' }, { 0x201D, '"' },
            { 0x201E, '"' }, { 0xA0, ' ' }, { 0x2026, '.' },
        };

        for (const auto& m : map)
        {
            if (m.from == c)
            {
                return m.to;
            }
        }

        return 0;
    }

    // китайский текстовый экран показать не может: переведённые строки возвращаются к английским
    std::string ChineseToEnglish(const std::string& s)
    {
        static const std::vector<std::pair<std::string, std::string>> pairs = []
        {
            std::vector<std::pair<std::string, std::string>> v;

            for (const Entry& e : Table)
            {
                if (e.text[9])
                {
                    v.push_back({ e.text[9], e.text[0] });
                }
            }

            for (const ExtraEntry& e : Extra)
            {
                v.push_back({ e.text[7], e.text[0] });
            }

            for (const Entry& e : More)
            {
                if (e.text[9])
                {
                    v.push_back({ e.text[9], e.text[0] });
                }
            }

            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });

            return v;
        }();

        std::string out = s;

        for (const auto& p : pairs)
        {
            for (size_t at = out.find(p.first); at != std::string::npos; at = out.find(p.first, at + p.second.size()))
            {
                out.replace(at, p.first.size(), p.second);
            }
        }

        return out;
    }

    const std::map<std::string, const Entry*>& Index()
    {
        static std::map<std::string, const Entry*> index = []
        {
            std::map<std::string, const Entry*> m;

            for (const Entry& e : Table)
            {
                m.emplace(e.text[0], &e);
            }

            return m;
        }();

        return index;
    }

    // кириллица: свои места в шрифте (как CP866: рамки 0B0h..0DFh остаются)
    int CyrillicCode(wchar_t c)
    {
        if (c >= 0x410 && c <= 0x42F) return 0x80 + (c - 0x410);        // А..Я
        if (c >= 0x430 && c <= 0x43F) return 0xA0 + (c - 0x430);        // а..п
        if (c >= 0x440 && c <= 0x44F) return 0xE0 + (c - 0x440);        // р..я

        switch (c)
        {
        case 0x401: return 0xF0;    // Ё
        case 0x451: return 0xF1;    // ё
        case 0x404: return 0xF2;    // Є
        case 0x454: return 0xF3;    // є
        case 0x407: return 0xF4;    // Ї
        case 0x457: return 0xF5;    // ї
        case 0x406: return 0xF6;    // І
        case 0x456: return 0xF7;    // і
        case 0x490: return 0xF8;    // Ґ
        case 0x491: return 0xF9;    // ґ
        default: return -1;
        }
    }
}


namespace Lang
{
    const char* Code(int index)
    {
        return Codes[index >= 0 && index < Count ? index : 0];
    }

    const wchar_t* Name(int index)
    {
        return Names[index >= 0 && index < Count ? index : 0];
    }

    int Current()
    {
        if (current >= 0)
        {
            return current;
        }

        current = 0;

        wchar_t value[16] = {};
        DWORD size = sizeof(value);

        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Dimobox", L"Language", RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS)
        {
            for (int i = 0; i < Count; i++)
            {
                if (Utf8(value) == Codes[i])
                {
                    current = i;
                }
            }

            return current;
        }

        // по умолчанию — язык Windows
        switch (PRIMARYLANGID(GetUserDefaultUILanguage()))
        {
        case LANG_RUSSIAN: current = 1; break;
        case LANG_UKRAINIAN: current = 2; break;
        case LANG_GERMAN: current = 3; break;
        case LANG_FRENCH: current = 4; break;
        case LANG_SPANISH: current = 5; break;
        case LANG_PORTUGUESE: current = 6; break;
        case LANG_POLISH: current = 7; break;
        case LANG_TURKISH: current = 8; break;
        case LANG_CHINESE: current = 9; break;
        default: current = 0; break;
        }

        return current;
    }

    void Set(int index)
    {
        current = index >= 0 && index < Count ? index : 0;

        std::wstring code = Wide(Codes[current]);

        RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Dimobox", L"Language", REG_SZ, code.c_str(),
            (DWORD)((code.size() + 1) * sizeof(wchar_t)));

        std::lock_guard<std::mutex> lock(wideLock);
        wideCache.clear();
    }

    void Override(int index)
    {
        current = index >= 0 && index < Count ? index : 0;

        std::lock_guard<std::mutex> lock(wideLock);
        wideCache.clear();
    }

    const char* Tr(const char* english)
    {
        int lang = Current();

        if (lang == 0 || !english)
        {
            return english;
        }

        auto it = Index().find(english);

        if (it != Index().end() && it->second->text[lang])
        {
            return it->second->text[lang];
        }

        if (lang >= 3)
        {
            auto extra = ExtraIndex().find(english);

            if (extra != ExtraIndex().end() && extra->second->text[lang - 2])
            {
                return extra->second->text[lang - 2];
            }
        }

        auto more = MoreIndex().find(english);

        if (more != MoreIndex().end() && more->second->text[lang])
        {
            return more->second->text[lang];
        }

        return english;
    }

    // строка из частей: «Move » + имя файла + «?» — переводятся известное начало и известный конец
    std::string TrText(const std::string& text)
    {
        if (Current() == 0 || text.empty())
        {
            return text;
        }

        const char* whole = Tr(text.c_str());

        if (whole != text.c_str())
        {
            return whole;
        }

        static std::mutex lock;
        static std::unordered_map<std::string, std::string> cache;
        static std::vector<std::string> heads, tails;

        std::lock_guard<std::mutex> guard(lock);

        if (heads.empty())
        {
            auto add = [](const std::string& key)
            {
                if (key.size() >= 3 && (key.back() == ' ' || key.back() == ':'))
                {
                    heads.push_back(key);
                }

                if (key.size() >= 3 && (key[0] == ' ' || key[0] == ',' || key[0] == '?' || key[0] == ':'))
                {
                    tails.push_back(key);
                }
            };

            for (auto& e : Index()) add(e.first);
            for (auto& e : ExtraIndex()) add(e.first);
            for (auto& e : MoreIndex()) add(e.first);

            heads.push_back("\x01");
        }

        auto hit = cache.find(text);

        if (hit != cache.end())
        {
            return hit->second;
        }

        size_t headLen = 0, tailLen = 0;

        for (const std::string& h : heads)
        {
            if (h.size() > headLen && h.size() < text.size() && text.compare(0, h.size(), h) == 0)
            {
                headLen = h.size();
            }
        }

        for (const std::string& t : tails)
        {
            if (t.size() > tailLen && t.size() + headLen < text.size() && text.compare(text.size() - t.size(), t.size(), t) == 0)
            {
                tailLen = t.size();
            }
        }

        std::string result = text;

        if (headLen || tailLen)
        {
            std::string head = text.substr(0, headLen), tail = text.substr(text.size() - tailLen);
            std::string middle = text.substr(headLen, text.size() - headLen - tailLen);

            result = (headLen ? std::string(Tr(head.c_str())) : "") + middle + (tailLen ? std::string(Tr(tail.c_str())) : "");
        }

        if (cache.size() > 4000)
        {
            cache.clear();
        }

        cache.emplace(text, result);
        return result;
    }

    const wchar_t* TrW(const wchar_t* english)
    {
        if (!english || Current() == 0)
        {
            return english;
        }

        std::lock_guard<std::mutex> lock(wideLock);

        auto cached = wideCache.find(english);

        if (cached != wideCache.end())
        {
            return cached->second.c_str();
        }

        // ключ: без & и без части после табуляции (клавиши)
        std::wstring source = english;
        std::wstring suffix;
        size_t tab = source.find(L'\t');

        if (tab != std::wstring::npos)
        {
            suffix = source.substr(tab);
            source = source.substr(0, tab);
        }

        std::wstring key;

        for (wchar_t c : source)
        {
            if (c != L'&')
            {
                key += c;
            }
        }

        std::string utf8 = Utf8(key);
        const char* translated = Tr(utf8.c_str());

        std::wstring result = translated == utf8.c_str() ? std::wstring(english) : Wide(translated) + suffix;

        return wideCache.emplace(english, result).first->second.c_str();
    }

    bool NeedsCyrillic()
    {
        int lang = Current();

        return lang == 1 || lang == 2;
    }

    std::string ToScreen(const std::string& source)
    {
        std::string utf8 = source;

        if (Current() == 9)
        {
            static std::mutex cacheLock;
            static std::unordered_map<std::string, std::string> cache;

            std::lock_guard<std::mutex> lock(cacheLock);

            auto it = cache.find(source);

            if (it == cache.end())
            {
                it = cache.emplace(source, ChineseToEnglish(source)).first;
            }

            utf8 = it->second;
        }

        std::wstring w = Wide(utf8);
        std::string out;

        for (wchar_t c : w)
        {
            if (c < 0x80)
            {
                out += (char)c;
                continue;
            }

            int code = CyrillicCode(c);

            if (code >= 0 && NeedsCyrillic())
            {
                out += (char)code;
                continue;
            }

            if (!NeedsCyrillic())
            {
                int latin = Cp437Code(c);

                if (latin >= 0)
                {
                    out += (char)latin;
                    continue;
                }
            }

            if (char plain = PlainLetter(c))
            {
                out += plain;
                continue;
            }

            switch (c)
            {
            case 0x2014: case 0x2013: out += '-'; break;        // тире
            case 0x2192: out += (char)0x1A; break;              // ->
            // кавычки и знаки, которых нет в шрифте с кириллицей (там на их месте буквы)
            case 0xAB: case 0xBB: case 0x201C: case 0x201D: case 0x201E: out += '"'; break;
            case 0x2018: case 0x2019: out += '\''; break;
            case 0x2026: out += "..."; break;
            case 0x2116: out += 'N'; break;                     // №
            case 0xD7: out += 'x'; break;                       // ×
            case 0x2022: case 0xB7: out += (char)0x07; break;   // •
            case 0xA0: out += ' '; break;
            case 0xB0: out += (char)0xF8; break;                // °
            default: out += '?'; break;
            }
        }

        return out;
    }
}


namespace Lang
{
    // самопроверка: каждая строка таблицы на каждом языке переводится в коды экранного шрифта без «?»
    int CheckScreenText(std::string* report)
    {
        int saved = Current();
        int bad = 0;

        for (int lang = 0; lang < Count; lang++)
        {
            Override(lang);

            // основная и дополнительная таблицы
            std::vector<const Entry*> all;

            for (const Entry& e : Table) all.push_back(&e);
            for (const Entry& e : More)
            {
                // значки в самом ключе (▶ ●) — строки только менеджера, не для шрифта ядра
                const char* key = e.text[0];

                if (std::none_of(key, key + std::strlen(key), [](char c) { return (unsigned char)c >= 0x80; }))
                {
                    all.push_back(&e);
                }
            }

            for (const Entry* pe : all)
            {
                const Entry& e = *pe;
                const char* text = e.text[lang];

                if (!text)
                {
                    continue;
                }

                // китайский переводится на экран целиком (английским текстом): проверить строку
                if (lang == 9)
                {
                    std::string screen = ToScreen(text);

                    // на экране — английский текст: сравнить с его «?»
                    const char* english = e.text[0];

                    if (std::count(screen.begin(), screen.end(), '?') > std::count(english, english + std::strlen(english), '?'))
                    {
                        bad++;

                        if (report && report->size() < 4000)
                        {
                            *report += std::string("zh: ") + screen + "; ";
                        }
                    }

                    continue;
                }

                // по одной букве: какие знаки шрифт не покажет
                std::wstring w = Wide(text);

                for (wchar_t c : w)
                {
                    if (c < 0x80 || c == L'?')
                    {
                        continue;
                    }

                    // одна буква обратно в UTF-8
                    std::string one;

                    if (c < 0x800)
                    {
                        one += (char)(0xC0 | (c >> 6));
                    }
                    else
                    {
                        one += (char)(0xE0 | (c >> 12));
                        one += (char)(0x80 | ((c >> 6) & 0x3F));
                    }

                    one += (char)(0x80 | (c & 0x3F));

                    std::string screen = ToScreen(one);

                    if (screen.find('?') != std::string::npos)
                    {
                        bad++;

                        if (report && report->size() < 4000)
                        {
                            char hex[16];
                            std::snprintf(hex, sizeof(hex), "U+%04X", (unsigned)c);
                            *report += std::string(Codes[lang]) + " " + hex + "; ";
                        }
                    }
                }
            }
        }

        Override(saved);
        return bad;
    }
}
