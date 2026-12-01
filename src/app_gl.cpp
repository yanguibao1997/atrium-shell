#include "app_gl.h"
#include "backdrop.h"

#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glcorearb.h>

#include <X11/Xlib.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif

namespace atrium {

namespace {


std::string ReadText(const std::string& path)
{
    std::ifstream f(path);
    if (!f)
        return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string ShaderPath(const char* name)
{
    // Run from the repo root or from build/: look in ../shaders and ./shaders.
    for (const char* prefix : {"shaders/", "../shaders/", "../../shaders/", "/usr/share/atrium-shell/shaders/"})
    {
        const std::string p = std::string(prefix) + name;
        std::ifstream f(p);
        if (f)
            return p;
    }
    return {};
}

bool Compile(unsigned type, const std::string& src, unsigned* out, std::string* error)
{
    unsigned sh = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(sh, 1, &p, nullptr);
    glCompileShader(sh);
    int ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[4096];
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        *error = std::string(type == GL_VERTEX_SHADER ? "vertex" : "fragment") + ": " + log;
        glDeleteShader(sh);
        return false;
    }
    *out = sh;
    return true;
}

bool Link(unsigned vs, unsigned fs, unsigned* out, std::string* error)
{
    unsigned prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "a_pos");
    glLinkProgram(prog);
    int ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok)
    {
        char log[4096];
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        *error = std::string("link: ") + log;
        glDeleteProgram(prog);
        return false;
    }
    *out = prog;
    return true;
}

} // namespace

GlRenderer::~GlRenderer()
{
    // The GL context is gone by the time the window is destroyed; nothing to do.
}

bool GlRenderer::Init(OverlayWindow& win, int winW, int winH)
{
    win_ = &win;
    winW_ = winW;
    winH_ = winH;

    win.MakeCurrent();
    glViewport(0, 0, winW, winH);
    printf("[gl] GL_VERSION=%s\n[gl] GL_SHADING_LANGUAGE_VERSION=%s\n[gl] GL_RENDERER=%s\n",
           (const char*)glGetString(GL_VERSION), (const char*)glGetString(GL_SHADING_LANGUAGE_VERSION),
           (const char*)glGetString(GL_RENDERER));

    // A VAO is required in core profile; nothing is bound to it because the
    // vertex shader generates its triangle from gl_VertexID.
    glGenVertexArrays(1, &quadVao_);
    glGenVertexArrays(1, &iconVao_);

    if (!LoadShaders())
        return false;

    haveBackdrop_ = CreateBackdrop();
    (void)haveBackdrop_;
    return true;
}

bool GlRenderer::LoadShaders()
{
    const std::string vertPath = ShaderPath("quad.vert");
    const std::string glassPath = ShaderPath("glass.frag");
    const std::string iconPath = ShaderPath("icon.frag");
    if (vertPath.empty() || glassPath.empty() || iconPath.empty())
    {
        error_ = "shaders not found (run from the repo root)";
        return false;
    }

    unsigned vs = 0, fs = 0;
    if (!Compile(GL_VERTEX_SHADER, ReadText(vertPath), &vs, &error_))
        return false;

    if (!Compile(GL_FRAGMENT_SHADER, ReadText(glassPath), &fs, &error_))
        return false;
    if (!Link(vs, fs, &glassProg_, &error_))
        return false;
    glDeleteShader(fs);

    if (!Compile(GL_FRAGMENT_SHADER, ReadText(iconPath), &fs, &error_))
        return false;
    if (!Link(vs, fs, &iconProg_, &error_))
        return false;
    glDeleteShader(fs);

    const std::string textPath = ShaderPath("text.frag");
    if (textPath.empty())
    {
        error_ = "text.frag not found";
        return false;
    }
    if (!Compile(GL_FRAGMENT_SHADER, ReadText(textPath), &fs, &error_))
        return false;
    if (!Link(vs, fs, &textProg_, &error_))
        return false;
    glDeleteShader(fs);
    glDeleteShader(vs);

    auto G = [&](const char* n) { return glGetUniformLocation(glassProg_, n); };
    gu_.Size = G("Size");
    gu_.RoiOrigin = G("RoiOrigin");
    gu_.RoiSize = G("RoiSize");
    gu_.Radius = G("Radius");
    gu_.Edge = G("Edge");
    gu_.Refract = G("Refract");
    gu_.Dispersion = G("Dispersion");
    gu_.BlurLod = G("BlurLod");
    gu_.TintMix = G("TintMix");
    gu_.Tint = G("Tint");
    gu_.Highlight = G("Highlight");
    gu_.Shadow = G("Shadow");
    gu_.LightDir = G("LightDir");
    gu_.Inset = G("Inset");
    gu_.BlurMix = G("BlurMix");
    gu_.Fade = G("Fade");
    gu_.Shape = G("Shape");
    gu_.Ripple = G("Ripple");
    gu_.Tail = G("Tail");
    gu_.Bg = G("Bg");

    auto I = [&](const char* n) { return glGetUniformLocation(iconProg_, n); };
    iu_.Rect = I("Rect");
    iu_.Size = I("WinSize");
    iu_.Tex = I("Icon");
    iu_.Alpha = I("Alpha");
    iu_.Plate = I("PlateAlpha");
    iu_.PlateColor = I("PlateColor");
    iu_.Radius = I("Radius");
    iu_.Lift = I("Lift");
    iu_.ClipRadius = I("ClipRadius");

    auto T = [&](const char* n) { return glGetUniformLocation(textProg_, n); };
    tu_.Rect = T("Rect");
    tu_.Size = T("WinSize");
    tu_.Tex = T("Ink");
    tu_.Color = T("Color");
    tu_.Halo = T("Halo");

    printf("[gl] shaders linked\n");
    return true;
}

