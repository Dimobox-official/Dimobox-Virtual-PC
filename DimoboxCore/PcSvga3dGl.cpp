// SVGA3D на видеокарте хоста: команды VGPU9 -> OpenGL 3.3 (ПК) / OpenGL ES 3.0 (телефон), шейдеры D3D9 -> GLSL.
// Память поверхностей (Mip::data) остаётся у PcSvga3d; в GL — копии. Флаги: imgDirty — память новее (залить в текстуру),
// glNewer — текстура новее (прочитать перед обменом с гостем). Строка 0 в памяти = строка 0 в GL, поэтому текстуры не
// переворачиваются, а при рисовании отражается Y в шейдере (и меняется обход граней). Отладка: DIMOBOX_SVGA3D_SOFT=1 —
// программный растеризатор, DIMOBOX_GLSL=1 — печать шейдеров в trace.txt.
#include "PcSvga3d.h"
#include "PcSm3Filter.h"
#include "PcVmsvga.h"
#include "PcGpu3d.h"
#include "PcFrontend.h"
#include "PcBios.h"

#if defined(DIMOBOX_VIRGL)

#include <epoxy/gl.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <thread>

namespace
{
    using Sm3::Instr;
    using Sm3::Param;
    using Sm3::Shader;

    enum : uint8_t
    {
        RegTemp = 0, RegInput = 1, RegConst = 2, RegAddr = 3, RegRastOut = 4, RegAttrOut = 5, RegOutput = 6,
        RegConstInt = 7, RegColorOut = 8, RegDepthOut = 9, RegSampler = 10, RegConstBool = 14, RegLoop = 15,
        RegMisc = 17, RegPredicate = 19,
    };

    enum : uint16_t
    {
        OpNop = 0, OpMov = 1, OpAdd = 2, OpSub = 3, OpMad = 4, OpMul = 5, OpRcp = 6, OpRsq = 7, OpDp3 = 8, OpDp4 = 9,
        OpMin = 10, OpMax = 11, OpSlt = 12, OpSge = 13, OpExp = 14, OpLog = 15, OpLit = 16, OpDst = 17, OpLrp = 18,
        OpFrc = 19, OpM4x4 = 20, OpM4x3 = 21, OpM3x4 = 22, OpM3x3 = 23, OpM3x2 = 24,
        OpLoop = 27, OpRet = 28, OpEndLoop = 29, OpPow = 32, OpCrs = 33, OpSgn = 34,
        OpAbs = 35, OpNrm = 36, OpSinCos = 37, OpRep = 38, OpEndRep = 39, OpIf = 40, OpIfc = 41, OpElse = 42,
        OpEndIf = 43, OpBreak = 44, OpBreakC = 45, OpMova = 46, OpTexCoord = 64, OpTexKill = 65,
        OpTex = 66, OpExpp = 78, OpLogp = 79, OpCnd = 80, OpCmp = 88, OpDp2Add = 90, OpDsx = 91,
        OpDsy = 92, OpTexLdd = 93, OpSetp = 94, OpTexLdl = 95, OpBreakP = 96,
    };

    const char* CompareOp(int c)
    {
        switch (c & 7)
        {
        case 1: return ">";
        case 2: return "==";
        case 3: return ">=";
        case 4: return "<";
        case 5: return "!=";
        case 6: return "<=";
        default: return "==";
        }
    }

    std::string Fl(float v)
    {
        if (!std::isfinite(v))
        {
            return v > 0 ? "1e30" : v < 0 ? "-1e30" : "0.0";
        }

        char t[48];
        std::snprintf(t, sizeof(t), "%.9g", v);
        std::string s = t;

        if (s.find_first_of(".e") == std::string::npos)
        {
            s += ".0";
        }

        return s;
    }

    // результат перевода одного шейдера
    struct Glsl
    {
        std::string decl;       // глобальные объявления
        std::string body;       // тело void body()
        std::set<std::string> ins, outs;    // имена varying (V<usage>_<индекс>)
        int maxConst = -1;
        bool relative = false;
        uint32_t samplers = 0;
        int samplerType[16] = {};
        bool usesFog = false;
        int colorOuts = 1;
        int posReg = -1;
        bool writesPs = false;
    };

    struct Translator
    {
        const Shader& s;
        Glsl g;
        int depth = 0;
        int loopId = 0;
        std::map<int, std::string> outByReg;     // VS3: o# -> имя
        std::map<int, std::string> inByReg;      // PS3: v# -> имя

        explicit Translator(const Shader& shader) : s(shader) {}

        std::string Index(const Param& p)
        {
            std::string i = std::to_string((int)p.reg);

            if (p.relative)
            {
                g.relative = true;
                i += p.relType == RegLoop ? " + aL" : std::string(" + a0.") + "xyzw"[p.relComp & 3];
            }

            return i;
        }

        bool IsDefF(int reg, Sm3::Vec4* out = nullptr) const
        {
            for (const auto& d : s.defF)
            {
                if (d.reg == reg)
                {
                    if (out) *out = d.v;
                    return true;
                }
            }

            return false;
        }

        std::string RegName(const Param& p)
        {
            switch (p.type)
            {
            case RegTemp: return "r" + std::to_string((int)p.reg);
            case RegInput: return "v" + std::to_string((int)p.reg);

            case RegConst:
            {
                Sm3::Vec4 d;

                if (!p.relative && IsDefF(p.reg, &d))
                {
                    return "vec4(" + Fl(d.x) + "," + Fl(d.y) + "," + Fl(d.z) + "," + Fl(d.w) + ")";
                }

                if (!p.relative) g.maxConst = std::max(g.maxConst, (int)p.reg);
                return "C[" + Index(p) + "]";
            }

            case RegAddr:
                if (s.pixel) return "t" + std::to_string((int)p.reg);
                return "vec4(a0)";

            case RegRastOut: return p.reg == 0 ? "oPos" : p.reg == 1 ? "oFog" : "oPts";
            case RegAttrOut: return "oD" + std::to_string((int)p.reg);
            case RegOutput: return (s.major >= 3 ? "o" : "oT") + std::to_string((int)p.reg);
            case RegColorOut: return "oC" + std::to_string((int)p.reg);

            case RegConstInt:
            {
                for (const auto& d : s.defI)
                {
                    if (d.reg == p.reg)
                    {
                        return "vec4(" + std::to_string(d.v[0]) + ".0," + std::to_string(d.v[1]) + ".0," + std::to_string(d.v[2]) + ".0," + std::to_string(d.v[3]) + ".0)";
                    }
                }

                return "vec4(I[" + std::to_string((int)p.reg) + "])";
            }

            case RegConstBool: return "vec4(" + BoolName(p.reg) + " ? 1.0 : 0.0)";
            case RegLoop: return "vec4(float(aL))";
            case RegMisc: return p.reg == 0 ? "vPos" : "vec4(gl_FrontFacing ? 1.0 : -1.0)";
            case RegPredicate: return "vec4(p0)";
            default: return "vec4(0.0)";
            }
        }

        std::string BoolName(int reg) const
        {
            for (const auto& d : s.defB)
            {
                if (d.reg == reg)
                {
                    return d.v ? "true" : "false";
                }
            }

            return "B[" + std::to_string(reg) + "]";
        }

        std::string Src(const Param& p, bool noSwizzle = false)
        {
            std::string e = RegName(p);

            if (!noSwizzle && p.swizzle != 0xE4)
            {
                e += ".";

                for (int c = 0; c < 4; c++)
                {
                    e += "xyzw"[(p.swizzle >> (c * 2)) & 3];
                }
            }

            switch (p.modifier)
            {
            case 1: return "(-" + e + ")";
            case 2: return "(" + e + " - 0.5)";
            case 3: return "(0.5 - " + e + ")";
            case 4: return "(2.0 * " + e + " - 1.0)";
            case 5: return "(1.0 - 2.0 * " + e + ")";
            case 6: return "(1.0 - " + e + ")";
            case 7: return "(2.0 * " + e + ")";
            case 8: return "(-2.0 * " + e + ")";
            case 9: return "dzdiv(" + e + ")";
            case 10: return "dwdiv(" + e + ")";
            case 11: return "abs(" + e + ")";
            case 12: return "(-abs(" + e + "))";
            case 13: return "(1.0 - " + e + ")";
            default: return e;
            }
        }

        std::string Condition(const Param& a)
        {
            if (a.type == RegConstBool) return (a.modifier == 13 ? "!" : "") + BoolName(a.reg);
            if (a.type == RegPredicate) return std::string(a.modifier == 13 ? "!p0." : "p0.") + "xyzw"[a.swizzle & 3];
            return "(" + Src(a) + ").x != 0.0";
        }

        void Line(const std::string& text)
        {
            g.body += std::string((size_t)depth * 2 + 2, ' ') + text + "\n";
        }

        void Write(const Instr& in, const std::string& value)
        {
            const Param& d = in.dst;
            std::string v = value;

            // сдвиг результата ps 1.x (mul_x2 и т. п.): без него игры Source темнее в 2 раза
            if (d.shift)
            {
                v = "(" + v + ") * " + Fl(d.shift > 0 ? (float)(1 << d.shift) : 1.0f / (float)(1 << -d.shift));
            }

            if (d.dstMod & 1)
            {
                v = "clamp(" + v + ", 0.0, 1.0)";
            }

            uint8_t mask = d.modifier ? d.modifier : 0xF;
            std::string m;

            for (int c = 0; c < 4; c++)
            {
                if (mask & (1 << c)) m += "xyzw"[c];
            }

            if (m.empty())
            {
                return;
            }

            Line("T = " + v + ";");

            if (d.type == RegDepthOut)
            {
                Line("gl_FragDepth = T.x;");
                g.decl += "";
                return;
            }

            if (d.type == RegAddr && !s.pixel)
            {
                for (char c : m)
                {
                    int k = c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : 3;
                    const std::string comp(1, "xyzw"[k]);
                    Line("a0." + comp + " = int(" + (in.op == OpMova ? "round" : "floor") + "(T." + comp + "));");
                }
                return;
            }

            if (d.type == RegPredicate)
            {
                for (char c : m)
                {
                    Line(std::string("p0.") + c + " = T." + c + " != 0.0;");
                }
                return;
            }

            std::string name;

            if (d.type == RegOutput)
            {
                name = (s.major >= 3 ? "o" : "oT") + std::to_string((int)d.reg);
            }
            else
            {
                Param q = d;
                q.relative = false;
                name = RegName(q);
            }

            if (d.type == RegColorOut)
            {
                g.colorOuts = std::max(g.colorOuts, (int)d.reg + 1);
            }

            if (in.predicated)
            {
                // У texldd четвёртый источник — производная по Y, предикат вынесен в jump.
                const uint8_t swizzle = in.srcCount == 4 ? uint8_t(in.jump) : in.src[3].swizzle;
                const bool invert = in.srcCount == 4 ? (in.jump >> 8) == 13 : in.src[3].modifier == 13;

                for (char c : m)
                {
                    int k = c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : 3;
                    char pc = "xyzw"[(swizzle >> (k * 2)) & 3];
                    Line(std::string("if (") + (invert ? "!" : "") + "p0." + pc + ") " + name + "." + c + " = T." + c + ";");
                }
                return;
            }

            Line(name + "." + m + " = T." + m + ";");
        }

        void Matrix(const Instr& in, int n, int rows)
        {
            std::string a = Src(in.src[0]);
            std::string v = "vec4(";

            for (int k = 0; k < 4; k++)
            {
                if (k) v += ", ";

                if (k < rows)
                {
                    Param m = in.src[1];
                    m.reg = (uint16_t)(m.reg + k);
                    std::string row = Src(m);
                    v += n == 4 ? "dot(" + a + ", " + row + ")" : "dot((" + a + ").xyz, (" + row + ").xyz)";
                }
                else
                {
                    v += "0.0";
                }
            }

            Write(in, v + ")");
        }

        std::string Sampler(int reg)
        {
            g.samplers |= 1u << (reg & 15);
            return "S" + std::to_string(reg);
        }

