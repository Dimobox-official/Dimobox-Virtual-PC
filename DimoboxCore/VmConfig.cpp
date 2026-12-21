#include "VmConfig.h"
#include "PcNetworkConfig.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>


namespace fs = std::filesystem;


namespace
{

    // Строки UTF-8 в путь: без этого русские имена папок ломаются на Windows
    fs::path Utf8Path(
        const std::string& text
    )
    {
        return fs::path(std::u8string(
            reinterpret_cast<const char8_t*>(text.data()),
            text.size()));
    }


    bool SaveConfig(
        const fs::path& file,
        const VmConfig& config
    )
    {
        std::ofstream out(file, std::ios::trunc | std::ios::binary);

        if (!out)
        {
            return false;
        }

        out << "name=" << config.name << "\n";
        out << "ramMb=" << config.ramMb << "\n";
        out << "vramMb=" << config.vramMb << "\n";
        out << "machine=" << config.machine << "\n";
        out << "floppy=" << config.floppy << "\n";
        out << "hdd=" << config.hdd << "\n";
        out << "cdrom=" << config.cdrom << "\n";
        out << "shared=" << config.shared << "\n";
        out << "nic=" << config.nic << "\n";
        out << "nic2=" << config.nic2 << "\n";
        out << "vga=" << config.vga << "\n";
        out << "boot=" << config.boot << "\n";
        out << "audio=" << (config.audio ? 1 : 0) << "\n";
        out << "bootOrder=" << config.bootOrder << "\n";
        out << "timeOffset=" << config.timeOffset << "\n";
        out << "secureBoot=" << (config.secureBoot ? 1 : 0) << "\n";
        out << "secureDb=" << config.secureDb << "\n";
        out << "scsi=" << (config.scsi ? 1 : 0) << "\n";
        for (int i = 0; i < 7; i++)
        {
            out << "scsi" << i << "=" << config.scsiImages[i] << "\n";
            out << "scsiCd" << i << "=" << (config.scsiCd[i] ? 1 : 0) << "\n";
        }
        out << "isaOnly=" << (config.isaOnly ? 1 : 0) << "\n";
        out << "sataMode=" << config.sataMode << "\n";
        out << "biosRom=" << config.biosRom << "\n";
        out << "showLogo=" << (config.showLogo ? 1 : 0) << "\n";
        out << "logoMs=" << config.logoMs << "\n";
        out << "numLock=" << (config.numLock ? 1 : 0) << "\n";
        out << "crt=" << (config.crt ? 1 : 0) << "\n";
        out << "sse2=" << (config.sse ? 1 : 0) << "\n";
        out << "jit=" << (config.jit ? 1 : 0) << "\n";
        out << "fastMode=" << (config.fastMode ? 1 : 0) << "\n";
        out << "bootHle=" << (config.bootHle ? 1 : 0) << "\n";
        out << "turbo=" << (config.turbo ? 1 : 0) << "\n";
        out << "ac97=" << (config.ac97 ? 1 : 0) << "\n";
        out << "hwaccel=" << (config.hwAccel ? 1 : 0) << "\n";
        out << "win9xLogoFix=" << (config.win9xLogoFix ? 1 : 0) << "\n";
        out << "acpi=" << (config.acpi ? 1 : 0) << "\n";
        out << "hpet=" << (config.hpetEnabled ? 1 : 0) << "\n";
        out << "tsc=" << (config.tscEnabled ? 1 : 0) << "\n";
        out << "multiThread=" << (config.multiThread ? 1 : 0) << "\n";
        out << "x64=" << (config.x64 ? 1 : 0) << "\n";
        out << "pae=" << (config.pae ? 1 : 0) << "\n";
        out << "ioapic=" << (config.ioapic ? 1 : 0) << "\n";
        out << "icon=" << config.icon << "\n";
        out << "cpuLimit=" << config.cpuLimit << "\n";
        out << "cpus=" << config.cpus << "\n";
        out << "firmware=" << config.firmware << "\n";
        out << "uefiImage=" << config.uefiImage << "\n";
        out << "sound=" << (config.sound ? 1 : 0) << "\n";
        out << "voodoo=" << (config.voodoo ? 1 : 0) << "\n";
        out << "hda=" << (config.hda ? 1 : 0) << "\n";
        out << "usb=" << (config.usb ? 1 : 0) << "\n";
        out << "touch=" << (config.touch ? 1 : 0) << "\n";
        if (config.modem) out << "modem=1" << "\n";
        out << "network=" << (config.network ? 1 : 0) << "\n";
        out << "networkMode=" << config.networkMode << "\n";
        out << "dnsServer=" << config.dnsServer << "\n";
        out << "hostForward=" << config.hostForward << "\n";
        out << "forwardBind=" << config.forwardBind << "\n";
        out << "tapAdapter=" << config.tapAdapter << "\n";
        out << "logoImage=" << config.logoImage << "\n";
        out << "guiWidth=" << config.guiWidth << "\n";
        out << "guiHeight=" << config.guiHeight << "\n";
        out << "textMode=" << config.textMode << "\n";

        return out.good();
    }


