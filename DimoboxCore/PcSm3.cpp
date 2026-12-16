#include "PcSm3.h"
#include <algorithm>
#include <cmath>
#include <cstring>


namespace Sm3
{
    namespace
    {
        enum : uint8_t
        {
            RegTemp = 0, RegInput = 1, RegConst = 2, RegAddr = 3, RegRastOut = 4, RegAttrOut = 5, RegOutput = 6,
            RegConstInt = 7, RegColorOut = 8, RegDepthOut = 9, RegSampler = 10, RegConstBool = 14, RegLoop = 15,
            RegMisc = 17, RegLabel = 18, RegPredicate = 19,
        };

        enum : uint16_t
        {
            OpNop = 0, OpMov = 1, OpAdd = 2, OpSub = 3, OpMad = 4, OpMul = 5, OpRcp = 6, OpRsq = 7, OpDp3 = 8, OpDp4 = 9,
            OpMin = 10, OpMax = 11, OpSlt = 12, OpSge = 13, OpExp = 14, OpLog = 15, OpLit = 16, OpDst = 17, OpLrp = 18,
            OpFrc = 19, OpM4x4 = 20, OpM4x3 = 21, OpM3x4 = 22, OpM3x3 = 23, OpM3x2 = 24, OpCall = 25, OpCallNz = 26,
            OpLoop = 27, OpRet = 28, OpEndLoop = 29, OpLabel = 30, OpDcl = 31, OpPow = 32, OpCrs = 33, OpSgn = 34,
            OpAbs = 35, OpNrm = 36, OpSinCos = 37, OpRep = 38, OpEndRep = 39, OpIf = 40, OpIfc = 41, OpElse = 42,
            OpEndIf = 43, OpBreak = 44, OpBreakC = 45, OpMova = 46, OpDefB = 47, OpDefI = 48, OpTexCoord = 64, OpTexKill = 65,
            OpTex = 66, OpExpp = 78, OpLogp = 79, OpCnd = 80, OpDef = 81, OpCmp = 88, OpDp2Add = 90, OpDsx = 91,
            OpDsy = 92, OpTexLdd = 93, OpSetp = 94, OpTexLdl = 95, OpBreakP = 96, OpPhase = 0xFFFD,
            OpComment = 0xFFFE, OpEnd = 0xFFFF,
        };

        bool NoDst(uint16_t op)
        {
            switch (op)
            {
            case OpNop: case OpCall: case OpCallNz: case OpLoop: case OpRet: case OpEndLoop: case OpLabel: case OpRep:
            case OpEndRep: case OpIf: case OpIfc: case OpElse: case OpEndIf: case OpBreak: case OpBreakC:
            case OpBreakP: case OpTexKill:
                return true;
            default:
                return false;
            }
        }

        uint8_t TypeOf(uint32_t t)
        {
            return (uint8_t)(((t >> 28) & 7) | ((t >> 8) & 0x18));
        }
    }