        void Tex(const Instr& in)
        {
            // ps 1.x: tex t# — выборка в сам регистр
            if (s.major < 2 && in.srcCount == 0)
            {
                std::string t = "t" + std::to_string((int)in.dst.reg);
                g.samplers |= 1u << (in.dst.reg & 15);
                Line(t + " = texture(S" + std::to_string((int)in.dst.reg) + ", " + t + ".xy);");
                return;
            }

            // ps_1_4: номер сэмплера задаёт регистр назначения rN.
            if (s.pixel && s.major == 1 && in.srcCount == 1 && in.dst.reg < 8)
            {
                Write(in, "texture(" + Sampler(in.dst.reg) + ", (" + Src(in.src[0]) + ").xy)");
                return;
            }

            if (in.srcCount < 2)
            {
                return;
            }

            int reg = in.src[1].reg & 15;
            const int kind = g.samplerType[reg];
            std::string c = Src(in.src[0]);
            std::string coord = "(" + c + ")" + (kind == 2 ? ".xy" : ".xyz");
            std::string name = Sampler(reg);
            std::string v;

            if (!s.pixel || in.op == OpTexLdl)
            {
                v = "textureLod(" + name + ", " + coord + ", (" + c + ").w)";
            }
            else if (in.op == OpTexLdd)
            {
                std::string dx = Src(in.src[2]), dy = Src(in.srcCount > 3 ? in.src[3] : in.src[2]);
                const char* sw = kind == 2 ? ".xy" : ".xyz";
                v = "textureGrad(" + name + ", " + coord + ", (" + dx + ")" + sw + ", (" + dy + ")" + sw + ")";
            }
            else if (in.control & 1)
            {
                v = kind == 2 ? "texture(" + name + ", (" + c + ").xy / (" + c + ").w)" : "texture(" + name + ", (" + c + ").xyz / (" + c + ").w)";
            }
            else if (in.control & 2)
            {
                v = "texture(" + name + ", " + coord + ", (" + c + ").w)";
            }
            else
            {
                v = "texture(" + name + ", " + coord + ")";
            }

            if (in.src[1].swizzle != 0xE4)
            {
                v += ".";

                for (int k = 0; k < 4; k++)
                {
                    v += "xyzw"[(in.src[1].swizzle >> (k * 2)) & 3];
                }
            }

            Write(in, v);
        }

        void Run()
        {
            // объявления
            for (const auto& d : s.decls)
            {
                if (d.type == RegSampler)
                {
                    g.samplerType[d.reg & 15] = d.texture == 3 ? 3 : d.texture == 4 ? 4 : 2;
                }
                else if (s.pixel && s.major >= 3 && d.type == RegInput)
                {
                    inByReg[d.reg] = "V" + std::to_string((int)d.usage) + "_" + std::to_string((int)d.index);
                }
                else if (!s.pixel && s.major >= 3 && d.type == RegOutput)
                {
                    if (d.usage == 0 && d.index == 0) g.posReg = d.reg;
                    else outByReg[d.reg] = "V" + std::to_string((int)d.usage) + "_" + std::to_string((int)d.index);
                }
            }

            for (int i = 0; i < 16; i++)
            {
                if (!g.samplerType[i]) g.samplerType[i] = 2;
            }

            for (const Instr& in : s.code)
            {
                const Param& a = in.src[0];
                const Param& b = in.src[1];
                const Param& c = in.src[2];

                switch (in.op)
                {
                case OpNop: break;
                case OpMov: case OpMova: Write(in, Src(a)); break;
                case OpAdd: Write(in, Src(a) + " + " + Src(b)); break;
                case OpSub: Write(in, Src(a) + " - " + Src(b)); break;
                case OpMul: Write(in, Src(a) + " * " + Src(b)); break;
                case OpMad: Write(in, Src(a) + " * " + Src(b) + " + " + Src(c)); break;
                case OpRcp: Write(in, "vec4(rcp1((" + Src(a) + ").w))"); break;
                case OpRsq: Write(in, "vec4(rcp1(sqrt(abs((" + Src(a) + ").w))))"); break;
                case OpDp3: Write(in, "vec4(dot((" + Src(a) + ").xyz, (" + Src(b) + ").xyz))"); break;
                case OpDp4: Write(in, "vec4(dot(" + Src(a) + ", " + Src(b) + "))"); break;
                case OpMin: Write(in, "min(" + Src(a) + ", " + Src(b) + ")"); break;
                case OpMax: Write(in, "max(" + Src(a) + ", " + Src(b) + ")"); break;
                case OpSlt: Write(in, "vec4(lessThan(" + Src(a) + ", " + Src(b) + "))"); break;
                case OpSge: Write(in, "vec4(greaterThanEqual(" + Src(a) + ", " + Src(b) + "))"); break;
                case OpExp: case OpExpp: Write(in, "vec4(pow(2.0, (" + Src(a) + ").w))"); break;
                case OpLog: case OpLogp: Write(in, "vec4(log2(max(abs((" + Src(a) + ").w), 1e-30)))"); break;
                case OpLit: Write(in, "lit1(" + Src(a) + ")"); break;

                case OpDst:
                    Write(in, "vec4(1.0, (" + Src(a) + ").y * (" + Src(b) + ").y, (" + Src(a) + ").z, (" + Src(b) + ").w)");
                    break;

                case OpLrp: Write(in, "mix(" + Src(c) + ", " + Src(b) + ", " + Src(a) + ")"); break;
                case OpFrc: Write(in, "fract(" + Src(a) + ")"); break;
                case OpM4x4: Matrix(in, 4, 4); break;
                case OpM4x3: Matrix(in, 4, 3); break;
                case OpM3x4: Matrix(in, 3, 4); break;
                case OpM3x3: Matrix(in, 3, 3); break;
                case OpM3x2: Matrix(in, 3, 2); break;
                case OpPow: Write(in, "vec4(pow(abs((" + Src(a) + ").w), (" + Src(b) + ").w))"); break;
                case OpCrs: Write(in, "vec4(cross((" + Src(a) + ").xyz, (" + Src(b) + ").xyz), 0.0)"); break;
                case OpSgn: Write(in, "sign(" + Src(a) + ")"); break;
                case OpAbs: Write(in, "abs(" + Src(a) + ")"); break;
                case OpNrm: Write(in, "nrm1(" + Src(a) + ")"); break;

                case OpSinCos:
                    Write(in, "vec4(cos((" + Src(a) + ").w), sin((" + Src(a) + ").w), 0.0, 0.0)");
                    break;

                case OpCnd: Write(in, "mix(" + Src(c) + ", " + Src(b) + ", greaterThan(" + Src(a) + ", vec4(0.5)))"); break;
                case OpCmp: Write(in, "mix(" + Src(c) + ", " + Src(b) + ", greaterThanEqual(" + Src(a) + ", vec4(0.0)))"); break;
                case OpDp2Add: Write(in, "vec4(dot((" + Src(a) + ").xy, (" + Src(b) + ").xy) + (" + Src(c) + ").x)"); break;
                case OpDsx: Write(in, "dFdx(" + Src(a) + ")"); break;
                case OpDsy: Write(in, "dFdy(" + Src(a) + ")"); break;

                case OpSetp:
                {
                    std::string x = Src(a), y = Src(b);
                    std::string f = (in.control & 7) == 1 ? "greaterThan" : (in.control & 7) == 2 ? "equal" : (in.control & 7) == 3 ? "greaterThanEqual" :
                        (in.control & 7) == 4 ? "lessThan" : (in.control & 7) == 5 ? "notEqual" : "lessThanEqual";
                    Write(in, "vec4(" + f + "(" + x + ", " + y + "))");
                    break;
                }

                case OpTexCoord:
                    if (s.pixel && s.major == 1 && in.srcCount == 1) Write(in, Src(a));
                    break;

                case OpTexKill:
                {
                    // у texkill на месте источника — приёмник с маской: swizzle не настоящий
                    if (in.srcCount > 0)
                    {
                        std::string v = RegName(a);
                        Line("if (any(lessThan((" + v + ").xyz, vec3(0.0)))) discard;");
                    }
                    break;
                }

                case OpTex: case OpTexLdl: case OpTexLdd:
                    Tex(in);
                    break;

                case OpIf:
                    Line("if (" + Condition(a) + ") {");
                    depth++;
                    break;

                case OpIfc:
                    Line("if ((" + Src(a) + ").x " + CompareOp(in.control) + " (" + Src(b) + ").x) {");
                    depth++;
                    break;

                case OpElse:
                    depth = std::max(0, depth - 1);
                    Line("} else {");
                    depth++;
                    break;

                case OpEndIf:
                    depth = std::max(0, depth - 1);
                    Line("}");
                    break;

                case OpRep:
                case OpLoop:
                {
                    const Param& ip = in.op == OpRep ? a : b;
                    std::string q;
                    bool found = false;

                    for (const auto& d : s.defI)
                    {
                        if (d.reg == ip.reg)
                        {
                            q = "ivec4(" + std::to_string(d.v[0]) + "," + std::to_string(d.v[1]) + "," + std::to_string(d.v[2]) + "," + std::to_string(d.v[3]) + ")";
                            found = true;
                        }
                    }

                    if (!found)
                    {
                        q = "I[" + std::to_string((int)ip.reg) + "]";
                    }

                    std::string id = std::to_string(loopId++);
                    Line("{ ivec4 q" + id + " = " + q + "; int s" + id + " = aL;");
                    depth++;

                    if (in.op == OpLoop)
                    {
                        Line("aL = q" + id + ".y;");
                    }

                    Line("for (int i" + id + " = 0; i" + id + " < q" + id + ".x; i" + id + "++) {");
                    depth++;
                    loopStack.push_back({ id, in.op == OpLoop });
                    break;
                }

                case OpEndRep:
                case OpEndLoop:
                {
                    if (loopStack.empty())
                    {
                        break;
                    }

                    auto l = loopStack.back();
                    loopStack.pop_back();

                    if (l.second)
                    {
                        Line("aL += q" + l.first + ".z;");
                    }

                    depth = std::max(0, depth - 1);
                    Line("}");
                    Line("aL = s" + l.first + ";");
                    depth = std::max(0, depth - 1);
                    Line("}");
                    break;
                }

                case OpBreak: Line("break;"); break;
                case OpBreakC: Line("if ((" + Src(a) + ").x " + CompareOp(in.control) + " (" + Src(b) + ").x) break;"); break;
                case OpBreakP: Line("if (" + Condition(a) + ") break;"); break;
                case OpRet: Line("return;"); break;
                default: Line("// op " + std::to_string((int)in.op)); break;
                }
            }

            while (depth > 0)
            {
                depth--;
                Line("}");
            }
        }

        std::vector<std::pair<std::string, bool>> loopStack;
    };

    const char* const Helpers =
        "float rcp1(float x) { return x == 0.0 ? 1e30 : 1.0 / x; }\n"
        "vec4 nrm1(vec4 a) { float l = dot(a.xyz, a.xyz); return l == 0.0 ? vec4(0.0) : a / sqrt(l); }\n"
        "vec4 lit1(vec4 a) { float p = clamp(a.w, -127.9961, 127.9961); return vec4(1.0, max(a.x, 0.0), (a.x > 0.0 && a.y > 0.0) ? pow(a.y, p) : 0.0, 1.0); }\n"
        "vec4 dzdiv(vec4 a) { return a.z != 0.0 ? vec4(a.xy / a.z, a.zw) : a; }\n"
        "vec4 dwdiv(vec4 a) { return a.w != 0.0 ? vec4(a.xy / a.w, a.zw) : a; }\n";

    // формат поверхности в GL. kind: как переводить байты памяти в байты текстуры
    struct GlFormat
    {
        GLenum internal = GL_RGBA8, format = GL_RGBA, type = GL_UNSIGNED_BYTE;
        enum Kind { Rgba8Swap, From565, From1555, From4444, Raw, Dxt, Depth, FromL16, FromRgba16, FromRg16, From1010102 } kind = Rgba8Swap;
        GLint swizzle[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA };
        uint32_t bytes = 4;     // байт на точку в текстуре
        bool alphaOne = false;
    };