bool GlRenderer::CreateBackdrop()
{
    glGenTextures(1, &backdropTex_);
    glBindTexture(GL_TEXTURE_2D, backdropTex_);
    return true;
}

void GlRenderer::UpdateBackdrop()
{
    if (!win_ || !win_->display)
        return;

    if (!backdropAttached_)
    {
        backdropAttached_ = AttachBackdrop(&frame_);
        if (!backdropAttached_)
            return; // the helper is not up yet; the glass shows its tint only
    }

    // The helper bumps `seq` twice per frame; a mismatch means it is mid-write.
    const int seq = frame_.Seq();
    if (seq == lastSeq_ || (seq & 1) != 0)
        return;
    lastSeq_ = seq;

    frame_.Copy(&pixels_);
    const int w = frame_.width, h = frame_.height;
    if (w <= 0 || h <= 0)
        return;

    glBindTexture(GL_TEXTURE_2D, backdropTex_);
    if (w != backdropW_ || h != backdropH_)
    {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                     pixels_.data());
        backdropW_ = w;
        backdropH_ = h;
    }
    else
    {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels_.data());
    }
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    haveBackdrop_ = true;
}

void GlRenderer::UploadIcons(const std::vector<AppIcon>& apps)
{
    iconTextures_.resize(apps.size());
    glGenTextures(int(apps.size()), iconTextures_.data());
    for (size_t i = 0; i < apps.size(); ++i)
    {
        glBindTexture(GL_TEXTURE_2D, iconTextures_[i]);
        if (!apps[i].rgba.empty())
        {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, apps[i].width, apps[i].height, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, apps[i].rgba.data());
        }
        else
        {
            const unsigned char px[4] = {40, 40, 40, 255};
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (!apps[i].rgba.empty())
            glGenerateMipmap(GL_TEXTURE_2D);
    }
}

void GlRenderer::RenderFrame(const Material& m, const DockLayout& layout,
                             const std::vector<AppIcon>& apps, const HoverWave& wave,
                             float pointerX, float timeMs, LabelState& label,
                             PreviewModel& preview)
{
    (void)timeMs;
    win_->MakeCurrent();
    UpdateBackdrop();

    // The ink follows the backdrop behind the label (Atrium's adaptive ink).
    // Decided here because this is where the latest frame lives.
    if (label.visible)
    {
        label.darkInk = LabelInkIsDark(pixels_, backdropW_, backdropH_, kBackdropPad, label, m,
                                       label.darkInk);
    }

    // Premultiplied alpha over a transparent window: clear to zero.
    glViewport(0, 0, winW_, winH_);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);

    DrawGlass(m, layout, wave, timeMs);
    DrawIcons(m, layout, apps, wave, pointerX);
    DrawLabel(m, label);
    DrawPreview(m, preview);
}

