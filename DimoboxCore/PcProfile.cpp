#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <mmsystem.h>

#include "PcProfile.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winmm.lib")


// Простой профилировщик для разработки: другой поток раз в ~0,5 мс останавливает рабочий поток,
// читает RIP и в конце печатает функции, где чаще всего оказывался процессор хоста.
void ProfileRun(const std::function<void()>& work, int top)
{
    HANDLE process = GetCurrentProcess();

    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(process, nullptr, TRUE);

    timeBeginPeriod(1);

    std::atomic<bool> done{ false };

    HANDLE target = nullptr;

    std::thread worker([&]
        {
            work();
            done = true;
        });

    DuplicateHandle(process, (HANDLE)worker.native_handle(), process, &target,
        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0);

    std::map<DWORD64, int> samples;
    int total = 0;

    while (!done)
    {
        Sleep(0);
        std::this_thread::sleep_for(std::chrono::microseconds(500));

        if (!profileGate || SuspendThread(target) == (DWORD)-1)
        {
            continue;
        }

        CONTEXT ctx{};

        ctx.ContextFlags = CONTEXT_CONTROL;

        bool ok = GetThreadContext(target, &ctx) != FALSE;

        // память выделяется только после продолжения потока (иначе можно застрять на блокировке кучи)
        ResumeThread(target);

        if (ok)
        {
#ifdef _M_X64
            samples[ctx.Rip]++;
#else
            samples[ctx.Eip]++;
#endif
            total++;
        }
    }

    worker.join();
    CloseHandle(target);

    // по функциям
    std::map<std::string, int> byFunction;

    alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256];

    for (const auto& s : samples)
    {
        SYMBOL_INFO* symbol = (SYMBOL_INFO*)buffer;

        std::memset(buffer, 0, sizeof(buffer));
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 255;

        DWORD64 displacement = 0;

        std::string name = SymFromAddr(process, s.first, &displacement, symbol) ? symbol->Name : "?";

        byFunction[name] += s.second;
    }

    std::vector<std::pair<int, std::string>> list;

    for (const auto& f : byFunction)
    {
        list.push_back({ f.second, f.first });
    }

    std::sort(list.rbegin(), list.rend());

    std::printf("profile: %d samples\n", total);

    for (int i = 0; i < (int)list.size() && i < top; i++)
    {
        std::printf("%6.1f%%  %s\n", 100.0 * list[i].first / std::max(1, total), list[i].second.c_str());
    }

    // по строкам исходника (нужен PDB): где внутри функций
    std::map<std::string, int> byLine;

    for (const auto& s : samples)
    {
        IMAGEHLP_LINE64 line{};
        DWORD offset = 0;

        line.SizeOfStruct = sizeof(line);

        if (SymGetLineFromAddr64(process, s.first, &offset, &line))
        {
            const char* file = std::strrchr(line.FileName, '\\');

            byLine[std::string(file ? file + 1 : line.FileName) + ":" + std::to_string(line.LineNumber)] += s.second;
        }
    }

    std::vector<std::pair<int, std::string>> lines;

    for (const auto& l : byLine)
    {
        lines.push_back({ l.second, l.first });
    }

    std::sort(lines.rbegin(), lines.rend());

    std::printf("hot lines:\n");

    for (int i = 0; i < (int)lines.size() && i < 60; i++)
    {
        std::printf("%6.1f%%  %s\n", 100.0 * lines[i].first / std::max(1, total), lines[i].second.c_str());
    }

    SymCleanup(process);

    timeEndPeriod(1);
}