    bool Shader::Parse(const uint32_t* tok, size_t count)
    {
        if (count < 2)
        {
            return false;
        }

        uint32_t version = tok[0];

        if ((version >> 16) != 0xFFFE && (version >> 16) != 0xFFFF)
        {
            return false;
        }

        pixel = (version >> 16) == 0xFFFF;
        major = (version >> 8) & 0xFF;
        minor = version & 0xFF;
        code.clear();
        decls.clear();
        defF.clear();
        defI.clear();
        defB.clear();

        std::vector<uint32_t> stack;
        size_t i = 1;

        while (i < count)
        {
            uint32_t t = tok[i];
            uint16_t op = (uint16_t)(t & 0xFFFF);

            if (op == OpEnd)
            {
                break;
            }

            if (op == OpComment)
            {
                i += 1 + ((t >> 16) & 0x7FFF);
                continue;
            }

            if (op == OpPhase)
            {
                i++;
                continue;
            }

            // длина: SM2+ — в токене, SM1 — все следующие токены-параметры (бит 31)
            size_t len = 0;

            if (major >= 2)
            {
                len = (t >> 24) & 0xF;
            }
            else if (op == OpDef)
            {
                len = 5;
            }
            else
            {
                while (i + 1 + len < count && (tok[i + 1 + len] & 0x80000000u))
                {
                    len++;
                }
            }

            const uint32_t* p = tok + i + 1;

            if (i + 1 + len > count)
            {
                return false;
            }

            i += 1 + len;

            if (op == OpDcl)
            {
                if (len < 2)
                {
                    continue;
                }

                Decl d;
                d.type = TypeOf(p[1]);
                d.reg = (uint16_t)(p[1] & 0x7FF);
                d.mask = (uint8_t)((p[1] >> 16) & 0xF);
                d.usage = (uint8_t)(p[0] & 0x1F);
                d.index = (uint8_t)((p[0] >> 16) & 0xF);
                d.texture = (uint8_t)((p[0] >> 27) & 0xF);
                decls.push_back(d);
                continue;
            }

            if (op == OpDef && len >= 5)
            {
                DefF d;
                d.reg = (uint16_t)(p[0] & 0x7FF);
                std::memcpy(&d.v, p + 1, 16);
                defF.push_back(d);
                continue;
            }

            if (op == OpDefI && len >= 5)
            {
                DefI d;
                d.reg = (uint16_t)(p[0] & 0x7FF);
                std::memcpy(d.v, p + 1, 16);
                defI.push_back(d);
                continue;
            }

            if (op == OpDefB && len >= 2)
            {
                defB.push_back(DefB{ (uint16_t)(p[0] & 0x7FF), p[1] != 0 });
                continue;
            }

            Instr in;
            in.op = op;
            in.control = (uint8_t)((t >> 16) & 0xFF);
            in.predicated = (t >> 28) & 1;

            size_t k = 0;

            auto readSrc = [&](Param& s)
            {
                uint32_t v = p[k++];
                s.type = TypeOf(v);
                s.reg = (uint16_t)(v & 0x7FF);
                s.swizzle = (uint8_t)((v >> 16) & 0xFF);
                s.modifier = (uint8_t)((v >> 24) & 0xF);
                s.relative = (v >> 13) & 1;

                if (s.relative)
                {
                    if (major >= 2)
                    {
                        if (k < len)
                        {
                            uint32_t r = p[k++];
                            s.relType = TypeOf(r);
                            s.relComp = (uint8_t)((r >> 16) & 3);
                        }
                    }
                    else
                    {
                        s.relType = RegAddr;
                        s.relComp = 0;
                    }
                }
            };

            if (!NoDst(op) && k < len)
            {
                uint32_t v = p[k++];
                in.hasDst = true;
                in.dst.type = TypeOf(v);
                in.dst.reg = (uint16_t)(v & 0x7FF);
                in.dst.modifier = (uint8_t)((v >> 16) & 0xF);
                in.dst.dstMod = (uint8_t)((v >> 20) & 0xF);
                in.dst.shift = (int8_t)((v >> 24) & 0xF);

                if (in.dst.shift > 7)
                {
                    in.dst.shift = (int8_t)(in.dst.shift - 16);
                }
                in.dst.relative = (v >> 13) & 1;

                if (in.dst.relative && major >= 2 && k < len)
                {
                    uint32_t r = p[k++];
                    in.dst.relType = TypeOf(r);
                    in.dst.relComp = (uint8_t)((r >> 16) & 3);
                }
            }

            // texldd занимает все четыре src. Для этой инструкции без
            // переходов храним в jump выбор каналов p0 и модификатор NOT.
            Param pred;

            if (in.predicated && k < len)
            {
                readSrc(pred);
            }

            while (k < len && in.srcCount < (op == OpTexLdd ? 4 : 3))
            {
                readSrc(in.src[in.srcCount++]);
            }

            if (in.predicated)
            {
                if (in.srcCount == 4) in.jump = pred.swizzle | (uint32_t(pred.modifier) << 8);
                else in.src[3] = pred;
            }
            if (op == OpTexKill && in.srcCount)
            {
                // Токен приёмника: 0x0F означает маску xyzw, а не swizzle wwxx.
                in.src[0].swizzle = 0xE4;
                in.src[0].modifier = 0;
            }

            // переходы ветвлений и циклов
            uint32_t at = (uint32_t)code.size();

            switch (op)
            {
            case OpIf: case OpIfc: case OpRep: case OpLoop:
                stack.push_back(at);
                break;

            case OpElse:
                if (!stack.empty())
                {
                    code[stack.back()].jump = at;
                    stack.back() = at;
                }
                break;

            case OpEndIf: case OpEndRep: case OpEndLoop:
                if (!stack.empty())
                {
                    uint32_t open = stack.back();
                    stack.pop_back();
                    code[open].jump = at;
                    in.jump = open;
                }
                break;

            default:
                break;
            }

            code.push_back(in);
        }

        return true;
    }


