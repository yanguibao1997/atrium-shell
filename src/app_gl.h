// GL renderer: the glass shader for the bar plus textured quads for icons.
// One EGL/GL context on the overlay window; the backdrop is uploaded as a
// mipmapped RGBA texture and sampled by the glass shader at its rim.
#pragma once

#include "apps.h"
#include "backdrop.h"
#include "control_center.h"
#include "hover_wave.h"
#include "launchpad.h"
#include "menu.h"
#include "overlay.h"
#include "preview.h"
#include "settings.h"
#include "stage.h"
#include "text.h"
#include "wintex.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace atrium {

// Liquid preset, from atrium-desktop settings (DESIGN.md §5.1).
struct Material {
    float transparency = 0.95f;
    float blur = 0.50f;
    float refraction = 30.f;
    float edge = 24.f;
    float dispersion = 0.30f;
    float highlight = 0.80f;
    float shadow = 0.30f;
    float tintR = 1.f, tintG = 1.f, tintB = 1.f;
    float radius = 30.f;
    float height = 60.f;
    float iconSize = 30.f;
    float iconSpacing = 5.f;
    float magnify = 1.7f;
    float margin = 10.f;
};

struct DockLayout {
    float plate = 0, gap = 0, pitch = 0, inset = 0;
    int count = 0;
    float barW = 0;
};

// Where one icon's plate lands in window px, after the magnification wave.
struct IconRect {
    float x = 0, y = 0, size = 0;
    bool Contains(float px, float py) const
    {
        return px >= x && px <= x + size && py >= y && py <= y + size;
    }
};

// The layout DrawIcons uses, exposed so pointer hit testing agrees with what is
// drawn. `winW`/`winH` are the window size in px.
IconRect IconRectAt(const Material& m, const DockLayout& layout, const HoverWave& wave, int index,
                    int winW, int winH);

// The hover label: a small glass callout above the icon under the pointer,
// with the app's name. Atrium shows it after a short delay (Bar::kTooltipDelayMs)
// and draws it with its tail pointing at the icon (Bar::ShowTooltip).
//
// The label's ink flips with what the glass shows (Atrium's Theme::For): dark
// text over bright glass, light text over dark glass.
namespace label {
constexpr float kFont = 12.5f;      // Atrium kTooltipFont
constexpr float kPadX = 12.f;       // kTooltipPadX
constexpr float kPadY = 6.f;        // kTooltipPadY
constexpr float kMinH = 28.f;       // kTooltipMinH
constexpr float kTailH = 5.f;       // kTooltipTailH
constexpr float kTailHalfW = 12.f;  // kTooltipTailHalfW
constexpr float kTailInset = 8.f;   // kTooltipTailInset
constexpr float kGap = 8.f;         // margin between the icon and the tail tip
constexpr float kDelayMs = 450.f;   // kTooltipDelayMs
constexpr float kMaxW = 320.f;      // Atrium's maxTextW
} // namespace label

struct LabelState {
    bool visible = false;
    int appIndex = -1;
    std::string text;
    TextImage ink;          // rasterised text, cropped
    uint32_t inkGen = 0;    // bumped whenever `ink` changes
    float x = 0, y = 0;     // label body rect in window px
    float w = 0, h = 0;
    float tipX = 0;         // where the pointer meets the icon, window px
    bool darkInk = false;   // ink tone, decided from what the glass shows
};

// Places the label body above icon `index` with its tail tip `label::kGap`
// above the magnified icon, clamped inside the window.
LabelState PlaceLabel(const Material& m, const DockLayout& layout, const HoverWave& wave,
                      int index, int winW, int winH, float labelW, float labelH);

// Decides the label ink from the backdrop behind it, Atrium's hysteresis rule
// (panel_glass_host.cpp kDarkInkAbove/kLightInkBelow, GlassLuma): dark ink on
// bright glass. `wasDark` is the current state; the threshold to flip back is
// lower so the ink does not flicker at the boundary.
bool LabelInkIsDark(const std::vector<uint8_t>& rgba, int imgW, int imgH, float roiX, float roiY,
                    const LabelState& label, const Material& m, bool wasDark, float scale = 1.f);

