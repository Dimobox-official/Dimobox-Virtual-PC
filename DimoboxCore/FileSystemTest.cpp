#include "FileSystemTest.h"
#include "FileSystem.h"
#include "Disk.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <vector>


static int failures = 0;


static void Check(bool ok, const char* what)
{
    std::cout
        << (ok ? "  [PASS] " : "  [FAIL] ")
        << what
        << "\n";

    if (!ok)
    {
        failures++;
    }
}



// образ как у DimoboxOS.dmb: заголовок DIMO + 1 байт программы
static void MakeImage(Disk& disk)
{
    std::vector<unsigned char> image =
    {
        'D', 'I', 'M', 'O', 1, 1, 0xFF
    };

    disk.InitMemory(image);
}



int RunFileSystemTests()
{
    std::cout << "FileSystem tests\n";

    failures = 0;


    Disk disk;

    MakeImage(disk);

    FileSystem fs;


    // монтирование пустого образа создаёт DimoFS
    Check(fs.Mount(disk) == FsResult::Ok,
        "mount creates filesystem");

    int sizeAfterMount = disk.Size();

    // программа OS не должна быть повреждена
    Check(disk.Read(6) == 0xFF,
        "OS program byte preserved");

    Check(fs.ListFiles().empty(),
        "empty list on new disk");


    // create / exists
    Check(fs.CreateFile("hello.txt") == FsResult::Ok,
        "create file");

    Check(fs.Exists("hello.txt"),
        "exists after create");

    Check(!fs.Exists("missing.txt"),
        "exists is false for missing file");

    Check(fs.CreateFile("hello.txt") == FsResult::AlreadyExists,
        "create duplicate fails");


    // пустой файл
    std::string text = "x";

    Check(fs.ReadFile("hello.txt", text) == FsResult::Ok && text.empty(),
        "read empty file");


    // обычный текст
    Check(fs.WriteFile("hello.txt", "Hello") == FsResult::Ok,
        "write plain text");

    Check(fs.ReadFile("hello.txt", text) == FsResult::Ok && text == "Hello",
        "read plain text");


    // текст с пробелами
    Check(fs.WriteFile("hello.txt", "Hello world this is DimoboxOS") == FsResult::Ok,
        "write text with spaces");

    Check(fs.ReadFile("hello.txt", text) == FsResult::Ok &&
        text == "Hello world this is DimoboxOS",
        "read text with spaces");


    // перезапись короче - не должно остаться хвоста
    Check(fs.WriteFile("hello.txt", "Hi") == FsResult::Ok &&
        fs.ReadFile("hello.txt", text) == FsResult::Ok && text == "Hi",
        "overwrite with shorter text");


    // несколько файлов
    Check(fs.WriteFile("test.txt", "second") == FsResult::Ok,
        "second file created by write");

    std::vector<std::string> names = fs.ListFiles();

    Check(names.size() == 2 && names[0] == "hello.txt" && names[1] == "test.txt",
        "list shows two files");


    // несуществующий файл
    Check(fs.ReadFile("nope.txt", text) == FsResult::NotFound,
        "read missing file -> NotFound");

    Check(fs.DeleteFile("nope.txt") == FsResult::NotFound,
        "delete missing file -> NotFound");


    // удаление
    Check(fs.DeleteFile("hello.txt") == FsResult::Ok,
        "delete file");

    Check(!fs.Exists("hello.txt"),
        "not exists after delete");

    Check(fs.ListFiles().size() == 1,
        "list after delete");


    // ошибочные имена и размеры
    std::string longName(FileSystem::MaxNameLength + 1, 'a');

    Check(fs.CreateFile(longName) == FsResult::InvalidName,
        "too long name rejected");

    Check(fs.CreateFile("bad name") == FsResult::InvalidName,
        "name with space rejected");

    Check(fs.WriteFile("big.txt", std::string(FileSystem::MaxFileSize + 1, 'z')) == FsResult::TooLarge,
        "too large file rejected");

    Check(!fs.Exists("big.txt"),
        "rejected write does not create file");


    // заполнение до лимита
    int created = (int)fs.ListFiles().size();

    for (int i = created; i < FileSystem::MaxFiles; i++)
    {
        std::string name = "f" + std::to_string(i);

        fs.CreateFile(name);
    }

    Check((int)fs.ListFiles().size() == FileSystem::MaxFiles,
        "fill to 32 files");

    Check(fs.CreateFile("overflow") == FsResult::DiskFull,
        "33rd file rejected");

    Check(fs.WriteFile("overflow", "x") == FsResult::DiskFull,
        "write of new file rejected when table full");


    // персистентность: повторное монтирование того же образа
    FileSystem again;

    Check(again.Mount(disk) == FsResult::Ok &&
        again.Exists("test.txt") &&
        again.ReadFile("test.txt", text) == FsResult::Ok && text == "second",
        "data survives remount");

    Check(disk.Size() == sizeAfterMount,
        "image size stable");

    Check(disk.Read(6) == 0xFF,
        "OS program byte still preserved");


    // сохранение в реальный файл: Save -> новый Disk::Load -> Mount
    const char* imagePath = "dimofs_selftest.dmb";

    {
        Disk file;

        MakeImage(file);

        FileSystem writer;

        Check(writer.Mount(file) == FsResult::Ok,
            "file image: mount");

        Check(writer.WriteFile("keep.txt", "Survives restart 123") == FsResult::Ok,
            "file image: write saved to disk");

        // сохраняем образ как настоящий DimoboxOS.dmb
        std::ofstream out(imagePath, std::ios::binary);

        out.write(
            reinterpret_cast<const char*>(file.Data()),
            file.Size()
        );
    }

    {
        Disk reloaded;

        Check(reloaded.Load(imagePath),
            "file image: load from disk");

        FileSystem reader;

        std::string content;

        Check(reader.Mount(reloaded) == FsResult::Ok &&
            reader.ReadFile("keep.txt", content) == FsResult::Ok &&
            content == "Survives restart 123",
            "file image: data survives restart");

        Check(reloaded.Read(6) == 0xFF,
            "file image: OS program intact");
    }

    std::remove(imagePath);


    std::cout
        << (failures == 0 ? "All tests passed.\n" : "Tests FAILED.\n");

    return failures;
}
