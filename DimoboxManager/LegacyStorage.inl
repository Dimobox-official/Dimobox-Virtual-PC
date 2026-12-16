// Черновик живёт до закрытия настроек. Отмена любого из двух окон не меняет vm.cfg.
struct LegacyStorage
{
    bool isa = false, scsi = false;
    std::array<std::string, 7> images;
    std::array<bool, 7> cd{};

    void Apply(VmConfig& vm) const
    {
        vm.isaOnly = isa;
        vm.scsi = scsi;
        vm.scsiImages = images;
        vm.scsiCd = cd;
    }

    std::wstring Caption() const
    {
        if (!scsi) return isa ? L"ISA • SCSI …" : L"ISA / SCSI …";
        int count = 0;
        for (const auto& image : images) if (!image.empty()) ++count;
        return std::wstring(isa ? L"ISA + SCSI (" : L"PCI + SCSI (") + std::to_wstring(count) + L"/7) …";
    }
};

namespace LegacyDialog
{
    enum { Isa = 101, Scsi, Type = 110, Image = 120, Browse = 130, Detach = 140 };

    // Один файловый образ нельзя отдавать двум контроллерам с правом записи.
    int ConflictingId(const VmConfig& vm, const fs::path& folder)
    {
        std::vector<std::pair<fs::path, bool>> disks;
        auto remember = [&](const std::string& image, bool readOnly)
        {
            if (image.empty()) return true;
            const auto path = (folder / ToWide(image)).lexically_normal();
            for (const auto& disk : disks)
            {
                if (readOnly && disk.second) continue;
                std::error_code error;
                if (_wcsicmp(path.c_str(), disk.first.c_str()) == 0 ||
                    (path.is_absolute() && disk.first.is_absolute() && fs::equivalent(path, disk.first, error)))
                    return false;
            }
            disks.emplace_back(path, readOnly);
            return true;
        };
        remember(vm.hdd, false);
        remember(vm.floppy, false);
        remember(vm.cdrom, true);
        for (int i = 0; i < 7; ++i)
        {
            if (!remember(vm.scsiImages[i], vm.scsiCd[i])) return i;
        }
        return -1;
    }

    bool Validate(HWND owner, const VmConfig& vm, const fs::path& folder)
    {
        int id = ConflictingId(vm, folder);
        if (id < 0) return true;
        std::wstring text = L"SCSI ID " + std::to_wstring(id) + L"\n" +
            Tx(L"This image is already attached. Only read-only CD images can be shared.",
                L"Этот образ уже подключён. Повторно можно подключать только CD-ROM для чтения.",
                L"Цей образ уже під’єднано. Повторно можна під’єднати лише CD-ROM для читання.");
        MessageBoxW(owner, text.c_str(), L"SCSI", MB_OK | MB_ICONWARNING);
        return false;
    }

    // При временном отключении адаптера сохраняем выбранные образы.
    void UpdateEnabled(HWND dialog)
    {
        BOOL enabled = IsDlgButtonChecked(dialog, Scsi) == BST_CHECKED;
        for (int i = 0; i < 7; ++i)
        {
            for (int id : { Type, Image, Browse, Detach })
                EnableWindow(GetDlgItem(dialog, id + i), enabled);
        }
    }

    bool Read(HWND dialog, LegacyStorage& target)
    {
        LegacyStorage draft;
        draft.isa = IsDlgButtonChecked(dialog, Isa) == BST_CHECKED;
        draft.scsi = IsDlgButtonChecked(dialog, Scsi) == BST_CHECKED;
        for (int i = 0; i < 7; ++i)
        {
            HWND edit = GetDlgItem(dialog, Image + i);
            int type = (int)SendDlgItemMessageW(dialog, Type + i, CB_GETCURSEL, 0, 0);
            if (!edit || (type != 0 && type != 1)) return false;
            auto path = GetText(edit);
            if (path.find_first_of(L"\r\n") != std::wstring::npos) return false;
            draft.cd[i] = type == 1;
            draft.images[i] = ToUtf8(path);
        }
        target = std::move(draft);
        return true;
    }