class GlRenderer {
public:
    GlRenderer() = default;
    ~GlRenderer();
    GlRenderer(const GlRenderer&) = delete;
    GlRenderer& operator=(const GlRenderer&) = delete;

    bool Init(OverlayWindow& win, int winW, int winH);
    // The Launchpad's sheet window: its own context, its own backdrop helper.
    bool Init(SheetWindow& sheet, int winW, int winH);
    const std::string& error() const { return error_; }

    // Which helper's segment the backdrop attaches to: the dock's, or the
    // Launchpad window's own (one helper per window).
    void SetBackdropName(const char* name) { backdropName_ = name; }

    // The sheet panels (Launchpad / control centre / settings) glass a
    // different rect each time one opens: the renderer samples the panel's
    // rect plus the pad, like the old sheet helper captured. The Render*
    // entry points set this before their UpdateBackdrop.
    void SetRegionHint(float x, float y, float w, float h)
    {
        hintX_ = x;
        hintY_ = y;
        hintW_ = w;
        hintH_ = h;
    }
    // True when the backdrop is the zero-copy window-texture path (the caller
    // then skips spawning the shared-memory capture helper). Only meaningful
    // after ModeDecided().
    bool UsingTextures() const { return useTextures_; }
    bool ModeDecided() const { return backdropModeDecided_; }

    void UploadIcons(const std::vector<AppIcon>& apps);

    void RenderFrame(const Material& m, const DockLayout& layout, const std::vector<AppIcon>& apps,
                     const HoverWave& wave, float pointerX, float timeMs, LabelState& label,
                     PreviewModel& preview, MenuModel& menu);

    // The Launchpad's sheet alone: this renderer belongs to the sheet window,
    // whose whole frame is the sheet on the glass.
    void RenderSheet(const Material& m, LaunchpadModel& lp);

    // The control centre, on the same sheet window: the model's draw list is
    // executed against the live backdrop (RenderCC/DrawControlCenter).
    void RenderCC(const Material& m, ControlCenterModel& cc);

    // The stage strip, on its own narrow sheet window: the waiting windows'
    // live pictures with their app badges. No backdrop helper serves it —
    // the cards are pictures, not glass.
    void RenderStage(const Material& m, StageModel& st);
    // The settings panel, on the sheet window next to the Launchpad/CC.
    void RenderSettings(const Material& m, SettingsModel& sm);

    // A monitor change moved/resized the window this renderer draws into:
    // the shaders size their coordinates by these.
    void SetSize(int w, int h) { winW_ = w; winH_ = h; }

    // Whether the helper published a completed frame this renderer has not
    // drawn yet. This is the render-on-demand gate in main(): redrawing an
    // unchanged window makes the compositor re-composite it again for the
    // same picture, and that constant background load (a full-monitor sheet,
    // every frame) is what turned every backdrop readback into a GPU
    // pipeline stall and dropped frames system-wide. A cheap header peek
    // into the shared segment — no GL calls, no round trips.
    bool BackdropFresh() const
    {
        // Texture path: any damage/stack event since the last composite.
        if (useTextures_)
            return wintex_.DamageGen() != renderedGen_;
        if (!backdropAttached_ || frame_.liveSeq == nullptr)
            return false;
        // Odd seq is a frame mid-write: not fresh. Reporting it would render
        // a frame whose upload UpdateBackdrop then refuses (it only accepts
        // even seqs), and the next frame would look fresh again — two draws
        // per publish instead of one.
        const int s = *frame_.liveSeq;
        return s != renderedSeq_ && (s & 1) == 0;
    }

