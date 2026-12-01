#include "text.h"

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_GLYPH_H

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace atrium {

namespace {

// FreeType and fontconfig are process-global; keep one library handle and one
// open face per (family, pixel size). The dock asks for the same label size
// over and over as the pointer moves across the bar.
struct GlyphLoader {
    FT_Library lib = nullptr;
    bool tried = false;
    bool ok = false;

    bool Ready()
    {
        if (tried)
            return ok;
        tried = true;
        ok = FT_Init_FreeType(&lib) == 0;
        if (!ok)
            fprintf(stderr, "[text] FreeType init failed\n");
        return ok;
    }
};

GlyphLoader& Loader()
{
    static GlyphLoader g;
    // Not thread-safe, but the dock rasterises on the render thread only.
    return g;
}

// Decodes one UTF-8 code point. Returns the byte length consumed (>= 1).
size_t DecodeUtf8(const std::string& s, size_t i, unsigned* cp)
{
    const unsigned char c = (unsigned char)s[i];
    if (c < 0x80)
    {
        *cp = c;
        return 1;
    }
    const int extra = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
    if (extra < 0 || i + size_t(extra) >= s.size())
    {
        *cp = 0xFFFD;
        return 1;
    }
    unsigned v = c & (0x7F >> extra);
    for (int k = 1; k <= extra; ++k)
    {
        const unsigned char cc = (unsigned char)s[i + size_t(k)];
        if ((cc & 0xC0) != 0x80)
        {
            *cp = 0xFFFD;
            return size_t(k);
        }
        v = (v << 6) | (cc & 0x3F);
    }
    *cp = v;
    return size_t(extra + 1);
}

// Rasterises one glyph, returning its coverage bitmap positioned at the
// pen origin (bearing applied) and advancing the pen by its x advance.
struct GlyphBitmap {
    std::vector<uint8_t> alpha; // coverage, w*h
    int pitch = 0, rows = 0, w = 0;
    int left = 0, top = 0;
};

bool RenderGlyph(FT_Face face, unsigned cp, GlyphBitmap* out)
{
    const FT_UInt index = FT_Get_Char_Index(face, cp);
    if (index == 0)
    {
        // No glyph for this code point: draw the font's .notdef rather than
        // skipping, so an unknown name still has a visible placeholder.
        if (FT_Load_Glyph(face, 0, FT_LOAD_DEFAULT) != 0)
            return false;
    }
    else if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT) != 0)
    {
        return false;
    }
    if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0)
        return false;
    const FT_Bitmap& bm = face->glyph->bitmap;
    out->w = int(bm.width);
    out->rows = int(bm.rows);
    out->pitch = out->w;
    out->left = face->glyph->bitmap_left;
    out->top = face->glyph->bitmap_top;
    out->alpha.assign(size_t(out->w) * size_t(out->rows), 0);
    for (int y = 0; y < out->rows; ++y)
    {
        const unsigned char* row = bm.buffer + y * bm.pitch;
        std::memcpy(&out->alpha[size_t(y) * out->pitch], row, size_t(out->w));
    }
    return true;
}

FT_Face OpenFace(float px, const std::string& pattern)
{
    GlyphLoader& g = Loader();
    if (!g.Ready())
        return nullptr;

    std::string pat = pattern.empty() ? "Sans" : pattern;
    if (pat.find(':') == std::string::npos)
        pat += ":lang=zh-cn"; // prefer a face that can render the CJK names
    FcPattern* p = FcNameParse((const FcChar8*)pat.c_str());
    if (!p)
        return nullptr;
    FcConfigSubstitute(nullptr, p, FcMatchPattern);
    FcDefaultSubstitute(p);
    FcResult result = FcResultNoMatch;
    FcPattern* match = FcFontMatch(nullptr, p, &result);
    FcPatternDestroy(p);
    if (!match)
        return nullptr;
    FcChar8* file = nullptr;
    if (FcPatternGetString(match, FC_FILE, 0, &file) != FcResultMatch || !file)
    {
        FcPatternDestroy(match);
        return nullptr;
    }
    const std::string path((const char*)file);
    FcPatternDestroy(match);

    FT_Face face = nullptr;
    if (FT_New_Face(g.lib, path.c_str(), 0, &face) != 0)
        return nullptr;
    // `px` is the em size in pixels: no scaling artefacts from a nominal 72 dpi.
    FT_Set_Pixel_Sizes(face, 0, (FT_UInt)std::max(1, int(std::lround(px))));
    return face;
}

} // namespace