    bool LoadConfig(
        const fs::path& file,
        VmConfig& config
    )
    {
        std::ifstream in(file, std::ios::binary);

        if (!in)
        {
            return false;
        }

        std::string line;

        // Старые vm.cfg не должны наследовать HLE от ранее открытой машины.
        config.bootHle = false;

        // старые vm.cfg без строки firmware: сторонний ROM, если он указан
        bool firmwareSet = false;

        while (std::getline(in, line))
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }

            size_t eq = line.find('=');

            if (eq == std::string::npos)
            {
                continue;
            }

            std::string key = line.substr(0, eq);
            std::string value = line.substr(eq + 1);

            if (key == "icon") { config.icon = value; continue; }

            if (key == "name")
            {
                config.name = value;
                continue;
            }

            if (key == "machine")
            {
                config.machine = value == "pc" ? "pc" : "dimobox";
                continue;
            }

            if (key == "floppy")
            {
                config.floppy = value;
                continue;
            }

            if (key == "hdd")
            {
                config.hdd = value;
                continue;
            }

            if (key == "cdrom")
            {
                config.cdrom = value;
                continue;
            }

            if (key == "shared")
            {
                config.shared = value;
                continue;
            }

            if (key == "vga")
            {
                config.vga = value == "cirrus" ? "cirrus" : value == "virtio" ? "virtio" : value == "vmsvga" ? "vmsvga" : value == "vmsvga3d" ? "vmsvga3d" : value == "vboxsvga" ? "vboxsvga" : value == "dimobox" ? "dimobox" : "std";
                continue;
            }

            if (key == "nic2")
            {
                config.nic2 = value == "e1000" || value == "rtl8139" ? value : "";
                continue;
            }

            if (key == "nic")
            {
                config.nic = value == "ne2000" ? "ne2000" : value == "e1000" ? "e1000" : "rtl8139";
                continue;
            }

            if (key == "boot")
            {
                config.boot = (value == "floppy" || value == "cd") ? value : "hdd";
                continue;
            }

            if (key == "audio")
            {
                config.audio = value != "0";
                continue;
            }