    void Populate(HWND dialog, const LegacyStorage& draft)
    {
        auto px = [](int v) { return (int)(gScale * v + 0.5f); };
        RECT r{ 0, 0, px(648), px(430) };
        AdjustWindowRectEx(&r, GetWindowLongW(dialog, GWL_STYLE), FALSE, GetWindowLongW(dialog, GWL_EXSTYLE));
        int width = r.right - r.left, height = r.bottom - r.top, x, y;
        CenterOn(GetParent(dialog), x, y, width, height);
        SetWindowPos(dialog, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
        SetWindowTextW(dialog, Tx(L"ISA and SCSI devices", L"Устройства ISA и SCSI", L"Пристрої ISA та SCSI"));
        auto add = [&](const wchar_t* cls, int id, const wchar_t* text, int left, int top,
            int w, int h, DWORD style, DWORD ex = 0)
        {
            HWND child = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style,
                px(left), px(top), px(w), px(h), dialog, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
            SetFont(child);
            return child;
        };
        Check(add(L"BUTTON", Isa, Tx(L"ISA only (no PCI or ACPI)", L"Только ISA (без PCI и ACPI)",
            L"Лише ISA (без PCI та ACPI)"), 16, 10, 616, 24, WS_TABSTOP | BS_AUTOCHECKBOX), draft.isa);
        add(L"STATIC", -1, Tx(L"Uses IDE, VGA and one CPU. Windows 10 needs ACPI.",
            L"Включает IDE, VGA и один процессор. Для Windows 10 нужна ACPI.",
            L"Вмикає IDE, VGA й один процесор. Windows 10 потребує ACPI."),
            34, 36, 596, 22, SS_LEFT);
        Check(add(L"BUTTON", Scsi, L"SCSI   Adaptec AHA-1542A    ·    330h    /    IRQ 11    /    DMA 6    /    ID 7",
            16, 64, 616, 24, WS_TABSTOP | BS_AUTOCHECKBOX), draft.scsi);
        add(L"STATIC", -1, L"ID", 18, 98, 30, 20, SS_LEFT);
        add(L"STATIC", -1, Tx(L"Type", L"Тип", L"Тип"), 52, 98, 90, 20, SS_LEFT);
        add(L"STATIC", -1, Tx(L"Disk image", L"Образ диска", L"Образ диска"), 156, 98, 400, 20, SS_LEFT);
        for (int i = 0; i < 7; ++i)
        {
            int top = 120 + 32 * i;
            add(L"STATIC", -1, std::to_wstring(i).c_str(), 22, top + 3, 26, 20, SS_LEFT);
            HWND type = add(L"COMBOBOX", Type + i, L"", 50, top, 96, 120,
                CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL);
            FillCombo(type, { L"HDD", L"CD-ROM" }, draft.cd[i] ? 1 : 0);
            add(L"EDIT", Image + i, ToWide(draft.images[i]).c_str(), 154, top, 310, 24,
                WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE);
            add(L"BUTTON", Browse + i, Tx(L"Browse", L"Обзор", L"Огляд"), 470, top, 68, 24, WS_TABSTOP);
            add(L"BUTTON", Detach + i, Tx(L"Detach", L"Отключить", L"Від’єднати"), 544, top, 88, 24, WS_TABSTOP);
        }
        add(L"STATIC", -1, Tx(L"CD-ROM is read only. Detaching an image keeps the file.",
            L"CD-ROM доступен только для чтения. При отключении файл остаётся на диске.",
            L"CD-ROM доступний лише для читання. Після від’єднання файл лишається на диску."),
            16, 348, 616, 32, SS_LEFT);
        add(L"BUTTON", IDOK, L"OK", 424, 386, 98, 30, WS_TABSTOP | BS_DEFPUSHBUTTON);
        add(L"BUTTON", IDCANCEL, Tx(L"Cancel", L"Отмена", L"Скасувати"), 532, 386, 100, 30, WS_TABSTOP);
        UpdateEnabled(dialog);
    }

    INT_PTR CALLBACK Proc(HWND dialog, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_INITDIALOG)
        {
            SetWindowLongPtrW(dialog, DWLP_USER, lp);
            Populate(dialog, *reinterpret_cast<LegacyStorage*>(lp));
            SetFocus(GetDlgItem(dialog, Isa));
            return FALSE;
        }
        if (msg != WM_COMMAND) return FALSE;
        int id = LOWORD(wp);
        if (id == IDOK)
        {
            auto* target = reinterpret_cast<LegacyStorage*>(GetWindowLongPtrW(dialog, DWLP_USER));
            if (target && Read(dialog, *target)) EndDialog(dialog, IDOK);
            else MessageBoxW(dialog, Tx(L"Check the image paths.", L"Проверьте пути к образам.",
                L"Перевірте шляхи до образів."), L"SCSI", MB_ICONWARNING | MB_OK);
        }
        else if (id == IDCANCEL) EndDialog(dialog, IDCANCEL);
        else if (id == Scsi) UpdateEnabled(dialog);
        else if (id >= Browse && id < Browse + 7)
        {
            int i = id - Browse;
            HWND edit = GetDlgItem(dialog, Image + i);
            bool cd = SendDlgItemMessageW(dialog, Type + i, CB_GETCURSEL, 0, 0) == 1;
            auto path = GetText(edit);
            if (OpenFileDialog(dialog, path, cd ? IsoFilter : HddFilter))
            {
                if (_wcsicmp(fs::path(path).extension().c_str(), L".iso") == 0)
                    SendDlgItemMessageW(dialog, Type + i, CB_SETCURSEL, 1, 0);
                SetWindowTextW(edit, path.c_str());
            }
        }
        else if (id >= Detach && id < Detach + 7)
            SetDlgItemTextW(dialog, Image + id - Detach, L"");
        else return FALSE;
        return TRUE;
    }

    // Пустой шаблон системного диалога, элементы создаём с учётом DPI и языка.
    struct alignas(DWORD) Layout
    {
        DLGTEMPLATE header{};
        WORD menu = 0, windowClass = 0, title = 0;
        Layout() { header.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME; }
    };

    bool Show(HWND owner, LegacyStorage& draft)
    {
        Layout layout;
        INT_PTR result = DialogBoxIndirectParamW(GetModuleHandleW(nullptr), &layout.header, owner, Proc,
            reinterpret_cast<LPARAM>(&draft));
        if (result == -1) MessageBoxW(owner, Tx(L"Cannot open device settings.", L"Не удалось открыть настройки устройств.",
            L"Не вдалося відкрити параметри пристроїв."), L"ISA / SCSI", MB_ICONERROR | MB_OK);
        return result == IDOK;
    }
}
