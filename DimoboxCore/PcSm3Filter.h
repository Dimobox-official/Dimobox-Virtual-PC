#pragma once
#include <cstddef>
#include "PcSm3.h"

namespace Sm3
{
    // Some legacy D3D9 draws supply only the centre texture of a multi-tap
    // alpha filter. Honor complete sets of bindings, including distinct images.
    // For incomplete sets, only infer a common image if both shader stages
    // describe the same filter. An unbound GLES sampler would return alpha 1.
    inline unsigned AlphaFilterTaps(const Shader& vs, const Shader& ps)
    {
        if (!ps.pixel || ps.major != 1 || ps.minor != 4 || vs.pixel || vs.major >= 3) return 0;
        constexpr unsigned mov = 1, add = 2, mad = 4, mul = 5, texld = 66;
        constexpr unsigned temp = 0, constant = 2, texCoord = 3, texOut = 6;
        unsigned taps = 0;
        for (const Instr& i : ps.code)
        {
            if (i.op != texld) break;
            if (i.dst.type != temp || i.dst.reg != taps || i.srcCount != 1 ||
                i.src[0].type != texCoord || i.src[0].reg != taps || i.src[0].modifier) return 0;
            ++taps;
        }
        if ((taps != 3 && taps != 5) || ps.code.size() < 2 * taps) return 0;
        for (std::size_t n = 2 * taps; n < ps.code.size(); ++n)
            if (ps.code[n].op == texld) return 0;
        for (unsigned n = 0; n < taps; ++n)
        {
            const auto& i = ps.code[taps+n];
            if (i.op != (n ? mad : mul) || i.dst.type != temp || i.dst.reg || i.dst.modifier != 1 ||
                i.src[0].type != temp || i.src[0].reg != n || i.src[0].swizzle != 0xff ||
                i.src[1].type != constant || i.src[1].reg != ps.code[taps].src[1].reg ||
                (n && (i.src[2].type != temp || i.src[2].reg || i.src[2].swizzle != 0))) return 0;
        }
        for (std::size_t first = 0; first + taps <= vs.code.size(); ++first)
        {
            const auto& centre = vs.code[first];
            if (centre.op != mov || centre.dst.type != texOut || centre.dst.reg || centre.src[0].type != temp) continue;
            for (unsigned n = 1; n < taps; ++n)
            {
                const auto& offset = vs.code[first+n];
                if (offset.op != add || offset.dst.type != texOut || offset.dst.reg != n ||
                    offset.src[0].type != temp || offset.src[0].reg != centre.src[0].reg ||
                    offset.src[1].type != constant || offset.src[1].modifier != (n % 2 ? 0 : 1) ||
                    (!(n % 2) && offset.src[1].reg != vs.code[first+n-1].src[1].reg)) return 0;
            }
            return taps;
        }
        return 0;
    }

    template<class Bound>
    inline bool NeedsSharedAlphaTexture(unsigned taps, Bound bound)
    {
        if (!taps || !bound(0)) return false;
        for (unsigned n = 1; n < taps; ++n) if (!bound(n)) return true;
        return false;
    }
}
