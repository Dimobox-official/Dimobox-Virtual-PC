#pragma once

#include <cstdint>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>


// Сборщик машинного кода x86 с метками: байты пишутся вручную (как в листинге),
// переходы и адреса меток вычисляются в Finish(). Нужен для тестов PC-режима
// и для демо-диска, который эмулятор создаёт сам.
class X86Emitter
{

public:

    explicit X86Emitter(uint32_t origin) : origin(origin) {}

    uint32_t Here() const { return origin + (uint32_t)code.size(); }

    void Byte(uint8_t v) { code.push_back(v); }

    void Bytes(std::initializer_list<int> list)
    {
        for (int v : list)
        {
            code.push_back((uint8_t)v);
        }
    }

    void Word(uint16_t v)
    {
        Byte((uint8_t)v);
        Byte((uint8_t)(v >> 8));
    }

    void Dword(uint32_t v)
    {
        Word((uint16_t)v);
        Word((uint16_t)(v >> 16));
    }

    // строка без нуля в конце
    void Text(const char* s)
    {
        while (*s)
        {
            Byte((uint8_t)*s++);
        }
    }

    void Align(uint32_t n, uint8_t fill = 0)
    {
        while (Here() % n)
        {
            Byte(fill);
        }
    }

    void Fill(uint32_t untilAddress, uint8_t fill = 0)
    {
        while (Here() < untilAddress)
        {
            Byte(fill);
        }
    }

    void Label(const std::string& name) { labels[name] = Here(); }

    // ссылки на метки: относительные (от конца поля) и абсолютные
    void Rel8(const std::string& name) { Ref(name, 1, true); }
    void Rel16(const std::string& name) { Ref(name, 2, true); }
    void Rel32(const std::string& name) { Ref(name, 4, true); }
    void Abs16(const std::string& name) { Ref(name, 2, false); }
    void Abs32(const std::string& name) { Ref(name, 4, false); }

    // false — есть ссылка на неизвестную метку или переход short не достаёт
    bool Finish()
    {
        bool ok = true;

        for (const Fixup& f : fixups)
        {
            auto it = labels.find(f.label);

            if (it == labels.end())
            {
                ok = false;
                continue;
            }

            int64_t value = it->second;

            if (f.relative)
            {
                value -= (int64_t)origin + f.position + f.size;

                if (f.size == 1 && (value < -128 || value > 127))
                {
                    ok = false;
                }
            }

            for (int i = 0; i < f.size; i++)
            {
                code[f.position + i] = (uint8_t)(value >> (8 * i));
            }
        }

        return ok;
    }

    uint32_t Address(const std::string& name) const
    {
        auto it = labels.find(name);

        return it == labels.end() ? 0 : it->second;
    }

    uint32_t origin;

    std::vector<uint8_t> code;


private:

    struct Fixup
    {
        std::string label;
        size_t position;
        int size;
        bool relative;
    };

    std::map<std::string, uint32_t> labels;

    std::vector<Fixup> fixups;

    void Ref(const std::string& name, int size, bool relative)
    {
        fixups.push_back({ name, code.size(), size, relative });

        for (int i = 0; i < size; i++)
        {
            code.push_back(0);
        }
    }
};