TextImage RenderText(const std::string& text, float px, const std::string& font, float maxWidth)
{
    TextImage img;
    if (text.empty() || px <= 0)
        return img;

    FT_Face face = OpenFace(px, font);
    if (!face)
        return img;

    // Ellipsis trimming. A title that does not fit is cut at a character
    // boundary and ends in U+2026; scaling it down instead (what squeezing the
    // quad would do) makes it unreadable, which is why Atrium asks DirectWrite
    // for DWRITE_TRIMMING_GRANULARITY_CHARACTER on these titles.
    std::string shown = text;
    if (maxWidth > 0.f)
    {
        auto advanceOf = [&](const std::string& str) {
            float pen = 0.f;
            size_t j = 0;
            while (j < str.size())
            {
                unsigned cp = 0;
                j += DecodeUtf8(str, j, &cp);
                if (cp == '\n')
                    continue;
                if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT) != 0)
                    continue;
                pen += float(face->glyph->advance.x) / 64.f;
            }
            return pen;
        };
        // Prefer the typographic ellipsis; fall back to three dots when the
        // face has no glyph for it (then it would render as .notdef boxes).
        const std::string ell = FT_Get_Char_Index(face, 0x2026) ? "\xe2\x80\xa6" : "...";
        if (advanceOf(shown) > maxWidth)
        {
            // Byte offsets of every character boundary, so the cut never
            // splits a UTF-8 sequence.
            std::vector<size_t> cuts;
            for (size_t j = 0; j < shown.size();)
            {
                unsigned cp = 0;
                j += DecodeUtf8(shown, j, &cp);
                cuts.push_back(j);
            }
            std::string best = ell;
            for (size_t cut : cuts)
            {
                std::string candidate = shown.substr(0, cut) + ell;
                if (advanceOf(candidate) > maxWidth)
                    break;
                best = std::move(candidate);
            }
            shown = std::move(best);
        }
    }

    // Lay the string out once to measure its ink bounds, then render into a
    // buffer exactly that size: the label's padding comes from the caller.
    struct Placed {
        GlyphBitmap bmp;
        int x = 0; // pen position when the glyph was drawn
        int y = 0; // baseline y
    };
    std::vector<Placed> placed;
    int penX = 0;
    int minX = 1 << 30, minY = 1 << 30, maxX = -(1 << 30), maxY = -(1 << 30);

    size_t i = 0;
    while (i < shown.size())
    {
        unsigned cp = 0;
        i += DecodeUtf8(shown, i, &cp);
        if (cp == '\n')
        {
            continue; // single line by design; a newline is just a space
        }
        Placed pl;
        if (!RenderGlyph(face, cp, &pl.bmp))
            continue;
        pl.x = penX + pl.bmp.left;
        // Baseline is at `ascent` inside the texture; the top of the ink is
        // bitmap_top above it.
        pl.y = -pl.bmp.top;
        if (pl.bmp.w > 0 && pl.bmp.rows > 0)
        {
            minX = std::min(minX, pl.x);
            minY = std::min(minY, pl.y);
            maxX = std::max(maxX, pl.x + pl.bmp.w);
            maxY = std::max(maxY, pl.y + pl.bmp.rows);
        }
        penX += int(std::lround(face->glyph->advance.x / 64.0));
        placed.push_back(std::move(pl));
    }

    if (maxX <= minX || maxY <= minY)
    {
        FT_Done_Face(face);
        return img; // whitespace only
    }

    img.width = maxX - minX;
    img.height = maxY - minY;
    img.rgba.assign(size_t(img.width) * size_t(img.height) * 4, 0);

    // The glyph bitmaps are coverage only; the ink colour is applied by the
    // shader, so premultiply white: rgb = alpha.
    for (const Placed& pl : placed)
    {
        for (int y = 0; y < pl.bmp.rows; ++y)
        {
            const int dy = pl.y - minY + y;
            if (dy < 0 || dy >= img.height)
                continue;
            for (int x = 0; x < pl.bmp.w; ++x)
            {
                const int dx = pl.x - minX + x;
                if (dx < 0 || dx >= img.width)
                    continue;
                const uint8_t a = pl.bmp.alpha[size_t(y) * pl.bmp.pitch + x];
                if (a == 0)
                    continue;
                uint8_t* d = &img.rgba[(size_t(dy) * img.width + dx) * 4];
                // Overlap between glyph pairs: take the brightest coverage
                // rather than accumulating, which would thicken the stem.
                d[0] = std::max(d[0], a);
                d[1] = std::max(d[1], a);
                d[2] = std::max(d[2], a);
                d[3] = std::max(d[3], a);
            }
        }
    }

    FT_Done_Face(face);
    return img;
}

} // namespace atrium