    GlFormat FormatOf(uint32_t f)
    {
        GlFormat o;

        switch (f)
        {
        case 1: o.alphaOne = true; break;
        case 2: break;
        case 3: o.kind = GlFormat::From565; o.alphaOne = true; break;
        case 4: o.kind = GlFormat::From1555; o.alphaOne = true; break;
        case 5: o.kind = GlFormat::From1555; break;
        case 6: o.kind = GlFormat::From4444; break;
        case 7: case 8: case 9: case 10: case 38:
            o.kind = GlFormat::Depth; o.internal = GL_DEPTH24_STENCIL8; o.format = GL_DEPTH_STENCIL; o.type = GL_UNSIGNED_INT_24_8;
            break;
        case 11:
            o.kind = GlFormat::Raw; o.internal = GL_R8; o.format = GL_RED; o.bytes = 1;
            o.swizzle[1] = GL_RED; o.swizzle[2] = GL_RED; o.swizzle[3] = GL_ONE;
            break;
        case 13:
            o.kind = GlFormat::FromL16; o.internal = GL_R8; o.format = GL_RED; o.bytes = 1;
            o.swizzle[1] = GL_RED; o.swizzle[2] = GL_RED; o.swizzle[3] = GL_ONE;
            break;
        case 14:
            o.kind = GlFormat::Raw; o.internal = GL_RG8; o.format = GL_RG; o.bytes = 2;
            o.swizzle[1] = GL_RED; o.swizzle[2] = GL_RED; o.swizzle[3] = GL_GREEN;
            break;
        case 15: case 16: case 17: case 18: case 19: o.kind = GlFormat::Dxt; break;
        case 20: case 27:
            o.kind = GlFormat::Raw; o.internal = GL_RG8_SNORM; o.format = GL_RG; o.type = GL_BYTE; o.bytes = 2;
            o.swizzle[2] = GL_ONE; o.swizzle[3] = GL_ONE;
            break;
        case 24: o.kind = GlFormat::Raw; o.internal = GL_RGBA16F; o.type = GL_HALF_FLOAT; o.bytes = 8; break;
        case 25: o.kind = GlFormat::Raw; o.internal = GL_RGBA32F; o.type = GL_FLOAT; o.bytes = 16; break;
        case 26: o.kind = GlFormat::From1010102; o.internal = GL_RGB10_A2; o.type = GL_UNSIGNED_INT_2_10_10_10_REV; break;
        case 32:
            o.kind = GlFormat::Raw; o.internal = GL_R8; o.format = GL_RED; o.bytes = 1;
            o.swizzle[0] = GL_ZERO; o.swizzle[1] = GL_ZERO; o.swizzle[2] = GL_ZERO; o.swizzle[3] = GL_RED;
            break;
        case 33: o.kind = GlFormat::Raw; o.internal = GL_R16F; o.format = GL_RED; o.type = GL_HALF_FLOAT; o.bytes = 2; o.swizzle[1] = GL_ONE; o.swizzle[2] = GL_ONE; o.swizzle[3] = GL_ONE; break;
        case 34: o.kind = GlFormat::Raw; o.internal = GL_R32F; o.format = GL_RED; o.type = GL_FLOAT; o.swizzle[1] = GL_ONE; o.swizzle[2] = GL_ONE; o.swizzle[3] = GL_ONE; break;
        case 35: o.kind = GlFormat::Raw; o.internal = GL_RG16F; o.format = GL_RG; o.type = GL_HALF_FLOAT; o.swizzle[2] = GL_ONE; o.swizzle[3] = GL_ONE; break;
        case 36: o.kind = GlFormat::Raw; o.internal = GL_RG32F; o.format = GL_RG; o.type = GL_FLOAT; o.bytes = 8; o.swizzle[2] = GL_ONE; o.swizzle[3] = GL_ONE; break;
        case 40: o.kind = GlFormat::FromRg16; o.internal = GL_RG16F; o.format = GL_RG; o.type = GL_FLOAT; o.bytes = 8; o.swizzle[2] = GL_ONE; o.swizzle[3] = GL_ONE; break;
        case 41: o.kind = GlFormat::FromRgba16; o.internal = GL_RGBA16F; o.type = GL_FLOAT; o.bytes = 16; break;
        default: break;
        }

        if (o.alphaOne)
        {
            o.swizzle[3] = GL_ONE;
        }

        return o;
    }

    // распаковка DXT1/3/5 в RGBA8 (если видеокарта хоста не знает S3TC — так почти на всех телефонах)
    void DecodeDxt(uint32_t format, const uint8_t* src, uint32_t w, uint32_t h, std::vector<uint8_t>& out)
    {
        out.resize((size_t)w * h * 4);
        const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
        const uint32_t step = format == 15 ? 8 : 16;

        for (uint32_t by = 0; by < bh; by++)
        {
            for (uint32_t bx = 0; bx < bw; bx++, src += step)
            {
                const uint8_t* colorBlock = format == 15 ? src : src + 8;
                uint16_t c0 = (uint16_t)(colorBlock[0] | (colorBlock[1] << 8)), c1 = (uint16_t)(colorBlock[2] | (colorBlock[3] << 8));
                uint32_t bits = colorBlock[4] | (colorBlock[5] << 8) | (colorBlock[6] << 16) | ((uint32_t)colorBlock[7] << 24);
                uint8_t pal[4][4];

                auto expand = [](uint16_t c, uint8_t* p)
                {
                    p[0] = (uint8_t)(((c >> 11) & 31) * 255 / 31);
                    p[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63);
                    p[2] = (uint8_t)((c & 31) * 255 / 31);
                    p[3] = 255;
                };

                expand(c0, pal[0]);
                expand(c1, pal[1]);

                for (int k = 0; k < 3; k++)
                {
                    if (format != 15 || c0 > c1)
                    {
                        pal[2][k] = (uint8_t)((2 * pal[0][k] + pal[1][k]) / 3);
                        pal[3][k] = (uint8_t)((pal[0][k] + 2 * pal[1][k]) / 3);
                    }
                    else
                    {
                        pal[2][k] = (uint8_t)((pal[0][k] + pal[1][k]) / 2);
                        pal[3][k] = 0;
                    }
                }

                pal[2][3] = 255;
                pal[3][3] = (format == 15 && c0 <= c1) ? 0 : 255;

                uint8_t alpha5[8] = {};
                uint64_t alphaBits = 0;

                if (format == 18 || format == 19)
                {
                    alpha5[0] = src[0];
                    alpha5[1] = src[1];

                    for (int k = 0; k < 6; k++)
                    {
                        alphaBits |= (uint64_t)src[2 + k] << (8 * k);
                    }

                    for (int k = 2; k < 8; k++)
                    {
                        alpha5[k] = alpha5[0] > alpha5[1] ? (uint8_t)(((8 - k) * alpha5[0] + (k - 1) * alpha5[1]) / 7) :
                            k == 6 ? 0 : k == 7 ? 255 : (uint8_t)(((6 - k) * alpha5[0] + (k - 1) * alpha5[1]) / 5);
                    }
                }

                const uint32_t rows = std::min(4u, h - by * 4), cols = std::min(4u, w - bx * 4);
                for (uint32_t y = 0; y < rows; y++)
                {
                    uint8_t* row = out.data() + ((size_t)(by * 4 + y) * w + bx * 4) * 4;

                    for (uint32_t x = 0; x < cols; x++, row += 4)
                    {
                        const uint8_t* p = pal[(bits >> ((y * 4 + x) * 2)) & 3];
                        std::memcpy(row, p, 4);

                        if (format == 16 || format == 17)
                        {
                            int n = (int)(y * 4 + x);
                            uint8_t a = (src[n / 2] >> ((n & 1) * 4)) & 0xF;
                            row[3] = (uint8_t)(a * 17);
                        }
                        else if (format == 18 || format == 19)
                        {
                            row[3] = alpha5[(alphaBits >> ((y * 4 + x) * 3)) & 7];
                        }
                    }
                }
            }
        }
    }

    GLenum CmpGl(uint32_t f)
    {
        switch (f)
        {
        case 1: return GL_NEVER;
        case 2: return GL_LESS;
        case 3: return GL_EQUAL;
        case 4: return GL_LEQUAL;
        case 5: return GL_GREATER;
        case 6: return GL_NOTEQUAL;
        case 7: return GL_GEQUAL;
        default: return GL_ALWAYS;
        }
    }

    GLenum BlendGl(uint32_t f)
    {
        switch (f)
        {
        case 1: return GL_ZERO;
        case 2: return GL_ONE;
        case 3: return GL_SRC_COLOR;
        case 4: return GL_ONE_MINUS_SRC_COLOR;
        case 5: return GL_SRC_ALPHA;
        case 6: return GL_ONE_MINUS_SRC_ALPHA;
        case 7: return GL_DST_ALPHA;
        case 8: return GL_ONE_MINUS_DST_ALPHA;
        case 9: return GL_DST_COLOR;
        case 10: return GL_ONE_MINUS_DST_COLOR;
        case 11: return GL_SRC_ALPHA_SATURATE;
        case 12: return GL_CONSTANT_COLOR;
        case 13: return GL_ONE_MINUS_CONSTANT_COLOR;
        default: return GL_ONE;
        }
    }

    GLenum EquationGl(uint32_t e)
    {
        switch (e)
        {
        case 2: return GL_FUNC_SUBTRACT;
        case 3: return GL_FUNC_REVERSE_SUBTRACT;
        case 4: return GL_MIN;
        case 5: return GL_MAX;
        default: return GL_FUNC_ADD;
        }
    }

    GLenum StencilOpGl(uint32_t o)
    {
        switch (o)
        {
        case 2: return GL_ZERO;
        case 3: return GL_REPLACE;
        case 4: return GL_INCR;
        case 5: return GL_DECR;
        case 6: return GL_INVERT;
        case 7: return GL_INCR_WRAP;
        case 8: return GL_DECR_WRAP;
        default: return GL_KEEP;
        }
    }

    float AsFloat(uint32_t v)
    {
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }

    struct Program
    {
        GLuint prog = 0;
        GLint cVs = -1, cPs = -1, iVs = -1, iPs = -1, bVs = -1, bPs = -1;
        GLint bgra = -1, halfPixel = -1, alphaFunc = -1, alphaRef = -1, fogOn = -1, fogColor = -1, pointSize = -1;
        GLint wvp = -1, viewport = -1, posT = -1, stageOps = -1, stageArgs = -1, stageCoord = -1, tfactor = -1, specular = -1;
        GLint lastBgra = -1, lastPosT = -1;
        int nVs = 0, nPs = 0;
        uint64_t constGen = ~0ull;
        uint32_t lastCid = ~0u;
        uint32_t samplers = 0;
        int samplerType[16] = {};
        std::shared_ptr<Sm3::Shader> keepVs, keepPs;
        unsigned alphaTaps = 0;
    };
}


struct PcSvga3d::Gl
{
    bool desktop = true;
    // Cache the preferred read pair for the RGBA8 framebuffer in this GL context.
    bool readPairKnown = false, readBgra = false;
    bool s3tc = false, dxt1 = false, dxt3 = false, dxt5 = false;
    std::thread::id thread;
    GLuint vao = 0, fbo = 0, readFbo = 0;
    std::map<std::pair<const void*, const void*>, Program> programs;
    Program* current = nullptr;
    std::vector<uint8_t> temp;
    uint64_t uploads = 0, compiled = 0, failedLinks = 0;
    bool dumpGlsl = false;
    bool noCull = false;            // отладка: DIMOBOX_SVGA3D_NOCULL=1 — без отсечения граней
    // что сейчас привязано к FBO и выставлено в GL: лишние вызовы — главная цена draw
    uint32_t fboKey[30] = {};
    bool fboValid = false;
    uint32_t fboW = 0, fboH = 0;
    uint32_t lastRs[256] = {};
    float lastViewport[4] = {}, lastZ[2] = {};
    uint32_t lastScissor[4] = {};
    bool stateValid = false;
    GLuint boundTex[16] = {};
    GLenum boundTarget[16] = {};
    int activeUnit = -1;
    // У этого рендера один VAO. GL сохраняет в нём буфер и описание
    // атрибута даже после выключения соответствующего массива.
    struct Attribute
    {
        GLuint buffer = 0;
        uint32_t type = 0, stride = 0;
        uintptr_t offset = 0;
    } attrs[16];
    uint32_t enabledAttrs = 0;
    GLuint arrayBuffer = 0, indexBuffer = 0;
    void BindArray(GLuint buffer)
    {
        if (arrayBuffer == buffer) return;
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        arrayBuffer = buffer;
    }
};


// ---- включение ----
bool PcSvga3d::GlOn()
{
    if (glState == 0)
    {
        glState = -1;

        char* v = nullptr;
        size_t len = 0;
        _dupenv_s(&v, &len, "DIMOBOX_SVGA3D_SOFT");
        bool soft = v != nullptr;
        free(v);

        if (!soft && PcHostGlUse())
        {
            int version = epoxy_gl_version();
            bool desktop = epoxy_is_desktop_gl();

            if (version >= 30 && (!desktop || version >= 33))
            {
                gl = std::make_shared<Gl>();
                gl->desktop = desktop;
                gl->thread = std::this_thread::get_id();
                gl->s3tc = epoxy_has_gl_extension("GL_EXT_texture_compression_s3tc");
                gl->dxt1 = gl->s3tc || epoxy_has_gl_extension("GL_EXT_texture_compression_dxt1");
                gl->dxt3 = gl->s3tc || epoxy_has_gl_extension("GL_ANGLE_texture_compression_dxt3");
                gl->dxt5 = gl->s3tc || epoxy_has_gl_extension("GL_ANGLE_texture_compression_dxt5");
                glGenVertexArrays(1, &gl->vao);
                glBindVertexArray(gl->vao);
                glGenFramebuffers(1, &gl->fbo);
                glGenFramebuffers(1, &gl->readFbo);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glPixelStorei(GL_PACK_ALIGNMENT, 1);

                if (desktop)
                {
                    glEnable(GL_PROGRAM_POINT_SIZE);
                }

                v = nullptr;
                _dupenv_s(&v, &len, "DIMOBOX_GLSL");
                gl->dumpGlsl = v != nullptr;
                free(v);

                v = nullptr;
                _dupenv_s(&v, &len, "DIMOBOX_SVGA3D_NOCULL");
                gl->noCull = v != nullptr;
                free(v);

                glState = 1;
                std::fprintf(stderr, "svga3d: GPU %s / %s, GL %d, s3tc %d\n", (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION), version, gl->s3tc ? 1 : 0);

                if (pcTrace)
                {
                    std::fprintf(pcTrace, "svga3d: GPU %s / %s, GL %d, s3tc %d\n", (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION), version, gl->s3tc ? 1 : 0);
                }
            }
        }

        if (glState != 1)
        {
            std::fprintf(stderr, "svga3d: software rasterizer\n");
        }
    }

    if (glState == 1 && gl->thread != std::this_thread::get_id())
    {
        PcHostGlUse();
        gl->thread = std::this_thread::get_id();
    }

    return glState == 1;
}