    // Whether the ink over this renderer's sheet glass should be dark (the
    // glass shows something bright behind the panel's middle — Atrium's
    // render thread decides the same thing per surface, WM_GLASS_INK). The
    // panel models bake it into their draw lists via SetInk.
    bool SheetInkDark(const Material& m);
    // The same rule for one rect of this renderer's own glass, with the
    // hysteresis kept in `state`.
    bool InkDarkFor(const Material& m, float x, float y, float w, float h, bool& state);

private:
    bool InitGl(int winW, int winH);
    bool LoadShaders();
    bool CreateBackdrop();
    void UpdateBackdrop();
    // The C-tier fallback switch (see blurApplied_): `healthy` is true when a
    // helper frame just arrived and the property must come off; false when
    // the helper is still down, where it applies the property after a 3 s
    // grace (a normal start never sees it — the helper spawns well within).
    void BlurBehindFallback(bool healthy);
    // The zero-copy path: pick the mode once, then refresh the window
    // textures and composite them into the backdrop target.
    void DecideBackdropMode();
    void TextureBackdrop();
    void EnsureBackdropFbo(int w, int h);
    void CompositeBackdrop();
    // Mean sRGB luma of a rect (surface px) of the composited backdrop, read
    // back from the target (a few KB — no pipeline stall). -1 when unavailable.
    float FboRegionLuma(float x, float y, float w, float h);
    void DrawGlass(const Material& m, const DockLayout& layout, const HoverWave& wave,
                   float timeMs);
    // Uploads the bar's glass parameters for one shape, as Atrium does per
    // piece of glass (panel_glass_host.cpp PanelParams). `tail` is the Dock
    // label pointer (Tail uniform): tip x, half width, height, overlap.
    void ApplyGlass(const Material& m, float shapeL, float shapeT, float shapeR, float shapeB,
                    float radius, const float tail[4], float fade = 0.f);
    void DrawIcons(const Material& m, const DockLayout& layout, const std::vector<AppIcon>& apps,
                   const HoverWave& wave, float pointerX);
    void DrawLabel(const Material& m, const LabelState& label);
    // The window preview panel and its cards, in the dock's own window.
    void DrawPreview(const Material& m, PreviewModel& preview);
    void DrawMenu(const Material& m, MenuModel& menu);
    // The Launchpad's glass sheet, its tiles, search field and page dots.
    void DrawLaunchpad(const Material& m, LaunchpadModel& lp);
    // The control centre's draw list: glass pieces, plates, text and icons.
    void DrawControlCenter(const Material& m, ControlCenterModel& cc);
    // The stage strip's cards: shadow, picture, app badge.
    void DrawStage(const Material& m, StageModel& st);
    void DrawSettings(const Material& m, SettingsModel& sm);

    // One uploaded RGBA texture.
    struct CcTex
    {
        unsigned tex = 0;
        int w = 0, h = 0;
    };
    // Tinted CcIcon rasters, keyed "<glyph>@<rgba>"; text rasters keyed
    // "<string>|<px>|<bold>". Both live for the renderer's lifetime.
    std::unordered_map<std::string, CcTex> ccIcons_, ccTexts_;

    std::string error_;
    OverlayWindow* win_ = nullptr;
    SheetWindow* sheet_ = nullptr; // set when this renderer is the sheet's
    int winW_ = 0, winH_ = 0;
    int barW_ = 0, barH_ = 0, headroom_ = 0;
    int barHeightPx_ = 60;