void GlRenderer::DrawGlass(const Material& m, const DockLayout& layout, const HoverWave& wave,
                           float timeMs)
{
    (void)timeMs;

    glUseProgram(glassProg_);
    glBindVertexArray(quadVao_);

    const float scale = 1.f;
    // The capsule is inset inside the window by the shadow margin on the sides
    // and bottom, and by the whole headroom above (that is where it rises to).
    const float inset = 14.f * scale;   // shadow room around the glass, DESIGN §4.1
    // The glass widens with the magnification wave, exactly as far as the wave
    // pushes the outer icons outwards (Atrium's StretchForMagnify).
    const float stretch = ((m.magnify - 1.f) * layout.pitch * 2.3f) * wave.Amount();
    const float centreX = float(winW_) * 0.5f;
    float shapeL = centreX - (layout.barW + stretch) * 0.5f;
    float shapeR = centreX + (layout.barW + stretch) * 0.5f;
    float shapeT = float(winH_) - float(m.height * scale);
    float shapeB = float(winH_) - inset;
    const float radius = std::min(m.radius * scale, (shapeB - shapeT) * 0.5f);

    const float tail[4] = {0.f, 0.f, 0.f, 0.f}; // the bar itself has no pointer
    ApplyGlass(m, shapeL, shapeT, shapeR, shapeB, radius, tail);

    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
}

void GlRenderer::ApplyGlass(const Material& m, float shapeL, float shapeT, float shapeR,
                            float shapeB, float radius, const float tail[4])
{
    const float scale = 1.f;
    const float inset = 14.f * scale; // shadow room around the glass, DESIGN §4.1

    glUniform2f(gu_.Size, float(winW_), float(winH_));
    // The capture region starts kBackdropPad px above-left of the window, so a
    // window pixel maps into the texture at (px + pad).
    glUniform2f(gu_.RoiOrigin, float(kBackdropPad), float(kBackdropPad));
    glUniform2f(gu_.RoiSize, float(backdropW_ > 0 ? backdropW_ : winW_ + kBackdropPad * 2),
                float(backdropH_ > 0 ? backdropH_ : winH_ + kBackdropPad * 2));
    glUniform1f(gu_.Radius, radius);
    glUniform1f(gu_.Edge, m.edge * scale);
    glUniform1f(gu_.Refract, m.refraction * scale);
    glUniform1f(gu_.Dispersion, m.dispersion);
    // Atrium's own mapping (panel_glass_host.cpp): blur is mostly the mip level.
    glUniform1f(gu_.BlurLod, 1.0f + 4.5f * m.blur);
    glUniform1f(gu_.TintMix, 1.0f - m.transparency);
    glUniform4f(gu_.Tint, m.tintR, m.tintG, m.tintB, 1.f);
    glUniform1f(gu_.Highlight, m.highlight);
    glUniform1f(gu_.Shadow, m.shadow);
    // Light from above-left, as Atrium sets it (panel_glass_host.cpp).
    glUniform2f(gu_.LightDir, -0.6f, -0.8f);
    glUniform1f(gu_.Inset, inset);
    // The backdrop is the real desktop rebuilt by the helper, so the glass can
    // take its bars from it the way Atrium does: mostly blurred, with a sharp
    // sample mixed in only at the low end (Atrium: min(1, blur*4)).
    glUniform1f(gu_.BlurMix, std::min(1.0f, m.blur * 4.0f));
    glUniform1f(gu_.Fade, 0.f);
    glUniform4f(gu_.Shape, shapeL, shapeT, shapeR, shapeB);
    glUniform4f(gu_.Ripple, 0.f, 0.f, 0.f, 0.f);
    glUniform4f(gu_.Tail, tail[0], tail[1], tail[2], tail[3]);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, backdropTex_);
    glUniform1i(gu_.Bg, 0);
}

// Luminance of what the glass shows, the bar's rule for its ink
// (panel_glass_host.cpp GlassLuma): the backdrop mixed with the tint.
static float GlassLuma(const Material& m, float backdropLuma)
{
    const float tm = 1.f - m.transparency;
    const float tintLuma = 0.2126f * m.tintR + 0.7152f * m.tintG + 0.0722f * m.tintB;
    return backdropLuma * (1.f - tm) + tintLuma * tm;
}