            if (key == "bootOrder") { config.bootOrder = value; continue; }
            if (key == "secureBoot") { config.secureBoot = value == "1"; continue; }
            if (key == "secureDb") { config.secureDb = value; continue; }
            if (key == "scsi") { config.scsi = value == "1"; continue; }
            if (key.size() == 5 && key.compare(0, 4, "scsi") == 0 && key[4] >= '0' && key[4] <= '6')
            { config.scsiImages[key[4] - '0'] = value; continue; }
            if (key.size() == 7 && key.compare(0, 6, "scsiCd") == 0 && key[6] >= '0' && key[6] <= '6')
            { config.scsiCd[key[6] - '0'] = value == "1"; continue; }
            if (key == "isaOnly") { config.isaOnly = value == "1"; continue; }
            if (key == "sataMode") { config.sataMode = value == "ahci" ? "ahci" : "ide"; continue; }
            if (key == "biosRom") { config.biosRom = value; continue; }
            if (key == "showLogo") { config.showLogo = value != "0"; continue; }
            if (key == "numLock") { config.numLock = value != "0"; continue; }
            if (key == "crt") { config.crt = value == "1"; continue; }
            // старый ключ sse (до 1.7.1 по умолчанию 0) не читается: без SSE2 не грузятся ядра Windows 8/10 и новые установщики 7
            if (key == "sse2") { config.sse = value == "1"; continue; }
            if (key == "sse") { continue; }
            if (key == "jit") { config.jit = value != "0"; continue; }
            if (key == "fastMode") { config.fastMode = value == "1"; continue; }
            if (key == "bootHle") { config.bootHle = value == "1"; continue; }
            if (key == "turbo") { config.turbo = value == "1"; continue; }
            if (key == "ac97") { config.ac97 = value != "0"; continue; }
            if (key == "hwaccel") { config.hwAccel = value != "0"; continue; }
            if (key == "win9xLogoFix") { config.win9xLogoFix = value != "0"; continue; }
            if (key == "acpi") { config.acpi = value != "0"; continue; }
            if (key == "hpet") { config.hpetEnabled = value != "0"; continue; }
            if (key == "tsc") { config.tscEnabled = value != "0"; continue; }
            if (key == "multiThread") { config.multiThread = value != "0"; continue; }
            if (key == "x64") { config.x64 = value != "0"; continue; }
            if (key == "pae") { config.pae = value != "0"; continue; }
            if (key == "ioapic") { config.ioapic = value != "0"; continue; }
            if (key == "cpus") { unsigned v = (unsigned)std::strtoul(value.c_str(), nullptr, 10); config.cpus = v < 1 ? 1 : (v > 4 ? 4 : v); continue; }
            if (key == "cpuLimit") { unsigned v = (unsigned)std::strtoul(value.c_str(), nullptr, 10); config.cpuLimit = v < 25 ? 25 : (v > 100 ? 100 : v); continue; }
            if (key == "firmware") { config.firmware = (value == "rom" || value == "uefi") ? value : "bios"; firmwareSet = true; continue; }
            if (key == "uefiImage") { config.uefiImage = value; continue; }
            if (key == "sound") { config.sound = value != "0"; continue; }
            if (key == "voodoo") { config.voodoo = value != "0"; continue; }
            if (key == "hda") { config.hda = value != "0"; continue; }
            if (key == "usb") { config.usb = value != "0"; continue; }
            if (key == "touch") { config.touch = value != "0"; continue; }
            if (key == "modem") { config.modem = value == "1"; continue; }
            if (key == "network") { config.network = value != "0"; continue; }
            if (key == "networkMode") { config.networkMode = value; continue; }
            if (key == "dnsServer") { config.dnsServer = value; continue; }
            if (key == "hostForward") { config.hostForward = value; continue; }
            if (key == "forwardBind") { config.forwardBind = value; continue; }
            if (key == "tapAdapter") { config.tapAdapter = value; continue; }
            if (key == "logoImage") { config.logoImage = value; continue; }
            if (key == "textMode") { config.textMode = value; continue; }

            if (key == "timeOffset")
            {
                try { config.timeOffset = std::stoll(value); } catch (...) {}
                continue;
            }