void PcSvga3d::GlResetObjects()
{
    if (!gl)
    {
        return;
    }

    for (auto& kv : gl->programs)
    {
        glDeleteProgram(kv.second.prog);
    }

    gl->programs.clear();
    gl->current = nullptr;
}


void PcSvga3d::GlForget(Surface& s)
{
    if (!gl)
    {
        return;
    }

    gl->fboValid = false;

    for (GLuint& t : gl->boundTex)
    {
        if (t == s.glTex) t = 0;
    }

    if (s.glTex) glDeleteTextures(1, &s.glTex);
    if (s.glBuf)
    {
        // Номера GL могут повторяться сразу после удаления.
        if (gl->arrayBuffer == s.glBuf) gl->arrayBuffer = 0;
        if (gl->indexBuffer == s.glBuf) gl->indexBuffer = 0;
        for (auto& a : gl->attrs) if (a.buffer == s.glBuf) a = {};
        glDeleteBuffers(1, &s.glBuf);
    }
    s.glTex = s.glBuf = 0;
}


// ---- поверхности ----
void PcSvga3d::GlBufferReady(Surface& s)
{
    if (s.images.empty())
    {
        return;
    }

    const auto& data = s.images[0].data;

    if (!s.glBuf)
    {
        glGenBuffers(1, &s.glBuf);
        gl->BindArray(s.glBuf);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)data.size(), data.data(), GL_DYNAMIC_DRAW);
        s.dirtyLo = ~0ull;
        s.dirtyHi = 0;
        return;
    }

    if (s.dirtyHi > s.dirtyLo)
    {
        gl->BindArray(s.glBuf);
        uint64_t hi = std::min<uint64_t>(s.dirtyHi, data.size());

        if (hi > s.dirtyLo)
        {
            glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)s.dirtyLo, (GLsizeiptr)(hi - s.dirtyLo), data.data() + s.dirtyLo);
        }

        s.dirtyLo = ~0ull;
        s.dirtyHi = 0;
    }
}


void PcSvga3d::GlTextureReady(Surface& s)
{
    GlFormat f = FormatOf(s.format);
    const uint32_t faces = s.mips ? (uint32_t)s.images.size() / s.mips : 1;
    const bool cube = faces == 6;
    const bool volume = !cube && !s.images.empty() && s.images[0].depth > 1;
    const GLenum target = cube ? GL_TEXTURE_CUBE_MAP : volume ? GL_TEXTURE_3D : GL_TEXTURE_2D;

    if (!s.glTex)
    {
        glGenTextures(1, &s.glTex);
        glBindTexture(target, s.glTex);
        s.glTarget = target;
        s.imgDirty.assign(s.images.size(), 1);
        glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, (GLint)s.mips - 1);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, f.swizzle[0]);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, f.swizzle[1]);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, f.swizzle[2]);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, f.swizzle[3]);
        s.glCreated.assign(s.images.size(), 0);
        s.anyDirty = true;
    }
    else
    {
        glBindTexture(target, s.glTex);
    }

    if (!s.anyDirty)
    {
        return;
    }

    s.anyDirty = false;

    for (uint32_t face = 0; face < faces; face++)
    {
        for (uint32_t mip = 0; mip < s.mips; mip++)
        {
            size_t i = (size_t)face * s.mips + mip;

            if (i >= s.images.size() || !s.imgDirty[i])
            {
                continue;
            }

            s.imgDirty[i] = 0;

            Mip& m = s.images[i];
            m.Alloc();
            GLenum image = cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : target;
            const uint8_t* src = m.data.data();
            const size_t pixels = (size_t)m.width * m.height * m.depth;
            auto& t = gl->temp;

            // На GLES наличие DXT1 не гарантирует DXT3/DXT5.
            if (f.kind == GlFormat::Dxt && !volume && (s.format == 15 ? gl->dxt1 : s.format <= 17 ? gl->dxt3 : gl->dxt5))
            {
                GLenum internal = s.format == 15 ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT : (s.format == 16 || s.format == 17) ? GL_COMPRESSED_RGBA_S3TC_DXT3_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;

                if (!s.glCreated[i])
                {
                    glCompressedTexImage2D(image, (GLint)mip, internal, (GLsizei)m.width, (GLsizei)m.height, 0, (GLsizei)m.data.size(), src);
                    s.glCreated[i] = 1;
                }
                else
                {
                    glCompressedTexSubImage2D(image, (GLint)mip, 0, 0, (GLsizei)m.width, (GLsizei)m.height, internal, (GLsizei)m.data.size(), src);
                }

                gl->uploads++;
                continue;
            }

            switch (f.kind)
            {
            case GlFormat::Rgba8Swap:
                t.resize(pixels * 4);

                for (size_t k = 0; k + 3 < m.data.size() && k + 3 < t.size(); k += 4)
                {
                    t[k] = src[k + 2];
                    t[k + 1] = src[k + 1];
                    t[k + 2] = src[k];
                    t[k + 3] = src[k + 3];
                }

                src = t.data();
                break;

            case GlFormat::From565:
            case GlFormat::From1555:
            case GlFormat::From4444:
                t.resize(pixels * 4);

                for (size_t k = 0; k < pixels && k * 2 + 1 < m.data.size(); k++)
                {
                    uint16_t v = (uint16_t)(src[k * 2] | (src[k * 2 + 1] << 8));
                    uint8_t* d = t.data() + k * 4;

                    if (f.kind == GlFormat::From565)
                    {
                        d[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31);
                        d[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
                        d[2] = (uint8_t)((v & 31) * 255 / 31);
                        d[3] = 255;
                    }
                    else if (f.kind == GlFormat::From1555)
                    {
                        d[0] = (uint8_t)(((v >> 10) & 31) * 255 / 31);
                        d[1] = (uint8_t)(((v >> 5) & 31) * 255 / 31);
                        d[2] = (uint8_t)((v & 31) * 255 / 31);
                        d[3] = (v & 0x8000) ? 255 : 0;
                    }
                    else
                    {
                        d[0] = (uint8_t)(((v >> 8) & 15) * 17);
                        d[1] = (uint8_t)(((v >> 4) & 15) * 17);
                        d[2] = (uint8_t)((v & 15) * 17);
                        d[3] = (uint8_t)(((v >> 12) & 15) * 17);
                    }
                }

                src = t.data();
                break;

            case GlFormat::Dxt:
                // S3TC в 2D не означает поддержки объёмных текстур. Распаковываем
                // по слою, чтобы не держать в памяти ещё и полный объём RGBA.
                if (volume)
                {
                    if (!s.glCreated[i])
                    {
                        glTexImage3D(target, (GLint)mip, (GLint)f.internal, (GLsizei)m.width, (GLsizei)m.height,
                            (GLsizei)m.depth, 0, f.format, f.type, nullptr);
                        s.glCreated[i] = 1;
                    }
                    const size_t layerBytes = (size_t)m.pitch * ((m.height + 3) / 4);
                    for (uint32_t z = 0; z < m.depth; z++)
                    {
                        DecodeDxt(s.format, src + z * layerBytes, m.width, m.height, t);
                        glTexSubImage3D(target, (GLint)mip, 0, 0, (GLint)z, (GLsizei)m.width, (GLsizei)m.height,
                            1, f.format, f.type, t.data());
                    }
                    gl->uploads++;
                    continue;
                }
                DecodeDxt(s.format, src, m.width, m.height, t);
                src = t.data();
                break;

            case GlFormat::FromL16:
                t.resize(pixels);

                for (size_t k = 0; k < pixels && k * 2 + 1 < m.data.size(); k++)
                {
                    t[k] = src[k * 2 + 1];
                }

                src = t.data();
                break;

            case GlFormat::FromRg16:
            case GlFormat::FromRgba16:
            {
                const int n = f.kind == GlFormat::FromRg16 ? 2 : 4;
                t.resize(pixels * n * 4);
                float* d = reinterpret_cast<float*>(t.data());

                for (size_t k = 0; k < pixels * n && k * 2 + 1 < m.data.size(); k++)
                {
                    d[k] = (uint16_t)(src[k * 2] | (src[k * 2 + 1] << 8)) / 65535.0f;
                }

                src = t.data();
                break;
            }

            case GlFormat::From1010102:
                t.resize(pixels * 4);

                for (size_t k = 0; k < pixels && k * 4 + 3 < m.data.size(); k++)
                {
                    uint32_t v;
                    std::memcpy(&v, src + k * 4, 4);
                    v = (v & 0xC00FFC00u) | ((v & 0x3FF00000u) >> 20) | ((v & 0x3FFu) << 20);
                    std::memcpy(t.data() + k * 4, &v, 4);
                }

                src = t.data();
                break;

            case GlFormat::Depth:
                src = nullptr;
                break;

            default:
                break;
            }

            if (volume)
            {
                if (!s.glCreated[i])
                {
                    glTexImage3D(GL_TEXTURE_3D, (GLint)mip, (GLint)f.internal, (GLsizei)m.width, (GLsizei)m.height, (GLsizei)m.depth, 0, f.format, f.type, src);
                    s.glCreated[i] = 1;
                }
                else
                {
                    glTexSubImage3D(GL_TEXTURE_3D, (GLint)mip, 0, 0, 0, (GLsizei)m.width, (GLsizei)m.height, (GLsizei)m.depth, f.format, f.type, src);
                }
            }
            else if (!s.glCreated[i])
            {
                glTexImage2D(image, (GLint)mip, (GLint)f.internal, (GLsizei)m.width, (GLsizei)m.height, 0, f.format, f.type, src);
                s.glCreated[i] = 1;
            }
            else if (src)
            {
                glTexSubImage2D(image, (GLint)mip, 0, 0, (GLsizei)m.width, (GLsizei)m.height, f.format, f.type, src);
            }

            gl->uploads++;
        }
    }
}


// память изменена гостем
void PcSvga3d::GlMarkDirty(uint32_t sid, uint32_t face, uint32_t mip, uint64_t lo, uint64_t hi)
{
    auto it = surfaces.find(sid);

    if (it == surfaces.end())
    {
        return;
    }

    Surface& s = it->second;
    s.dirtyLo = std::min(s.dirtyLo, lo);
    s.dirtyHi = std::max(s.dirtyHi, hi);

    size_t i = (size_t)face * s.mips + mip;

    if (s.imgDirty.size() != s.images.size())
    {
        s.imgDirty.assign(s.images.size(), 1);
    }
    else if (i < s.imgDirty.size())
    {
        s.imgDirty[i] = 1;
    }

    s.anyDirty = true;
}