void GlRenderer::DrawLabel(const Material& m, const LabelState& label)
{
    if (!label.visible)
        return;

    const float tailX = std::clamp(label.tipX, 0.f, float(winW_));
    glUseProgram(glassProg_);
    glBindVertexArray(quadVao_);
    const float radius = std::min(16.f, label.h * 0.5f);
    // Tail: tip x, base half width, height below the body, overlap inside it.
    const float tail[4] = {tailX, label::kTailHalfW, label::kTailH, label::kTailInset};
    ApplyGlass(m, label.x, label.y, label.x + label.w, label.y + label.h, radius, tail);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);

    if (label.ink.width <= 0 || label.ink.height <= 0)
        return;

    // The ink is rasterised white coverage; tint it per the glass behind it.
    // Atrium: Theme::For(darkInk) — dark ink 0x111317 at 0.92, light ink
    // 0xFFFFFF at 0.96, halo the opposite tone at ~0.33.
    const float inkR = label.darkInk ? 0x11 / 255.f : 1.f;
    const float inkG = label.darkInk ? 0x13 / 255.f : 1.f;
    const float inkB = label.darkInk ? 0x17 / 255.f : 1.f;
    const float inkA = label.darkInk ? 0.92f : 0.96f;
    const float haloA = label.darkInk ? 0.35f : 0.32f;

    // Upload the ink once per text.
    if (labelTex_ == 0)
        glGenTextures(1, &labelTex_);
    if (labelTexGen_ != label.inkGen)
    {
        glBindTexture(GL_TEXTURE_2D, labelTex_);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, label.ink.width, label.ink.height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, label.ink.rgba.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        labelTexGen_ = label.inkGen;
    }

    glUseProgram(textProg_);
    glBindVertexArray(quadVao_);
    glUniform2f(tu_.Size, float(winW_), float(winH_));
    // Centre the ink in the body, on the padded box (label::kPadX/Y).
    const float inkX = label.x + (label.w - float(label.ink.width)) * 0.5f;
    const float inkY = label.y + (label.h - float(label.ink.height)) * 0.5f;
    glUniform4f(tu_.Rect, inkX, inkY, float(label.ink.width), float(label.ink.height));
    glUniform4f(tu_.Color, inkR * inkA, inkG * inkA, inkB * inkA, inkA);
    glUniform4f(tu_.Halo, label.darkInk ? 1.f : 0.f, label.darkInk ? 1.f : 0.f,
                label.darkInk ? 1.f : 0.f, haloA);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, labelTex_);
    glUniform1i(tu_.Tex, 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
}

IconRect IconRectAt(const Material& m, const DockLayout& layout, const HoverWave& wave, int index,
                    int winW, int winH)
{
    const float scale = 1.f;
    const float inset = 14.f * scale;
    const float capTop = float(winH) - float(m.height * scale);
    const float capH = float(m.height * scale) - inset * 2.f;
    const float totalW = layout.count * layout.plate + (layout.count - 1) * layout.gap;
    const float startX = (float(winW) - totalW) * 0.5f;

    const float baseX = startX + float(index) * layout.pitch + layout.plate * 0.5f;
    const float mapped = wave.MapX(baseX);
    const float s = wave.Scale(baseX, layout.plate);
    const float plate = layout.plate * s;
    const float capCentre = capTop + capH * 0.5f;
    const float bottom = capCentre + layout.plate * 0.5f;

    IconRect r;
    r.size = plate;
    r.x = mapped - plate * 0.5f;
    r.y = bottom - plate;
    return r;
}

LabelState PlaceLabel(const Material& m, const DockLayout& layout, const HoverWave& wave,
                      int index, int winW, int winH, float labelW, float labelH)
{
    LabelState l;
    const IconRect icon = IconRectAt(m, layout, wave, index, winW, winH);
    l.tipX = icon.x + icon.size * 0.5f;

    // The tail tip sits label::kGap above the icon's top edge; the body starts
    // one tail height above that. Clamped inside the window so a label near the
    // dock's edge still has all its rounded corners on screen.
    const float tipY = icon.y - label::kGap;
    const float bodyBottom = tipY - label::kTailH;
    l.w = labelW;
    l.h = labelH;
    l.x = std::clamp(l.tipX - labelW * 0.5f, 0.f, std::max(0.f, float(winW) - labelW));
    l.y = std::max(0.f, bodyBottom - labelH);
    return l;
}

