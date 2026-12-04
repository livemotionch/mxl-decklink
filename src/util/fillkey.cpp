// SPDX-License-Identifier: MIT
#include "fillkey.hpp"

#include <array>
#include <cstring>

namespace mxldl::util
{
    namespace
    {
        constexpr std::uint32_t kKeyRange = kKeyOpaque - kKeyTransparent; // 876
        constexpr int kShift = 16;

        /// recip[a] = 876 / a in Q16 (a = key − 64), recip[0] = 0: α = 0
        /// gives the offset itself, which is black.
        constexpr std::array<std::int64_t, kKeyRange + 1> makeReciprocals()
        {
            std::array<std::int64_t, kKeyRange + 1> r{};
            for (std::uint32_t a = 1; a <= kKeyRange; ++a)
            {
                r[a] = ((static_cast<std::int64_t>(kKeyRange) << kShift) + a / 2) / a;
            }
            return r;
        }

        constexpr auto kRecip = makeReciprocals();

        inline std::uint32_t clampKey(std::uint32_t y)
        {
            return y < kKeyTransparent ? kKeyTransparent : (y > kKeyOpaque ? kKeyOpaque : y);
        }

        /// a = key − 64, 0..876, for any 10-bit key sample.
        inline std::uint32_t alphaOf(std::uint16_t k)
        {
            return clampKey(k) - kKeyTransparent;
        }

        inline std::uint32_t scale(std::uint32_t sample, std::int64_t recip, std::int32_t offset)
        {
            auto const d = static_cast<std::int64_t>(static_cast<std::int32_t>(sample) - offset);
            auto v = offset + static_cast<std::int32_t>((d * recip + (std::int64_t{1} << (kShift - 1))) >> kShift);
            v = v < 4 ? 4 : (v > 1019 ? 1019 : v);
            return static_cast<std::uint32_t>(v);
        }

        inline std::uint32_t load32(std::uint8_t const* p)
        {
            std::uint32_t w;
            std::memcpy(&w, p, 4);
            return w;
        }

        inline void store32(std::uint8_t* p, std::uint32_t w)
        {
            std::memcpy(p, &w, 4);
        }

        constexpr std::uint32_t pack3(std::uint32_t a, std::uint32_t b, std::uint32_t c)
        {
            return (a & 0x3ffU) | ((b & 0x3ffU) << 10) | ((c & 0x3ffU) << 20);
        }

        // A black v210 group: Cb Y Cr | Y Cb Y | Cr Y Cb | Y Cr Y.
        constexpr std::uint32_t kBlack0 = pack3(512, 64, 512);
        constexpr std::uint32_t kBlack1 = pack3(64, 512, 64);
    }

    std::uint16_t unpremultiplySample(std::uint16_t sample, std::uint32_t a, std::uint16_t offset)
    {
        return static_cast<std::uint16_t>(scale(sample, kRecip[a > kKeyRange ? kKeyRange : a], offset));
    }

    void v210LumaToKey(std::uint8_t const* v210Row, std::uint32_t width, std::uint16_t* key)
    {
        std::uint32_t const groups = keyStride(width) / 6U;
        for (std::uint32_t g = 0; g < groups; ++g)
        {
            std::uint8_t const* w = v210Row + static_cast<std::size_t>(g) * 16U;
            std::uint32_t const w0 = load32(w);
            std::uint32_t const w1 = load32(w + 4);
            std::uint32_t const w2 = load32(w + 8);
            std::uint32_t const w3 = load32(w + 12);
            std::uint16_t* k = key + static_cast<std::size_t>(g) * 6U;
            k[0] = static_cast<std::uint16_t>(clampKey((w0 >> 10) & 0x3ffU));
            k[1] = static_cast<std::uint16_t>(clampKey(w1 & 0x3ffU));
            k[2] = static_cast<std::uint16_t>(clampKey((w1 >> 20) & 0x3ffU));
            k[3] = static_cast<std::uint16_t>(clampKey((w2 >> 10) & 0x3ffU));
            k[4] = static_cast<std::uint16_t>(clampKey(w3 & 0x3ffU));
            k[5] = static_cast<std::uint16_t>(clampKey((w3 >> 20) & 0x3ffU));
        }
        for (std::uint32_t x = width; x < groups * 6U; ++x)
        {
            key[x] = kKeyTransparent;
        }
    }

    void packAlpha10(std::uint16_t const* key, std::uint32_t width, std::uint8_t* alphaRow)
    {
        std::uint32_t const whole = width / 3U;
        for (std::uint32_t j = 0; j < whole; ++j)
        {
            store32(alphaRow + static_cast<std::size_t>(j) * 4U, pack3(key[3 * j], key[3 * j + 1], key[3 * j + 2]));
        }
        std::uint32_t const rest = width - whole * 3U;
        if (rest != 0)
        {
            std::uint32_t const base = whole * 3U;
            store32(alphaRow + static_cast<std::size_t>(whole) * 4U, pack3(key[base], rest > 1 ? key[base + 1] : 0U, 0U));
        }
    }

