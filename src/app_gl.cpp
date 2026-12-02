#include "app_gl.h"
#include "backdrop.h"
#include "ccicon.h"

#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glcorearb.h>

#include <X11/Xlib.h>
#include <X11/Xatom.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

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

// Defined below DrawGlass; RenderFrame's label ink needs it up here.
static float GlassLuma(const Material& m, float backdropLuma);

bool GlRenderer::Init(OverlayWindow& win, int winW, int winH)
{
    win_ = &win;
    sheet_ = nullptr;
    // The zero-copy backdrop: this connection's events (damage, stack
    // changes) feed the window-texture set.
    wintex_.Init((Display*)win.display, win.window);
    win.SetEventHook(
        [](void* ud, const XEvent& e) { static_cast<WindowTextureSet*>(ud)->NoteEvent(e); },
        &wintex_);
    win.MakeCurrent();
    return InitGl(winW, winH);
}

bool GlRenderer::Init(SheetWindow& sheet, int winW, int winH)
{
    win_ = nullptr;
    sheet_ = &sheet;
    wintex_.Init((Display*)sheet.display, sheet.window);
    sheet.SetEventHook(
        [](void* ud, const XEvent& e) { static_cast<WindowTextureSet*>(ud)->NoteEvent(e); },
        &wintex_);
    sheet.MakeCurrent();
    return InitGl(winW, winH);
}