bool LabelInkIsDark(const std::vector<uint8_t>& rgba, int imgW, int imgH, int roiPad,
                    const LabelState& label, const Material& m, bool wasDark)
{
    if (rgba.empty() || imgW <= 0 || imgH <= 0)
        return wasDark;

    // Atrium samples cells of ~20 DIP and flips with hysteresis; a label is
    // one small region, so its mean over a few cells is the equivalent.
    const float pad = float(roiPad);
    const int x0 = int(label.x + pad);
    const int y0 = int(label.y + pad);
    const int x1 = int(label.x + label.w + pad);
    const int y1 = int(label.y + label.h + pad);
    double sum = 0;
    long count = 0;
    for (int y = std::max(0, y0); y < std::min(imgH, y1); y += 2)
    {
        const uint8_t* row = &rgba[size_t(y) * size_t(imgW) * 4];
        for (int x = std::max(0, x0); x < std::min(imgW, x1); x += 2)
        {
            const uint8_t* p = &row[size_t(x) * 4];
            // sRGB luma, as Atrium's RegionLuma.
            sum += 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
            ++count;
        }
    }
    if (count == 0)
        return wasDark;
    const float backdrop = float(sum / double(count)) / 255.f;
    const float luma = GlassLuma(m, backdrop);
    constexpr float kDarkInkAbove = 0.50f, kLightInkBelow = 0.42f;
    if (!wasDark && luma > kDarkInkAbove)
        return true;
    if (wasDark && luma < kLightInkBelow)
        return false;
    return wasDark;
}

void GlRenderer::DrawIcons(const Material& m, const DockLayout& layout,
                           const std::vector<AppIcon>& apps, const HoverWave& wave,
                           float pointerX)
{
    if (apps.empty())
        return;

    glUseProgram(iconProg_);
    glBindVertexArray(iconVao_);

    const float scale = 1.f;
    const float inset = 14.f * scale;   // same shadow margin as the glass
    const float capH = float(m.height * scale) - inset * 2.f;

    glUniform2f(iu_.Size, float(winW_), float(winH_));
    glUniform1f(iu_.Radius, std::min(capH * 0.5f, layout.plate * 0.30f));
    glUniform4f(iu_.PlateColor, 1.f, 1.f, 1.f, 1.f);
    glUniform1f(iu_.Plate, 0.f);
    glUniform1f(iu_.ClipRadius, 0.f);
    glUniform1i(iu_.Tex, 0);

    for (size_t i = 0; i < apps.size() && i < iconTextures_.size(); ++i)
    {
        const IconRect r = IconRectAt(m, layout, wave, int(i), winW_, winH_);
        glUniform4f(iu_.Rect, r.x, r.y, r.size, r.size);
        glUniform1f(iu_.Alpha, 1.f);
        glUniform1f(iu_.Lift, 0.f);

        // Hover plate: only under the pointer, as macOS's dock does.
        const bool hovered = pointerX >= r.x && pointerX <= r.x + r.size;
        glUniform1f(iu_.Plate, hovered ? 0.20f : 0.f);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, iconTextures_[i]);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    glBindVertexArray(0);
}

