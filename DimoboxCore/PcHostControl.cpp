#include "PcHostControl.h"

#include <windows.h>

#include <string>


PcHostControl::~PcHostControl()
{
    Stop();
}


bool PcHostControl::Start(std::function<void(int)> handler)
{
    static const wchar_t* names[5] = { L"PowerOff", L"Reset", L"Pause", L"Media", L"Shutdown" };

    onCommand = handler;

    DWORD pid = GetCurrentProcessId();

    for (int i = 0; i < 5; i++)
    {
        std::wstring name = L"Local\\DimoboxCore." + std::to_wstring(pid) + L"." + names[i];

        events[i] = CreateEventW(nullptr, FALSE, FALSE, name.c_str());

        if (!events[i])
        {
            Stop();
            return false;
        }
    }

    running = true;

    worker = std::thread([this]()
        {
            while (running)
            {
                DWORD result = WaitForMultipleObjects(5, (HANDLE*)events, FALSE, 200);

                if (result < WAIT_OBJECT_0 + 5 && onCommand)
                {
                    onCommand((int)(result - WAIT_OBJECT_0));
                }
            }
        });

    return true;
}


void PcHostControl::Stop()
{
    running = false;

    if (worker.joinable())
    {
        worker.join();
    }

    for (void*& e : events)
    {
        if (e)
        {
            CloseHandle((HANDLE)e);
            e = nullptr;
        }
    }
}