bool GlRenderer::InitGl(int winW, int winH)
{
    winW_ = winW;
    winH_ = winH;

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

    // The zero-copy backdrop compositor: places one window texture per draw.
    const std::string compPath = ShaderPath("comp.frag");
    if (!compPath.empty())
    {
        if (!Compile(GL_FRAGMENT_SHADER, ReadText(compPath), &fs, &error_))
            return false;
        if (!Link(vs, fs, &compProg_, &error_))
            return false;
        glDeleteShader(fs);
    }
    glDeleteShader(vs);

    auto C = [&](const char* n) { return glGetUniformLocation(compProg_, n); };
    cu_.Tex = C("Tex");
    cu_.Win = C("Win");
    cu_.Region = C("Region");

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

// Chooses between the zero-copy window-texture path and the shared-memory
// capture helper, once. The texture path needs EGL image import (present on
// Mesa/glamor — verified live on this machine); ATRIUM_BACKDROP=shm forces
// the legacy path.
void GlRenderer::DecideBackdropMode()
{
    backdropModeDecided_ = true;
    // The window-texture path cannot see GL-application content on this
    // stack (deepin-kwin presents client buffers through DRI3 without
    // filling XComposite pixmaps — verified: redirected window pixmaps read
    // blank white while the screen shows live content), so the shm helper
    // stays the default. ATRIUM_BACKDROP=tex opts into the texture path for
    // wallpaper-only experiments.
    const char* mode = getenv("ATRIUM_BACKDROP");
    if (mode && strcmp(mode, "tex") == 0)
        useTextures_ = true;
}

void GlRenderer::EnsureBackdropFbo(int w, int h)
{
    if (backdropFbo_ == 0)
        glGenFramebuffers(1, &backdropFbo_);
    if (backdropW_ == w && backdropH_ == h && haveBackdrop_)
        return;
    glBindTexture(GL_TEXTURE_2D, backdropTex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    // Sampling past the region repeats the edge pixels — the GPU equivalent
    // of the helper's ExtendEdges (the glass displacement pushes samples a
    // few px past the captured area at the rim).
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, backdropFbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, backdropTex_,
                           0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    backdropW_ = w;
    backdropH_ = h;
    haveBackdrop_ = true;
}

void GlRenderer::CompositeBackdrop()
{
    glBindFramebuffer(GL_FRAMEBUFFER, backdropFbo_);
    glViewport(0, 0, backdropW_, backdropH_);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    // Window pixmaps carry premultiplied alpha (the X server's own rule), so
    // this is source-over; uncovered pixels stay at the clear colour.
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(compProg_);
    glBindVertexArray(quadVao_);
    glUniform2f(cu_.Region, float(backdropW_), float(backdropH_));
    glUniform1i(cu_.Tex, 0);
    glActiveTexture(GL_TEXTURE0);
    // Entries are topmost first (the walk descends the stacking order), so
    // paint them bottom-up — later children of the root are higher, and a
    // painter's pass needs the lowest window first.
    const auto& es = wintex_.Entries();
    for (auto it = es.rbegin(); it != es.rend(); ++it)
    {
        glUniform4f(cu_.Win, float(it->x - regionX_), float(it->y - regionY_), float(it->w),
                    float(it->h));
        glBindTexture(GL_TEXTURE_2D, it->tex);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindVertexArray(0);
}

float GlRenderer::FboRegionLuma(float x, float y, float w, float h)
{
    if (!haveBackdrop_ || backdropW_ <= 0 || backdropH_ <= 0)
        return -1.f;
    // The rect arrives in surface px; the target stores backdrop px
    // (roiScale_ root px per backdrop px), so shrink it first.
    const float s = roiScale_ > 0.f ? roiScale_ : 1.f;
    const int x0 = std::max(0, int(x / s + roiX_)), y0 = std::max(0, int(y / s + roiY_));
    const int x1 = std::min(backdropW_, int((x + w) / s + roiX_));
    const int y1 = std::min(backdropH_, int((y + h) / s + roiY_));
    if (x1 <= x0 || y1 <= y0)
        return -1.f;
    readback_.resize(size_t(x1 - x0) * (y1 - y0) * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, backdropFbo_);
    // The target stores the region top-down from texture v=1, i.e. its rows
    // are flipped in GL's bottom-up readback order; a mean ignores row order.
    glReadPixels(x0, backdropH_ - y1, x1 - x0, y1 - y0, GL_RGBA, GL_UNSIGNED_BYTE,
                 readback_.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    double sum = 0;
    long count = 0;
    for (int sy = 0; sy < y1 - y0; sy += 2)
        for (int sx = 0; sx < x1 - x0; sx += 2)
        {
            const uint8_t* p = &readback_[(size_t(sy) * (x1 - x0) + size_t(sx)) * 4];
            sum += 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
            ++count;
        }
    if (count == 0)
        return -1.f;
    return float(sum / double(count)) / 255.f;
}

void GlRenderer::TextureBackdrop()
{
    // The region: this surface's rect plus the sampling pad, clamped to the
    // screen — the same rect the capture helper used to be spawned with. The
    // sheet panels glass a different rect each time one opens (the hint).
    int cx = 0, cy = 0, cw = 0, chh = 0;
    if (sheet_ && hintW_ > 0 && hintH_ > 0)
    {
        const int mx = sheet_->MonX(), my = sheet_->MonY();
        const int sw = sheet_->width(), sh = sheet_->height();
        cx = std::max(mx, mx + int(hintX_) - kBackdropPad);
        cy = std::max(my, my + int(hintY_) - kBackdropPad);
        const int x1 = std::min(mx + sw, mx + int(hintX_ + hintW_) + kBackdropPad);
        const int y1 = std::min(my + sh, my + int(hintY_ + hintH_) + kBackdropPad);
        cw = std::max(1, x1 - cx);
        chh = std::max(1, y1 - cy);
    }
    else if (win_)
    {
        cx = std::max(0, win_->info.winX - kBackdropPad);
        cy = std::max(0, win_->info.winY - kBackdropPad);
        const int x1 = std::min(win_->info.winX + win_->info.winW + kBackdropPad,
                                win_->info.screenW);
        const int y1 = std::min(win_->info.winY + win_->info.winH + kBackdropPad,
                                win_->info.screenH);
        cw = std::max(1, x1 - cx);
        chh = std::max(1, y1 - cy);
    }
    else
        return;

    wintex_.SetRegion(cx, cy, cw, chh);
    if (!wintex_.Refresh(eglGetCurrentDisplay(), eglGetCurrentContext()))
    {
        useTextures_ = false; // image import broke mid-run: fall back to the helper
        printf("[backdrop] texture path broken; falling back to shm helper\n");
        return;
    }
    roiScale_ = 1.f; // the window-texture target is full res
    EnsureBackdropFbo(cw, chh);
    regionX_ = cx;
    regionY_ = cy;
    // The glass maps window px into the texture with (px + RoiOrigin)/RoiSize;
    // the window sits at (winX, winY) inside the region.
    const int winX = sheet_ ? sheet_->MonX() : win_->info.winX;
    const int winY = sheet_ ? sheet_->MonY() : win_->info.winY;
    roiX_ = float(std::clamp(winX - cx, 0, cw - 1));
    roiY_ = float(std::clamp(winY - cy, 0, chh - 1));
    CompositeBackdrop();
    glGenerateMipmap(GL_TEXTURE_2D);
    renderedGen_ = wintex_.DamageGen();
}

// The C-tier fallback: without the helper the shm backdrop never attaches
// and the glass would show its bare tint over whatever the compositor draws
// under the window. _KDE_NET_WM_BLUR_BEHIND makes kwin blur whatever is
// really behind this surface's window — the compositor's blur, not ours, so
// degraded — but far closer to the intended look than an unblurred wall.
// deepin-kwin keys on the property's presence; the value is a formality.
void GlRenderer::BlurBehindFallback(bool healthy)
{
    Display* d = (Display*)(sheet_ ? sheet_->display : win_ ? win_->display : nullptr);
    Window w = sheet_ ? (Window)sheet_->window : win_ ? (Window)win_->window : 0;
    if (!d || !w)
        return;
    if (healthy)
    {
        helperDownAt_ = std::chrono::steady_clock::time_point::max();
        if (!blurApplied_)
            return;
        XDeleteProperty(d, w, blurAtom_);
        blurApplied_ = false;
        printf("[backdrop] helper back; blur-behind fallback off\n");
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (helperDownAt_ == std::chrono::steady_clock::time_point::max())
        helperDownAt_ = now;
    if (blurApplied_ || now - helperDownAt_ < std::chrono::milliseconds(3000))
        return;
    if (!blurAtom_)
        blurAtom_ = XInternAtom(d, "_KDE_NET_WM_BLUR_BEHIND", False);
    const long one = 1;
    XChangeProperty(d, w, blurAtom_, XA_CARDINAL, 32, PropModeReplace,
                    (const unsigned char*)&one, 1);
    blurApplied_ = true;
    printf("[backdrop] helper down 3 s; blur-behind fallback on\n");
}

void GlRenderer::UpdateBackdrop()
{
    void* display = sheet_ ? sheet_->display : win_ ? win_->display : nullptr;
    if (!display)
        return;
    if (sheet_)
        sheet_->MakeCurrent();
    else if (win_)
        win_->MakeCurrent();

    if (!backdropModeDecided_)
        DecideBackdropMode();
    if (useTextures_)
    {
        TextureBackdrop();
        return;
    }

    if (!backdropAttached_)
    {
        backdropAttached_ = AttachBackdrop(&frame_, backdropName_);
        if (!backdropAttached_)
        {
            BlurBehindFallback(false); // still down: apply the fallback after the grace
            return; // the helper is not up yet; the glass shows its tint only
        }
        lastSeq_ = frame_.seq;
        renderedSeq_ = lastSeq_; // nothing uploaded yet; the gate waits like the texture
        backdropSeqAt_ = std::chrono::steady_clock::now();
    }

    // The helper bumps `seq` twice per frame; a mismatch means it is mid-write.
    const int seq = frame_.Seq();
    const auto now = std::chrono::steady_clock::now();
    const bool fresh = seq != lastSeq_ && (seq & 1) == 0;
    if (fresh)
    {
        lastSeq_ = seq;
        backdropSeqAt_ = now;
        BlurBehindFallback(true); // a frame arrived: the fallback property comes off
    }
    else
    {
        // Frozen for too long: this mapping is the old inode of a restarted
        // helper (its replacement lives under the same name). Let go; the
        // next frame reattaches to the live segment. A helper that died
        // mid-write freezes at an odd seq — covered by the same branch.
        if (seq != 0 && now - backdropSeqAt_ > std::chrono::milliseconds(1500))
        {
            frame_.Detach();
            backdropAttached_ = false;
            lastSeq_ = 0;
            printf("[backdrop] sequence stale; reattaching\n");
            BlurBehindFallback(false); // the helper stopped publishing
        }
        return;
    }

    frame_.Copy(&pixels_);
    const int w = frame_.width, h = frame_.height;
    if (w <= 0 || h <= 0)
        return;
    // Env-gated probe: what the renderer actually received from the helper
    // (a few sampled pixels from the published frame).
    if (getenv("ATRIUM_BACKDROP_DEBUG"))
    {
        const int cx = w / 2, cy = h / 2;
        const uint8_t* c = &pixels_[(size_t(cy) * w + cx) * 4];
        const uint8_t* t = &pixels_[size_t(8) * w * 4 + size_t(w / 2) * 4];
        printf("[backdrop-dbg] upload %dx%d roi=(%.0f,%.0f) scale=%d centre=(%d,%d,%d) top=(%d,%d,%d)\n",
               w, h, roiX_, roiY_, frame_.scale, c[0], c[1], c[2], t[0], t[1], t[2]);
    }
    // The helper records the region it actually captured (clamped to the
    // virtual screen); the window sits at (frame_.x, frame_.y) .. + (w, h)
    // inside it. The helper may publish downsampled frames (scale in the
    // header pad): a root px maps to 1/scale backdrop px. Clamp guards a
    // stale helper still serving an old region.
    const int winX = sheet_ ? sheet_->MonX() : win_->info.winX;
    const int winY = sheet_ ? sheet_->MonY() : win_->info.winY;
    const int sc = frame_.scale > 0 ? frame_.scale : 1;
    roiScale_ = float(sc);
    roiX_ = float(std::clamp((winX - frame_.x) / sc, 0, w - 1));
    roiY_ = float(std::clamp((winY - frame_.y) / sc, 0, h - 1));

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
    renderedSeq_ = seq; // this frame is in the texture: the gate may go idle
}

void GlRenderer::UploadIcons(const std::vector<AppIcon>& apps)
{
    // Re-entrant: a pin change rebuilds the dock's list, so the previous set
    // dies before the new one uploads (the ids would leak otherwise).
    if (!iconTextures_.empty())
        glDeleteTextures(GLsizei(iconTextures_.size()), iconTextures_.data());
    iconTextures_.clear();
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
                             PreviewModel& preview, MenuModel& menu)
{
    (void)timeMs;
    win_->MakeCurrent();
    UpdateBackdrop();

    // The ink follows the backdrop behind the label (Atrium's adaptive ink).
    // Decided here because this is where the latest frame lives.
    if (label.visible)
    {
        if (useTextures_)
        {
            const float backdrop = FboRegionLuma(label.x, label.y, label.w, label.h);
            if (backdrop >= 0.f)
            {
                const float luma = GlassLuma(m, backdrop);
                constexpr float kDarkInkAbove = 0.50f, kLightInkBelow = 0.42f;
                if (!label.darkInk && luma > kDarkInkAbove)
                    label.darkInk = true;
                else if (label.darkInk && luma < kLightInkBelow)
                    label.darkInk = false;
            }
        }
        else
        {
            label.darkInk = LabelInkIsDark(pixels_, backdropW_, backdropH_, roiX_, roiY_, label,
                                           m, label.darkInk, roiScale_);
        }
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
    DrawMenu(m, menu); // topmost piece of glass, like Atrium's z-order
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
                            float shapeB, float radius, const float tail[4], float fade)
{
    const float scale = 1.f;
    const float inset = 14.f * scale; // shadow room around the glass, DESIGN §4.1

    // The backdrop may be published below root resolution (the helper's scale:
    // root px per backdrop px). The shader samples (px + RoiOrigin)/RoiSize in
    // window px, and a texture uv is unitless, so the origin and size go up in
    // ROOT px — the GPU then resolves them against the real texture size.
    // (Passing backdrop px here drew the glass from the region's wrong corner:
    // the fullscreen Launchpad sheet showed the monitor's top-left quadrant
    // magnified 2x, the dock capsule a smeared edge strip.)
    const float bs = backdropW_ > 0 ? (roiScale_ > 0.f ? roiScale_ : 1.f) : 1.f;

    glUniform2f(gu_.Size, float(winW_), float(winH_));
    // The captured region starts kBackdropPad px above-left of the window —
    // less where the helper clamped it to the screen — so a window pixel maps
    // into the texture at (px + roi).
    glUniform2f(gu_.RoiOrigin, roiX_ * bs, roiY_ * bs);
    glUniform2f(gu_.RoiSize, float(backdropW_ > 0 ? backdropW_ : winW_ + kBackdropPad * 2) * bs,
                float(backdropH_ > 0 ? backdropH_ : winH_ + kBackdropPad * 2) * bs);
    glUniform1f(gu_.Radius, radius);
    glUniform1f(gu_.Edge, m.edge * scale);
    glUniform1f(gu_.Refract, m.refraction * scale);
    glUniform1f(gu_.Dispersion, m.dispersion);
    // Atrium's own mapping (panel_glass_host.cpp): blur is mostly the mip
    // level — of a FULL-RES backdrop. A half-res texture's texel is `scale`
    // root px wide, so the same screen-space blur needs log2(scale) less.
    glUniform1f(gu_.BlurLod, 1.0f + 4.5f * m.blur - std::log2(bs));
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
    glUniform1f(gu_.Fade, fade);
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

// Mean sRGB luma of a rect (surface px) inside the captured backdrop, sampled
// every 2nd pixel (Atrium's RegionLuma). `scale` is the helper's root-px per
// backdrop px (1 = full res): the surface rect maps into backdrop px first.
// -1 when there is no backdrop yet.
static float RegionBackdropLuma(const std::vector<uint8_t>& rgba, int imgW, int imgH, float roiX,
                                float roiY, float x, float y, float w, float h, float scale = 1.f)
{
    if (rgba.empty() || imgW <= 0 || imgH <= 0)
        return -1.f;
    const float s = scale > 0.f ? scale : 1.f;
    const int x0 = int(x / s + roiX);
    const int y0 = int(y / s + roiY);
    const int x1 = int((x + w) / s + roiX);
    const int y1 = int((y + h) / s + roiY);
    double sum = 0;
    long count = 0;
    for (int sy = std::max(0, y0); sy < std::min(imgH, y1); sy += 2)
    {
        const uint8_t* row = &rgba[size_t(sy) * size_t(imgW) * 4];
        for (int sx = std::max(0, x0); sx < std::min(imgW, x1); sx += 2)
        {
            const uint8_t* p = &row[size_t(sx) * 4];
            sum += 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
            ++count;
        }
    }
    if (count == 0)
        return -1.f;
    return float(sum / double(count)) / 255.f;
}

// The ink rule for one region of glass: dark ink when the glass shows
// something bright (GlassLuma), flipping with hysteresis so a boundary under
// the panel does not flicker the tones.
bool GlRenderer::InkDarkFor(const Material& m, float x, float y, float w, float h, bool& state)
{
    const float backdrop = useTextures_ ? FboRegionLuma(x, y, w, h)
                                        : RegionBackdropLuma(pixels_, backdropW_, backdropH_,
                                                             roiX_, roiY_, x, y, w, h, roiScale_);
    if (backdrop < 0.f)
        return state;
    const float luma = GlassLuma(m, backdrop);
    constexpr float kDarkInkAbove = 0.50f, kLightInkBelow = 0.42f;
    if (!state && luma > kDarkInkAbove)
        state = true;
    else if (state && luma < kLightInkBelow)
        state = false;
    return state;
}

bool GlRenderer::SheetInkDark(const Material& m)
{
    // The panel models bake their tones before a render, so this reads the
    // previous frame's backdrop — a frame stale at most, hysteresis absorbs
    // it. The sampled band is the sheet's middle, where a panel's content
    // sits (the Launchpad's grid, the CC's and settings' cards).
    return InkDarkFor(m, winW_ * 0.25f, winH_ * 0.30f, winW_ * 0.50f, winH_ * 0.40f,
                      sheetInkDark_);
}

bool LabelInkIsDark(const std::vector<uint8_t>& rgba, int imgW, int imgH, float roiX, float roiY,
                    const LabelState& label, const Material& m, bool wasDark, float scale)
{
    const float backdrop = RegionBackdropLuma(rgba, imgW, imgH, roiX, roiY, label.x, label.y,
                                              label.w, label.h, scale);
    if (backdrop < 0.f)
        return wasDark;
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
    const bool dk = InkDarkFor(m, px, py, pw, ph, previewInkDark_); // ink follows the glass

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

        // Theme::For — the hovered card washes white at 0.20 (dark ink: black
        // at 0.10); the close plate turns red under the pointer (kCloseHot).
        if (hovered && !overClose)
        {
            glUseProgram(iconProg_);
            glBindVertexArray(iconVao_);
            glUniform2f(iu_.Size, float(winW_), float(winH_));
            glUniform4f(iu_.Rect, c.x, c.y, c.w, c.h);
            glUniform1f(iu_.Alpha, 0.f);
            glUniform1f(iu_.Plate, 1.f);
            const float wa = dk ? 0.10f : 0.20f;
            glUniform4f(iu_.PlateColor, dk ? 0.f : wa, dk ? 0.f : wa, dk ? 0.f : wa, wa);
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
            if (dk)
                glUniform4f(tu_.Color, 0x11 / 255.f, 0x13 / 255.f, 0x17 / 255.f, inkA);
            else
                glUniform4f(tu_.Color, inkA, inkA, inkA, inkA);
            glUniform4f(tu_.Halo, dk ? 1.f : 0.f, dk ? 1.f : 0.f, dk ? 1.f : 0.f,
                        dk ? 0.35f : 0.32f);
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
            {
                const float wa = dk ? ca * 0.5f : ca;
                glUniform4f(iu_.PlateColor, dk ? 0.f : wa, dk ? 0.f : wa, dk ? 0.f : wa, wa);
            }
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
                if (overClose)
                    glUniform4f(tu_.Color, 1.f, 1.f, 1.f, 1.f);
                else if (dk)
                    glUniform4f(tu_.Color, 0x11 / 255.f, 0x13 / 255.f, 0x17 / 255.f, 0.85f);
                else
                    glUniform4f(tu_.Color, 0.85f, 0.85f, 0.85f, 0.85f);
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

void GlRenderer::DrawMenu(const Material& m, MenuModel& menu)
{
    // A replaced or closed menu's rasters are dead: names must not linger for
    // the next menu's glGenTextures to trip over (the preview's own leak made
    // that mistake once).
    if (!menuTexs_.empty() && menu.gen() != menuTexGen_)
    {
        glDeleteTextures(GLsizei(menuTexs_.size()), menuTexs_.data());
        menuTexs_.clear();
    }
    if (!menu.Visible() || menu.entries().empty())
        return;

    const float x = menu.left(), y = menu.top();
    const float w = menu.width(), h = menu.height();

    // The ink follows the glass (Theme::For): dark text and washes over a
    // bright backdrop, light over a dark one.
    const bool dk = InkDarkFor(m, x, y, w, h, menuInkDark_);

    // The body: the bar's own glass (Atrium paints the menu's surface with
    // c.panel over the same glass as the bar).
    glUseProgram(glassProg_);
    glBindVertexArray(quadVao_);
    const float tail[4] = {0.f, 0.f, 0.f, 0.f};
    ApplyGlass(m, x, y, x + w, y + h, menu::kRadius, tail);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);

    // Upload this menu's row rasters once (a menu is static while open).
    if (menuTexGen_ != menu.gen())
    {
        menuTexs_.resize(menu.entries().size());
        glGenTextures(GLsizei(menuTexs_.size()), menuTexs_.data());
        for (size_t i = 0; i < menu.entries().size(); ++i)
        {
            const TextImage& ink = menu.rasters()[i];
            glBindTexture(GL_TEXTURE_2D, menuTexs_[i]);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            if (ink.width > 0 && ink.height > 0)
            {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ink.width, ink.height, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, ink.rgba.data());
            }
            else
            {
                const unsigned char px[4] = {0, 0, 0, 0};
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
            }
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        menuTexGen_ = menu.gen();
    }

    // Rows clip against the body so a scrolled row shaves at the pad, like
    // Atrium's c.Clip(0, kPad/2, w, h-kPad/2). The scissor is bottom-up GL.
    glEnable(GL_SCISSOR_TEST);
    glScissor(int(x), int(std::lround(winH_ - (y + h - menu::kPad * 0.5f))), int(w),
              int(std::lround(h - menu::kPad)));

    // A plate fill (the hover/press wash, a separator line) in the icon
    // shader, as the preview's washes are.
    auto plate = [&](float rx, float ry, float rw, float rh, float radius, float a) {
        // The wash flips to black at about half strength on dark ink
        // (Theme::For: hover 0.20/0.10, press 0.28/0.16, divider 0.24/0.12).
        const float wa = dk ? a * 0.5f : a;
        glUseProgram(iconProg_);
        glBindVertexArray(iconVao_);
        glUniform2f(iu_.Size, float(winW_), float(winH_));
        glUniform4f(iu_.Rect, rx, ry, rw, rh);
        glUniform1f(iu_.Alpha, 0.f);
        glUniform1f(iu_.Plate, 1.f);
        glUniform4f(iu_.PlateColor, dk ? 0.f : wa, dk ? 0.f : wa, dk ? 0.f : wa, wa);
        glUniform1f(iu_.Radius, radius);
        glUniform1f(iu_.ClipRadius, 0.f);
        glUniform1f(iu_.Lift, 0.f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
    };

    const float plateR = menu::kRadius - menu::kPad;
    for (size_t i = 0; i < menu.entries().size(); ++i)
    {
        const MenuEntry& e = menu.entries()[i];
        const MenuModel::Row& r = menu.rows()[i];
        const float top = y + r.y - menu.scroll();

        if (e.text.empty())
        {
            // Atrium's c.Line(kPad+12 .. w-kPad-12) at the separator's middle.
            plate(x + menu::kPad + 12, top + menu::kSepH * 0.5f - 0.5f,
                  w - 2 * (menu::kPad + 12), 1.f, 0.f, 0.24f);
            continue;
        }

        const float rowH = e.header ? menu::kHeaderH : menu::kRowH;
        const bool hovered = menu.Hover() == int(i);
        // Theme::For: hover wash 0.20 (dark ink 0.10), press 0.28 (0.16),
        // faint ink 0.56, header ink 0.76, text 0.96 — the plate lambda
        // halves its alpha for the dark washes.
        if (hovered && !e.disabled)
            plate(x + r.x, top, r.w, rowH, plateR, 0.20f);
        if (menu.Pressed() == int(i) && !e.disabled)
            plate(x + r.x, top, r.w, rowH, plateR, 0.28f);

        const TextImage& ink = menu.rasters()[i];
        if (ink.width > 0 && ink.height > 0)
        {
            const float inkA = e.disabled ? 0.56f : e.header ? 0.76f : 0.96f;
            const float tx = x + menu::kPad + 12;
            const float ty = top + (rowH - float(ink.height)) * 0.5f;
            glUseProgram(textProg_);
            glBindVertexArray(quadVao_);
            glUniform2f(tu_.Size, float(winW_), float(winH_));
            glUniform4f(tu_.Rect, tx, ty, float(ink.width), float(ink.height));
            if (dk)
                glUniform4f(tu_.Color, 0x11 / 255.f, 0x13 / 255.f, 0x17 / 255.f, inkA);
            else
                glUniform4f(tu_.Color, inkA, inkA, inkA, inkA);
            glUniform4f(tu_.Halo, dk ? 1.f : 0.f, dk ? 1.f : 0.f, dk ? 1.f : 0.f,
                        dk ? 0.35f : 0.32f);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, menuTexs_[i]);
            glUniform1i(tu_.Tex, 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(0);
        }
    }
    glDisable(GL_SCISSOR_TEST);
    glBindVertexArray(0);
}

void GlRenderer::RenderSheet(const Material& m, LaunchpadModel& lp)
{
    // This renderer belongs to the sheet window (sheet_ set, win_ null) —
    // making the dock's context current here would crash the first frame.
    if (sheet_)
        sheet_->MakeCurrent();
    else if (win_)
        win_->MakeCurrent();
    SetRegionHint(lp.SheetX(), lp.SheetY(), float(lp.SheetW()), float(lp.SheetH()));
    UpdateBackdrop();

    glViewport(0, 0, winW_, winH_);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);

    DrawLaunchpad(m, lp);
}

// A rounded plate on the sheet, the washes the theme fills with (the search
// field, a hovered tile, the page dots).
void GlRenderer::DrawLaunchpad(const Material& m, LaunchpadModel& lp)
{
    if (!lp.Visible() || lp.SheetW() <= 0)
        return;
    const float a = lp.OpenAmount(); // the sheet fades with the opening
    if (a <= 0.001f)
        return;
    const float x = lp.SheetX(), y = lp.SheetY();
    const float w = lp.SheetW(), h = lp.SheetH();

    // The sheet: the bar's own glass, fading in (Atrium's sheet.fade = 1-a).
    // Fullscreen the glass runs to the monitor's edges — the frost is the
    // material itself (its blur and tint over the real desktop), the way the
    // reference's host glass reads. No veil: Atrium paints one only when the
    // glass is unavailable, and ours never is while a helper serves.
    glUseProgram(glassProg_);
    glBindVertexArray(quadVao_);
    const float tail[4] = {0.f, 0.f, 0.f, 0.f};
    ApplyGlass(m, x, y, x + w, y + h, lp.Radius(), tail, 1.f - a);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);

    // The ink follows the sheet's glass (the host's ink rule): dark where
    // the blurred desktop behind reads bright. The band is the sheet's
    // middle, where the grid sits.
    bool dk = sheetInkDark_;
    {
        const float backdrop =
            useTextures_ ? FboRegionLuma(x + w * 0.25f, y + h * 0.30f, w * 0.50f, h * 0.40f)
                         : RegionBackdropLuma(pixels_, backdropW_, backdropH_, roiX_, roiY_,
                                              x + w * 0.25f, y + h * 0.30f, w * 0.50f, h * 0.40f,
                                              roiScale_);
        if (backdrop > 0.f)
        {
            const float luma = GlassLuma(m, backdrop);
            if (!dk && luma > 0.50f)
                dk = true;
            else if (dk && luma < 0.42f)
                dk = false;
            sheetInkDark_ = dk;
        }
    }

    // Icon textures sit in this renderer in the model's order; the label cache
    // is keyed by the source index too, so it is sized against ALL apps.
    const auto& all = lp.AllApps();
    if (lpLabelTexs_.size() < all.size())
    {
        lpLabelTexs_.resize(all.size(), 0);
        lpLabelW_.resize(all.size(), 0);
        lpLabelH_.resize(all.size(), 0);
    }

    // A wash plate (hover, search field, page dots); `ink` marks the few
    // plates that are ink-coloured (the caret) and skip the wash scaling.
    auto plate = [&](float rx, float ry, float rw, float rh, float radius, float alpha,
                     bool ink = false) {
        if (alpha <= 0.001f || rw <= 0 || rh <= 0)
            return;
        const float wa = !ink && dk ? alpha * 0.55f : alpha;
        glUseProgram(iconProg_);
        glBindVertexArray(iconVao_);
        glUniform2f(iu_.Size, float(winW_), float(winH_));
        glUniform4f(iu_.Rect, rx, ry, rw, rh);
        glUniform1f(iu_.Alpha, 0.f);
        glUniform1f(iu_.Plate, 1.f);
        if (ink && dk)
            glUniform4f(iu_.PlateColor, 0x11 / 255.f * wa, 0x13 / 255.f * wa, 0x17 / 255.f * wa,
                        wa);
        else
            glUniform4f(iu_.PlateColor, dk ? 0.f : wa, dk ? 0.f : wa, dk ? 0.f : wa, wa);
        glUniform1f(iu_.Radius, radius);
        glUniform1f(iu_.ClipRadius, 0.f);
        glUniform1f(iu_.Lift, 0.f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
    };

    // One textured quad in the icon shader (Plate off).
    auto image = [&](unsigned tex, float rx, float ry, float rw, float rh) {
        glUseProgram(iconProg_);
        glBindVertexArray(iconVao_);
        glUniform2f(iu_.Size, float(winW_), float(winH_));
        glUniform4f(iu_.Rect, rx, ry, rw, rh);
        glUniform1f(iu_.Alpha, a);
        glUniform1f(iu_.Plate, 0.f);
        glUniform1f(iu_.Lift, 0.f);
        glUniform1f(iu_.Radius, 0.f);
        glUniform1f(iu_.ClipRadius, 0.f);
        glUniform4f(iu_.PlateColor, 0.f, 0.f, 0.f, 0.f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glUniform1i(iu_.Tex, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
    };

    auto text = [&](unsigned tex, float rx, float ry, float rw, float rh, float inkA,
                    bool centered = false) {
        glUseProgram(textProg_);
        glBindVertexArray(quadVao_);
        glUniform2f(tu_.Size, float(winW_), float(winH_));
        const float dx = centered ? (winW_ - rw) * 0.5f - x : 0.f;
        (void)dx;
        glUniform4f(tu_.Rect, rx, ry, rw, rh);
        if (dk)
            glUniform4f(tu_.Color, 0x11 / 255.f, 0x13 / 255.f, 0x17 / 255.f, inkA);
        else
            glUniform4f(tu_.Color, inkA, inkA, inkA, inkA);
        glUniform4f(tu_.Halo, dk ? 1.f : 0.f, dk ? 1.f : 0.f, dk ? 1.f : 0.f, dk ? 0.35f : 0.32f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glUniform1i(tu_.Tex, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
    };

    // --- the tiles of the current page -------------------------------------
    const LaunchpadGrid& grid = lp.grid();
    const int first = lp.Page() * grid.perPage;
    const int count = std::min(grid.perPage, int(lp.Shown().size()) - first);
    for (int s = 0; s < count; ++s)
    {
        const int index = first + s;
        const LaunchpadModel::Rect cell = lp.CellRect(s);
        const float icon = grid.iconDip;
        const float block = icon + launchpad::kLabelGap + launchpad::kLabelH;
        const float cx = cell.x + cell.w * 0.5f;
        const float top = cell.y + (cell.h - block) * 0.5f;

        // Under the pointer: a soft plate behind the icon and its name.
        if (lp.Hover() == index)
        {
            const float half = std::min(cell.w * 0.5f - 4, icon * 0.5f + 22);
            plate(x + cx - half, y + top - 12, half * 2, block + 22, 18.f, 0.20f * a);
        }

        // The tile's picture and name belong to ITS app: while a search filter
        // is on, the shown index is not the texture array's slot (SourceIndex
        // maps it back, and the label cache is keyed by that too).
        const size_t ui = size_t(lp.SourceIndex(index));
        image(iconTextures_[ui], x + cx - icon * 0.5f, y + top, icon, icon);
        if (lpLabelTexs_[ui] == 0 && !all[ui].name.empty())
        {
            // The name is trimmed with an ellipsis at the tile's width — a full
            // raster would run into the neighbour's (the layout's own cap).
            const float maxW = std::min(grid.maxCellW, grid.cellW - 8.f);
            TextImage ink = RenderText(all[ui].name, launchpad::kLabel, "Sans", maxW);
            if (ink.width > 0)
            {
                glGenTextures(1, &lpLabelTexs_[ui]);
                glBindTexture(GL_TEXTURE_2D, lpLabelTexs_[ui]);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ink.width, ink.height, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, ink.rgba.data());
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                lpLabelW_[ui] = ink.width;
                lpLabelH_[ui] = ink.height;
            }
        }
        if (lpLabelTexs_[ui] && lpLabelW_[ui] > 0)
        {
            const float lw = float(lpLabelW_[ui]);
            const float lx = x + cx - lw * 0.5f;
            const float ly = y + top + icon + launchpad::kLabelGap +
                             (launchpad::kLabelH - float(lpLabelH_[ui])) * 0.5f;
            text(lpLabelTexs_[ui], lx, ly, lw, float(lpLabelH_[ui]), 0.96f * a);
        }
    }

    // --- the search field --------------------------------------------------
    const LaunchpadModel::Rect sr = lp.SearchRect();
    plate(x + sr.x, y + sr.y, sr.w, sr.h, sr.h * 0.5f, 0.26f * a); // t.hover * 1.3
    // The magnifier at the field's left (Atrium paints it in the rect
    // r.left+12 .. r.left+30, size 13, in t.subtext): rasterised once as
    // white coverage, tinted per draw like the text.
    if (lpSearchTex_ == 0)
    {
        TextImage g = CcIcon("search", 13);
        if (g.width > 0)
        {
            glGenTextures(1, &lpSearchTex_);
            glBindTexture(GL_TEXTURE_2D, lpSearchTex_);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g.width, g.height, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, g.rgba.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            lpSearchW_ = g.width;
            lpSearchH_ = g.height;
        }
    }
    if (lpSearchTex_ && lpSearchW_ > 0)
        text(lpSearchTex_, x + sr.x + 12, y + sr.y + (sr.h - float(lpSearchH_)) * 0.5f,
             float(lpSearchW_), float(lpSearchH_), (dk ? 0.66f : 0.76f) * a);
    const float textLeft = x + sr.x + 36, textRight = x + sr.x + sr.w - 14;
    const float textMidY = y + sr.y + sr.h * 0.5f;
    const std::string& q = lp.Query();
    if (q != lpQueryShown_)
    {
        if (lpQueryTex_ && !q.empty())
        {
            glDeleteTextures(1, &lpQueryTex_);
            lpQueryTex_ = 0;
        }
        if (!q.empty())
        {
            TextImage ink = RenderText(q, 13.5f, "Sans", std::max(8.f, textRight - textLeft));
            if (ink.width > 0)
            {
                glGenTextures(1, &lpQueryTex_);
                glBindTexture(GL_TEXTURE_2D, lpQueryTex_);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ink.width, ink.height, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, ink.rgba.data());
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                lpQueryW_ = ink.width;
                lpQueryH_ = ink.height;
            }
            else
            {
                lpQueryW_ = lpQueryH_ = 0;
            }
        }
        lpQueryShown_ = q;
        if (q.empty())
            lpQueryW_ = lpQueryH_ = 0;
    }
    if (!q.empty() && lpQueryTex_ && lpQueryW_ > 0)
    {
        text(lpQueryTex_, textLeft, textMidY - lpQueryH_ * 0.5f, float(lpQueryW_),
             float(lpQueryH_), 0.96f * a);
        // The caret, blinking at ~530 ms (Atrium uses the system's pace).
        plate(textLeft + lpQueryW_ + 2, textMidY - 9, 1.5f, 18.f, 0.f, 0.96f * a, true);
    }
    else
    {
        // Placeholder when empty: "搜索", rasterised once.
        if (lpPlaceholderTex_ == 0)
        {
            TextImage ink = RenderText("搜索", 13.5f, "Sans");
            if (ink.width > 0)
            {
                glGenTextures(1, &lpPlaceholderTex_);
                glBindTexture(GL_TEXTURE_2D, lpPlaceholderTex_);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ink.width, ink.height, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, ink.rgba.data());
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                lpPlaceholderW_ = ink.width;
                lpPlaceholderH_ = ink.height;
            }
        }
        if (lpPlaceholderTex_)
            text(lpPlaceholderTex_, textLeft, textMidY - float(lpPlaceholderH_) * 0.5f,
                 float(lpPlaceholderW_), float(lpPlaceholderH_), 0.76f * a);
    }

    // --- no matches --------------------------------------------------------
    if (!q.empty() && lp.Shown().empty() && lpNoMatchW_ >= 0)
    {
        if (lpNoMatchTex_ == 0)
        {
            TextImage ink = RenderText("没有匹配的应用", 17.f, "Sans");
            if (ink.width > 0)
            {
                glGenTextures(1, &lpNoMatchTex_);
                glBindTexture(GL_TEXTURE_2D, lpNoMatchTex_);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ink.width, ink.height, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, ink.rgba.data());
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                lpNoMatchW_ = ink.width;
                lpNoMatchH_ = ink.height;
            }
            else
            {
                lpNoMatchW_ = -1; // do not retry
            }
        }
        if (lpNoMatchTex_ && lpNoMatchW_ > 0)
            text(lpNoMatchTex_, x + w * 0.5f - lpNoMatchW_ * 0.5f, y + h * 0.5f - lpNoMatchH_ * 0.5f,
                 float(lpNoMatchW_), float(lpNoMatchH_), 0.76f * a);
    }

    // --- the page dots -----------------------------------------------------
    const int pages = lp.Pages();
    if (pages > 1)
    {
        const float dy = lp.DotsY();
        const float dx0 = lp.DotsX0();
        for (int p = 0; p < pages; ++p)
        {
            const float dx = dx0 + float(p) * launchpad::kDotStep;
            const float lit = p == lp.Page() ? 1.f : 0.f;
            plate(x + dx - launchpad::kDot, y + dy - launchpad::kDot, launchpad::kDot * 2,
                  launchpad::kDot * 2, launchpad::kDot, (0.28f + 0.62f * lit) * a);
        }
    }
}

// The control centre: this renderer belongs to the sheet window too — the
// model hands over a draw list and every command is executed against the live
// backdrop (the pieces of glass refract what is really behind the panel).
void GlRenderer::RenderCC(const Material& m, ControlCenterModel& cc)
{
    if (sheet_)
        sheet_->MakeCurrent();
    else if (win_)
        win_->MakeCurrent();
    SetRegionHint(cc.left(), cc.bottom() - cc.shownH(), float(cc::kW), cc.shownH());
    UpdateBackdrop();

    glViewport(0, 0, winW_, winH_);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);

    DrawControlCenter(m, cc);
}

void GlRenderer::DrawControlCenter(const Material& m, ControlCenterModel& cc)
{
    if (!cc.Visible() || cc.frame().empty())
        return;
    const float a = float(cc.OpenAmount()); // the panel fades with the opening
    if (a <= 0.001f)
        return;

    // A tinted plate (the washes, the fills), premultiplied colour × open fade.
    auto plateC = [&](uint32_t rgba, float rx, float ry, float rw, float rh, float radius) {
        if (rw <= 0.01f || rh <= 0.01f)
            return;
        glUseProgram(iconProg_);
        glBindVertexArray(iconVao_);
        glUniform2f(iu_.Size, float(winW_), float(winH_));
        glUniform4f(iu_.Rect, rx, ry, rw, rh);
        glUniform1f(iu_.Alpha, 0.f);
        glUniform1f(iu_.Plate, 1.f);
        glUniform4f(iu_.PlateColor, (rgba & 255) / 255.f * a, ((rgba >> 8) & 255) / 255.f * a,
                    ((rgba >> 16) & 255) / 255.f * a, ((rgba >> 24) & 255) / 255.f * a);
        glUniform1f(iu_.Radius, radius);
        glUniform1f(iu_.ClipRadius, 0.f);
        glUniform1f(iu_.Lift, 0.f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
    };

    // One textured quad, the icon shader's image path.
    auto image = [&](unsigned tex, float rx, float ry, float rw, float rh) {
        glUseProgram(iconProg_);
        glBindVertexArray(iconVao_);
        glUniform2f(iu_.Size, float(winW_), float(winH_));
        glUniform4f(iu_.Rect, rx, ry, rw, rh);
        glUniform1f(iu_.Alpha, a);
        glUniform1f(iu_.Plate, 0.f);
        glUniform1f(iu_.Lift, 0.f);
        glUniform1f(iu_.Radius, 0.f);
        glUniform1f(iu_.ClipRadius, 0.f);
        glUniform4f(iu_.PlateColor, 0.f, 0.f, 0.f, 0.f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glUniform1i(iu_.Tex, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
    };

    auto upload = [&](CcTex& t, const TextImage& ink) {
        glGenTextures(1, &t.tex);
        glBindTexture(GL_TEXTURE_2D, t.tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ink.width, ink.height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, ink.rgba.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        t.w = ink.width;
        t.h = ink.height;
    };

    // Tinted glyph raster, cached by glyph + colour. The mark is rasterised
    // once at 32 px (every drawn size is at or under it) and the tint is baked
    // into the pixels: the icon shader only knows a scalar Alpha.
    auto iconTex = [&](const std::string& key, uint32_t rgba) -> CcTex& {
        CcTex& t = ccIcons_[key + "@" + std::to_string(rgba)];
        if (t.tex || t.w == -1)
            return t;
        TextImage ink = CcIcon(key, 32);
        if (ink.width <= 0)
        {
            t.w = -1; // unknown glyph: do not retry
            return t;
        }
        const float cr = (rgba & 255) / 255.f, cg = ((rgba >> 8) & 255) / 255.f,
                    cb = ((rgba >> 16) & 255) / 255.f, ca = ((rgba >> 24) & 255) / 255.f;
        for (size_t i = 0; i < ink.rgba.size(); i += 4)
        {
            const uint8_t cov = ink.rgba[i + 3]; // premultiplied white: rgb == a
            ink.rgba[i + 0] = uint8_t(cr * ca * cov + 0.5f);
            ink.rgba[i + 1] = uint8_t(cg * ca * cov + 0.5f);
            ink.rgba[i + 2] = uint8_t(cb * ca * cov + 0.5f);
            ink.rgba[i + 3] = uint8_t(ca * cov + 0.5f);
        }
        upload(t, ink);
        return t;
    };

    // Text raster, cached by content; the ink colour comes per draw.
    auto textTex = [&](const std::string& s, float px, bool bold, float maxW) -> CcTex& {
        CcTex& t = ccTexts_[s + "|" + std::to_string(int(px * 2)) + (bold ? "|b" : "")];
        if (t.tex || t.w == -1)
            return t;
        TextImage ink = RenderText(s, px, bold ? "Sans:weight=demibold" : "Sans", maxW);
        if (ink.width <= 0)
        {
            t.w = -1;
            return t;
        }
        upload(t, ink);
        return t;
    };

    for (const ControlCenterModel::Draw& d : cc.frame())
    {
        switch (d.kind)
        {
        case ControlCenterModel::Draw::Kind::Glass:
        {
            // A piece of the bar's glass: as the panel opens it settles in
            // (fade 1-a), and during a page swap the pieces crossfade.
            glUseProgram(glassProg_);
            glBindVertexArray(quadVao_);
            const float tail[4] = {0.f, 0.f, 0.f, 0.f};
            ApplyGlass(m, d.rect.x, d.rect.y, d.rect.x + d.rect.w, d.rect.y + d.rect.h, d.radius,
                       tail, (1.f - a) * d.fade);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(0);
            break;
        }
        case ControlCenterModel::Draw::Kind::Plate:
            plateC(d.rgba, d.rect.x, d.rect.y, d.rect.w, d.rect.h, d.radius);
            break;
        case ControlCenterModel::Draw::Kind::Icon:
        {
            const CcTex& t = iconTex(d.icon, d.rgba);
            if (t.tex)
                image(t.tex, d.rect.x, d.rect.y, d.rect.w, d.rect.h);
            break;
        }
        case ControlCenterModel::Draw::Kind::Text:
        {
            const CcTex& t = textTex(d.text, d.textPx, d.bold, std::max(8.f, d.rect.w));
            if (!t.tex)
                break;
            float rx = d.rect.x;
            if (d.align == 1)
                rx += (d.rect.w - float(t.w)) * 0.5f;
            else if (d.align == 2)
                rx += d.rect.w - float(t.w);
            const float ry = d.rect.y + (d.rect.h - float(t.h)) * 0.5f;
            glUseProgram(textProg_);
            glBindVertexArray(quadVao_);
            glUniform2f(tu_.Size, float(winW_), float(winH_));
            glUniform4f(tu_.Rect, rx, ry, float(t.w), float(t.h));
            glUniform4f(tu_.Color, (d.rgba & 255) / 255.f * a, ((d.rgba >> 8) & 255) / 255.f * a,
                        ((d.rgba >> 16) & 255) / 255.f * a, ((d.rgba >> 24) & 255) / 255.f * a);
            glUniform4f(tu_.Halo, 0.f, 0.f, 0.f, 0.25f);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, t.tex);
            glUniform1i(tu_.Tex, 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(0);
            break;
        }
        }
    }
}

// The stage strip: this renderer belongs to the strip's narrow window, and
// the cards are the waiting windows' own pictures — no glass, no backdrop
// helper; the pieces are a shadow plate, the picture and the app badge.
void GlRenderer::RenderStage(const Material& m, StageModel& st)
{
    if (sheet_)
        sheet_->MakeCurrent();
    else if (win_)
        win_->MakeCurrent();

    glViewport(0, 0, winW_, winH_);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);

    DrawStage(m, st);
}

void GlRenderer::DrawStage(const Material& m, StageModel& st)
{
    (void)m;
    // Cards whose windows are gone leave their textures behind.
    const std::vector<unsigned> dead = st.TakeDead();
    if (!dead.empty())
        glDeleteTextures(GLsizei(dead.size()), dead.data());

    const float a = float(st.OpenAmount()); // the strip fades with the opening
    if (a <= 0.001f)
        return;
    const float e = motion::EaseOut(a);
    const float slide = -stage::kOpenFrom * (1 - e); // it slides in from the edge

    auto plate = [&](uint32_t grey, float rx, float ry, float rw, float rh, float radius) {
        if (rw <= 0.01f || rh <= 0.01f || (grey >> 24) == 0)
            return;
        glUseProgram(iconProg_);
        glBindVertexArray(iconVao_);
        glUniform2f(iu_.Size, float(winW_), float(winH_));
        glUniform4f(iu_.Rect, rx, ry, rw, rh);
        glUniform1f(iu_.Alpha, 0.f);
        glUniform1f(iu_.Plate, 1.f);
        const float k = ((grey >> 24) & 255) / 255.f;
        glUniform4f(iu_.PlateColor, k, k, k, k); // grey is premultiplied white or black
        glUniform1f(iu_.Radius, radius);
        glUniform1f(iu_.ClipRadius, 0.f);
        glUniform1f(iu_.Lift, 0.f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
    };

    auto image = [&](unsigned tex, float rx, float ry, float rw, float rh, float alpha,
                     float radius, float clip) {
        glUseProgram(iconProg_);
        glBindVertexArray(iconVao_);
        glUniform2f(iu_.Size, float(winW_), float(winH_));
        glUniform4f(iu_.Rect, rx, ry, rw, rh);
        glUniform1f(iu_.Alpha, alpha);
        glUniform1f(iu_.Plate, 0.f);
        glUniform1f(iu_.Lift, 0.f);
        glUniform1f(iu_.Radius, radius);
        glUniform1f(iu_.ClipRadius, clip);
        glUniform4f(iu_.PlateColor, 0.f, 0.f, 0.f, 0.f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glUniform1i(iu_.Tex, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
    };

    std::vector<StageModel::Card>& cards = st.cards();
    for (size_t i = 0; i < cards.size(); ++i)
    {
        StageModel::Card& c = cards[i];
        if (!c.shown)
            continue; // scrolled out of the column (the wheel pages it back in)
        // Stagger: each card joins the strip kStaggerMs after the one above.
        const float delay = float(std::min(i, size_t(8))) * float(stage::kStaggerMs);
        const float ca = std::clamp((float(a * stage::kInMs) - delay) / float(stage::kInMs), 0.f,
                                    1.f);
        if (ca <= 0.003f)
            continue;

        // Under the pointer the card turns to face the viewer: it grows and
        // steps toward the screen's middle.
        const float grow = 1.f + stage::kHoverGrow * c.hover;
        const float cx = c.x + slide + c.w * 0.5f + stage::kHoverShift * c.hover;
        const float cy = c.y + c.h * 0.5f;
        const float w = c.w * grow, h = c.h * grow;
        const float x = cx - w * 0.5f, y = cy - h * 0.5f;

        // The shadow the card stands on (Atrium kShadowDrop/kShadowAlpha).
        const float shadowA = stage::kShadowAlpha * (0.75f + 0.25f * c.hover) * ca;
        const uint32_t sv = uint32_t(std::lround(std::clamp(shadowA, 0.f, 1.f) * 255.f));
        plate(sv << 24, x, y + stage::kShadowDrop, w, h, stage::kRadius + 2);

        // The picture, uploaded when the capture refreshed it.
        if (c.thumbDirty && !c.thumb.rgba.empty())
        {
            if (c.tex == 0)
                glGenTextures(1, &c.tex);
            glBindTexture(GL_TEXTURE_2D, c.tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, int(c.w) > 0 ? int(c.w) : 1,
                         int(c.h) > 0 ? int(c.h) : 1, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                         c.thumb.rgba.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            c.thumbDirty = false;
        }
        if (c.tex)
            image(c.tex, x, y, w, h, ca, stage::kRadius, 0.f);

        // The app's icon at the picture's lower left (Atrium's badge), on a
        // white disc so dark icons keep their shape.
        if (c.appIndex >= 0 && c.appIndex < int(iconTextures_.size()))
        {
            const float bx = x + stage::kIconInset, by = y + h - stage::kIcon - stage::kIconInset;
            const uint32_t bv = uint32_t(std::lround(std::clamp(0.95f * ca, 0.f, 1.f) * 255.f));
            plate(bv << 24 | bv << 16 | bv << 8 | bv, bx, by, stage::kIcon, stage::kIcon,
                  stage::kIcon * 0.5f);
            image(iconTextures_[size_t(c.appIndex)], bx + 2, by + 2, stage::kIcon - 4,
                  stage::kIcon - 4, ca, 0.f, 0.f);
        }
    }
}

// The settings panel rides the sheet window (the Launchpad's renderer); the
// panel is one piece of glass under its list of pinned apps and the tiles.
void GlRenderer::RenderSettings(const Material& m, SettingsModel& sm)
{
    if (sheet_)
        sheet_->MakeCurrent();
    else if (win_)
        win_->MakeCurrent();
    // The settings glass samples the live backdrop like the other sheet
    // surfaces (the legacy path never refreshed it here — an omission this
    // path depends on not having).
    SetRegionHint(sm.left(), sm.top(), float(st::kW), sm.height());
    UpdateBackdrop();
    glViewport(0, 0, winW_, winH_);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    DrawSettings(m, sm);
}

void GlRenderer::DrawSettings(const Material& m, SettingsModel& sm)
{
    (void)m;
    if (!sm.Visible() || sm.frame().empty())
        return;
    const float a = float(sm.OpenAmount()); // the panel fades with the opening
    if (a <= 0.001f)
        return;

    // A tinted plate, premultiplied colour × the panel's fade × the draw's.
    auto plateC = [&](uint32_t rgba, float rx, float ry, float rw, float rh, float radius,
                      float alpha) {
        if (rw <= 0.01f || rh <= 0.01f)
            return;
        glUseProgram(iconProg_);
        glBindVertexArray(iconVao_);
        glUniform2f(iu_.Size, float(winW_), float(winH_));
        glUniform4f(iu_.Rect, rx, ry, rw, rh);
        glUniform1f(iu_.Alpha, 0.f);
        glUniform1f(iu_.Plate, 1.f);
        const float k = a * alpha;
        glUniform4f(iu_.PlateColor, (rgba & 255) / 255.f * k, ((rgba >> 8) & 255) / 255.f * k,
                    ((rgba >> 16) & 255) / 255.f * k, ((rgba >> 24) & 255) / 255.f * k);
        glUniform1f(iu_.Radius, radius);
        glUniform1f(iu_.ClipRadius, 0.f);
        glUniform1f(iu_.Lift, 0.f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
    };

    // One textured quad; `clip` rounds the picture's corners (the app icons).
    auto image = [&](unsigned tex, float rx, float ry, float rw, float rh, float alpha,
                     float radius, float clip) {
        glUseProgram(iconProg_);
        glBindVertexArray(iconVao_);
        glUniform2f(iu_.Size, float(winW_), float(winH_));
        glUniform4f(iu_.Rect, rx, ry, rw, rh);
        glUniform1f(iu_.Alpha, a * alpha);
        glUniform1f(iu_.Plate, 0.f);
        glUniform1f(iu_.Lift, 0.f);
        glUniform1f(iu_.Radius, radius);
        glUniform1f(iu_.ClipRadius, clip);
        glUniform4f(iu_.PlateColor, 0.f, 0.f, 0.f, 0.f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glUniform1i(iu_.Tex, 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
    };

    auto upload = [&](CcTex& t, const TextImage& ink) {
        glGenTextures(1, &t.tex);
        glBindTexture(GL_TEXTURE_2D, t.tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ink.width, ink.height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, ink.rgba.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        t.w = ink.width;
        t.h = ink.height;
    };

    // Tinted glyph raster, the control centre's cache (the keys are shared).
    auto iconTex = [&](const std::string& key, uint32_t rgba) -> CcTex& {
        CcTex& t = ccIcons_[key + "@" + std::to_string(rgba)];
        if (t.tex || t.w == -1)
            return t;
        TextImage ink = CcIcon(key, 32);
        if (ink.width <= 0)
        {
            t.w = -1; // unknown glyph: do not retry
            return t;
        }
        const float cr = (rgba & 255) / 255.f, cg = ((rgba >> 8) & 255) / 255.f,
                    cb = ((rgba >> 16) & 255) / 255.f, ca = ((rgba >> 24) & 255) / 255.f;
        for (size_t i = 0; i < ink.rgba.size(); i += 4)
        {
            const uint8_t cov = ink.rgba[i + 3]; // premultiplied white: rgb == a
            ink.rgba[i + 0] = uint8_t(cr * ca * cov + 0.5f);
            ink.rgba[i + 1] = uint8_t(cg * ca * cov + 0.5f);
            ink.rgba[i + 2] = uint8_t(cb * ca * cov + 0.5f);
            ink.rgba[i + 3] = uint8_t(ca * cov + 0.5f);
        }
        upload(t, ink);
        return t;
    };

    // Text raster, cached by content + size + width cap (the cap shapes the
    // ellipsis, so it is part of the identity).
    auto textTex = [&](const std::string& s, float px, bool bold, float maxW) -> CcTex& {
        CcTex& t = ccTexts_[s + "|" + std::to_string(int(px * 2)) + (bold ? "|b" : "") + "|" +
                             std::to_string(int(maxW))];
        if (t.tex || t.w == -1)
            return t;
        TextImage ink = RenderText(s, px, bold ? "Sans:weight=demibold" : "Sans", maxW);
        if (ink.width <= 0)
        {
            t.w = -1;
            return t;
        }
        upload(t, ink);
        return t;
    };

    for (const SettingsModel::Draw& d : sm.frame())
    {
        switch (d.kind)
        {
        case SettingsModel::Draw::Kind::Glass:
        {
            glUseProgram(glassProg_);
            glBindVertexArray(quadVao_);
            const float tail[4] = {0.f, 0.f, 0.f, 0.f};
            ApplyGlass(m, d.rect.x, d.rect.y, d.rect.x + d.rect.w, d.rect.y + d.rect.h, d.radius,
                       tail, 1.f - a);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(0);
            break;
        }
        case SettingsModel::Draw::Kind::Plate:
            plateC(d.rgba, d.rect.x, d.rect.y, d.rect.w, d.rect.h, d.radius, d.alpha);
            break;
        case SettingsModel::Draw::Kind::Icon:
        {
            const CcTex& t = iconTex(d.icon, d.rgba);
            if (t.tex)
                image(t.tex, d.rect.x, d.rect.y, d.rect.w, d.rect.h, d.alpha, 0.f, 0.f);
            break;
        }
        case SettingsModel::Draw::Kind::AppIcon:
        {
            if (d.appIndex < 0 || size_t(d.appIndex) >= iconTextures_.size())
                break;
            image(iconTextures_[size_t(d.appIndex)], d.rect.x, d.rect.y, d.rect.w, d.rect.h,
                  d.alpha, d.radius, d.radius);
            break;
        }
        case SettingsModel::Draw::Kind::Text:
        {
            const CcTex& t = textTex(d.text, d.textPx, d.bold, std::max(8.f, d.rect.w));
            if (!t.tex)
                break;
            float rx = d.rect.x;
            if (d.align == 1)
                rx += (d.rect.w - float(t.w)) * 0.5f;
            else if (d.align == 2)
                rx += d.rect.w - float(t.w);
            const float ry = d.rect.y + (d.rect.h - float(t.h)) * 0.5f;
            glUseProgram(textProg_);
            glBindVertexArray(quadVao_);
            glUniform2f(tu_.Size, float(winW_), float(winH_));
            glUniform4f(tu_.Rect, rx, ry, float(t.w), float(t.h));
            const float k = a * d.alpha;
            glUniform4f(tu_.Color, (d.rgba & 255) / 255.f * k, ((d.rgba >> 8) & 255) / 255.f * k,
                        ((d.rgba >> 16) & 255) / 255.f * k, ((d.rgba >> 24) & 255) / 255.f * k);
            glUniform4f(tu_.Halo, 0.f, 0.f, 0.f, 0.25f);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, t.tex);
            glUniform1i(tu_.Tex, 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(0);
            break;
        }
        }
    }
}

} // namespace atrium