void GlRenderer::DrawPreview(const Material& m, PreviewModel& preview)
{
    if (!preview.DeadTextures().empty())
    {
        glDeleteTextures(GLsizei(preview.DeadTextures().size()), preview.DeadTextures().data());
        preview.ClearDeadTextures();
    }
    if (!preview.Visible() || preview.cards().empty())
        return;

    const float px = preview.left(), py = preview.top();
    const float pw = preview.width(), ph = preview.height();

    // The panel: the bar's own glass, one continuous body (Atrium paints the
    // preview's surface with c.panel, the same material as the bar).
    glUseProgram(glassProg_);
    glBindVertexArray(quadVao_);
    const float tail[4] = {0.f, 0.f, 0.f, 0.f};
    ApplyGlass(m, px, py, px + pw, py + ph, preview::kRadius, tail);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);

    // Cards in Atrium's paint order (WindowPreview::Paint): the hover wash,
    // then the picture and the title row, then the close button. The wash is
    // drawn UNDER the picture — on Windows the DWM thumbnail is composited
    // over the surface, so hovering only tints the card's rim and title band.
    for (size_t i = 0; i < preview.cards().size(); ++i)
    {
        PreviewCard& c = preview.cards()[i];
        const bool hovered = preview.Hover() == int(i);
        const bool overClose = hovered && preview.OverClose();

        // Theme::For(false) — the light-ink theme the preview titles use —
        // washes the hovered card with white at 0.20; the close plate turns
        // red under the pointer (kCloseHot).
        if (hovered && !overClose)
        {
            glUseProgram(iconProg_);
            glBindVertexArray(iconVao_);
            glUniform2f(iu_.Size, float(winW_), float(winH_));
            glUniform4f(iu_.Rect, c.x, c.y, c.w, c.h);
            glUniform1f(iu_.Alpha, 0.f);
            glUniform1f(iu_.Plate, 1.f);
            glUniform4f(iu_.PlateColor, 0.20f, 0.20f, 0.20f, 0.20f); // premultiplied white
            glUniform1f(iu_.Radius, preview::kCardR);
            glUniform1f(iu_.ClipRadius, 0.f);
            glUniform1f(iu_.Lift, 0.f);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(0);
        }

        if (c.thumbDirty && c.thumb.width > 0 && c.thumb.height > 0)
        {
            if (c.tex == 0)
                glGenTextures(1, &c.tex);
            const int tw = int(std::lround(c.imageW)), th = int(std::lround(c.imageH));
            // The XRender capture may have been sized from a stale layout; the
            // texture is stretched to the card anyway.
            glBindTexture(GL_TEXTURE_2D, c.tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                         c.thumb.rgba.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            c.thumbDirty = false;
        }

        if (c.tex)
        {
            // The picture fills the image rect; the icon shader is a plain
            // textured quad (PlateAlpha 0, Lift 0).
            glUseProgram(iconProg_);
            glBindVertexArray(iconVao_);
            glUniform2f(iu_.Size, float(winW_), float(winH_));
            glUniform4f(iu_.Rect, c.imageX, c.imageY, c.imageW, c.imageH);
            glUniform1f(iu_.Alpha, 1.f);
            glUniform1f(iu_.Plate, 0.f);
            glUniform1f(iu_.Lift, 0.f);
            glUniform1f(iu_.Radius, 4.f);
            glUniform1f(iu_.ClipRadius, preview::kCardR - 4.f);
            glUniform4f(iu_.PlateColor, 0.f, 0.f, 0.f, 0.f);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, c.tex);
            glUniform1i(iu_.Tex, 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(0);
        }

        // The title row: left-aligned after the card padding, ending before the
        // close button's seat. A title too long for that width is cut at a
        // character boundary and ends in an ellipsis — never scaled down, which
        // is what a squeezed quad would do (Atrium sets DirectWrite's
        // character-granularity trimming on this very text, canvas.cpp).
        const float textLeft = c.x + preview::kCardPad + 2;
        // The close button's seat is reserved whether or not the card is
        // hovered, so the raster does not change (and flicker) on hover.
        const float textRight = c.x + c.w - preview::kCardPad - 28;
        const float maxTextW = std::max(8.f, textRight - textLeft);
        // Re-raster when the text changed (a browser tab retitled its window)
        // or when the card narrowed (a third window shrank every card): the
        // old raster would be trimmed to a wider box than the card has.
        const bool textChanged = c.titleShown != c.title;
        const bool narrower = c.titleMaxW > 0.f && maxTextW < c.titleMaxW - 0.5f;
        if (c.titleTex != 0 && (textChanged || narrower))
        {
            glDeleteTextures(1, &c.titleTex);
            c.titleTex = 0;
            c.titleW = c.titleH = 0;
        }
        if (c.titleTex == 0 && !c.title.empty())
        {
            TextImage ink = RenderText(c.title, 12.5f, "Sans", maxTextW);
            c.titleShown = c.title;
            c.titleMaxW = maxTextW;
            if (ink.width > 0)
            {
                glGenTextures(1, &c.titleTex);
                glBindTexture(GL_TEXTURE_2D, c.titleTex);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ink.width, ink.height, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, ink.rgba.data());
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                c.titleW = ink.width;
                c.titleH = ink.height;
                { // DEBUG
                    std::vector<uint8_t> back(size_t(ink.width) * size_t(ink.height) * 4);
                    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, back.data());
                    int nz = 0, full = 0;
                    for (size_t k = 3; k < back.size(); k += 4) { if (back[k]) nz++; if (back[k] == 255) full++; }
                    printf("[dbg] title %zu raster %dx%d tex %dx%d nz=%d full=%d first=(%d,%d,%d,%d)\n",
                           i, ink.width, ink.height, ink.width, ink.height, nz, full,
                           back[0], back[1], back[2], back[3]);
                }
            }
            else
            {
                c.titleTex = 0; // nothing to draw; do not retry every frame
            }
        }
        if (c.titleTex && c.titleW > 0)
        {
            glUseProgram(textProg_);
            glBindVertexArray(quadVao_);
            const float ty = c.y + preview::kCardPad + (preview::kTitleH - float(c.titleH)) * 0.5f;
            glUniform2f(tu_.Size, float(winW_), float(winH_));
            glUniform4f(tu_.Rect, textLeft, ty, float(c.titleW), float(c.titleH));
            const float inkA = 0.96f;
            glUniform4f(tu_.Color, inkA, inkA, inkA, inkA);
            glUniform4f(tu_.Halo, 0.f, 0.f, 0.f, 0.32f);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, c.titleTex);
            glUniform1i(tu_.Tex, 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(0);
        }

        if (hovered)
        {
            // The close button: a plate (red under the pointer) and an x.
            const float ca = overClose ? 0.95f : 0.16f;
            glUseProgram(iconProg_);
            glBindVertexArray(iconVao_);
            glUniform2f(iu_.Size, float(winW_), float(winH_));
            glUniform4f(iu_.Rect, c.closeX, c.closeY, c.closeW, c.closeH);
            glUniform1f(iu_.Alpha, 0.f);
            glUniform1f(iu_.Plate, 1.f);
            if (overClose)
                glUniform4f(iu_.PlateColor, 0.91f * ca, 0.27f * ca, 0.23f * ca, ca);
            else
                glUniform4f(iu_.PlateColor, ca, ca, ca, ca);
            glUniform1f(iu_.Radius, 12.f);
            glUniform1f(iu_.ClipRadius, 0.f);
            glUniform1f(iu_.Lift, 0.f);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(0);

            if (closeGlyphTex_ == 0)
            {
                TextImage g = RenderText("×", 14.f, "Sans");
                if (g.width > 0)
                {
                    glGenTextures(1, &closeGlyphTex_);
                    glBindTexture(GL_TEXTURE_2D, closeGlyphTex_);
                    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g.width, g.height, 0, GL_RGBA,
                                 GL_UNSIGNED_BYTE, g.rgba.data());
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    closeGlyphW_ = g.width;
                    closeGlyphH_ = g.height;
                }
            }
            if (closeGlyphTex_ && closeGlyphW_ > 0)
            {
                glUseProgram(textProg_);
                glBindVertexArray(quadVao_);
                const float gx = c.closeX + (c.closeW - closeGlyphW_) * 0.5f;
                const float gy = c.closeY + (c.closeH - closeGlyphH_) * 0.5f;
                glUniform2f(tu_.Size, float(winW_), float(winH_));
                glUniform4f(tu_.Rect, gx, gy, float(closeGlyphW_), float(closeGlyphH_));
                const float ink = overClose ? 1.f : 0.85f;
                glUniform4f(tu_.Color, ink, ink, ink, ink);
                glUniform4f(tu_.Halo, 0.f, 0.f, 0.f, 0.f);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, closeGlyphTex_);
                glUniform1i(tu_.Tex, 0);
                glDrawArrays(GL_TRIANGLES, 0, 3);
                glBindVertexArray(0);
            }
        }
    }
}

} // namespace atrium