    unsigned glassProg_ = 0;
    unsigned iconProg_ = 0;
    unsigned textProg_ = 0;
    unsigned compProg_ = 0;
    unsigned quadVao_ = 0;
    unsigned backdropTex_ = 0;
    unsigned backdropFbo_ = 0;
    unsigned iconVao_ = 0;
    unsigned labelTex_ = 0;      // the hover label's ink, one per shown text
    uint32_t labelTexGen_ = 0;   // inkGen the texture holds
    unsigned closeGlyphTex_ = 0; // the preview close button's x glyph
    int closeGlyphW_ = 0, closeGlyphH_ = 0;
    std::vector<unsigned> menuTexs_;   // the open menu's row rasters
    uint32_t menuTexGen_ = 0;          // menu gen the textures hold
    const char* backdropName_ = "/atrium-shell-backdrop";
    // The Launchpad's tile labels and search text (its renderer's window).
    std::vector<unsigned> lpLabelTexs_;
    std::vector<int> lpLabelW_, lpLabelH_;
    unsigned lpQueryTex_ = 0;       // the search field's current text
    std::string lpQueryShown_;
    int lpQueryW_ = 0, lpQueryH_ = 0;
    unsigned lpNoMatchTex_ = 0;     // "没有匹配的应用", rasterised once
    int lpNoMatchW_ = 0, lpNoMatchH_ = 0;
    unsigned lpPlaceholderTex_ = 0; // the search field's "搜索"
    int lpPlaceholderW_ = 0, lpPlaceholderH_ = 0;
    unsigned lpSearchTex_ = 0;      // the search field's magnifier glyph
    int lpSearchW_ = 0, lpSearchH_ = 0;
    std::vector<unsigned> iconTextures_;
    unsigned long rootPixmap_ = 0;
    bool haveBackdrop_ = false;
    bool backdropAttached_ = false;
    // The C-tier fallback: when no capture helper publishes (failed to spawn,
    // died, or its segment went stale), _KDE_NET_WM_BLUR_BEHIND goes on this
    // surface's window so kwin blurs the real desktop behind the glass. It is
    // removed again the moment a helper frame arrives.
    unsigned long blurAtom_ = 0;
    bool blurApplied_ = false;
    std::chrono::steady_clock::time_point helperDownAt_ =
        std::chrono::steady_clock::time_point::max();
    // When the sequence last advanced: a mapping that stops advancing is the
    // old inode of a restarted helper (backdrop.cpp Detach).
    std::chrono::steady_clock::time_point backdropSeqAt_ = std::chrono::steady_clock::now();
    // (The Launchpad veil members lived here; the fullscreen sheet glasses
    // with the bar material alone, as the reference does when its glass is
    // up — no veil, no smoothed backdrop sample.)
    // Ink state per surface, with hysteresis (LabelInkIsDark's rule).
    bool sheetInkDark_ = false, menuInkDark_ = false, previewInkDark_ = false;
    int lastSeq_ = 0;
    // The sequence whose pixels BackdropFresh() considers drawn: bumped when
    // UpdateBackdrop uploads a frame (and at attach), read by the gate.
    int renderedSeq_ = 0;
    // The zero-copy window-texture path (wintex.h) and its render gate: the
    // damage generation last composited.
    WindowTextureSet wintex_;
    bool useTextures_ = false;
    bool backdropModeDecided_ = false;
    unsigned long renderedGen_ = 0;
    // The sheet panel rect the current render is glassing (SetRegionHint).
    float hintX_ = -1, hintY_ = -1, hintW_ = -1, hintH_ = -1;
    std::vector<uint8_t> readback_; // FboRegionLuma's scratch
    BackdropFrame frame_;
    std::vector<uint8_t> pixels_;
    int backdropW_ = 0, backdropH_ = 0;
    // The live frame's helper scale (root px per backdrop px): converts the
    // surface-px rects of ink sampling into backdrop px, and the shader's
    // RoiOrigin/RoiSize up into root px (see ApplyGlass).
    float roiScale_ = 1.f;
    // Where the dock window sits inside the captured backdrop: the helper
    // clamps its region to the virtual screen, so the offset is not always
    // kBackdropPad (it is, until the first real frame lands).
    float roiX_ = float(kBackdropPad), roiY_ = float(kBackdropPad);
    // The backdrop region's top-left in root coordinates (texture path).
    int regionX_ = 0, regionY_ = 0;

    struct GlassUniforms
    {
        int Size = -1, RoiOrigin = -1, RoiSize = -1, Radius = -1, Edge = -1, Refract = -1,
            Dispersion = -1, BlurLod = -1, TintMix = -1, Tint = -1, Highlight = -1, Shadow = -1,
            LightDir = -1, Inset = -1, BlurMix = -1, Fade = -1, Shape = -1, Ripple = -1, Tail = -1,
            Bg = -1;
    } gu_;
    struct IconUniforms
    {
        int Rect = -1, Size = -1, Tex = -1, Alpha = -1, Plate = -1, PlateColor = -1, Radius = -1,
            Lift = -1, ClipRadius = -1;
    } iu_;
    struct CompUniforms
    {
        int Tex = -1, Win = -1, Region = -1;
    } cu_;
    struct TextUniforms
    {
        int Rect = -1, Size = -1, Tex = -1, Color = -1, Halo = -1;
    } tu_;
};

} // namespace atrium