    namespace
    {
        struct Machine
        {
            const Shader& s;
            Env& e;
            Vec4 r[32];
            int a0[4] = {};
            int aL = 0;
            bool p0[4] = {};
            Vec4 zero;

            Machine(const Shader& shader, Env& env) : s(shader), e(env) {}

            int Index(const Param& p) const
            {
                int i = p.reg;

                if (p.relative)
                {
                    i += p.relType == RegLoop ? aL : a0[p.relComp];
                }

                return i;
            }

            Vec4 ConstF(int i) const
            {
                for (const auto& d : s.defF)
                {
                    if (d.reg == i)
                    {
                        return d.v;
                    }
                }

                return e.c && i >= 0 && (uint32_t)i < e.cCount ? e.c[i] : Vec4{};
            }

            void ConstI(int i, int out[4]) const
            {
                for (const auto& d : s.defI)
                {
                    if (d.reg == i)
                    {
                        std::memcpy(out, d.v, 16);
                        return;
                    }
                }

                if (e.ci && i >= 0 && i < 16)
                {
                    std::memcpy(out, e.ci[i], 16);
                }
                else
                {
                    out[0] = out[1] = out[2] = out[3] = 0;
                }
            }

            bool ConstB(int i) const
            {
                for (const auto& d : s.defB)
                {
                    if (d.reg == i)
                    {
                        return d.v;
                    }
                }

                return e.cb && i >= 0 && i < 16 ? e.cb[i] : false;
            }

            Vec4* Reg(uint8_t type, int i)
            {
                if (i < 0) return nullptr;
                switch (type)
                {
                case RegTemp: return i < 32 ? &r[i] : nullptr;
                case RegInput: return i < 16 ? &e.v[i] : nullptr;
                case RegAddr: return s.pixel ? (i < 8 ? &e.t[i] : nullptr) : nullptr;
                case RegRastOut: return i == 0 ? &e.oPos : i == 1 ? &e.oFog : &e.oPts;
                case RegAttrOut: return i < 2 ? &e.oD[i] : nullptr;
                case RegOutput: return s.major >= 3 ? (i < 16 ? &e.o[i] : nullptr) : (i < 8 ? &e.oT[i] : nullptr);
                case RegColorOut: return i < 4 ? &e.oC[i] : nullptr;
                case RegMisc: return i == 0 ? &e.vPos : nullptr;
                default: return nullptr;
                }
            }

