// Проверяем настоящие элементы Win32 в скрытом окне, без запуска ВМ.
#include "../../DimoboxManager/DimoboxManager.cpp"

int main()
{
    using namespace LegacyDialog;
    int failures = 0;
    auto verify = [&](bool ok, const char* text)
    {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", text);
        if (!ok) ++failures;
    };
    Lang::Override(1);
    gFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    VmConfig vm;
    vm.machine = "pc";
    vm.sataMode = "ahci";
    vm.name = "Test";
    vm.hdd = "disk.ddi";
    vm.scsiImages[0] = "data.img";
    LegacyStorage draft{vm.isaOnly, vm.scsi, vm.scsiImages, vm.scsiCd};
    LegacyDialog::Layout layout;
    HWND dialog = CreateDialogIndirectParamW(GetModuleHandleW(nullptr), &layout.header, GetDesktopWindow(),
        Proc, reinterpret_cast<LPARAM>(&draft));
    verify(dialog != nullptr, "create Win32 dialog");
    if (!dialog) return 1;
    verify(!IsWindowEnabled(GetDlgItem(dialog, Image)), "SCSI off initially disables disk controls");
    SendDlgItemMessageW(dialog, Scsi, BM_CLICK, 0, 0);
    SendDlgItemMessageW(dialog, Isa, BM_CLICK, 0, 0);
    bool rows = true;
    for (int id = 0; id < 7; ++id)
    {
        rows &= IsWindowEnabled(GetDlgItem(dialog, Image + id)) &&
            IsWindowEnabled(GetDlgItem(dialog, Browse + id)) && IsWindowEnabled(GetDlgItem(dialog, Detach + id)) &&
            SendDlgItemMessageW(dialog, Type + id, CB_GETCOUNT, 0, 0) == 2;
        if (id > 0) SetDlgItemTextW(dialog, Image + id, (L"Образ " + std::to_wstring(id) + L".img").c_str());
    }
    verify(rows, "all seven target rows available");
    SendDlgItemMessageW(dialog, Type + 6, CB_SETCURSEL, 1, 0);
    SetDlgItemTextW(dialog, Image + 6, L"путь с пробелами\\диск.iso");
    SendDlgItemMessageW(dialog, Detach, BM_CLICK, 0, 0);
    verify(vm.scsiImages[0] == "data.img" && !draft.scsi, "cancel before applying leaves both models intact");
    verify(Read(dialog, draft) && draft.isa && draft.scsi && draft.cd[6] && !draft.cd[5] &&
        draft.images[0].empty() && ToWide(draft.images[6]) == L"путь с пробелами\\диск.iso",
        "read controls, detach ID 0, attach Cyrillic CD at ID 6");
    draft.Apply(vm);
    verify(vm.acpi && vm.name == "Test" && vm.hdd == "disk.ddi" && vm.sataMode == "ahci" && vm.scsi && vm.isaOnly,
        "commit changes only ISA and SCSI");
    SendDlgItemMessageW(dialog, Scsi, BM_CLICK, 0, 0);
    verify(Read(dialog, draft) && !draft.scsi && draft.images == vm.scsiImages && draft.cd == vm.scsiCd,
        "disabling adapter retains disks and types");
    DestroyWindow(dialog);
    vm.scsiImages[0] = "C:\\VM\\DISK.ddi";
    verify(ConflictingId(vm, L"C:\\VM") == 0, "reject primary disk aliased by SCSI");
    vm.scsiImages[0] = vm.scsiImages[2];
    verify(ConflictingId(vm, L"C:\\VM") == 2, "reject writable duplicate");
    vm.scsiImages[0] = vm.scsiImages[6];
    vm.scsiCd[0] = true;
    verify(ConflictingId(vm, L"C:\\VM") == -1, "allow multiple read-only CDs");
    VmConfig restored;
    std::string file = "dialog-" + std::to_string(GetCurrentProcessId()) + ".cfg";
    verify(!fs::exists(file) && vm.Save(file) && VmConfig::Load(file, restored) && restored.scsiImages == vm.scsiImages &&
        restored.scsiCd == vm.scsiCd && restored.scsi && restored.isaOnly && restored.sataMode == vm.sataMode,
        "save and reload vm.cfg with both controllers and six distinct images");
    return failures ? 1 : 0;
}
