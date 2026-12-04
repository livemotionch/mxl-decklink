// SPDX-License-Identifier: MIT
// Fill+key input kernels (SPECIFICATION.md §3.3): the key port's luma as the
// v210a alpha plane, and un-premultiplying a shaped fill.
//
// Key samples are in video range, like the fill: 64 = transparent, 940 =
// opaque (what the MXL readers expect, e.g. lm-mxl-mixer). α = (key − 64) /
// 876.
#pragma once

#include <cstddef>
#include <cstdint>

namespace mxldl::util
{
    constexpr std::uint16_t kKeyTransparent = 64;
    constexpr std::uint16_t kKeyOpaque = 940;

    /// Key samples per row of a key buffer: the width rounded up to whole
    /// v210 groups (6 pixels), so the kernels never read past a row. The
    /// padding holds kKeyTransparent.
    constexpr std::uint32_t keyStride(std::uint32_t width)
    {
        return (width + 5U) / 6U * 6U;
    }

    /// The luma of one v210 row as key samples, clamped to 64..940.
    /// Writes keyStride(width) samples (the padding transparent).
    void v210LumaToKey(std::uint8_t const* v210Row, std::uint32_t width, std::uint16_t* key);

    /// Packs `width` key samples into a v210a alpha row: three 10-bit samples
    /// per 32-bit little-endian word (sample 3j in bits 0-9), alpha10RowBytes
    /// (width) bytes. Unused bits of the last word are 0.
    void packAlpha10(std::uint16_t const* key, std::uint32_t width, std::uint8_t* alphaRow);

    /// The inverse of packAlpha10 (tests, tools).
    void unpackAlpha10(std::uint8_t const* alphaRow, std::uint32_t width, std::uint16_t* key);

    /// Un-premultiplies one v210 row of a shaped fill by its key:
    /// Y = 64 + (Y' − 64) / α, Cb/Cr = 512 + (C' − 512) / α, clamped to
    /// 4..1019. A chroma sample uses the mean α of its two pixels. Where α is
    /// 0 the pixel is black (64/512/512). Integer only: a reciprocal table,
    /// no division per pixel. `src` and `dst` may be the same row.
    /// `key` holds keyStride(width) samples.
    void unpremultiplyV210Row(std::uint8_t const* src, std::uint16_t const* key, std::uint32_t width, std::uint8_t* dst);

    /// Writes a black v210 row (64/512/512): keyStride(width) / 6 groups of
    /// 16 bytes, which a v210 row (128-byte aligned) always holds.
    void blackV210Row(std::uint32_t width, std::uint8_t* dst);

    /// One sample of the un-premultiply (the reference the row kernel
    /// follows). `a` is the key − 64, 0..876; `offset` 64 (luma) or 512
    /// (chroma).
    std::uint16_t unpremultiplySample(std::uint16_t sample, std::uint32_t a, std::uint16_t offset);
}