// Прочитать только те грани и уровни, которые менялись на видеокарте.
void PcSvga3d::GlSync(uint32_t sid)
{
    auto it = surfaces.find(sid);

    if (it == surfaces.end() || !it->second.glTex || !gl)
    {
        return;
    }

    Surface& s = it->second;
    if (std::none_of(s.images.begin(), s.images.end(), [](const Mip& m) { return m.glNewer; }))
    {
        return;
    }

    syncs++;
    const auto syncStart = std::chrono::steady_clock::now();
    GlFormat f = FormatOf(s.format);

    if (f.kind == GlFormat::Depth || f.kind == GlFormat::Dxt || s.glTarget == GL_TEXTURE_3D)
    {
        return;
    }

    glBindFramebuffer(GL_READ_FRAMEBUFFER, gl->readFbo);

    for (size_t i = 0; i < s.images.size(); i++)
    {
        Mip& m = s.images[i];

        if (!m.glNewer)
        {
            continue;
        }

        m.glNewer = false;
        m.Alloc();
        const GLenum image = s.glTarget == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)(i / s.mips) : GL_TEXTURE_2D;
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, image, s.glTex, (GLint)(i % s.mips));
        glReadBuffer(GL_COLOR_ATTACHMENT0);

        const size_t pixels = (size_t)m.width * m.height;
        auto& t = gl->temp;

        if (f.kind == GlFormat::Rgba8Swap && pixels <= m.data.size() / 4)
        {
            // GLES only guarantees RGBA/UNSIGNED_BYTE and the pair advertised
            // for the bound read framebuffer. Query it once, never per draw.
            if (!gl->desktop && !gl->readPairKnown && f.internal == GL_RGBA8)
            {
                GLint format = 0, type = 0;
                glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT, &format);
                glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &type);
                gl->readBgra = format == GL_BGRA && type == GL_UNSIGNED_BYTE;
                gl->readPairKnown = true;
            }
            const bool bgra = gl->desktop || (gl->readBgra && f.internal == GL_RGBA8);
            glReadPixels(0, 0, (GLsizei)m.width, (GLsizei)m.height, bgra ? GL_BGRA : GL_RGBA, GL_UNSIGNED_BYTE, m.data.data());
            if (!bgra)
            {
                // In-place shuffle avoids a second full-size allocation.
                uint8_t* d = m.data.data();
                for (size_t k = 0; k < pixels; ++k, d += 4) std::swap(d[0], d[2]);
            }
        }
        else if ((f.kind == GlFormat::From565 || f.kind == GlFormat::From1555 ||
                  f.kind == GlFormat::From4444) && pixels <= m.data.size() / 2)
        {
            t.resize(pixels * 4);
            glReadPixels(0, 0, (GLsizei)m.width, (GLsizei)m.height, GL_RGBA, GL_UNSIGNED_BYTE, t.data());

            for (size_t k = 0; k < pixels; k++)
            {
                const uint8_t* q = t.data() + k * 4;
                uint16_t v;
                if (f.kind == GlFormat::From565)
                    v = (uint16_t)(((q[0] >> 3) << 11) | ((q[1] >> 2) << 5) | (q[2] >> 3));
                else if (f.kind == GlFormat::From1555)
                    v = (uint16_t)(((f.alphaOne || q[3] >= 128) ? 0x8000 : 0) |
                        ((q[0] >> 3) << 10) | ((q[1] >> 3) << 5) | (q[2] >> 3));
                else
                    v = (uint16_t)(((q[3] >> 4) << 12) | ((q[0] >> 4) << 8) | ((q[1] >> 4) << 4) | (q[2] >> 4));
                std::memcpy(m.data.data() + k * 2, &v, 2);
            }
        }
        else if (f.kind == GlFormat::Raw && m.data.size() >= pixels * f.bytes)
        {
            glReadPixels(0, 0, (GLsizei)m.width, (GLsizei)m.height, f.format, f.type, m.data.data());
        }

        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, image, 0, 0);
    }

    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    gl->activeUnit = -1;
    nsSync += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - syncStart).count();
}


// цели рисования контекста -> FBO
bool PcSvga3d::GlBindTargets(Context& ctx, uint32_t& width, uint32_t& height)
{
    // те же цели, что в прошлый раз: FBO не трогаем (переподключение заставляет драйвер проверять его заново)
    uint32_t key[30];

    for (int i = 0; i < 10; i++)
    {
        key[i * 3] = ctx.targets[i].sid;
        key[i * 3 + 1] = ctx.targets[i].face;
        key[i * 3 + 2] = ctx.targets[i].mip;
    }

    bool ready = gl->fboValid && std::memcmp(key, gl->fboKey, sizeof(key)) == 0;

    if (ready)
    {
        for (int t = 2; t < 10; t++)
        {
            auto it = surfaces.find(ctx.targets[t].sid);

            if (it != surfaces.end())
            {
                if (!it->second.glTex || it->second.anyDirty)
                {
                    ready = false;
                    break;
                }

                const Target& tg = ctx.targets[t];

                if (Mip* m = Image(tg.sid, tg.face, tg.mip))
                {
                    m->glNewer = true;
                }
            }
        }

        auto zi0 = surfaces.find(ctx.targets[0].sid);

        if (zi0 != surfaces.end() && (!zi0->second.glTex || zi0->second.anyDirty))
        {
            ready = false;
        }
    }

    if (ready)
    {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl->fbo);
        width = gl->fboW;
        height = gl->fboH;
        return width != 0;
    }

    gl->activeUnit = -1;
    std::memset(gl->boundTex, 0, sizeof(gl->boundTex));
    std::memset(gl->boundTarget, 0, sizeof(gl->boundTarget));
    std::memset(gl->fboKey, 0, sizeof(gl->fboKey));
    gl->fboValid = false;
    glActiveTexture(GL_TEXTURE0 + 15);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl->fbo);
    GLenum buffers[8];
    int count = 0;
    width = height = 0;

    for (int t = 0; t < 8; t++)
    {
        const Target& tg = ctx.targets[2 + t];
        auto it = surfaces.find(tg.sid);
        Mip* m = it != surfaces.end() ? Image(tg.sid, tg.face, tg.mip) : nullptr;
        GLuint tex = 0;
        GLenum image = GL_TEXTURE_2D;

        if (m)
        {
            GlTextureReady(it->second);
            tex = it->second.glTex;
            image = it->second.glTarget == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + tg.face : GL_TEXTURE_2D;
            m->glNewer = true;

            if (!width)
            {
                width = m->width;
                height = m->height;
            }

            buffers[t] = GL_COLOR_ATTACHMENT0 + t;
            count = t + 1;
        }
        else
        {
            buffers[t] = GL_NONE;
        }

        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + t, image, tex, tex ? (GLint)tg.mip : 0);
    }

    const Target& z = ctx.targets[0];
    auto zi = surfaces.find(z.sid);
    Mip* zm = zi != surfaces.end() ? Image(z.sid, z.face, z.mip) : nullptr;
    GLuint ztex = 0;

    if (zm)
    {
        GlTextureReady(zi->second);
        ztex = zi->second.glTex;

        if (!width)
        {
            width = zm->width;
            height = zm->height;
        }
    }

    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, ztex, ztex ? (GLint)z.mip : 0);
    glDrawBuffers(count ? count : 1, buffers);

    if (!width)
    {
        return false;
    }

    std::memcpy(gl->fboKey, key, sizeof(key));
    gl->fboValid = true;
    gl->fboW = width;
    gl->fboH = height;
    return true;
}


bool PcSvga3d::GlClear(const uint32_t* b, uint32_t size)
{
    if (size < 20)
    {
        return true;
    }

    clears++;

    Context& ctx = contexts[b[0]];
    uint32_t width, height;

    if (!GlBindTargets(ctx, width, height))
    {
        return true;
    }

    const uint32_t flags = b[1], color = b[2];
    GLbitfield mask = 0;
    gl->stateValid = false;

    if (flags & 1)
    {
        mask |= GL_COLOR_BUFFER_BIT;
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f, ((color >> 24) & 255) / 255.0f);
    }

    if (flags & 2)
    {
        mask |= GL_DEPTH_BUFFER_BIT;
        glDepthMask(GL_TRUE);
        if (gl->desktop) glClearDepth(std::clamp(AsFloat(b[3]), 0.0f, 1.0f));
        else glClearDepthf(std::clamp(AsFloat(b[3]), 0.0f, 1.0f));
    }

    if (flags & 4)
    {
        mask |= GL_STENCIL_BUFFER_BIT;
        glStencilMask(0xFF);
        glClearStencil((GLint)(b[4] & 0xFF));
    }

    const uint32_t rects = (size - 20) / 16;

    if (!rects)
    {
        glDisable(GL_SCISSOR_TEST);
        glClear(mask);
        return true;
    }

    glEnable(GL_SCISSOR_TEST);

    for (uint32_t r = 0; r < rects; r++)
    {
        glScissor((GLint)b[5 + r * 4], (GLint)b[6 + r * 4], (GLsizei)b[7 + r * 4], (GLsizei)b[8 + r * 4]);
        glClear(mask);
    }

    return true;
}


// копирование и растяжение: src {sid,face,mip}, dst {sid,face,mip}, прямоугольники
bool PcSvga3d::GlBlit(uint32_t ssid, uint32_t sface, uint32_t smip, uint32_t dsid, uint32_t dface, uint32_t dmip,
    int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, bool linear)
{
    auto si = surfaces.find(ssid), di = surfaces.find(dsid);

    Mip* dst = Image(dsid, dface, dmip);

    if (si == surfaces.end() || di == surfaces.end() || !Image(ssid, sface, smip) || !dst)
    {
        return false;
    }

    GlFormat sf = FormatOf(si->second.format), df = FormatOf(di->second.format);

    if (sf.kind == GlFormat::Dxt || df.kind == GlFormat::Dxt || (sf.kind == GlFormat::Depth) != (df.kind == GlFormat::Depth))
    {
        return false;
    }

    glActiveTexture(GL_TEXTURE0 + 15);
    gl->activeUnit = 15;
    gl->boundTex[15] = 0;
    gl->boundTarget[15] = 0;
    GlTextureReady(si->second);
    GlTextureReady(di->second);

    const bool depth = sf.kind == GlFormat::Depth;
    const GLenum attach = depth ? GL_DEPTH_STENCIL_ATTACHMENT : GL_COLOR_ATTACHMENT0;
    GLenum simg = si->second.glTarget == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + sface : GL_TEXTURE_2D;
    GLenum dimg = di->second.glTarget == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + dface : GL_TEXTURE_2D;

    gl->fboValid = false;
    gl->stateValid = false;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, gl->readFbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attach, simg, si->second.glTex, (GLint)smip);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl->fbo);

    // цели контекста в fbo будут выставлены заново при следующей отрисовке
    for (int t = 0; t < 8; t++)
    {
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + t, GL_TEXTURE_2D, 0, 0);
    }

    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, attach, dimg, di->second.glTex, (GLint)dmip);

    if (!depth)
    {
        const GLenum one = GL_COLOR_ATTACHMENT0;
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glDrawBuffers(1, &one);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }

    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(sx, sy, sx + sw, sy + sh, dx, dy, dx + dw, dy + dh, depth ? (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT) : GL_COLOR_BUFFER_BIT,
        (linear && !depth) ? GL_LINEAR : GL_NEAREST);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, attach, simg, 0, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);

    dst->glNewer = !depth;
    return true;
}


// ---- программы ----
static GLuint CompileStage(GLenum stage, const std::string& text, bool dump)
{
    GLuint sh = glCreateShader(stage);
    const char* src = text.c_str();
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);

    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);

    if (!ok || dump)
    {
        char log[2048] = {};
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);

        if (pcTrace)
        {
            std::fprintf(pcTrace, "glsl %s %s:\n%s\n%s\n", stage == GL_VERTEX_SHADER ? "vs" : "ps", ok ? "ok" : "ERROR", log, text.c_str());
            std::fflush(pcTrace);
        }
    }

    return sh;
}


static const char* const FfVertex =
    "in vec4 a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10;\n"
    "uniform mat4 WVP; uniform vec4 VP; uniform int PosT;\n";


static const char* const FfPixelCode =
    "uniform ivec4 StOps[4]; uniform ivec4 StArgs[4]; uniform int StCoord[4]; uniform vec4 TFactor; uniform int SpecOn;\n"
    "uniform sampler2D S0, S1, S2, S3;\n"
    "vec4 stTex(int i, vec2 c) { if (i == 0) return texture(S0, c); if (i == 1) return texture(S1, c); if (i == 2) return texture(S2, c); return texture(S3, c); }\n"
    "vec4 stArg(int code, vec4 cur, vec4 dif, vec4 tex, vec4 spec) { if (code == 1) return TFactor; if (code == 2) return cur; if (code == 3) return dif; if (code == 4) return tex; if (code == 5) return spec; return cur; }\n"
    "float stOp(int op, float a, float b, float ta, float ca, float da) {\n"
    " if (op == 2) return a; if (op == 3) return b; if (op == 4) return a * b; if (op == 5) return a + b; if (op == 6) return a + b - 0.5; if (op == 7) return a - b;\n"
    " if (op == 8) return mix(b, a, ta); if (op == 9) return mix(b, a, da); if (op == 10) return mix(b, a, ca); if (op == 12) return a * b * 2.0; if (op == 13) return a * b * 4.0;\n"
    " if (op == 16) return a + b * (1.0 - ta); if (op == 17) return (a + b - 0.5) * 2.0; if (op == 18) return a + b - a * b; return a * b; }\n";