            Vec4 Read(const Param& p)
            {
                int i = Index(p);
                Vec4 v;

                switch (p.type)
                {
                case RegConst:
                    v = ConstF(i);
                    break;

                case RegConstInt:
                {
                    int q[4];
                    ConstI(i, q);
                    v = Vec4{ (float)q[0], (float)q[1], (float)q[2], (float)q[3] };
                    break;
                }

                case RegConstBool:
                    v.x = v.y = v.z = v.w = ConstB(i) ? 1.0f : 0.0f;
                    break;

                case RegAddr:
                    if (!s.pixel)
                    {
                        v = Vec4{ (float)a0[0], (float)a0[1], (float)a0[2], (float)a0[3] };
                        break;
                    }
                    [[fallthrough]];

                default:
                    if (p.type == RegLoop)
                    {
                        v.x = v.y = v.z = v.w = (float)aL;
                    }
                    else if (p.type == RegMisc && i == 1)
                    {
                        v.x = v.y = v.z = v.w = e.vFace;
                    }
                    else if (p.type == RegPredicate)
                    {
                        v = Vec4{ (float)p0[0], (float)p0[1], (float)p0[2], (float)p0[3] };
                    }
                    else if (Vec4* q = Reg(p.type, i))
                    {
                        v = *q;
                    }
                    break;
                }

                Vec4 o;

                for (int c = 0; c < 4; c++)
                {
                    o[c] = v[(p.swizzle >> (c * 2)) & 3];
                }

                switch (p.modifier)
                {
                case 1: for (int c = 0; c < 4; c++) o[c] = -o[c]; break;
                case 2: for (int c = 0; c < 4; c++) o[c] = o[c] - 0.5f; break;
                case 3: for (int c = 0; c < 4; c++) o[c] = 0.5f - o[c]; break;
                case 4: for (int c = 0; c < 4; c++) o[c] = 2 * o[c] - 1; break;
                case 5: for (int c = 0; c < 4; c++) o[c] = 1 - 2 * o[c]; break;
                case 6: for (int c = 0; c < 4; c++) o[c] = 1 - o[c]; break;
                case 7: for (int c = 0; c < 4; c++) o[c] = 2 * o[c]; break;
                case 8: for (int c = 0; c < 4; c++) o[c] = -2 * o[c]; break;
                case 9: if (o.z != 0) { o.x /= o.z; o.y /= o.z; } break;
                case 10: if (o.w != 0) { o.x /= o.w; o.y /= o.w; } break;
                case 11: for (int c = 0; c < 4; c++) o[c] = std::fabs(o[c]); break;
                case 12: for (int c = 0; c < 4; c++) o[c] = -std::fabs(o[c]); break;
                case 13: for (int c = 0; c < 4; c++) o[c] = o[c] != 0 ? 0.0f : 1.0f; break;
                default: break;
                }

                return o;
            }

            void Write(const Instr& in, const Vec4& value)
            {
                const Param& d = in.dst;
                Vec4 v = value;

                if (d.shift)
                {
                    const float k = d.shift > 0 ? (float)(1 << d.shift) : 1.0f / (float)(1 << -d.shift);

                    for (int c = 0; c < 4; c++)
                    {
                        v[c] *= k;
                    }
                }

                if (d.dstMod & 1)
                {
                    for (int c = 0; c < 4; c++)
                    {
                        v[c] = std::clamp(v[c], 0.0f, 1.0f);
                    }
                }

                uint8_t mask = d.modifier;

                if (in.predicated)
                {
                    uint8_t swizzle = in.srcCount == 4 ? uint8_t(in.jump) : in.src[3].swizzle;
                    bool invert = in.srcCount == 4 ? (in.jump >> 8) == 13 : in.src[3].modifier == 13;

                    for (int c = 0; c < 4; c++)
                    {
                        bool on = p0[(swizzle >> (c * 2)) & 3];

                        if (invert)
                        {
                            on = !on;
                        }

                        if (!on)
                        {
                            mask &= (uint8_t)~(1 << c);
                        }
                    }
                }

                int i = Index(d);

                if (d.type == RegAddr && !s.pixel)
                {
                    for (int c = 0; c < 4; c++)
                    {
                        if (mask & (1 << c))
                        {
                            a0[c] = in.op == OpMova ? (int)std::lround(v[c]) : (int)std::floor(v[c]);
                        }
                    }
                    return;
                }

                if (d.type == RegPredicate)
                {
                    for (int c = 0; c < 4; c++)
                    {
                        if (mask & (1 << c))
                        {
                            p0[c] = v[c] != 0;
                        }
                    }
                    return;
                }

                if (d.type == RegDepthOut)
                {
                    e.oDepth = v.x;
                    e.depthWritten = true;
                    return;
                }

                if (Vec4* q = Reg(d.type, i))
                {
                    for (int c = 0; c < 4; c++)
                    {
                        if (mask & (1 << c))
                        {
                            (*q)[c] = v[c];
                        }
                    }
                }
            }