            // числа: битое значение оставляем по умолчанию
            try
            {
                unsigned long number = std::stoul(value);

                if (key == "ramMb")
                {
                    config.ramMb = (unsigned int)number;
                }
                else if (key == "vramMb")
                {
                    config.vramMb = (unsigned int)number;
                }
                else if (key == "logoMs")
                {
                    config.logoMs = number < 0 ? 0 : (number > 10000 ? 10000 : (unsigned int)number);
                }
                else if (key == "guiWidth")
                {
                    config.guiWidth = (unsigned int)number;
                }
                else if (key == "guiHeight")
                {
                    config.guiHeight = number < 0 ? 0 : (number > 2400 ? 2400 : (unsigned int)number);
                }
            }
            catch (...)
            {
            }
        }

        if (config.networkMode == "none") config.network = false;

        if (!firmwareSet && !config.biosRom.empty())
        {
            config.firmware = "rom";
        }

        return true;
    }


    bool ContainsForbidden(
        const std::string& text
    )
    {
        for (char c : text)
        {
            if (c == '\\' || c == '/' || c == ':' || c == '*' ||
                c == '?' || c == '"' || c == '<' || c == '>' || c == '|' ||
                c == '\n' || c == '\r' || c == '=')
            {
                return true;
            }
        }

        return false;
    }

}



const unsigned int VmConfig::RamChoices[] = { 16, 32, 64, 128, 256, 512, 768, 1024, 1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384 };

const unsigned int VmConfig::RamChoiceCount = 16;

const unsigned int VmConfig::VramChoices[] = { 1, 2, 4, 8, 16, 32, 64, 128, 256, 512 };

const unsigned int VmConfig::VramChoiceCount = sizeof(VramChoices) / sizeof(VramChoices[0]);



std::string VmConfig::Validate() const
{
    std::string networkError;
    if (!PcValidateNetwork(networkMode,dnsServer,forwardBind,hostForward,tapAdapter,networkError)) return networkError;
    bool blank = true;

    for (char c : name)
    {
        if (c != ' ' && c != '\t')
        {
            blank = false;
        }
    }

    if (blank)
    {
        return "Enter a name for the virtual machine.";
    }

    if (ContainsForbidden(name))
    {
        return "The name contains characters that are not allowed: \\ / : * ? \" < > | =";
    }

    if (ramMb < 16 || ramMb > 16384)
    {
        return "RAM must be between 16 MB and 16 GB (DimoboxOS machines use at most 512 MB).";
    }

    if (vramMb < 1 || vramMb > 512)
    {
        return "Video memory must be between 1 and 512 MB.";
    }

    return "";
}



bool VmConfig::Load(
    const std::string& file,
    VmConfig& out
)
{
    return LoadConfig(Utf8Path(file), out);
}



bool VmConfig::Save(
    const std::string& file
) const
{
    return SaveConfig(Utf8Path(file), *this);
}



bool OpenVm(
    const std::string& folder,
    VmConfig& config
)
{
    fs::path dir = Utf8Path(folder);

    std::error_code ec;

    if (!fs::is_directory(dir, ec))
    {
        return false;
    }

    fs::current_path(dir, ec);

    if (ec)
    {
        return false;
    }

    config = VmConfig();

    LoadConfig(fs::path("vm.cfg"), config);

    return true;
}



bool CreateVmFolder(
    const std::string& folder,
    const VmConfig& config
)
{
    fs::path dir = Utf8Path(folder);

    std::error_code ec;

    fs::create_directories(dir, ec);

    if (ec)
    {
        return false;
    }

    if (!SaveConfig(dir / "vm.cfg", config))
    {
        return false;
    }

    // BIOS: один образ DimoboxOS.dmb, загрузка с него
    fs::path biosFile = dir / "bios.cfg";

    if (!fs::exists(biosFile))
    {
        std::ofstream bios(biosFile, std::ios::trunc | std::ios::binary);

        if (!bios)
        {
            return false;
        }

        bios << "1|DimoboxOS.dmb\n";
    }

    // пустой образ: заголовок DIMO, версия 1, одна инструкция HLT (как DimoboxOS по умолчанию)
    fs::path disk = dir / "DimoboxOS.dmb";

    if (!fs::exists(disk))
    {
        std::ofstream image(disk, std::ios::binary | std::ios::trunc);

        if (!image)
        {
            return false;
        }

        const char blank[] = { 'D', 'I', 'M', 'O', 1, 1, (char)0xFF };

        image.write(blank, sizeof(blank));
    }

    return true;
}