PcSvga3d::GlProgramPtr PcSvga3d::GlGetProgram(Context& ctx)
{
    auto vsIt = ctx.shaders.find((1u << 24) | ctx.vs);
    auto psIt = ctx.shaders.find((2u << 24) | ctx.ps);
    static const std::shared_ptr<Sm3::Shader> none;
    const auto& vs = vsIt != ctx.shaders.end() ? vsIt->second : none;
    const auto& ps = psIt != ctx.shaders.end() ? psIt->second : none;
    if (gl->current && gl->current->keepVs == vs && gl->current->keepPs == ps)
        return gl->current;

    auto key = std::make_pair((const void*)vs.get(), (const void*)ps.get());
    auto found = gl->programs.find(key);

    if (found != gl->programs.end())
    {
        return &found->second;
    }

    static const Sm3::Shader empty;
    Translator vsT(vs ? *vs : empty), psT(ps ? *ps : empty);

    if (gl->dumpGlsl && pcTrace)
    {
        std::fprintf(pcTrace, "glsl program vs %u ps %u\n", ctx.vs, ctx.ps);
    }

    if (vs) vsT.Run();
    if (ps) psT.Run();

    const std::string head = gl->desktop ? "#version 330 core\n" :
        "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\nprecision highp samplerCube;\nprecision highp sampler3D;\n";

    // ---- имена varying ----
    std::set<std::string> vsOut, psIn;

    if (vs && vs->major >= 3)
    {
        for (auto& kv : vsT.outByReg) vsOut.insert(kv.second);
    }
    else
    {
        // старые VS и фиксированный конвейер: цвета и координаты
        vsOut.insert("V10_0");
        vsOut.insert("V10_1");
        vsOut.insert("V11_0");

        for (int i = 0; i < 8; i++)
        {
            vsOut.insert("V5_" + std::to_string(i));
        }
    }

    std::string psInputs;

    if (ps && ps->major >= 3)
    {
        for (auto& kv : psT.inByReg) psIn.insert(kv.second);
    }
    else
    {
        psIn.insert("V10_0");
        psIn.insert("V10_1");
        psIn.insert("V11_0");

        for (int i = 0; i < 8; i++)
        {
            psIn.insert("V5_" + std::to_string(i));
        }
    }

    // ---- вершинный шейдер ----
    std::string v = head + Helpers;
    v += "uniform vec2 HP; uniform float PtSize; uniform int BM;\n";
    v += "vec4 T; ivec4 a0v = ivec4(0); int aL = 0; bvec4 p0 = bvec4(false);\n";

    for (const auto& name : psIn)
    {
        v += "out vec4 " + name + ";\n";
    }

    for (const auto& name : vsOut)
    {
        if (!psIn.count(name))
        {
            v += "vec4 " + name + ";\n";     // пиксельному шейдеру не нужно: просто переменная
        }
    }

    if (vs)
    {
        int nc = vsT.g.relative ? 256 : vsT.g.maxConst + 1;
        // константы вершин и пикселей — разные: в GLSL одно имя было бы одной переменной
        v += "uniform vec4 CV[" + std::to_string(std::max(nc, 1)) + "];\nuniform ivec4 IV[16];\nuniform bool BV[16];\n#define C CV\n#define I IV\n#define B BV\n";

        for (int i = 0; i < 16; i++)
        {
            v += "in vec4 A" + std::to_string(i) + ";\nvec4 v" + std::to_string(i) + ";\n";
        }

        for (int i = 0; i < 32; i++)
        {
            v += "vec4 r" + std::to_string(i) + " = vec4(0.0);\n";
        }

        v += "vec4 oPos = vec4(0.0,0.0,0.0,1.0), oFog = vec4(1.0), oPts = vec4(1.0), oD0 = vec4(0.0), oD1 = vec4(0.0);\n";

        for (int i = 0; i < 8; i++)
        {
            v += "vec4 oT" + std::to_string(i) + " = vec4(0.0);\n";
        }

        for (int i = 0; i < 16; i++)
        {
            v += "vec4 o" + std::to_string(i) + " = vec4(0.0);\n";
        }

        v += "uniform sampler2D VS0;\n#define a0 a0v\n";

        // выборка в VS: все сэмплеры — заглушка VS0 (текстуры вершин почти не используются)
        std::string body = vsT.g.body;

        for (int i = 15; i >= 0; i--)
        {
            std::string from = "(S" + std::to_string(i) + ",";
            size_t at = 0;

            while ((at = body.find(from, at)) != std::string::npos)
            {
                body.replace(at, from.size(), "(VS0,");
                at += 5;
            }
        }

        v += "void body() {\n" + body + "}\n";
        v += "void main() {\n";

        for (int i = 0; i < 16; i++)
        {
            std::string n = std::to_string(i);
            v += "  v" + n + " = (BM & " + std::to_string(1 << i) + ") != 0 ? A" + n + ".bgra : A" + n + ";\n";
        }

        v += "  body();\n";

        if (vs->major >= 3)
        {
            if (vsT.g.posReg >= 0)
            {
                v += "  oPos = o" + std::to_string(vsT.g.posReg) + ";\n";
            }

            for (auto& kv : vsT.outByReg)
            {
                v += "  " + kv.second + " = o" + std::to_string(kv.first) + ";\n";
            }
        }
        else
        {
            v += "  V10_0 = clamp(oD0, 0.0, 1.0);\n  V10_1 = clamp(oD1, 0.0, 1.0);\n  V11_0 = oFog;\n";

            for (int i = 0; i < 8; i++)
            {
                v += "  V5_" + std::to_string(i) + " = oT" + std::to_string(i) + ";\n";
            }
        }

        for (const auto& name : psIn)
        {
            if (!vsOut.count(name))
            {
                v += "  " + name + " = vec4(0.0);\n";
            }
        }
    }
    else
    {
        // фиксированный конвейер: a0 позиция, a1 a2 цвета, a3.. координаты
        v += FfVertex;
        v += "vec4 oPos;\nvoid main() {\n";
        v += "  vec4 c0 = (BM & 2) != 0 ? a1.bgra : a1; vec4 c1 = (BM & 4) != 0 ? a2.bgra : a2;\n";
        v += "  if (PosT != 0) { float w = a0.w != 0.0 ? 1.0 / a0.w : 1.0; oPos = vec4(((a0.x - VP.x) / VP.z * 2.0 - 1.0) * w, (1.0 - (a0.y - VP.y) / VP.w * 2.0) * w, a0.z * w, w); }\n";
        v += "  else oPos = WVP * vec4(a0.xyz, 1.0);\n";
        v += "  V10_0 = c0; V10_1 = c1; V11_0 = vec4(1.0);\n";

        for (int i = 0; i < 8; i++)
        {
            v += "  V5_" + std::to_string(i) + " = " + (i < 8 ? "a" + std::to_string(3 + i) : std::string("vec4(0.0)")) + ";\n";
        }

        for (const auto& name : psIn)
        {
            if (!vsOut.count(name))
            {
                v += "  " + name + " = vec4(0.0);\n";
            }
        }
    }

    v += "  gl_PointSize = PtSize;\n";
    v += "  vec4 p = oPos;\n  p.xy += HP * p.w;\n  p.y = -p.y;\n  p.z = 2.0 * p.z - p.w;\n  gl_Position = p;\n}\n";

    // ---- пиксельный шейдер ----
    std::string f = head + Helpers;
    f += "uniform int AF; uniform float AR; uniform int FogOn; uniform vec4 FogC;\n";
    f += "vec4 T; int aL = 0; bvec4 p0 = bvec4(false);\n";

    for (const auto& name : psIn)
    {
        f += "in vec4 " + name + ";\n";
    }

    const int colorOuts = ps ? psT.g.colorOuts : 1;

    for (int i = 0; i < colorOuts; i++)
    {
        f += "layout(location = " + std::to_string(i) + ") out vec4 oC" + std::to_string(i) + ";\n";
    }

    if (ps)
    {
        int nc = psT.g.relative ? 224 : psT.g.maxConst + 1;
        f += "uniform vec4 C[" + std::to_string(std::max(nc, 1)) + "];\nuniform ivec4 I[16];\nuniform bool B[16];\n";

        for (int i = 0; i < 32; i++)
        {
            f += "vec4 r" + std::to_string(i) + " = vec4(0.0);\n";
        }

        for (int i = 0; i < 16; i++)
        {
            f += "vec4 v" + std::to_string(i) + " = vec4(0.0);\n";
        }

        for (int i = 0; i < 8; i++)
        {
            f += "vec4 t" + std::to_string(i) + ";\n";
        }

        f += "vec4 vPos;\n";

        for (int i = 0; i < 16; i++)
        {
            if (psT.g.samplers & (1u << i))
            {
                const int kind = psT.g.samplerType[i];
                f += std::string("uniform ") + (kind == 3 ? "samplerCube" : kind == 4 ? "sampler3D" : "sampler2D") + " S" + std::to_string(i) + ";\n";
            }
        }

        f += "void body() {\n" + psT.g.body + "}\n";
        f += "void main() {\n  vPos = vec4(gl_FragCoord.xy - 0.5, gl_FragCoord.z, 1.0);\n";

        if (ps->major >= 3)
        {
            for (auto& kv : psT.inByReg)
            {
                f += "  v" + std::to_string(kv.first) + " = " + kv.second + ";\n";
            }
        }
        else
        {
            f += "  v0 = V10_0; v1 = V10_1;\n";

            for (int i = 0; i < 8; i++)
            {
                f += "  t" + std::to_string(i) + " = V5_" + std::to_string(i) + ";\n";
            }
        }

        for (int i = 0; i < colorOuts; i++)
        {
            f += "  oC" + std::to_string(i) + " = vec4(0.0);\n";
        }

        f += "  body();\n";

        if (ps->major < 2)
        {
            f += "  oC0 = r0;\n";
        }
    }
    else
    {
        f += FfPixelCode;
        f += "void main() {\n  vec4 dif = V10_0, spec = V10_1, cur = dif;\n";

        const char* const coords[4] = { "V5_0", "V5_1", "V5_2", "V5_3" };
        (void)coords;

        f += "  vec2 tc[8]; tc[0]=V5_0.xy; tc[1]=V5_1.xy; tc[2]=V5_2.xy; tc[3]=V5_3.xy; tc[4]=V5_4.xy; tc[5]=V5_5.xy; tc[6]=V5_6.xy; tc[7]=V5_7.xy;\n";
        f += "  for (int s = 0; s < 4; s++) {\n";
        f += "    if (StOps[s].x == 1) break;\n";
        f += "    vec4 tex = StOps[s].z != 0 ? stTex(s, tc[StCoord[s] & 7]) : vec4(1.0);\n";
        f += "    vec4 c1 = stArg(StArgs[s].x, cur, dif, tex, spec), c2 = stArg(StArgs[s].y, cur, dif, tex, spec);\n";
        f += "    vec4 a1 = stArg(StArgs[s].z, cur, dif, tex, spec), a2 = stArg(StArgs[s].w, cur, dif, tex, spec);\n";
        f += "    vec4 o; for (int k = 0; k < 3; k++) o[k] = clamp(stOp(StOps[s].x, c1[k], c2[k], tex.a, cur.a, dif.a), 0.0, 1.0);\n";
        f += "    o.a = clamp(stOp(StOps[s].y, a1.a, a2.a, tex.a, cur.a, dif.a), 0.0, 1.0);\n";
        f += "    cur = o;\n  }\n";
        f += "  if (SpecOn != 0) cur.rgb = min(vec3(1.0), cur.rgb + spec.rgb);\n";
        f += "  oC0 = cur;\n";
    }

    // туман и проверка альфы (то, что D3D делает после шейдера)
    f += "  if (FogOn != 0) oC0.rgb = mix(FogC.rgb, oC0.rgb, clamp(V11_0.x, 0.0, 1.0));\n";
    f += "  if (AF != 0) { float a = clamp(oC0.a, 0.0, 1.0); bool pass = AF == 2 ? a < AR : AF == 3 ? a == AR : AF == 4 ? a <= AR : AF == 5 ? a > AR : AF == 6 ? a != AR : AF == 7 ? a >= AR : AF != 1; if (!pass) discard; }\n";
    f += "}\n";

    if (ps && ps->major >= 3 && !psIn.count("V11_0"))
    {
        // в ps 3.0 тумана нет
        size_t at = f.find("  if (FogOn != 0) oC0.rgb");
        size_t end = f.find('\n', at);
        f.erase(at, end - at + 1);
    }

    GLuint vsh = CompileStage(GL_VERTEX_SHADER, v, gl->dumpGlsl);
    GLuint fsh = CompileStage(GL_FRAGMENT_SHADER, f, gl->dumpGlsl);
    Program p;
    p.prog = glCreateProgram();
    glAttachShader(p.prog, vsh);
    glAttachShader(p.prog, fsh);

    for (int i = 0; i < 16; i++)
    {
        glBindAttribLocation(p.prog, (GLuint)i, ((vs ? "A" : "a") + std::to_string(i)).c_str());
    }

    glLinkProgram(p.prog);
    glDeleteShader(vsh);
    glDeleteShader(fsh);

    GLint linked = 0;
    glGetProgramiv(p.prog, GL_LINK_STATUS, &linked);
    gl->compiled++;
    compiled++;

    if (!linked)
    {
        gl->failedLinks++;

        if (pcTrace)
        {
            char log[2048] = {};
            glGetProgramInfoLog(p.prog, sizeof(log), nullptr, log);
            std::fprintf(pcTrace, "glsl link ERROR: %s\n", log);
            std::fflush(pcTrace);
        }
    }

    glUseProgram(p.prog);
    p.keepVs = vs;
    p.keepPs = ps;
    p.alphaTaps = (vs && ps) ? Sm3::AlphaFilterTaps(*vs, *ps) : 0;

    p.cVs = glGetUniformLocation(p.prog, "CV");
    p.cPs = glGetUniformLocation(p.prog, "C");
    p.iVs = glGetUniformLocation(p.prog, "IV");
    p.iPs = glGetUniformLocation(p.prog, "I");
    p.bVs = glGetUniformLocation(p.prog, "BV");
    p.bPs = glGetUniformLocation(p.prog, "B");
    p.nVs = vs ? (vsT.g.relative ? 256 : vsT.g.maxConst + 1) : 0;
    p.nPs = ps ? (psT.g.relative ? 224 : psT.g.maxConst + 1) : 0;
    p.bgra = glGetUniformLocation(p.prog, "BM");
    p.halfPixel = glGetUniformLocation(p.prog, "HP");
    p.pointSize = glGetUniformLocation(p.prog, "PtSize");
    p.alphaFunc = glGetUniformLocation(p.prog, "AF");
    p.alphaRef = glGetUniformLocation(p.prog, "AR");
    p.fogOn = glGetUniformLocation(p.prog, "FogOn");
    p.fogColor = glGetUniformLocation(p.prog, "FogC");
    p.wvp = glGetUniformLocation(p.prog, "WVP");
    p.viewport = glGetUniformLocation(p.prog, "VP");
    p.posT = glGetUniformLocation(p.prog, "PosT");
    p.stageOps = glGetUniformLocation(p.prog, "StOps");
    p.stageArgs = glGetUniformLocation(p.prog, "StArgs");
    p.stageCoord = glGetUniformLocation(p.prog, "StCoord");
    p.tfactor = glGetUniformLocation(p.prog, "TFactor");
    p.specular = glGetUniformLocation(p.prog, "SpecOn");
    p.samplers = ps ? psT.g.samplers : 0xF;

    if (ps)
    {
        std::memcpy(p.samplerType, psT.g.samplerType, sizeof(p.samplerType));
    }

    for (int i = 0; i < 16; i++)
    {
        GLint s = glGetUniformLocation(p.prog, ("S" + std::to_string(i)).c_str());

        if (s >= 0)
        {
            glUniform1i(s, i);
        }
    }

    return &gl->programs.emplace(key, std::move(p)).first->second;
}


