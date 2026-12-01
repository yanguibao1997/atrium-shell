// Text rasterisation for the hover label.
//
// FreeType renders the glyphs, fontconfig picks a font that can spell the
// label (the desktop entry names are often Chinese, and the dock must not
// show boxes for them). One textured quad per string, uploaded once when the
// label appears; the label is static while it is up, so there is no reason to
// rasterise per frame.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace atrium {

// A rasterised string, premultiplied RGBA, tightly cropped to its ink.
struct TextImage {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
};

// Rasterises `text` at `px` size in `fontPx` (a fontconfig pattern such as
// "Sans" or "Sans:lang=zh-cn"; empty means Sans). Returns an empty image when
// FreeType or a font is unavailable, so the caller can draw the label body
// without the text instead of failing.
//
// When `maxWidth` > 0 and the string would be wider, it is cut at a character
// boundary and ends in an ellipsis, as DirectWrite's character-granularity
// trimming does for Atrium's preview titles. The ink is never scaled: the
// returned image is always at the requested size.
TextImage RenderText(const std::string& text, float px, const std::string& font = "Sans",
                     float maxWidth = 0.f);

} // namespace atrium