            static float Dot(const Vec4& a, const Vec4& b, int n)
            {
                float s = 0;

                for (int c = 0; c < n; c++)
                {
                    s += a[c] * b[c];
                }

                return s;
            }

            static Vec4 Splat(float f)
            {
                return Vec4{ f, f, f, f };
            }

            bool Compare(int op, float a, float b) const
            {
                switch (op)
                {
                case 1: return a > b;
                case 2: return a == b;
                case 3: return a >= b;
                case 4: return a < b;
                case 5: return a != b;
                case 6: return a <= b;
                default: return false;
                }
            }

            void Execute()
            {
                struct Loop { uint32_t start; int count; int step; int savedAL; bool isLoop; };
                Loop loops[8];
                int depth = 0;
                const auto& code = s.code;
                uint32_t steps = 0;

                for (uint32_t pc = 0; pc < code.size(); pc++)
                {
                    // защита от бесконечных циклов
                    if (++steps > 200000)
                    {
                        return;
                    }

                    const Instr& in = code[pc];

                    switch (in.op)
                    {
                    case OpNop:
                        break;

                    case OpMov: case OpMova: Write(in, Read(in.src[0])); break;
                    case OpAdd: { Vec4 a = Read(in.src[0]), b = Read(in.src[1]); Write(in, { a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w }); break; }
                    case OpSub: { Vec4 a = Read(in.src[0]), b = Read(in.src[1]); Write(in, { a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w }); break; }
                    case OpMul: { Vec4 a = Read(in.src[0]), b = Read(in.src[1]); Write(in, { a.x * b.x, a.y * b.y, a.z * b.z, a.w * b.w }); break; }

                    case OpMad:
                    {
                        Vec4 a = Read(in.src[0]), b = Read(in.src[1]), c = Read(in.src[2]);
                        Write(in, { a.x * b.x + c.x, a.y * b.y + c.y, a.z * b.z + c.z, a.w * b.w + c.w });
                        break;
                    }

                    case OpRcp: { float f = Read(in.src[0]).w; Write(in, Splat(f == 0 ? INFINITY : 1.0f / f)); break; }
                    case OpRsq: { float f = std::fabs(Read(in.src[0]).w); Write(in, Splat(f == 0 ? INFINITY : 1.0f / std::sqrt(f))); break; }
                    case OpDp3: Write(in, Splat(Dot(Read(in.src[0]), Read(in.src[1]), 3))); break;
                    case OpDp4: Write(in, Splat(Dot(Read(in.src[0]), Read(in.src[1]), 4))); break;

                    case OpMin: case OpMax: case OpSlt: case OpSge:
                    {
                        Vec4 a = Read(in.src[0]), b = Read(in.src[1]), o;

                        for (int c = 0; c < 4; c++)
                        {
                            o[c] = in.op == OpMin ? std::min(a[c], b[c]) : in.op == OpMax ? std::max(a[c], b[c]) :
                                in.op == OpSlt ? (a[c] < b[c] ? 1.0f : 0.0f) : (a[c] >= b[c] ? 1.0f : 0.0f);
                        }

                        Write(in, o);
                        break;
                    }

                    case OpExp: case OpExpp: Write(in, Splat(std::exp2(Read(in.src[0]).w))); break;
                    case OpLog: case OpLogp: { float f = std::fabs(Read(in.src[0]).w); Write(in, Splat(f == 0 ? -INFINITY : std::log2(f))); break; }

                    case OpLit:
                    {
                        Vec4 a = Read(in.src[0]);
                        float p = std::clamp(a.w, -127.9961f, 127.9961f);
                        Write(in, { 1.0f, std::max(a.x, 0.0f), a.x > 0 && a.y > 0 ? std::pow(a.y, p) : 0.0f, 1.0f });
                        break;
                    }

                    case OpDst: { Vec4 a = Read(in.src[0]), b = Read(in.src[1]); Write(in, { 1.0f, a.y * b.y, a.z, b.w }); break; }

                    case OpLrp:
                    {
                        Vec4 a = Read(in.src[0]), b = Read(in.src[1]), c = Read(in.src[2]), o;

                        for (int k = 0; k < 4; k++)
                        {
                            o[k] = a[k] * (b[k] - c[k]) + c[k];
                        }

                        Write(in, o);
                        break;
                    }

                    case OpFrc: { Vec4 a = Read(in.src[0]), o; for (int c = 0; c < 4; c++) o[c] = a[c] - std::floor(a[c]); Write(in, o); break; }

                    case OpM4x4: case OpM4x3: case OpM3x4: case OpM3x3: case OpM3x2:
                    {
                        Vec4 a = Read(in.src[0]), o;
                        int n = (in.op == OpM4x4 || in.op == OpM4x3) ? 4 : 3;
                        int rows = in.op == OpM4x4 || in.op == OpM3x4 ? 4 : in.op == OpM3x2 ? 2 : 3;

                        for (int k = 0; k < rows; k++)
                        {
                            Param m = in.src[1];
                            m.reg = (uint16_t)(m.reg + k);
                            o[k] = Dot(a, Read(m), n);
                        }

                        Write(in, o);
                        break;
                    }

                    case OpPow:
                    {
                        float a = std::fabs(Read(in.src[0]).w), b = Read(in.src[1]).w;
                        Write(in, Splat(std::pow(a, b)));
                        break;
                    }

                    case OpCrs:
                    {
                        Vec4 a = Read(in.src[0]), b = Read(in.src[1]);
                        Write(in, { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x, 0 });
                        break;
                    }

                    case OpSgn: { Vec4 a = Read(in.src[0]), o; for (int c = 0; c < 4; c++) o[c] = (float)((a[c] > 0) - (a[c] < 0)); Write(in, o); break; }
                    case OpAbs: { Vec4 a = Read(in.src[0]), o; for (int c = 0; c < 4; c++) o[c] = std::fabs(a[c]); Write(in, o); break; }

                    case OpNrm:
                    {
                        Vec4 a = Read(in.src[0]);
                        float l = std::sqrt(Dot(a, a, 3));
                        float k = l == 0 ? 0.0f : 1.0f / l;
                        Write(in, { a.x * k, a.y * k, a.z * k, a.w * k });
                        break;
                    }

                    case OpSinCos:
                    {
                        float f = Read(in.src[0]).w;
                        Write(in, { std::cos(f), std::sin(f), 0, 0 });
                        break;
                    }

                    case OpCnd:
                    {
                        Vec4 a = Read(in.src[0]), b = Read(in.src[1]), c = Read(in.src[2]), o;
                        for (int k = 0; k < 4; k++) o[k] = a[k] > 0.5f ? b[k] : c[k];
                        Write(in, o);
                        break;
                    }

                    case OpCmp:
                    {
                        Vec4 a = Read(in.src[0]), b = Read(in.src[1]), c = Read(in.src[2]), o;
                        for (int k = 0; k < 4; k++) o[k] = a[k] >= 0 ? b[k] : c[k];
                        Write(in, o);
                        break;
                    }

                    case OpDp2Add:
                    {
                        Vec4 a = Read(in.src[0]), b = Read(in.src[1]), c = Read(in.src[2]);
                        Write(in, Splat(a.x * b.x + a.y * b.y + c[0]));
                        break;
                    }

                    case OpDsx: case OpDsy:
                        Write(in, Vec4{});
                        break;

                    case OpSetp:
                    {
                        Vec4 a = Read(in.src[0]), b = Read(in.src[1]), o;
                        for (int k = 0; k < 4; k++) o[k] = Compare(in.control & 7, a[k], b[k]) ? 1.0f : 0.0f;
                        Write(in, o);
                        break;
                    }

                    case OpTexCoord:
                        if (s.pixel && s.major == 1 && in.srcCount == 1) Write(in, Read(in.src[0]));
                        break;

                    case OpTexKill:
                    {
                        Param p = in.src[0];

                        // у texkill регистр стоит на месте приёмника
                        if (in.srcCount == 0)
                        {
                            break;
                        }

                        Vec4 a = Read(p);

                        if (a.x < 0 || a.y < 0 || a.z < 0 || (s.major >= 2 && a.w < 0))
                        {
                            e.discard = true;
                            return;
                        }
                        break;
                    }

                    case OpTex: case OpTexLdl: case OpTexLdd:
                    {
                        // ps_1_1..1_3: tex tN. ps_1_4: texld rN, tM или rM.
                        // Номер текстуры задаёт приёмник, координаты — источник.
                        if (s.pixel && s.major == 1 && in.op == OpTex && in.dst.reg < 8)
                        {
                            Vec4 uv = in.srcCount ? Read(in.src[0]) : e.t[in.dst.reg];
                            Write(in, e.sample ? e.sample(e.user, in.dst.reg, uv, 0, 0) : Vec4{0, 0, 0, 1});
                            break;
                        }
                        if (!e.sample || in.srcCount < 2)
                        {
                            Write(in, Vec4{ 0, 0, 0, 1 });
                            break;
                        }

                        Vec4 coord = Read(in.src[0]);
                        int sampler = in.src[1].reg;
                        int mode = 0;
                        float lod = 0;

                        if (in.op == OpTexLdl)
                        {
                            lod = coord.w;
                            mode = 3;
                        }
                        else if (in.control & 1)
                        {
                            // texldp: деление на w
                            if (coord.w != 0)
                            {
                                coord.x /= coord.w; coord.y /= coord.w; coord.z /= coord.w;
                            }
                        }
                        else if (in.control & 2)
                        {
                            lod = coord.w;
                            mode = 2;
                        }

                        Vec4 t = e.sample(e.user, sampler, coord, lod, mode);
                        Vec4 o;

                        // смешивание каналов источника-сэмплера (ps 3.0 разрешает swizzle на s#)
                        for (int c = 0; c < 4; c++)
                        {
                            o[c] = t[(in.src[1].swizzle >> (c * 2)) & 3];
                        }

                        Write(in, o);
                        break;
                    }

                    case OpIf:
                        if (!(Read(in.src[0]).x != 0))
                        {
                            pc = in.jump;       // на ELSE (выполнится его тело) или ENDIF
                        }
                        break;

                    case OpIfc:
                        if (!Compare(in.control & 7, Read(in.src[0]).x, Read(in.src[1]).x))
                        {
                            pc = in.jump;
                        }
                        break;

                    case OpElse:
                        // дошли до ELSE из ветки «истина»: прыжок на ENDIF
                        pc = in.jump;
                        break;

                    case OpEndIf:
                        break;

                    case OpRep: case OpLoop:
                    {
                        int q[4];
                        ConstI(in.op == OpRep ? in.src[0].reg : in.src[1].reg, q);

                        if (q[0] <= 0 || depth >= 8)
                        {
                            pc = in.jump;
                            break;
                        }

                        loops[depth++] = Loop{ pc, q[0], q[2], aL, in.op == OpLoop };

                        if (in.op == OpLoop)
                        {
                            aL = q[1];
                        }
                        break;
                    }

                    case OpEndRep: case OpEndLoop:
                        if (depth > 0)
                        {
                            Loop& l = loops[depth - 1];

                            if (--l.count > 0)
                            {
                                if (l.isLoop)
                                {
                                    aL += l.step;
                                }

                                pc = l.start;
                            }
                            else
                            {
                                aL = l.savedAL;
                                depth--;
                            }
                        }
                        break;

                    case OpBreak: case OpBreakC: case OpBreakP:
                    {
                        bool brk = in.op == OpBreak ||
                            (in.op == OpBreakC && Compare(in.control & 7, Read(in.src[0]).x, Read(in.src[1]).x)) ||
                            (in.op == OpBreakP && Read(in.src[0]).x != 0);

                        if (brk && depth > 0)
                        {
                            Loop& l = loops[--depth];
                            aL = l.savedAL;
                            pc = code[l.start].jump;
                        }
                        break;
                    }

                    case OpRet:
                        return;

                    default:
                        break;
                    }
                }
            }
        };
    }


    void Run(const Shader& s, Env& e)
    {
        Machine m(s, e);
        m.Execute();
        if (s.pixel && s.major == 1 && !e.discard) e.oC[0] = m.r[0];
    }
}