// ---- отрисовка ----
void PcSvga3d::GlDraw(const uint32_t* b, uint32_t size)
{
    if (size < 12)
    {
        return;
    }

    const uint32_t nDecl = b[1], nRange = b[2];

    if (nDecl > 32 || nRange > 64 || 12 + nDecl * 36 + nRange * 28 > size)
    {
        return;
    }

    auto cit = contexts.find(b[0]);

    if (cit == contexts.end())
    {
        return;
    }

    draws++;

    Context& ctx = cit->second;
    uint32_t rtW, rtH;

    if (!GlBindTargets(ctx, rtW, rtH))
    {
        return;
    }

    Program* p = static_cast<Program*>(GlGetProgram(ctx));

    const bool newProgram = gl->current != p;
    if (newProgram)
    {
        glUseProgram(p->prog);
        gl->current = p;
    }

    const uint32_t* rs = ctx.rs;

    // ---- состояния ----
    float vx = ctx.viewport[0], vy = ctx.viewport[1], vw = ctx.viewport[2], vh = ctx.viewport[3];

    if (vw <= 0 || vh <= 0)
    {
        vx = vy = 0;
        vw = (float)rtW;
        vh = (float)rtH;
    }

    const float vpNow[4] = { vx, vy, vw, vh };
    const bool sameState = gl->stateValid && std::memcmp(gl->lastRs, rs, sizeof(gl->lastRs)) == 0 && std::memcmp(gl->lastViewport, vpNow, sizeof(vpNow)) == 0 &&
        gl->lastZ[0] == ctx.zmin && gl->lastZ[1] == ctx.zmax && std::memcmp(gl->lastScissor, ctx.scissor, sizeof(ctx.scissor)) == 0;

    if (!sameState)
    {
    std::memcpy(gl->lastRs, rs, sizeof(gl->lastRs));
    std::memcpy(gl->lastViewport, vpNow, sizeof(vpNow));
    gl->lastZ[0] = ctx.zmin;
    gl->lastZ[1] = ctx.zmax;
    std::memcpy(gl->lastScissor, ctx.scissor, sizeof(ctx.scissor));
    gl->stateValid = true;

    glViewport((GLint)vx, (GLint)vy, (GLsizei)vw, (GLsizei)vh);
    if (gl->desktop) glDepthRange(std::clamp(ctx.zmin, 0.0f, 1.0f), std::clamp(ctx.zmax, 0.0f, 1.0f));
    else glDepthRangef(std::clamp(ctx.zmin, 0.0f, 1.0f), std::clamp(ctx.zmax, 0.0f, 1.0f));

    if (ctx.scissor[2] && ctx.scissor[3] && rs[55])
    {
        glEnable(GL_SCISSOR_TEST);
        glScissor((GLint)ctx.scissor[0], (GLint)ctx.scissor[1], (GLsizei)ctx.scissor[2], (GLsizei)ctx.scissor[3]);
    }
    else
    {
        glDisable(GL_SCISSOR_TEST);
    }

    if (rs[1]) glEnable(GL_DEPTH_TEST);
    else glDisable(GL_DEPTH_TEST);

    glDepthFunc(CmpGl(rs[36]));
    glDepthMask(rs[2] ? GL_TRUE : GL_FALSE);

    if (rs[5])
    {
        glEnable(GL_BLEND);

        if (rs[93])
        {
            glBlendFuncSeparate(BlendGl(rs[32]), BlendGl(rs[33]), BlendGl(rs[94]), BlendGl(rs[95]));
            glBlendEquationSeparate(EquationGl(rs[34]), EquationGl(rs[96]));
        }
        else
        {
            glBlendFunc(BlendGl(rs[32]), BlendGl(rs[33]));
            glBlendEquation(EquationGl(rs[34]));
        }

        const uint32_t bc = rs[56];
        glBlendColor(((bc >> 16) & 255) / 255.0f, ((bc >> 8) & 255) / 255.0f, (bc & 255) / 255.0f, ((bc >> 24) & 255) / 255.0f);
    }
    else
    {
        glDisable(GL_BLEND);
    }

    const uint32_t wm = rs[47];
    glColorMask((wm & 1) != 0, (wm & 2) != 0, (wm & 4) != 0, (wm & 8) != 0);

    // обход граней: строка 0 памяти = нижняя строка GL, поэтому «по часовой» D3D — GL_CCW
    glFrontFace(rs[43] == 2 ? GL_CW : GL_CCW);

    if ((rs[35] == 2 || rs[35] == 3) && !gl->noCull)
    {
        glEnable(GL_CULL_FACE);
        glCullFace(rs[35] == 2 ? GL_FRONT : GL_BACK);
    }
    else
    {
        glDisable(GL_CULL_FACE);
    }

    if (rs[8])
    {
        glEnable(GL_STENCIL_TEST);
        const GLint ref = (GLint)rs[13];

        if (rs[57])
        {
            glStencilFuncSeparate(GL_FRONT, CmpGl(rs[38]), ref, rs[14]);
            glStencilOpSeparate(GL_FRONT, StencilOpGl(rs[39]), StencilOpGl(rs[40]), StencilOpGl(rs[41]));
            glStencilFuncSeparate(GL_BACK, CmpGl(rs[58]), ref, rs[14]);
            glStencilOpSeparate(GL_BACK, StencilOpGl(rs[59]), StencilOpGl(rs[60]), StencilOpGl(rs[61]));
        }
        else
        {
            glStencilFunc(CmpGl(rs[38]), ref, rs[14]);
            glStencilOp(StencilOpGl(rs[39]), StencilOpGl(rs[40]), StencilOpGl(rs[41]));
        }

        glStencilMask(rs[15]);
    }
    else
    {
        glDisable(GL_STENCIL_TEST);
    }

    const float slope = AsFloat(rs[63]), bias = AsFloat(rs[64]);

    if (slope != 0 || bias != 0)
    {
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(slope, bias * 16777215.0f);
    }
    else
    {
        glDisable(GL_POLYGON_OFFSET_FILL);
    }
    }

    // ---- переменные ----
    if (newProgram || !sameState)
    {
        if (p->halfPixel >= 0) glUniform2f(p->halfPixel, 1.0f / vw, 1.0f / vh);
        if (p->pointSize >= 0) glUniform1f(p->pointSize, rs[19] ? std::max(AsFloat(rs[19]), 1.0f) : 1.0f);
        if (p->alphaFunc >= 0) glUniform1i(p->alphaFunc, rs[3] ? (GLint)rs[37] : 0);
        if (p->alphaRef >= 0) glUniform1f(p->alphaRef, AsFloat(rs[42]));

        if (p->fogOn >= 0)
        {
            glUniform1i(p->fogOn, rs[6] ? 1 : 0);
            const uint32_t fc = rs[25];
            if (p->fogColor >= 0) glUniform4f(p->fogColor, ((fc >> 16) & 255) / 255.0f, ((fc >> 8) & 255) / 255.0f, (fc & 255) / 255.0f, 1.0f);
        }
    }

    // константы
    if (p->constGen != ctx.constGen || p->lastCid != b[0])
    {
        p->constGen = ctx.constGen;
        p->lastCid = b[0];

        const GLint cv = p->cVs, iv = p->iVs, bv = p->bVs, cp = p->cPs, ip = p->iPs, bp = p->bPs;

        if (cv >= 0 && p->nVs > 0) glUniform4fv(cv, p->nVs, &ctx.vsConst[0].x);
        if (cp >= 0 && p->nPs > 0) glUniform4fv(cp, p->nPs, &ctx.psConst[0].x);
        if (iv >= 0) glUniform4iv(iv, 16, &ctx.vsInt[0][0]);
        if (ip >= 0) glUniform4iv(ip, 16, &ctx.psInt[0][0]);

        GLint bools[16];

        if (bv >= 0)
        {
            for (int i = 0; i < 16; i++) bools[i] = ctx.vsBool[i] ? 1 : 0;
            glUniform1iv(bv, 16, bools);
        }

        if (bp >= 0)
        {
            for (int i = 0; i < 16; i++) bools[i] = ctx.psBool[i] ? 1 : 0;
            glUniform1iv(bp, 16, bools);
        }
    }

    // ---- текстуры ----
    enum { TsBind = 1, TsColorOp = 2, TsColorArg1 = 3, TsColorArg2 = 4, TsAlphaOp = 5, TsAlphaArg1 = 6, TsAlphaArg2 = 7, TsAddrU = 8, TsAddrV = 9, TsMip = 10, TsMag = 11, TsMin = 12, TsCoordIndex = 14, TsAddrW = 23 };

    GLint ops[16], args[16], coords[4];
    const bool ffp = !p->keepPs;
    const bool sharedAlpha = Sm3::NeedsSharedAlphaTexture(p->alphaTaps, [&](unsigned s) {
        return surfaces.count(ctx.ts[s][TsBind]) != 0;
    });

    for (int s = 0; s < 16; s++)
    {
        if (!(p->samplers & (1u << s)))
        {
            continue;
        }

        const uint32_t* st = ctx.ts[sharedAlpha && unsigned(s) < p->alphaTaps ? 0 : s];
        auto it = surfaces.find(st[TsBind]);

        // Если привязка, фильтры и адресация сохранились, переключать
        // активный текстурный блок ради проверки параметров не требуется.
        auto activate = [&]()
        {
            if (gl->activeUnit == s) return;
            glActiveTexture(GL_TEXTURE0 + s);
            gl->activeUnit = s;
        };

        const int kind = p->samplerType[s] ? p->samplerType[s] : 2;
        const GLenum wanted = kind == 3 ? GL_TEXTURE_CUBE_MAP : kind == 4 ? GL_TEXTURE_3D : GL_TEXTURE_2D;

        if (it == surfaces.end() || it->second.images.empty())
        {
            if (!gl->boundTex[s] && gl->boundTarget[s] == wanted) continue;
            activate();
            glBindTexture(wanted, 0);
            gl->boundTex[s] = 0;
            gl->boundTarget[s] = wanted;
            continue;
        }

        Surface& tex = it->second;

        // цель рисования как текстура: память не трогаем, текстура и так свежая
        if (!tex.glTex || tex.anyDirty || gl->boundTex[s] != tex.glTex)
        {
            activate();
            GlTextureReady(tex);
            gl->boundTex[s] = tex.glTex;
            gl->boundTarget[s] = tex.glTarget;
        }

        if (tex.glTarget != wanted)
        {
            activate();
            glBindTexture(wanted, 0);
            gl->boundTex[s] = 0;
            gl->boundTarget[s] = wanted;
            continue;
        }

        const uint32_t mipF = st[TsMip], magF = st[TsMag], minF = st[TsMin];
        const bool hasMips = tex.mips > 1;
        const GLint mag = magF == 1 ? GL_NEAREST : GL_LINEAR;
        const GLint mn = !hasMips || mipF == 0 ? (minF == 1 ? GL_NEAREST : GL_LINEAR) :
            (minF == 1 ? (mipF == 1 ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_LINEAR) : (mipF == 1 ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR));

        auto address = [](uint32_t a) -> GLint
        {
            switch (a)
            {
            case 2: return GL_MIRRORED_REPEAT;
            case 3: case 4: case 5: case 6: return GL_CLAMP_TO_EDGE;
            default: return GL_REPEAT;
            }
        };

        const GLint au = address(st[TsAddrU]), av = address(st[TsAddrV]), aw = address(st[TsAddrW]);

        if (tex.sMin == mn && tex.sMag == mag && tex.sU == au && tex.sV == av &&
            (wanted == GL_TEXTURE_2D || tex.sW == aw)) continue;
        activate();
        if (tex.sMin != mn) { glTexParameteri(wanted, GL_TEXTURE_MIN_FILTER, mn); tex.sMin = mn; }
        if (tex.sMag != mag) { glTexParameteri(wanted, GL_TEXTURE_MAG_FILTER, mag); tex.sMag = mag; }
        if (tex.sU != au) { glTexParameteri(wanted, GL_TEXTURE_WRAP_S, au); tex.sU = au; }
        if (tex.sV != av) { glTexParameteri(wanted, GL_TEXTURE_WRAP_T, av); tex.sV = av; }

        if (wanted != GL_TEXTURE_2D && tex.sW != aw)
        {
            glTexParameteri(wanted, GL_TEXTURE_WRAP_R, aw);
            tex.sW = aw;
        }
    }

    if (ffp)
    {
        for (int s = 0; s < 4; s++)
        {
            const uint32_t* st = ctx.ts[s];
            const bool bound = surfaces.count(st[TsBind]) != 0;
            uint32_t cop = st[TsColorOp], aop = st[TsAlphaOp];

            if (cop == 0)
            {
                cop = s == 0 && bound ? 4 : 1;
            }

            if (aop == 0 || aop == 1)
            {
                aop = 3;
            }

            ops[s * 4] = (GLint)cop;
            ops[s * 4 + 1] = (GLint)aop;
            ops[s * 4 + 2] = bound ? 1 : 0;
            ops[s * 4 + 3] = 0;

            args[s * 4] = st[TsColorArg1] ? (GLint)(st[TsColorArg1] & 15) : 4;
            args[s * 4 + 1] = st[TsColorArg2] ? (GLint)(st[TsColorArg2] & 15) : 2;
            args[s * 4 + 2] = st[TsAlphaArg1] ? (GLint)(st[TsAlphaArg1] & 15) : 4;
            args[s * 4 + 3] = st[TsAlphaArg2] ? (GLint)(st[TsAlphaArg2] & 15) : 2;
            coords[s] = (GLint)(st[TsCoordIndex] & 7);
        }

        if (p->stageOps >= 0) glUniform4iv(p->stageOps, 4, ops);
        if (p->stageArgs >= 0) glUniform4iv(p->stageArgs, 4, args);
        if (p->stageCoord >= 0) glUniform1iv(p->stageCoord, 4, coords);

        if (p->tfactor >= 0)
        {
            const uint32_t tf = rs[53];
            glUniform4f(p->tfactor, ((tf >> 16) & 255) / 255.0f, ((tf >> 8) & 255) / 255.0f, (tf & 255) / 255.0f, ((tf >> 24) & 255) / 255.0f);
        }

        if (p->specular >= 0) glUniform1i(p->specular, rs[7] ? 1 : 0);
    }

    if (!p->keepVs)
    {
        // мир * вид * проекция: строки D3D (вектор слева) -> столбцы GL
        auto mul = [](const float* a, const float* m2, float* r)
        {
            for (int i = 0; i < 4; i++)
            {
                for (int j = 0; j < 4; j++)
                {
                    r[i * 4 + j] = a[i * 4] * m2[j] + a[i * 4 + 1] * m2[4 + j] + a[i * 4 + 2] * m2[8 + j] + a[i * 4 + 3] * m2[12 + j];
                }
            }
        };
        float wv[16], wvp[16];

        mul(ctx.transform[1], ctx.transform[2], wv);
        mul(wv, ctx.transform[3], wvp);

        if (p->wvp >= 0) glUniformMatrix4fv(p->wvp, 1, GL_FALSE, wvp);
        if (p->viewport >= 0) glUniform4f(p->viewport, vx, vy, vw, vh);
    }

    // ---- вершины ----
    const uint32_t* decls = b + 3;
    const uint32_t* ranges = decls + nDecl * 9;

    glBindVertexArray(gl->vao);

    // вход -> описание вершины
    int declOf[16];
    GLint bgraMask = 0;
    bool posT = false;

    for (int i = 0; i < 16; i++)
    {
        declOf[i] = -1;
    }

    if (p->keepVs)
    {
        for (const auto& d : p->keepVs->decls)
        {
            if (d.type != RegInput || d.reg >= 16)
            {
                continue;
            }

            for (uint32_t k = 0; k < nDecl; k++)
            {
                if (decls[k * 9 + 2] == d.usage && decls[k * 9 + 3] == d.index)
                {
                    declOf[d.reg] = (int)k;
                    break;
                }
            }
        }
    }
    else
    {
        for (uint32_t k = 0; k < nDecl; k++)
        {
            const uint32_t usage = decls[k * 9 + 2], index = decls[k * 9 + 3];

            if ((usage == 0 || usage == 9) && index == 0)
            {
                declOf[0] = (int)k;
                posT = usage == 9;
            }
            else if (usage == 10 && index < 2) declOf[1 + index] = (int)k;
            else if (usage == 5 && index < 8) declOf[3 + index] = (int)k;
        }

        if (p->posT >= 0 && p->lastPosT != (int)posT)
        {
            glUniform1i(p->posT, posT ? 1 : 0);
            p->lastPosT = (int)posT;
        }
    }

    struct TypeInfo { GLint size; GLenum type; GLboolean norm; };
    static const TypeInfo types[17] = {
        { 1, GL_FLOAT, GL_FALSE }, { 2, GL_FLOAT, GL_FALSE }, { 3, GL_FLOAT, GL_FALSE }, { 4, GL_FLOAT, GL_FALSE },
        { 4, GL_UNSIGNED_BYTE, GL_TRUE }, { 4, GL_UNSIGNED_BYTE, GL_FALSE }, { 2, GL_SHORT, GL_FALSE }, { 4, GL_SHORT, GL_FALSE },
        { 4, GL_UNSIGNED_BYTE, GL_TRUE }, { 2, GL_SHORT, GL_TRUE }, { 4, GL_SHORT, GL_TRUE }, { 2, GL_UNSIGNED_SHORT, GL_TRUE },
        { 4, GL_UNSIGNED_SHORT, GL_TRUE }, { 4, GL_UNSIGNED_INT_2_10_10_10_REV, GL_FALSE }, { 4, GL_INT_2_10_10_10_REV, GL_TRUE },
        { 2, GL_HALF_FLOAT, GL_FALSE }, { 4, GL_HALF_FLOAT, GL_FALSE },
    };

    for (uint32_t r = 0; r < nRange; r++)
    {
        const uint32_t* q = ranges + r * 7;
        const uint32_t prim = q[0], count = q[1], isid = q[2], ioff = q[3], width = q[5];
        const int32_t rbias = (int32_t)q[6];
        GLenum mode;
        GLsizei verts;

        switch (prim)
        {
        case 1: mode = GL_TRIANGLES; verts = (GLsizei)count * 3; break;
        case 2: mode = GL_POINTS; verts = (GLsizei)count; break;
        case 3: mode = GL_LINES; verts = (GLsizei)count * 2; break;
        case 4: mode = GL_LINE_STRIP; verts = (GLsizei)count + 1; break;
        case 5: mode = GL_TRIANGLE_STRIP; verts = (GLsizei)count + 2; break;
        case 6: mode = GL_TRIANGLE_FAN; verts = (GLsizei)count + 2; break;
        default: continue;
        }

        auto is = surfaces.find(isid);
        const bool indexed = is != surfaces.end() && (width == 2 || width == 4);
        bgraMask = 0;
        uint32_t enabled = 0;

        for (int i = 0; i < 16; i++)
        {
            if (declOf[i] < 0) continue;

            const uint32_t* d = decls + declOf[i] * 9;
            auto s = surfaces.find(d[4]);

            if (s == surfaces.end() || d[0] > 16) continue;

            GlBufferReady(s->second);
            const GLuint buffer = s->second.glBuf;
            if (!buffer) continue;
            enabled |= 1u << i;
            if (!(gl->enabledAttrs & (1u << i))) glEnableVertexAttribArray((GLuint)i);

            const TypeInfo& t = types[d[0]];
            int64_t start = (int64_t)d[5] + (int64_t)rbias * d[6];

            if (d[0] == 4)
            {
                bgraMask |= 1 << i;
            }

            auto& prev = gl->attrs[i];
            const uintptr_t offset = (uintptr_t)std::max<int64_t>(start, 0);
            if (prev.buffer != buffer || prev.type != d[0] || prev.stride != d[6] || prev.offset != offset)
            {
                gl->BindArray(buffer);
                glVertexAttribPointer((GLuint)i, t.size, t.type, t.norm, (GLsizei)d[6], reinterpret_cast<const void*>(offset));
                prev = {buffer, d[0], d[6], offset};
            }
        }

        uint32_t removed = gl->enabledAttrs & ~enabled;
        for (GLuint i = 0; removed; ++i, removed >>= 1)
            if (removed & 1) glDisableVertexAttribArray(i);
        gl->enabledAttrs = enabled;

        if (p->bgra >= 0 && p->lastBgra != bgraMask)
        {
            glUniform1i(p->bgra, bgraMask);
            p->lastBgra = bgraMask;
        }

        if (indexed)
        {
            GlBufferReady(is->second);
            if (gl->indexBuffer != is->second.glBuf)
            {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, is->second.glBuf);
                gl->indexBuffer = is->second.glBuf;
            }
            glDrawElements(mode, verts, width == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT, reinterpret_cast<const void*>((intptr_t)ioff));
        }
        else
        {
            glDrawArrays(mode, 0, verts);
        }

        trisOut += (uint64_t)count;
    }

    if (pcTrace && draws < 2000)
    {
        static int errors = 0;
        GLenum err = glGetError();

        if (err != GL_NO_ERROR && errors < 30)
        {
            errors++;
            std::fprintf(pcTrace, "svga3d gl error %04X after draw %llu\n", err, (unsigned long long)draws);
            std::fflush(pcTrace);
        }
    }
}

#else

// сборка без GL (32-битная Windows): только программный растеризатор
bool PcSvga3d::GlOn() { return false; }
void PcSvga3d::GlResetObjects() {}
void PcSvga3d::GlForget(Surface&) {}
void PcSvga3d::GlMarkDirty(uint32_t, uint32_t, uint32_t, uint64_t, uint64_t) {}
void PcSvga3d::GlSync(uint32_t) {}
bool PcSvga3d::GlClear(const uint32_t*, uint32_t) { return false; }
void PcSvga3d::GlDraw(const uint32_t*, uint32_t) {}
bool PcSvga3d::GlBlit(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, int, int, int, int, int, int, int, int, bool) { return false; }

#endif
