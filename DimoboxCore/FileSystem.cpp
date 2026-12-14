#include "FileSystem.h"
#include "Disk.h"


static const int MagicSize = 4;
static const int NameField = FileSystem::MaxNameLength + 1;
static const int EntrySize = 1 + NameField + 2;
static const int TableSize = FileSystem::MaxFiles * EntrySize;
static const int DataSize = FileSystem::MaxFiles * FileSystem::MaxFileSize;
static const int TotalSize = MagicSize + TableSize + DataSize;

static const char Magic[MagicSize] = { 'D', 'F', 'S', '1' };



FileSystem::FileSystem()
{
    disk = nullptr;

    base = 0;

    mounted = false;
}



int FileSystem::EntryOffset(int slot) const
{
    return base + MagicSize + slot * EntrySize;
}



int FileSystem::DataOffset(int slot) const
{
    return base + MagicSize + TableSize +
        slot * FileSystem::MaxFileSize;
}



FsResult FileSystem::Mount(Disk& target)
{
    disk = &target;

    mounted = false;


    // заголовок DIMO + programSize определяют начало DimoFS

    if (disk->Size() < 6 ||
        disk->Read(0) != 'D' ||
        disk->Read(1) != 'I' ||
        disk->Read(2) != 'M' ||
        disk->Read(3) != 'O')
    {
        return FsResult::IoError;
    }


    base = 6 + disk->Read(5);


    if (disk->Size() < base)
    {
        return FsResult::IoError;
    }


    bool valid = disk->Size() >= base + TotalSize;

    for (int i = 0; valid && i < MagicSize; i++)
    {
        if (disk->Read(base + i) != (unsigned char)Magic[i])
        {
            valid = false;
        }
    }


    if (valid)
    {
        mounted = true;

        return FsResult::Ok;
    }


    return Format();
}



FsResult FileSystem::Format()
{
    disk->Resize(base);

    disk->Resize(base + TotalSize);


    for (int i = 0; i < MagicSize; i++)
    {
        disk->Write(base + i, (unsigned char)Magic[i]);
    }


    mounted = true;


    return Commit();
}



FsResult FileSystem::Commit()
{
    return disk->Save() ? FsResult::Ok : FsResult::IoError;
}



bool FileSystem::SlotUsed(int slot)
{
    return disk->Read(EntryOffset(slot)) == 1;
}



std::string FileSystem::SlotName(int slot)
{
    std::string name;

    for (int i = 0; i < FileSystem::MaxNameLength; i++)
    {
        char c = (char)disk->Read(EntryOffset(slot) + 1 + i);

        if (c == 0)
        {
            break;
        }

        name += c;
    }

    return name;
}



int FileSystem::SlotSize(int slot)
{
    int offset = EntryOffset(slot) + 1 + NameField;

    int size =
        disk->Read(offset) |
        (disk->Read(offset + 1) << 8);

    // защита от повреждённой таблицы
    if (size > FileSystem::MaxFileSize)
    {
        size = FileSystem::MaxFileSize;
    }

    return size;
}



int FileSystem::FindSlot(const std::string& name)
{
    for (int i = 0; i < FileSystem::MaxFiles; i++)
    {
        if (SlotUsed(i) && SlotName(i) == name)
        {
            return i;
        }
    }

    return -1;
}



int FileSystem::FindFreeSlot()
{
    for (int i = 0; i < FileSystem::MaxFiles; i++)
    {
        if (!SlotUsed(i))
        {
            return i;
        }
    }

    return -1;
}