    void unpackAlpha10(std::uint8_t const* alphaRow, std::uint32_t width, std::uint16_t* key)
    {
        for (std::uint32_t x = 0; x < width; ++x)
        {
            std::uint32_t const w = load32(alphaRow + static_cast<std::size_t>(x / 3U) * 4U);
            key[x] = static_cast<std::uint16_t>((w >> (10U * (x % 3U))) & 0x3ffU);
        }
    }

    void blackV210Row(std::uint32_t width, std::uint8_t* dst)
    {
        std::uint32_t const groups = keyStride(width) / 6U;
        for (std::uint32_t g = 0; g < groups; ++g)
        {
            std::uint8_t* d = dst + static_cast<std::size_t>(g) * 16U;
            store32(d, kBlack0);
            store32(d + 4, kBlack1);
            store32(d + 8, kBlack0);
            store32(d + 12, kBlack1);
        }
    }

    void unpremultiplyV210Row(std::uint8_t const* src, std::uint16_t const* key, std::uint32_t width, std::uint8_t* dst)
    {
        std::uint32_t const groups = keyStride(width) / 6U;
        for (std::uint32_t g = 0; g < groups; ++g)
        {
            std::uint16_t const* k = key + static_cast<std::size_t>(g) * 6U;
            std::uint32_t const a0 = alphaOf(k[0]);
            std::uint32_t const a1 = alphaOf(k[1]);
            std::uint32_t const a2 = alphaOf(k[2]);
            std::uint32_t const a3 = alphaOf(k[3]);
            std::uint32_t const a4 = alphaOf(k[4]);
            std::uint32_t const a5 = alphaOf(k[5]);
            std::uint8_t const* s = src + static_cast<std::size_t>(g) * 16U;
            std::uint8_t* d = dst + static_cast<std::size_t>(g) * 16U;

            // Most of a graphic is fully transparent or fully opaque.
            if ((a0 & a1 & a2 & a3 & a4 & a5) == kKeyRange)
            {
                if (s != d)
                {
                    std::memcpy(d, s, 16);
                }
                continue;
            }
            if ((a0 | a1 | a2 | a3 | a4 | a5) == 0)
            {
                store32(d, kBlack0);
                store32(d + 4, kBlack1);
                store32(d + 8, kBlack0);
                store32(d + 12, kBlack1);
                continue;
            }

            std::uint32_t const w0 = load32(s);
            std::uint32_t const w1 = load32(s + 4);
            std::uint32_t const w2 = load32(s + 8);
            std::uint32_t const w3 = load32(s + 12);

            // Chroma pairs: (Y0, Y1) share Cb0/Cr0, (Y2, Y3) Cb1/Cr1, (Y4, Y5) Cb2/Cr2.
            std::int64_t const rc0 = kRecip[(a0 + a1 + 1U) >> 1];
            std::int64_t const rc1 = kRecip[(a2 + a3 + 1U) >> 1];
            std::int64_t const rc2 = kRecip[(a4 + a5 + 1U) >> 1];

            std::uint32_t const cb0 = scale(w0 & 0x3ffU, rc0, 512);
            std::uint32_t const y0 = scale((w0 >> 10) & 0x3ffU, kRecip[a0], 64);
            std::uint32_t const cr0 = scale((w0 >> 20) & 0x3ffU, rc0, 512);
            std::uint32_t const y1 = scale(w1 & 0x3ffU, kRecip[a1], 64);
            std::uint32_t const cb1 = scale((w1 >> 10) & 0x3ffU, rc1, 512);
            std::uint32_t const y2 = scale((w1 >> 20) & 0x3ffU, kRecip[a2], 64);
            std::uint32_t const cr1 = scale(w2 & 0x3ffU, rc1, 512);
            std::uint32_t const y3 = scale((w2 >> 10) & 0x3ffU, kRecip[a3], 64);
            std::uint32_t const cb2 = scale((w2 >> 20) & 0x3ffU, rc2, 512);
            std::uint32_t const y4 = scale(w3 & 0x3ffU, kRecip[a4], 64);
            std::uint32_t const cr2 = scale((w3 >> 10) & 0x3ffU, rc2, 512);
            std::uint32_t const y5 = scale((w3 >> 20) & 0x3ffU, kRecip[a5], 64);

            store32(d, pack3(cb0, y0, cr0));
            store32(d + 4, pack3(y1, cb1, y2));
            store32(d + 8, pack3(cr1, y3, cb2));
            store32(d + 12, pack3(y4, cr2, y5));
        }
    }
}
