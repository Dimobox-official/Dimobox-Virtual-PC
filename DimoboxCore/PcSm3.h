#pragma once

#include <cstdint>
#include <vector>


// Шейдеры Direct3D 9 (vs_1_1 … vs_3_0, ps_2_0 … ps_3_0) — разбор байткода и исполнение на процессоре хоста.
// Нужны SVGA3D (VGPU9: шейдеры приходят от Mesa svga, Mesa9x, драйверов VMware) и позже d3d9 гостя.
// Формат токенов — открытая документация D3D9 DDI (d3d9types.h)
namespace Sm3
{
    struct Vec4
    {
        float x = 0, y = 0, z = 0, w = 0;

        float& operator[](int i) { return (&x)[i]; }
        float operator[](int i) const { return (&x)[i]; }
    };

    // регистр-операнд
    struct Param
    {
        uint8_t type = 0;           // D3DSPR_*
        uint16_t reg = 0;
        uint8_t swizzle = 0xE4;     // по 2 бита на x,y,z,w
        uint8_t modifier = 0;       // D3DSPSM_* (источник) или маска записи (приёмник)
        uint8_t dstMod = 0;         // насыщение и т.п. (приёмник)
        int8_t shift = 0;           // сдвиг результата: 1 _x2, 2 _x4, 3 _x8, -1 _d2, -2 _d4, -3 _d8 (ps 1.x)
        bool relative = false;      // индекс + a0.x / aL
        uint8_t relType = 0, relComp = 0;
    };

    struct Instr
    {
        uint16_t op = 0;
        uint8_t control = 0;        // сравнение IFC/SETP/BREAKC, флаги TEXLD
        uint8_t srcCount = 0;
        bool hasDst = false;
        bool predicated = false;
        Param dst;
        Param src[4];
        uint32_t jump = 0;          // ELSE/ENDIF/ENDREP/ENDLOOP — куда переходить
    };

    struct Decl
    {
        uint8_t type = 0;           // регистр (вход/выход/сэмплер)
        uint16_t reg = 0;
        uint8_t usage = 0, index = 0, mask = 0xF;
        uint8_t texture = 0;        // для сэмплера: 2 — 2D, 3 — куб, 4 — объём
    };

    struct Shader
    {
        bool pixel = false;
        int major = 0, minor = 0;
        std::vector<Instr> code;
        std::vector<Decl> decls;

        // DEF/DEFI/DEFB внутри шейдера
        struct DefF { uint16_t reg; Vec4 v; };
        struct DefI { uint16_t reg; int v[4]; };
        struct DefB { uint16_t reg; bool v; };
        std::vector<DefF> defF;
        std::vector<DefI> defI;
        std::vector<DefB> defB;

        bool Parse(const uint32_t* tokens, size_t count);
    };

    // выборка текстуры: сэмплер, координаты, уровень детализации (texldl) или смещение (texldb)
    using SampleFn = Vec4 (*)(void* user, int sampler, const Vec4& coord, float lod, int mode);

    struct Env
    {
        Vec4 v[16];                 // входы
        Vec4 o[16];                 // выходы VS 3.0 (o#), для старых VS — oPos, oD, oT разложены по своим номерам
        Vec4 oPos, oFog, oPts;
        Vec4 oD[2], oT[8];
        Vec4 oC[4];
        float oDepth = 0;
        bool depthWritten = false;
        bool discard = false;
        Vec4 vPos;                  // ps: координаты точки
        float vFace = 1;
        Vec4 t[8];                  // ps 1.x-2.0: текстурные координаты t#

        const Vec4* c = nullptr;    // константы float (вне шейдера)
        uint32_t cCount = 0;
        const int (*ci)[4] = nullptr;
        const bool* cb = nullptr;

        SampleFn sample = nullptr;
        void* user = nullptr;
    };

    // выполнить шейдер (Env.v и константы заполнены)
    void Run(const Shader& s, Env& e);
}