bool FileSystem::IsValidName(const std::string& name)
{
    if (name.empty() ||
        name.size() > (size_t)FileSystem::MaxNameLength)
    {
        return false;
    }


    for (char c : name)
    {
        bool ok =
            (c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') ||
            c == '.' || c == '_' || c == '-';

        if (!ok)
        {
            return false;
        }
    }

    return true;
}



bool FileSystem::Exists(const std::string& name)
{
    return mounted && FindSlot(name) >= 0;
}



FsResult FileSystem::CreateFile(const std::string& name)
{
    if (!mounted)
        return FsResult::NotMounted;

    if (!IsValidName(name))
        return FsResult::InvalidName;

    if (FindSlot(name) >= 0)
        return FsResult::AlreadyExists;


    int slot = FindFreeSlot();

    if (slot < 0)
        return FsResult::DiskFull;


    int entry = EntryOffset(slot);

    disk->Write(entry, 1);

    for (int i = 0; i < NameField; i++)
    {
        disk->Write(
            entry + 1 + i,
            i < (int)name.size() ? (unsigned char)name[i] : 0
        );
    }

    disk->Write(entry + 1 + NameField, 0);
    disk->Write(entry + 1 + NameField + 1, 0);


    return Commit();
}



FsResult FileSystem::WriteFile(
    const std::string& name,
    const std::string& text
)
{
    if (!mounted)
        return FsResult::NotMounted;

    if (!IsValidName(name))
        return FsResult::InvalidName;

    if (text.size() > (size_t)FileSystem::MaxFileSize)
        return FsResult::TooLarge;


    int slot = FindSlot(name);

    if (slot < 0)
    {
        // нет свободного слота - ничего не меняем
        if (FindFreeSlot() < 0)
            return FsResult::DiskFull;

        FsResult created = CreateFile(name);

        if (created != FsResult::Ok)
            return created;

        slot = FindSlot(name);
    }


    int data = DataOffset(slot);

    for (int i = 0; i < FileSystem::MaxFileSize; i++)
    {
        disk->Write(
            data + i,
            i < (int)text.size() ? (unsigned char)text[i] : 0
        );
    }


    int size = (int)text.size();

    int entry = EntryOffset(slot) + 1 + NameField;

    disk->Write(entry, (unsigned char)(size & 0xFF));
    disk->Write(entry + 1, (unsigned char)((size >> 8) & 0xFF));


    return Commit();
}



FsResult FileSystem::ReadFile(
    const std::string& name,
    std::string& out
)
{
    out.clear();

    if (!mounted)
        return FsResult::NotMounted;

    if (!IsValidName(name))
        return FsResult::InvalidName;


    int slot = FindSlot(name);

    if (slot < 0)
        return FsResult::NotFound;


    int size = SlotSize(slot);

    int data = DataOffset(slot);

    for (int i = 0; i < size; i++)
    {
        out += (char)disk->Read(data + i);
    }


    return FsResult::Ok;
}



FsResult FileSystem::DeleteFile(const std::string& name)
{
    if (!mounted)
        return FsResult::NotMounted;

    if (!IsValidName(name))
        return FsResult::InvalidName;


    int slot = FindSlot(name);

    if (slot < 0)
        return FsResult::NotFound;


    int entry = EntryOffset(slot);

    for (int i = 0; i < EntrySize; i++)
    {
        disk->Write(entry + i, 0);
    }


    int data = DataOffset(slot);

    for (int i = 0; i < FileSystem::MaxFileSize; i++)
    {
        disk->Write(data + i, 0);
    }


    return Commit();
}



std::vector<std::string> FileSystem::ListFiles()
{
    std::vector<std::string> names;

    if (!mounted)
        return names;


    for (int i = 0; i < FileSystem::MaxFiles; i++)
    {
        if (SlotUsed(i))
        {
            names.push_back(SlotName(i));
        }
    }

    return names;
}



const char* FileSystem::Describe(FsResult result)
{
    switch (result)
    {
    case FsResult::Ok:            return "OK.";
    case FsResult::NotFound:      return "File not found.";
    case FsResult::AlreadyExists: return "File already exists.";
    case FsResult::InvalidName:   return "Invalid file name (max 32 chars: a-z A-Z 0-9 . _ -).";
    case FsResult::TooLarge:      return "File too large (max 512 bytes).";
    case FsResult::DiskFull:      return "Disk full (max 32 files).";
    case FsResult::IoError:       return "Disk I/O error.";
    case FsResult::NotMounted:    return "Filesystem not mounted.";
    }

    return "Unknown error.";
}
