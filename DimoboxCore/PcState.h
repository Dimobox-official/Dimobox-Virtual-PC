#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <type_traits>
#include <vector>

#include <type_traits>
#include <utility>

// простые данные для снимка: тривиально копируемые типы и пары из них (std::pair в libc++ не тривиально копируемая)
template<class T> struct PcPlainData : std::bool_constant<std::is_trivially_copyable_v<T>> {};
template<class A, class B> struct PcPlainData<std::pair<A, B>> : std::bool_constant<std::is_trivially_copyable_v<A> && std::is_trivially_copyable_v<B>> {};


// Снимок состояния машины: один и тот же код State() у каждого устройства и пишет, и читает поля.
// Отметки времени устройств (часы хоста) при загрузке сдвигаются, чтобы таймеры продолжили с того же места.
class PcState
{

public:

    bool saving = true;

    std::vector<uint8_t> data;

    // файл снимка: писать и читать прямо в него, без буфера в памяти размером с ОЗУ гостя (на телефоне
    // гигабайтный буфер вдобавок к ОЗУ машины — и Android убивает приложение посреди сохранения)
    FILE* file = nullptr;
    uint64_t fileSize = 0;

    uint64_t pos = 0;

    // false — данных не хватило или метка раздела не совпала
    bool ok = true;

    // версия формата снимка (при загрузке — из файла)
    uint32_t version = 0;

    // сдвиг часов: steady_clock в микросекундах (APIC, HPET, звук) и часы таймера PIT
    double usShift = 0;

    int64_t pitShift = 0;


    // при загрузке: сколько байт ещё не прочитано
    uint64_t Left() const { return (file ? fileSize : data.size()) - pos; }

    void Bytes(void* p, size_t n)
    {
        if (saving)
        {
            if (file)
            {
                if (std::fwrite(p, 1, n, file) != n)
                {
                    ok = false;
                }

                return;
            }

            const uint8_t* b = static_cast<const uint8_t*>(p);

            data.insert(data.end(), b, b + n);
            return;
        }

        if (!ok || n > Left())
        {
            ok = false;
            return;
        }

        if (file)
        {
            if (std::fread(p, 1, n, file) != n)
            {
                ok = false;
                return;
            }
        }
        else
        {
            std::memcpy(p, data.data() + pos, n);
        }

        pos += n;
    }

    template<class T>
    void Pod(T& v)
    {
        static_assert(PcPlainData<T>::value, "only plain data");

        Bytes(&v, sizeof(v));
    }

    template<class T>
    void Atomic(std::atomic<T>& a)
    {
        T v = a.load();

        Pod(v);

        if (!saving && ok)
        {
            a = v;
        }
    }

    // отметка времени steady_clock (мкс)
    void Time(double& us)
    {
        Pod(us);

        if (!saving)
        {
            us += usShift;
        }
    }

    void Str(std::string& s)
    {
        uint32_t n = (uint32_t)s.size();

        Pod(n);

        if (!saving)
        {
            if (!ok || n > Left())
            {
                ok = false;
                return;
            }

            s.resize(n);
        }

        Bytes(s.data(), n);
    }

    template<class T>
    void Vec(std::vector<T>& v)
    {
        static_assert(PcPlainData<T>::value, "only plain data");

        uint32_t n = (uint32_t)v.size();

        Pod(n);

        if (!saving)
        {
            if (!ok || (uint64_t)n * sizeof(T) > Left())
            {
                ok = false;
                return;
            }

            v.resize(n);
        }

        if (n)
        {
            Bytes(v.data(), (size_t)n * sizeof(T));
        }
    }

    template<class T>
    void Deque(std::deque<T>& d)
    {
        std::vector<T> v(d.begin(), d.end());

        Vec(v);

        if (!saving && ok)
        {
            d.assign(v.begin(), v.end());
        }
    }

    // метка раздела: при загрузке проверяет, что разделы идут в том же порядке
    void Tag(uint32_t tag)
    {
        uint32_t v = tag;

        Pod(v);

        if (!saving && v != tag)
        {
            ok = false;
        }
    }

    // при загрузке: следующая метка раздела равна tag? (ничего не читает; для разделов, которых может не быть)
    bool PeekTag(uint32_t tag)
    {
        uint32_t v = 0;

        if (saving || !ok || Left() < sizeof(v))
        {
            return false;
        }

        if (file)
        {
            size_t got = std::fread(&v, 1, sizeof(v), file);

            std::fseek(file, -(long)got, SEEK_CUR);

            if (got != sizeof(v))
            {
                v = 0;
            }
        }
        else
        {
            std::memcpy(&v, data.data() + pos, sizeof(v));
        }

        return v == tag;
    }

    // память страницами по 4 КБ: нулевые не пишутся
    void Memory(uint8_t* p, uint64_t size);
};
