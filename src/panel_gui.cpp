#include "panel_gui.h"
#include "imgui.h"
#include "imgui_internal.h"
#include <SDL3/SDL_dialog.h>
#include <fstream>
#include <sstream>
#include <chrono>
#include <random>
#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <regex>
#include <unordered_set>
#include <kemena/kscriptgraph.h>

namespace fs = std::filesystem;
using json = nlohmann::json;

// ===========================================================================
// Small helpers
// ===========================================================================

static ImU32 colorU32(const float c[4])
{
    return IM_COL32((int)(ImClamp(c[0], 0.0f, 1.0f) * 255.0f),
                    (int)(ImClamp(c[1], 0.0f, 1.0f) * 255.0f),
                    (int)(ImClamp(c[2], 0.0f, 1.0f) * 255.0f),
                    (int)(ImClamp(c[3], 0.0f, 1.0f) * 255.0f));
}

static void copyToBuf(char* dst, size_t n, const std::string& src)
{
    if (n == 0) return;
    size_t len = src.size() < (n - 1) ? src.size() : (n - 1);
    if (len > 0) memcpy(dst, src.data(), len);
    dst[len] = '\0';
}

static char asciiLower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static std::string toLower(std::string s)
{
    for (char& c : s)
        c = asciiLower(c);
    return s;
}

static bool containsCI(const std::string& haystack, const std::string& needle)
{
    if (needle.empty()) return true;
    return toLower(haystack).find(toLower(needle)) != std::string::npos;
}

/**
 * @brief True when a project image asset was imported with the "GUI" image type.
 *
 * Mirrors the Image Type combo in the Inspector
 * (0 = Texture, 1 = GUI, 2 = Sprite, 3 = Normal Map) and reads the value from
 * Library/Metadata/<uuid>.json. Used to filter the .ui texture picker so only
 * UI-configured images are offered.
 */
static bool isGuiImageAsset(const fs::path& projectPath, const kString& assetUuid)
{
    if (assetUuid.empty())
        return false;
    std::ifstream f(projectPath / "Library" / "Metadata" / (assetUuid + ".json"));
    if (!f.is_open())
        return false;
    try
    {
        json j;
        f >> j;
        return j.value("imageType", 0) == 1; // 1 = "GUI"
    }
    catch (...)
    {
        return false;
    }
}

// ===========================================================================
// Widget type metadata
// ===========================================================================

const char* guiWidgetTypeName(GuiWidgetType t)
{
    switch (t)
    {
        case GuiWidgetType::Text:        return "Text";
        case GuiWidgetType::Button:      return "Button";
        case GuiWidgetType::Panel:       return "Panel";
        case GuiWidgetType::Image:       return "Image";
        case GuiWidgetType::Spacer:      return "Spacer";
        case GuiWidgetType::Line:        return "Line";
        case GuiWidgetType::ScrollView:  return "Scroll View";
        case GuiWidgetType::ProgressBar: return "Progress Bar";
        case GuiWidgetType::Toggle:      return "Toggle";
        case GuiWidgetType::Slider:      return "Slider";
        case GuiWidgetType::InputField:  return "Input Field";
        case GuiWidgetType::Particle:    return "Particle";
    }
    return "Widget";
}

bool guiWidgetTypeIsContainer(GuiWidgetType t)
{
    return t == GuiWidgetType::Panel || t == GuiWidgetType::ScrollView;
}

const std::vector<GuiWidgetType>& guiWidgetTypes()
{
    static const std::vector<GuiWidgetType> types = {
        GuiWidgetType::Text,
        GuiWidgetType::Button,
        GuiWidgetType::Panel,
        GuiWidgetType::Image,
        GuiWidgetType::Spacer,
        GuiWidgetType::Line,
        GuiWidgetType::ScrollView,
        GuiWidgetType::ProgressBar,
        GuiWidgetType::Toggle,
        GuiWidgetType::Slider,
        GuiWidgetType::InputField,
        GuiWidgetType::Particle
    };
    return types;
}

// Stable identifiers written to .ui files (independent of display names).
static const char* widgetTypeKey(GuiWidgetType t)
{
    switch (t)
    {
        case GuiWidgetType::Text:        return "Text";
        case GuiWidgetType::Button:      return "Button";
        case GuiWidgetType::Panel:       return "Panel";
        case GuiWidgetType::Image:       return "Image";
        case GuiWidgetType::Spacer:      return "Spacer";
        case GuiWidgetType::Line:        return "Line";
        case GuiWidgetType::ScrollView:  return "ScrollView";
        case GuiWidgetType::ProgressBar: return "ProgressBar";
        case GuiWidgetType::Toggle:      return "Toggle";
        case GuiWidgetType::Slider:      return "Slider";
        case GuiWidgetType::InputField:  return "InputField";
        case GuiWidgetType::Particle:    return "Particle";
    }
    return "Panel";
}

static GuiWidgetType widgetTypeFromKey(const std::string& key)
{
    for (GuiWidgetType t : guiWidgetTypes())
        if (key == widgetTypeKey(t)) return t;
    return GuiWidgetType::Panel;
}

static const char* kAnchorNames[] = {
    "Top Left", "Top", "Top Right",
    "Middle Left", "Center", "Middle Right",
    "Bottom Left", "Bottom", "Bottom Right",
    "Stretch Horizontal", "Stretch Vertical", "Stretch All"
};
static const char* kTextAlignNames[] = { "Left", "Center", "Right" };
static const char* kImageModeNames[] = { "Simple", "Sliced", "Tiled", "Filled" };
static const char* kImageFitNames[]  = { "Cover", "Contain", "Fill", "Scale Down", "None" };
static const char* kScrollDirNames[]  = { "Vertical", "Horizontal", "Both" };

const char* guiImageFitName(GuiImageFit f)
{
    const int i = (int)f;
    if (i < 0 || i >= (int)(sizeof(kImageFitNames) / sizeof(kImageFitNames[0])))
        return "Fill";
    return kImageFitNames[i];
}

/**
 * @brief Destination rect for a texture inside a widget rect, per fit mode.
 *
 * Sizes are in the same space as @p rectMin / @p rectMax (screen pixels);
 * @p texSize is the texture's pixel size. Cover and None may return a rect
 * larger than the widget — callers clip to the widget rect in those two modes.
 */
static void computeGuiImageRect(GuiImageFit fit, ImVec2 rectMin, ImVec2 rectMax,
                                ImVec2 texSize, ImVec2& outMin, ImVec2& outMax)
{
    const float rw = rectMax.x - rectMin.x;
    const float rh = rectMax.y - rectMin.y;
    if (rw <= 0.0f || rh <= 0.0f || texSize.x <= 0.0f || texSize.y <= 0.0f)
    {
        outMin = rectMin;
        outMax = rectMax;
        return;
    }

    if (fit == GuiImageFit::Fill)
    {
        outMin = rectMin;
        outMax = rectMax;
        return;
    }

    float s;
    if (fit == GuiImageFit::None)
    {
        s = 1.0f; // native pixel size, centred
    }
    else
    {
        const float sx = rw / texSize.x;
        const float sy = rh / texSize.y;
        s = (fit == GuiImageFit::Cover) ? ImMax(sx, sy) : ImMin(sx, sy);
        if (fit == GuiImageFit::ScaleDown)
            s = ImMin(s, 1.0f);
        }
    
        const float dw = texSize.x * s;
        const float dh = texSize.y * s;
        outMin = ImVec2(rectMin.x + (rw - dw) * 0.5f, rectMin.y + (rh - dh) * 0.5f);
        outMax = ImVec2(outMin.x + dw, outMin.y + dh);
    }

/** @brief Clamp a normalized (u0, v0, u1, v1) crop rect to valid bounds. */
static void normalizeGuiCropRect(float c[4], float minSize = 0.01f)
{
    float x0 = ImClamp(ImMin(c[0], c[2]), 0.0f, 1.0f);
    float y0 = ImClamp(ImMin(c[1], c[3]), 0.0f, 1.0f);
    float x1 = ImClamp(ImMax(c[0], c[2]), 0.0f, 1.0f);
    float y1 = ImClamp(ImMax(c[1], c[3]), 0.0f, 1.0f);
    if (x1 - x0 < minSize) x1 = ImMin(1.0f, x0 + minSize);
    if (y1 - y0 < minSize) y1 = ImMin(1.0f, y0 + minSize);
    if (x1 - x0 < minSize) x0 = ImMax(0.0f, x1 - minSize);
    if (y1 - y0 < minSize) y0 = ImMax(0.0f, y1 - minSize);
    c[0] = x0; c[1] = y0; c[2] = x1; c[3] = y1;
}

/** @brief Resolve the UV rectangle used to sample a texture, honouring crop. */
static void guiImageUv(bool cropEnabled, const float crop[4], ImVec2& uv0, ImVec2& uv1)
{
    uv0 = ImVec2(0.0f, 0.0f);
    uv1 = ImVec2(1.0f, 1.0f);
    if (!cropEnabled) return;
    float c[4] = { crop[0], crop[1], crop[2], crop[3] };
    normalizeGuiCropRect(c);
    uv0 = ImVec2(c[0], c[1]);
    uv1 = ImVec2(c[2], c[3]);
}

/** @brief Draw a (cropped) texture stretched into a destination rect. */
static void drawGuiImageCropped(ImDrawList* dl, uint32_t glId, ImVec2 dstMin, ImVec2 dstMax,
                                bool cropEnabled, const float crop[4], ImU32 tint)
{
    if (glId == 0 || dstMax.x <= dstMin.x || dstMax.y <= dstMin.y) return;
    ImVec2 uv0, uv1;
    guiImageUv(cropEnabled, crop, uv0, uv1);
    dl->AddImage((ImTextureRef)(intptr_t)glId, dstMin, dstMax, uv0, uv1, tint);
}

/**
 * @brief Draw a (cropped) texture fitted inside a rect, returning its dst rect.
 *
 * Fit modes use the cropped source size so a sub-region keeps its own aspect
 * ratio. Cover/None may overflow the destination, so an optional clip rect is
 * pushed for those modes.
 */
static void drawGuiImageFitted(ImDrawList* dl, uint32_t glId, ImVec2 texSize,
                               ImVec2 rectMin, ImVec2 rectMax, GuiImageFit fit,
                               bool cropEnabled, const float crop[4], ImU32 tint,
                               const ImVec2* clipMin, const ImVec2* clipMax)
{
    if (glId == 0) return;
    ImVec2 uv0, uv1;
    guiImageUv(cropEnabled, crop, uv0, uv1);
    const ImVec2 srcSize(ImMax(1.0f, texSize.x * (uv1.x - uv0.x)),
                         ImMax(1.0f, texSize.y * (uv1.y - uv0.y)));
    ImVec2 dmin, dmax;
    computeGuiImageRect(fit, rectMin, rectMax, srcSize, dmin, dmax);
    const bool clip = (fit == GuiImageFit::Cover || fit == GuiImageFit::None) &&
                      clipMin && clipMax;
    if (clip) dl->PushClipRect(*clipMin, *clipMax, true);
    dl->AddImage((ImTextureRef)(intptr_t)glId, dmin, dmax, uv0, uv1, tint);
    if (clip) dl->PopClipRect();
}

/**
 * @brief Draw a Panel's border and corner skin images.
 *
 * The existing slice values define the edge thickness and corner size, while
 * each slot draws its (optionally cropped) texture stretched into that region.
 */
template <typename ResolveFn>
static void drawGuiPanelBorderImages(ImDrawList* dl, const GuiWidget& w, ImVec2 p0, ImVec2 p1,
                                     float scale, ImU32 tint, ResolveFn&& resolve)
{
    float sl = ImMax(0.0f, w.sliceLeft * scale);
    float sr = ImMax(0.0f, w.sliceRight * scale);
    float st = ImMax(0.0f, w.sliceTop * scale);
    float sb = ImMax(0.0f, w.sliceBottom * scale);
    const float rw = p1.x - p0.x;
    const float rh = p1.y - p0.y;
    if (rw > 0.0f && sl + sr > rw) { const float k = rw / (sl + sr); sl *= k; sr *= k; }
    if (rh > 0.0f && st + sb > rh) { const float k = rh / (st + sb); st *= k; sb *= k; }

    auto drawSlot = [&](const GuiImageRef& ref, ImVec2 a, ImVec2 b)
    {
        if (ref.uuid.empty() || b.x <= a.x || b.y <= a.y) return;
        GuiTextureInfo tex = resolve(ref.uuid);
        if (tex.glId == 0) return;
        drawGuiImageCropped(dl, tex.glId, a, b, ref.cropEnabled, ref.cropRect, tint);
    };

    // Borders: Top, Bottom, Left, Right.
    drawSlot(w.panelBorder[0], ImVec2(p0.x + sl, p0.y),      ImVec2(p1.x - sr, p0.y + st));
    drawSlot(w.panelBorder[1], ImVec2(p0.x + sl, p1.y - sb), ImVec2(p1.x - sr, p1.y));
    drawSlot(w.panelBorder[2], ImVec2(p0.x, p0.y + st),      ImVec2(p0.x + sl, p1.y - sb));
    drawSlot(w.panelBorder[3], ImVec2(p1.x - sr, p0.y + st), ImVec2(p1.x, p1.y - sb));
    // Corners: TopLeft, TopRight, BottomLeft, BottomRight.
    drawSlot(w.panelCorner[0], ImVec2(p0.x, p0.y),           ImVec2(p0.x + sl, p0.y + st));
    drawSlot(w.panelCorner[1], ImVec2(p1.x - sr, p0.y),      ImVec2(p1.x, p0.y + st));
    drawSlot(w.panelCorner[2], ImVec2(p0.x, p1.y - sb),      ImVec2(p0.x + sl, p1.y));
    drawSlot(w.panelCorner[3], ImVec2(p1.x - sr, p1.y - sb), ImVec2(p1.x, p1.y));
}

// ===========================================================================
// Text rendering helpers
// ===========================================================================

/**
 * @brief Resolve (and lazily load into the ImGui atlas) a font file path.
 * @return The loaded font, or nullptr to use the default ImGui font.
 */
static ImFont* resolveGuiFont(const std::string& fontPath)
{
    if (fontPath.empty()) return nullptr;

    static std::unordered_map<std::string, ImFont*> cache;
    auto it = cache.find(fontPath);
    if (it != cache.end()) return it->second;

    ImFont* font = nullptr;
    std::error_code ec;
    fs::path p(fontPath);
    if (!fs::exists(p, ec))
    {
        // Allow plain names to resolve from the bundled res/fonts folder.
        fs::path alt = fs::path("res") / "fonts" / p;
        if (fs::exists(alt, ec)) p = alt;
    }
    if (fs::exists(p, ec))
    {
        ImGuiIO& io = ImGui::GetIO();
        if (io.Fonts)
            font = io.Fonts->AddFontFromFileTTF(p.string().c_str(), 16.0f);
    }
    cache[fontPath] = font;
    return font;
}

/** @brief Measure a string in pixels using @p font (or the default font). */
static ImVec2 guiMeasureText(ImFont* font, float fontPx, const std::string& s)
{
    if (s.empty()) return ImVec2(0.0f, 0.0f);
    if (font)
        return font->CalcTextSizeA(fontPx, FLT_MAX, 0.0f, s.c_str());
    ImVec2 ts = ImGui::CalcTextSize(s.c_str());
    const float ref = ImMax(1.0f, ImGui::GetFontSize());
    const float scale = fontPx / ref;
    return ImVec2(ts.x * scale, ts.y * scale);
}

static void guiDrawTextRun(ImDrawList* dl, ImFont* font, float fontPx, ImVec2 pos,
                           ImU32 col, const char* s)
{
    if (font)
        dl->AddText(font, fontPx, pos, col, s);
    else
        dl->AddText(NULL, fontPx, pos, col, s);
}

/** @brief Resolved per-widget text style used by the styled-text helpers. */
struct GuiTextRenderStyle
{
    ImFont* font = nullptr;
    ImU32   color = IM_COL32_WHITE;
    ImU32   borderColor = IM_COL32_BLACK;
    float   borderSize = 0.0f;
    ImVec2  offset = ImVec2(0.0f, 0.0f);
    bool    bold = false;
    bool    italic = false;
    bool    underline = false;
    bool    strikethrough = false;
    bool    glow = false;
    ImU32   glowColor = IM_COL32(255, 255, 255, 160);
    float   glowSize = 0.0f;
    bool    dropShadow = false;
    ImU32   shadowColor = IM_COL32(0, 0, 0, 190);
    ImVec2  shadowOffset = ImVec2(2.0f, 2.0f);
    int     emboss = 0; ///< 0 = none, 1 = raised, 2 = sunken.
};

/**
 * @brief Draw a single text run with outline, glow, drop shadow, emboss,
 *        bold, italic, underline and strikethrough styling.
 *
 * Bold is simulated by drawing the glyphs twice with a tiny offset; italic is
 * a horizontal shear of the vertices emitted for this text run.
 */
static void guiDrawStyledText(ImDrawList* dl, float fontPx, ImVec2 pos,
                              const char* s, const GuiTextRenderStyle& st)
{
    if (!s || !*s) return;

    const int vtxBegin = dl->VtxBuffer.Size;
    const float boldOff = st.bold ? ImMax(0.6f, fontPx * 0.035f) : 0.0f;

    auto drawCopy = [&](ImVec2 p, ImU32 col)
    {
        guiDrawTextRun(dl, st.font, fontPx, p, col, s);
        if (boldOff > 0.0f)
            guiDrawTextRun(dl, st.font, fontPx, ImVec2(p.x + boldOff, p.y), col, s);
    };

    static const ImVec2 dirs[8] = {
        ImVec2(-1, 0), ImVec2(1, 0), ImVec2(0, -1), ImVec2(0, 1),
        ImVec2(-1, -1), ImVec2(1, -1), ImVec2(-1, 1), ImVec2(1, 1)
    };

    // Drop shadow: offset copy drawn behind everything else.
    if (st.dropShadow)
        drawCopy(ImVec2(pos.x + st.shadowOffset.x, pos.y + st.shadowOffset.y), st.shadowColor);

    // Glow: soft halo made from two rings of 8 offset copies.
    if (st.glow && st.glowSize > 0.0f)
    {
        const float rings[2] = { st.glowSize * 0.5f, st.glowSize };
        for (float rad : rings)
            for (const ImVec2& d : dirs)
                drawCopy(ImVec2(pos.x + d.x * rad, pos.y + d.y * rad), st.glowColor);
    }

    // Raised / sunken emboss: light and dark offset copies behind the glyphs.
    if (st.emboss != 0)
    {
        const float e = ImMax(1.0f, fontPx * 0.045f);
        const ImU32 hi = IM_COL32(255, 255, 255, 190);
        const ImU32 lo = IM_COL32(0, 0, 0, 190);
        const bool raised = (st.emboss == 1);
        drawCopy(ImVec2(pos.x + (raised ? -e : e), pos.y + (raised ? -e : e)), hi);
        drawCopy(ImVec2(pos.x + (raised ? e : -e), pos.y + (raised ? e : -e)), lo);
    }

    // Outline so the filled glyphs sit on top.
    if (st.borderSize > 0.0f)
    {
        for (const ImVec2& d : dirs)
            drawCopy(ImVec2(pos.x + d.x * st.borderSize, pos.y + d.y * st.borderSize),
                     st.borderColor);
    }

    drawCopy(pos, st.color);

    const ImVec2 ts = guiMeasureText(st.font, fontPx, s);
    const float lineTh = ImMax(1.0f, fontPx * 0.07f);
    if (st.underline)
        dl->AddLine(ImVec2(pos.x, pos.y + ts.y - lineTh),
                    ImVec2(pos.x + ts.x, pos.y + ts.y - lineTh), st.color, lineTh);
    if (st.strikethrough)
        dl->AddLine(ImVec2(pos.x, pos.y + ts.y * 0.55f),
                    ImVec2(pos.x + ts.x, pos.y + ts.y * 0.55f), st.color, lineTh);

    if (st.italic)
    {
        const float pivotY = pos.y + ts.y;
        for (int i = vtxBegin; i < dl->VtxBuffer.Size; ++i)
            dl->VtxBuffer[i].pos.x += (pivotY - dl->VtxBuffer[i].pos.y) * 0.22f;
    }
}

/** @brief Draw text aligned inside p0..p1 with offset/border/font/style applied.
 *
 * @p alignS, when non-null, is the full text used only to compute the
 * horizontal alignment. This keeps a typewriter prefix pinned to the position
 * of the completed line instead of shifting every time a character is added.
 */
static void guiDrawAlignedText(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float pad,
                               GuiTextAlign align, const std::string& s, float fontPx,
                               const GuiTextRenderStyle& st,
                               const std::string* alignS = nullptr)
{
    if (s.empty()) return;
    const ImVec2 ts = guiMeasureText(st.font, fontPx, alignS ? *alignS : s);
    float tx = p0.x + pad;
    if (align == GuiTextAlign::Center) tx = p0.x + ((p1.x - p0.x) - ts.x) * 0.5f;
    else if (align == GuiTextAlign::Right) tx = p1.x - pad - ts.x;
    float ty = p0.y + ((p1.y - p0.y) - ts.y) * 0.5f;
    tx += st.offset.x;
    ty += st.offset.y;
    guiDrawStyledText(dl, fontPx, ImVec2(tx, ty), s.c_str(), st);
}

/**
 * @brief Return widget ids ordered for drawing (ascending order value).
 *
 * Stable sort keeps the hierarchy order for equal values, so higher @ref
 * GuiWidget::order values are drawn later (in front of lower ones) while
 * same-order widgets keep their relative hierarchy position.
 */
static std::vector<int> sortedByDrawOrder(const GuiLayout& layout, const std::vector<int>& ids)
{
    std::vector<int> out = ids;
    std::stable_sort(out.begin(), out.end(), [&](int a, int b)
    {
        const GuiWidget* wa = layout.findWidget(a);
        const GuiWidget* wb = layout.findWidget(b);
        return (wa ? wa->order : 0) < (wb ? wb->order : 0);
    });
    return out;
}

// ===========================================================================
// Rotation / scale / shear / opacity helpers
//
// ImDrawList has no transform stack, so a widget's subtree is drawn normally and
// the vertices it emitted are transformed afterwards. An ancestor's transform is
// applied by its own (outer) call once the subtree returns, which composes into
// the expected parent -> child hierarchy.
// ===========================================================================

/** @brief Virtual camera distance (screen pixels) behind the tilt perspective divide. */
static constexpr float kGuiTiltCameraDistance = 1000.0f;

GuiAffine GuiAffine::fromTransform(ImVec2 pivot, float scale, float rotationDeg,
                                   float shearXDeg, float shearYDeg,
                                   float tiltXDeg, float tiltYDeg, float tiltZDeg)
{
    const float rad = rotationDeg * (IM_PI / 180.0f);
    const float c = cosf(rad);
    const float s = sinf(rad);

    // Shear/skew angles are clamped just short of ±90° so tan() stays finite.
    auto shearTan = [](float deg) -> float
    {
        const float clamped = ImClamp(deg, -89.0f, 89.0f);
        return tanf(clamped * (IM_PI / 180.0f));
    };
    const float kx = shearTan(shearXDeg);
    const float ky = shearTan(shearYDeg);

    // Linear part: rotate * scale * shear, where the shear matrix is
    // [[1, kx], [ky, 1]]. A positive X shear leans the widget's vertical edges
    // right as Y grows; a positive Y shear leans its horizontal edges down as X
    // grows. Children inherit the full composed matrix.
    const float a = c * scale;
    const float b = -s * scale;
    const float d = s * scale;
    const float e = c * scale;

    const float a00 = a + b * ky;
    const float a01 = a * kx + b;
    const float a10 = d + e * ky;
    const float a11 = d * kx + e;

    GuiAffine r;

    // No tilt: plain 2D affine about the pivot (bottom row stays 0, 0, 1).
    if (tiltXDeg == 0.0f && tiltYDeg == 0.0f && tiltZDeg == 0.0f)
    {
        r.m[0] = a00;
        r.m[1] = a01;
        r.m[2] = pivot.x - (a00 * pivot.x + a01 * pivot.y);
        r.m[3] = a10;
        r.m[4] = a11;
        r.m[5] = pivot.y - (a10 * pivot.x + a11 * pivot.y);
        return r;
    }

    const float rx = tiltXDeg * (IM_PI / 180.0f);
    const float ry = tiltYDeg * (IM_PI / 180.0f);
    const float rz = tiltZDeg * (IM_PI / 180.0f);
    const float cx = cosf(rx), sx = sinf(rx);
    const float cy = cosf(ry), sy = sinf(ry);
    const float cz = cosf(rz), sz = sinf(rz);

    // 3D rotation R = Rz * Ry * Rx applied to the widget plane (local z = 0):
    // only the first two columns matter for points in that plane.
    const float r00 = cz * cy;
    const float r01 = cz * sy * sx - sz * cx;
    const float r10 = sz * cy;
    const float r11 = sz * sy * sx + cz * cx;
    const float r20 = -sy;
    const float r21 = cy * sx;

    // In-plane 2D transform first, then the tilt about the same pivot.
    const float m00 = r00 * a00 + r01 * a10;
    const float m01 = r00 * a01 + r01 * a11;
    const float m10 = r10 * a00 + r11 * a10;
    const float m11 = r10 * a01 + r11 * a11;
    const float m20 = r20 * a00 + r21 * a10;
    const float m21 = r20 * a01 + r21 * a11;

    // Perspective divide: the virtual camera sits camDist in front of the
    // widget plane, so w = 1 - z / camDist (points tipped toward the viewer
    // grow, points tipped away shrink).
    const float invD = 1.0f / kGuiTiltCameraDistance;
    const float px = pivot.x;
    const float py = pivot.y;

    r.m[0] = m00 - px * m20 * invD;
    r.m[1] = m01 - px * m21 * invD;
    r.m[2] = px - (r.m[0] * px + r.m[1] * py);
    r.m[3] = m10 - py * m20 * invD;
    r.m[4] = m11 - py * m21 * invD;
    r.m[5] = py - (r.m[3] * px + r.m[4] * py);
    r.m[6] = -m20 * invD;
    r.m[7] = -m21 * invD;
    r.m[8] = 1.0f + (m20 * px + m21 * py) * invD;
    return r;
}

GuiAffine GuiAffine::fromRotScale(ImVec2 pivot, float scale, float rotationDeg)
{
    return fromTransform(pivot, scale, rotationDeg, 0.0f, 0.0f);
}

GuiAffine GuiAffine::compose(const GuiAffine& rhs) const
{
    GuiAffine r;
    for (int row = 0; row < 3; ++row)
    {
        for (int col = 0; col < 3; ++col)
        {
            float sum = 0.0f;
            for (int k = 0; k < 3; ++k)
                sum += m[row * 3 + k] * rhs.m[k * 3 + col];
            r.m[row * 3 + col] = sum;
        }
    }
    return r;
}

ImVec2 GuiAffine::transform(ImVec2 p) const
{
    float w = m[6] * p.x + m[7] * p.y + m[8];
    if (w > -1e-4f && w < 1e-4f)
        w = (w < 0.0f) ? -1e-4f : 1e-4f;
    return ImVec2((m[0] * p.x + m[1] * p.y + m[2]) / w,
                  (m[3] * p.x + m[4] * p.y + m[5]) / w);
}

GuiAffine GuiAffine::inverse() const
{
    const float a = m[0], b = m[1], c = m[2];
    const float d = m[3], e = m[4], f = m[5];
    const float g = m[6], h = m[7], i = m[8];

    const float cof0 = e * i - f * h;
    const float cof1 = -(d * i - f * g);
    const float cof2 = d * h - e * g;
    const float det  = a * cof0 + b * cof1 + c * cof2;
    if (det > -1e-12f && det < 1e-12f)
        return GuiAffine{};

    const float inv = 1.0f / det;
    GuiAffine r;
    r.m[0] =  cof0 * inv;
    r.m[1] = -(b * i - c * h) * inv;
    r.m[2] =  (b * f - c * e) * inv;
    r.m[3] =  cof1 * inv;
    r.m[4] =  (a * i - c * g) * inv;
    r.m[5] = -(a * f - c * d) * inv;
    r.m[6] =  cof2 * inv;
    r.m[7] = -(a * h - b * g) * inv;
    r.m[8] =  (a * e - b * d) * inv;
    return r;
}

/** @brief True when a widget has a non-identity local rotation/scale/shear/tilt. */
static bool hasGuiTransform(const GuiWidget& w)
{
    return w.rotation != 0.0f || w.scale != 1.0f ||
           w.shearX != 0.0f || w.shearY != 0.0f ||
           w.tiltX != 0.0f || w.tiltY != 0.0f || w.tiltZ != 0.0f;
}

/** @brief True when an accumulated transform is not the identity. */
static bool isIdentityXf(const GuiAffine& xf)
{
    return xf.m[0] == 1.0f && xf.m[1] == 0.0f && xf.m[2] == 0.0f &&
           xf.m[3] == 0.0f && xf.m[4] == 1.0f && xf.m[5] == 0.0f &&
           xf.m[6] == 0.0f && xf.m[7] == 0.0f && xf.m[8] == 1.0f;
}

/** @brief Rotate/scale every vertex in [vtxBegin, vtxEnd) about @p pivot. */
static void transformDrawVertices(ImDrawList* dl, int vtxBegin, int vtxEnd,
                                  ImVec2 pivot, float scale, float rotationDeg)
{
    if (!dl || vtxEnd <= vtxBegin)
        return;
    if (rotationDeg == 0.0f && scale == 1.0f)
        return;

    const float rad = rotationDeg * (IM_PI / 180.0f);
    const float c = cosf(rad) * scale;
    const float s = sinf(rad) * scale;

    ImDrawVert* verts = dl->VtxBuffer.Data;
    for (int i = vtxBegin; i < vtxEnd; ++i)
    {
        const float dx = verts[i].pos.x - pivot.x;
        const float dy = verts[i].pos.y - pivot.y;
        verts[i].pos.x = pivot.x + dx * c - dy * s;
        verts[i].pos.y = pivot.y + dx * s + dy * c;
    }
}

/** @brief Apply an accumulated affine transform to vertices in [vtxBegin, vtxEnd). */
static void transformDrawVerticesAffine(ImDrawList* dl, int vtxBegin, int vtxEnd,
                                        const GuiAffine& xf)
{
    if (!dl || vtxEnd <= vtxBegin || isIdentityXf(xf))
        return;
    ImDrawVert* verts = dl->VtxBuffer.Data;
    for (int i = vtxBegin; i < vtxEnd; ++i)
        verts[i].pos = xf.transform(verts[i].pos);
}

/**
 * @brief Multiply the alpha channel of every vertex in [vtxBegin, vtxEnd).
 *
 * ImDrawList stores vertex colour as packed ABGR, so scaling the top byte fades
 * fills, borders, textures and text alike. This is how a widget's opacity
 * override is pushed onto its own visuals; descendants receive the accumulated
 * opacity when they draw, so the whole subtree fades together.
 */
static void applyVertexOpacity(ImDrawList* dl, int vtxBegin, int vtxEnd, float alpha)
{
    if (!dl || vtxEnd <= vtxBegin || alpha >= 0.9999f)
        return;
    alpha = ImClamp(alpha, 0.0f, 1.0f);
    ImDrawVert* verts = dl->VtxBuffer.Data;
    for (int i = vtxBegin; i < vtxEnd; ++i)
    {
        const ImU32 col = verts[i].col;
        const ImU32 a = (col >> IM_COL32_A_SHIFT) & 0xFF;
        const ImU32 faded = (ImU32)(a * alpha + 0.5f);
        verts[i].col = (col & ~IM_COL32_A_MASK) | (faded << IM_COL32_A_SHIFT);
    }
}

/**
 * @brief Clip rect enclosing a widget rect after its transform.
 *
 * Clip rects are stored axis-aligned in the command list and are not affected by
 * the vertex transform, so a rotated/scaled widget uses the bounding box of its
 * transformed corners.
 */
static void guiClipRect(ImVec2 p0, ImVec2 p1, const GuiAffine& xf,
                        bool transformed, ImVec2& outMin, ImVec2& outMax)
{
    outMin = p0;
    outMax = p1;
    if (!transformed)
        return;

    const ImVec2 corners[4] = {
        xf.transform(p0),
        xf.transform(ImVec2(p1.x, p0.y)),
        xf.transform(p1),
        xf.transform(ImVec2(p0.x, p1.y))
    };
    outMin = corners[0];
    outMax = corners[0];
    for (int i = 1; i < 4; ++i)
    {
        outMin.x = ImMin(outMin.x, corners[i].x);
        outMin.y = ImMin(outMin.y, corners[i].y);
        outMax.x = ImMax(outMax.x, corners[i].x);
        outMax.y = ImMax(outMax.y, corners[i].y);
    }
}

static GuiWidgetType widgetTypeFromDisplayName(const char* name)
{
    for (GuiWidgetType t : guiWidgetTypes())
        if (strcmp(name, guiWidgetTypeName(t)) == 0) return t;
    return GuiWidgetType::Panel;
}

// ===========================================================================
// GuiLayout
// ===========================================================================

GuiWidget* GuiLayout::findWidget(int id)
{
    for (auto& w : widgets)
        if (w.id == id) return &w;
    return nullptr;
}

const GuiWidget* GuiLayout::findWidget(int id) const
{
    for (const auto& w : widgets)
        if (w.id == id) return &w;
    return nullptr;
}

std::vector<int> GuiLayout::rootIds() const
{
    std::vector<int> roots;
    for (const auto& w : widgets)
        if (w.parentId < 0) roots.push_back(w.id);
    return roots;
}

int GuiLayout::addWidget(GuiWidgetType type, int parentId)
{
    GuiWidget w;
    w.id       = newId();
    w.type     = type;
    w.parentId = parentId;
    w.name     = guiWidgetTypeName(type);

    const bool child = (parentId >= 0);
    w.x = child ? 8.0f : 24.0f;
    w.y = child ? 8.0f : 24.0f;

    switch (type)
    {
        case GuiWidgetType::Text:
            w.width = 220.0f; w.height = 32.0f;
            w.text = "New Text"; w.fontSize = 20.0f;
            w.textAlign = GuiTextAlign::Left;
            w.fillBackground = false;
            break;
        case GuiWidgetType::Button:
            w.width = 200.0f; w.height = 48.0f;
            w.text = "Button"; w.fontSize = 18.0f;
            w.cornerRadius = 4.0f; w.showBorder = true;
            w.color[0] = 0.22f; w.color[1] = 0.40f; w.color[2] = 0.75f;
            break;
        case GuiWidgetType::Panel:
            w.width = 420.0f; w.height = 260.0f;
            w.cornerRadius = 6.0f; w.showBorder = true;
            w.color[0] = 0.16f; w.color[1] = 0.17f; w.color[2] = 0.20f; w.color[3] = 0.90f;
            break;
        case GuiWidgetType::Image:
            w.width = 200.0f; w.height = 200.0f;
            w.color[0] = 0.30f; w.color[1] = 0.31f; w.color[2] = 0.35f; w.color[3] = 1.00f;
            break;
        case GuiWidgetType::Spacer:
            w.width = 80.0f; w.height = 40.0f;
            w.fillBackground = false;
            break;
        case GuiWidgetType::Line:
            w.width = 220.0f; w.height = 2.0f;
            w.color[0] = 0.55f; w.color[1] = 0.56f; w.color[2] = 0.60f; w.color[3] = 1.00f;
            break;
        case GuiWidgetType::ScrollView:
            w.width = 340.0f; w.height = 240.0f;
            w.cornerRadius = 4.0f; w.showBorder = true;
            w.color[0] = 0.12f; w.color[1] = 0.13f; w.color[2] = 0.15f; w.color[3] = 0.92f;
            break;
        case GuiWidgetType::ProgressBar:
            w.width = 240.0f; w.height = 24.0f;
            w.cornerRadius = 4.0f; w.showBorder = true;
            w.value = 0.65f;
            break;
        case GuiWidgetType::Toggle:
            w.width = 44.0f; w.height = 24.0f;
            w.cornerRadius = 12.0f;
            break;
        case GuiWidgetType::Slider:
            w.width = 240.0f; w.height = 24.0f;
            w.value = 0.50f;
            break;
        case GuiWidgetType::InputField:
            w.width = 240.0f; w.height = 34.0f;
            w.text = "Enter text..."; w.fontSize = 18.0f;
            w.textAlign = GuiTextAlign::Left;
            w.showBorder = true; w.cornerRadius = 4.0f;
            break;
        case GuiWidgetType::Particle:
            w.width = 256.0f; w.height = 256.0f;
            // Particles use the widget colour as a tint/opacity: default to white
            // and no solid background so the effect is not hidden behind a fill.
            w.fillBackground = false;
            w.color[0] = 1.0f; w.color[1] = 1.0f; w.color[2] = 1.0f; w.color[3] = 1.0f;
            break;
    }

    // Link into the parent (or the canvas root list).
    if (parentId >= 0)
    {
        if (GuiWidget* parent = findWidget(parentId))
            parent->children.push_back(w.id);
        else
            w.parentId = -1;
    }

    widgets.push_back(w);
    return w.id;
}

void GuiLayout::removeWidget(int id)
{
    // Collect the subtree (breadth-first) so nested children are removed too.
    std::vector<int> toRemove = { id };
    for (size_t i = 0; i < toRemove.size(); ++i)
    {
        if (const GuiWidget* w = findWidget(toRemove[i]))
            for (int c : w->children)
                toRemove.push_back(c);
    }

    // Detach from the parent's child list.
    if (const GuiWidget* w = findWidget(id))
    {
        if (w->parentId >= 0)
        {
            if (GuiWidget* parent = findWidget(w->parentId))
                parent->children.erase(std::remove(parent->children.begin(),
                                                    parent->children.end(), id),
                                       parent->children.end());
        }
    }

    widgets.erase(std::remove_if(widgets.begin(), widgets.end(),
        [&](const GuiWidget& w)
        {
            return std::find(toRemove.begin(), toRemove.end(), w.id) != toRemove.end();
        }),
        widgets.end());
}

bool GuiLayout::reparentWidget(int id, int newParentId, int insertBeforeId)
{
    if (id == newParentId || id == insertBeforeId) return false;

    GuiWidget* w = findWidget(id);
    if (!w) return false;

    // Refuse to nest a widget inside its own descendant (would orphan a cycle).
    for (int c : w->children)
    {
        if (c == newParentId) return false;
        if (const GuiWidget* cw = findWidget(c))
        {
            // Depth-first check of the child subtree.
            std::vector<int> stack = { c };
            while (!stack.empty())
            {
                int cur = stack.back(); stack.pop_back();
                if (cur == newParentId) return false;
                if (const GuiWidget* n = findWidget(cur))
                    for (int cc : n->children) stack.push_back(cc);
            }
        }
    }

    if (w->parentId >= 0)
    {
        if (GuiWidget* oldParent = findWidget(w->parentId))
            oldParent->children.erase(std::remove(oldParent->children.begin(),
                                                  oldParent->children.end(), id),
                                      oldParent->children.end());
    }

    w->parentId = newParentId;
    if (newParentId >= 0)
    {
        if (GuiWidget* parent = findWidget(newParentId))
        {
            auto& kids = parent->children;
            kids.erase(std::remove(kids.begin(), kids.end(), id), kids.end());
            if (insertBeforeId >= 0)
            {
                auto it = std::find(kids.begin(), kids.end(), insertBeforeId);
                if (it != kids.end())
                {
                    kids.insert(it, id);
                    return true;
                }
            }
            kids.push_back(id);
        }
        return true;
    }

    // Root-level widgets are ordered by their position in the flat widget list.
    if (insertBeforeId >= 0)
    {
        auto itId = std::find_if(widgets.begin(), widgets.end(),
            [&](const GuiWidget& x) { return x.id == id; });
        auto itBefore = std::find_if(widgets.begin(), widgets.end(),
            [&](const GuiWidget& x) { return x.id == insertBeforeId; });
        if (itId != widgets.end() && itBefore != widgets.end() && itId != itBefore)
        {
            GuiWidget moved = std::move(*itId);
            widgets.erase(itId);
            itBefore = std::find_if(widgets.begin(), widgets.end(),
                [&](const GuiWidget& x) { return x.id == insertBeforeId; });
            if (itBefore != widgets.end())
                widgets.insert(itBefore, std::move(moved));
            else
                widgets.push_back(std::move(moved));
        }
    }
    return true;
}

nlohmann::json GuiLayout::toJson() const
{
    json j;
    j["uuid"] = uuid;
    j["name"] = name;
    j["version"] = 1;
    j["canvasWidth"]  = canvasWidth;
    j["canvasHeight"] = canvasHeight;
    j["canvasColor"]  = { canvasColor[0], canvasColor[1], canvasColor[2], canvasColor[3] };
    j["showCanvasGrid"] = showCanvasGrid;
    j["nextId"] = nextId;

    json arr = json::array();
    for (const auto& w : widgets)
    {
        json jw;
        jw["id"]       = w.id;
        jw["parentId"] = w.parentId;
        jw["type"]     = widgetTypeKey(w.type);
        jw["name"]     = w.name;

        jw["x"] = w.x; jw["y"] = w.y;
        jw["width"] = w.width; jw["height"] = w.height;
        jw["anchor"] = (int)w.anchor;
        jw["offsetLeft"]   = w.offsetLeft;
        jw["offsetRight"]  = w.offsetRight;
        jw["offsetTop"]    = w.offsetTop;
        jw["offsetBottom"] = w.offsetBottom;
        jw["rotation"] = w.rotation;
        jw["scale"] = w.scale;
        jw["shearX"] = w.shearX;
        jw["shearY"] = w.shearY;
        jw["tiltX"] = w.tiltX;
        jw["tiltY"] = w.tiltY;
        jw["tiltZ"] = w.tiltZ;
        jw["opacity"] = w.opacity;
        jw["order"] = w.order;
        jw["visible"] = w.visible;
        jw["interactable"] = w.interactable;
        jw["enabled"] = w.enabled;

        jw["color"]       = { w.color[0], w.color[1], w.color[2], w.color[3] };
        jw["textColor"]   = { w.textColor[0], w.textColor[1], w.textColor[2], w.textColor[3] };
        jw["borderColor"] = { w.borderColor[0], w.borderColor[1], w.borderColor[2], w.borderColor[3] };
        jw["borderWidth"]  = w.borderWidth;
        jw["cornerRadius"] = w.cornerRadius;
        jw["fillBackground"] = w.fillBackground;
        jw["showBorder"]     = w.showBorder;

        jw["sliceLeft"]   = w.sliceLeft;
        jw["sliceRight"]  = w.sliceRight;
        jw["sliceTop"]    = w.sliceTop;
        jw["sliceBottom"] = w.sliceBottom;
        jw["showCorners"] = w.showCorners;

        jw["text"]      = w.text;
        jw["fontSize"]  = w.fontSize;
        jw["textAlign"] = (int)w.textAlign;
        jw["wordWrap"]  = w.wordWrap;
        jw["textOffset"] = { w.textOffset[0], w.textOffset[1] };
        jw["textBorderSize"] = w.textBorderSize;
        jw["textBorderColor"] = { w.textBorderColor[0], w.textBorderColor[1],
                                  w.textBorderColor[2], w.textBorderColor[3] };
        jw["textFont"] = w.textFont;
        jw["textBold"] = w.textBold;
        jw["textItalic"] = w.textItalic;
        jw["textUnderline"] = w.textUnderline;
        jw["textStrikethrough"] = w.textStrikethrough;
        jw["textGlow"] = w.textEffects.glow;
        jw["textGlowColor"] = { w.textEffects.glowColor[0], w.textEffects.glowColor[1],
                                w.textEffects.glowColor[2], w.textEffects.glowColor[3] };
        jw["textGlowSize"] = w.textEffects.glowSize;
        jw["textDropShadow"] = w.textEffects.dropShadow;
        jw["textShadowColor"] = { w.textEffects.shadowColor[0], w.textEffects.shadowColor[1],
                                  w.textEffects.shadowColor[2], w.textEffects.shadowColor[3] };
        jw["textShadowOffset"] = { w.textEffects.shadowOffset[0], w.textEffects.shadowOffset[1] };
        jw["textEmboss"] = w.textEffects.emboss;
        jw["typewriterEnabled"] = w.typewriterEnabled;
        jw["typewriterCharsPerSecond"] = w.typewriterCharsPerSecond;
        jw["typewriterStartDelay"] = w.typewriterStartDelay;
        jw["typewriterPunctuationPause"] = w.typewriterPunctuationPause;

        jw["textureUuid"] = w.textureUuid;
        jw["imageMode"]   = (int)w.imageMode;
        jw["imageFit"]    = (int)w.imageFit;
        jw["fillAmount"]  = w.fillAmount;
        jw["imageCropEnabled"] = w.imageCropEnabled;
        jw["imageCropRect"] = { w.imageCropRect[0], w.imageCropRect[1],
                                w.imageCropRect[2], w.imageCropRect[3] };

        jw["flipbookEnabled"]     = w.flipbookEnabled;
        jw["flipbookColumns"]     = w.flipbookColumns;
        jw["flipbookRows"]        = w.flipbookRows;
        jw["flipbookFps"]         = w.flipbookFps;
        jw["flipbookLoop"]        = w.flipbookLoop;
        jw["flipbookRandomStart"] = w.flipbookRandomStart;
        jw["flipbookStartFrame"]  = w.flipbookStartFrame;

        jw["particleAssetUuid"] = w.particleAssetUuid;
        jw["particleSpeed"]     = w.particleSpeed;

        jw["scrollDirection"] = (int)w.scrollDirection;
        jw["showScrollbar"]   = w.showScrollbar;
        jw["scrollPosition"]  = w.scrollPosition;

        jw["minValue"] = w.minValue;
        jw["maxValue"] = w.maxValue;
        jw["value"]    = w.value;
        jw["checked"]  = w.checked;
        jw["vertical"] = w.vertical;

        auto imageRefJson = [](const GuiImageRef& r)
        {
            json jr;
            jr["uuid"]        = r.uuid;
            jr["cropEnabled"] = r.cropEnabled;
            jr["cropRect"]    = { r.cropRect[0], r.cropRect[1], r.cropRect[2], r.cropRect[3] };
            return jr;
        };
        json borders = json::array();
        for (int i = 0; i < 4; ++i) borders.push_back(imageRefJson(w.panelBorder[i]));
        jw["panelBorder"] = borders;
        json corners = json::array();
        for (int i = 0; i < 4; ++i) corners.push_back(imageRefJson(w.panelCorner[i]));
        jw["panelCorner"] = corners;

        auto buttonStateJson = [](const GuiButtonStateStyle& st)
        {
            json js;
            js["enabled"] = st.enabled;
            js["textureUuid"] = st.textureUuid;
            js["imageFit"] = (int)st.imageFit;
            js["imageCropEnabled"] = st.imageCropEnabled;
            js["imageCropRect"] = { st.imageCropRect[0], st.imageCropRect[1],
                                    st.imageCropRect[2], st.imageCropRect[3] };
            js["color"] = { st.color[0], st.color[1], st.color[2], st.color[3] };
            js["borderColor"] = { st.borderColor[0], st.borderColor[1],
                                  st.borderColor[2], st.borderColor[3] };
            js["textColor"] = { st.textColor[0], st.textColor[1],
                                st.textColor[2], st.textColor[3] };
            js["textBorderColor"] = { st.textBorderColor[0], st.textBorderColor[1],
                                      st.textBorderColor[2], st.textBorderColor[3] };
            js["textBorderSize"] = st.textBorderSize;
            js["textOffset"] = { st.textOffset[0], st.textOffset[1] };
            js["textFont"] = st.textFont;
            js["textBold"] = st.textBold;
            js["textItalic"] = st.textItalic;
            js["textUnderline"] = st.textUnderline;
            js["textStrikethrough"] = st.textStrikethrough;
            js["textGlow"] = st.textEffects.glow;
            js["textGlowColor"] = { st.textEffects.glowColor[0], st.textEffects.glowColor[1],
                                    st.textEffects.glowColor[2], st.textEffects.glowColor[3] };
            js["textGlowSize"] = st.textEffects.glowSize;
            js["textDropShadow"] = st.textEffects.dropShadow;
            js["textShadowColor"] = { st.textEffects.shadowColor[0], st.textEffects.shadowColor[1],
                                      st.textEffects.shadowColor[2], st.textEffects.shadowColor[3] };
            js["textShadowOffset"] = { st.textEffects.shadowOffset[0], st.textEffects.shadowOffset[1] };
            js["textEmboss"] = st.textEffects.emboss;
            return js;
        };
        jw["hoverStyle"] = buttonStateJson(w.hoverStyle);
        jw["pressedStyle"] = buttonStateJson(w.pressedStyle);
        jw["disabledStyle"] = buttonStateJson(w.disabledStyle);
        jw["hoverAudioUuid"] = w.hoverAudioUuid;
        jw["pressedAudioUuid"] = w.pressedAudioUuid;
        jw["actionTarget"] = (int)w.actionTarget;
        jw["actionObjectUuid"] = w.actionObjectUuid;
        jw["actionFunctionName"] = w.actionFunctionName;

        arr.push_back(jw);
    }
    j["widgets"] = arr;
    return j;
}

void GuiLayout::fromJson(const nlohmann::json& j)
{
    *this = GuiLayout{};
    uuid = j.value("uuid", std::string());
    name = j.value("name", std::string());
    canvasWidth  = j.value("canvasWidth", 1920);
    canvasHeight = j.value("canvasHeight", 1080);
    if (canvasWidth  < 1) canvasWidth  = 1920;
    if (canvasHeight < 1) canvasHeight = 1080;
    if (j.contains("canvasColor") && j["canvasColor"].is_array() && j["canvasColor"].size() == 4)
        for (int i = 0; i < 4; ++i) canvasColor[i] = j["canvasColor"][i].get<float>();
    showCanvasGrid = j.value("showCanvasGrid", true);
    nextId = j.value("nextId", 1);

    if (j.contains("widgets") && j["widgets"].is_array())
    {
        for (const auto& jw : j["widgets"])
        {
            GuiWidget w;
            w.id       = jw.value("id", -1);
            w.parentId = jw.value("parentId", -1);
            w.type     = widgetTypeFromKey(jw.value("type", std::string("Panel")));
            w.name     = jw.value("name", std::string("Widget"));

            w.x = jw.value("x", 0.0f); w.y = jw.value("y", 0.0f);
            w.width = jw.value("width", 200.0f); w.height = jw.value("height", 100.0f);
            w.anchor = (GuiAnchor)ImClamp(jw.value("anchor", 0), 0, 11);
            w.offsetLeft   = jw.value("offsetLeft", 0.0f);
            w.offsetRight  = jw.value("offsetRight", 0.0f);
            w.offsetTop    = jw.value("offsetTop", 0.0f);
            w.offsetBottom = jw.value("offsetBottom", 0.0f);
            w.rotation = jw.value("rotation", 0.0f);
            w.scale = jw.value("scale", 1.0f);
            w.shearX = ImClamp(jw.value("shearX", 0.0f), -89.0f, 89.0f);
            w.shearY = ImClamp(jw.value("shearY", 0.0f), -89.0f, 89.0f);
            w.tiltX = ImClamp(jw.value("tiltX", 0.0f), -89.0f, 89.0f);
            w.tiltY = ImClamp(jw.value("tiltY", 0.0f), -89.0f, 89.0f);
            w.tiltZ = ImClamp(jw.value("tiltZ", 0.0f), -360.0f, 360.0f);
            w.opacity = ImClamp(jw.value("opacity", 1.0f), 0.0f, 1.0f);
            w.order = jw.value("order", 0);
            w.visible = jw.value("visible", true);
            w.interactable = jw.value("interactable", true);
            w.enabled = jw.value("enabled", true);

            auto readCol = [&](const char* key, float out[4])
            {
                if (jw.contains(key) && jw[key].is_array() && jw[key].size() == 4)
                    for (int i = 0; i < 4; ++i) out[i] = jw[key][i].get<float>();
            };
            readCol("color", w.color);
            readCol("textColor", w.textColor);
            readCol("borderColor", w.borderColor);

            w.borderWidth  = jw.value("borderWidth", 0.0f);
            w.cornerRadius = jw.value("cornerRadius", 0.0f);
            w.fillBackground = jw.value("fillBackground", true);
            w.showBorder     = jw.value("showBorder", false);

            w.sliceLeft   = jw.value("sliceLeft", 8.0f);
            w.sliceRight  = jw.value("sliceRight", 8.0f);
            w.sliceTop    = jw.value("sliceTop", 8.0f);
            w.sliceBottom = jw.value("sliceBottom", 8.0f);
            w.showCorners = jw.value("showCorners", true);

            w.text     = jw.value("text", std::string("Text"));
            w.fontSize = jw.value("fontSize", 16.0f);
            w.textAlign = (GuiTextAlign)ImClamp(jw.value("textAlign", 1), 0, 2);
            w.wordWrap = jw.value("wordWrap", false);
            if (jw.contains("textOffset") && jw["textOffset"].is_array() &&
                jw["textOffset"].size() == 2)
                for (int i = 0; i < 2; ++i)
                    w.textOffset[i] = jw["textOffset"][i].get<float>();
            w.textBorderSize = jw.value("textBorderSize", 0.0f);
            readCol("textBorderColor", w.textBorderColor);
            w.textFont = jw.value("textFont", std::string());
            w.textBold = jw.value("textBold", false);
            w.textItalic = jw.value("textItalic", false);
            w.textUnderline = jw.value("textUnderline", false);
            w.textStrikethrough = jw.value("textStrikethrough", false);
            w.textEffects.glow = jw.value("textGlow", false);
            readCol("textGlowColor", w.textEffects.glowColor);
            w.textEffects.glowSize = jw.value("textGlowSize", 4.0f);
            w.textEffects.dropShadow = jw.value("textDropShadow", false);
            readCol("textShadowColor", w.textEffects.shadowColor);
            if (jw.contains("textShadowOffset") && jw["textShadowOffset"].is_array() &&
                jw["textShadowOffset"].size() == 2)
                for (int i = 0; i < 2; ++i)
                    w.textEffects.shadowOffset[i] = jw["textShadowOffset"][i].get<float>();
            w.textEffects.emboss = ImClamp(jw.value("textEmboss", 0), 0, 2);
            w.typewriterEnabled = jw.value("typewriterEnabled", false);
            w.typewriterCharsPerSecond =
                ImClamp(jw.value("typewriterCharsPerSecond", 30.0f), 0.1f, 1000.0f);
            w.typewriterStartDelay =
                ImClamp(jw.value("typewriterStartDelay", 0.0f), 0.0f, 60.0f);
            w.typewriterPunctuationPause =
                ImClamp(jw.value("typewriterPunctuationPause", 0.0f), 0.0f, 10.0f);

            w.textureUuid = jw.value("textureUuid", std::string());
            w.imageMode   = (GuiImageMode)ImClamp(jw.value("imageMode", 0), 0, 3);
            // 2 = "Fill" (the authoring default) for layouts saved before this field existed.
            w.imageFit    = (GuiImageFit)ImClamp(jw.value("imageFit", 2), 0, 4);
            w.fillAmount  = jw.value("fillAmount", 1.0f);
            w.imageCropEnabled = jw.value("imageCropEnabled", false);
            if (jw.contains("imageCropRect") && jw["imageCropRect"].is_array() &&
                jw["imageCropRect"].size() == 4)
                for (int i = 0; i < 4; ++i)
                    w.imageCropRect[i] = jw["imageCropRect"][i].get<float>();

            w.flipbookEnabled     = jw.value("flipbookEnabled", false);
            w.flipbookColumns     = ImClamp(jw.value("flipbookColumns", 1), 1, 64);
            w.flipbookRows        = ImClamp(jw.value("flipbookRows", 1), 1, 64);
            w.flipbookFps         = jw.value("flipbookFps", 12.0f);
            w.flipbookLoop        = jw.value("flipbookLoop", true);
            w.flipbookRandomStart = jw.value("flipbookRandomStart", false);
            w.flipbookStartFrame  = ImMax(0, jw.value("flipbookStartFrame", 0));

            w.particleAssetUuid = jw.value("particleAssetUuid", std::string());
            w.particleSpeed     = jw.value("particleSpeed", 1.0f);

            w.scrollDirection = (GuiScrollDirection)ImClamp(jw.value("scrollDirection", 0), 0, 2);
            w.showScrollbar   = jw.value("showScrollbar", true);
            w.scrollPosition  = jw.value("scrollPosition", 0.0f);

            w.minValue = jw.value("minValue", 0.0f);
            w.maxValue = jw.value("maxValue", 1.0f);
            w.value    = jw.value("value", 0.5f);
            w.checked  = jw.value("checked", true);
            w.vertical = jw.value("vertical", false);

            auto readImageRef = [&](const char* key, int idx, GuiImageRef& out)
            {
                if (!jw.contains(key) || !jw[key].is_array() ||
                    (int)jw[key].size() <= idx || !jw[key][idx].is_object())
                    return;
                const auto& jr = jw[key][idx];
                out.uuid        = jr.value("uuid", std::string());
                out.cropEnabled = jr.value("cropEnabled", false);
                if (jr.contains("cropRect") && jr["cropRect"].is_array() &&
                    jr["cropRect"].size() == 4)
                    for (int i = 0; i < 4; ++i)
                        out.cropRect[i] = jr["cropRect"][i].get<float>();
            };
            for (int i = 0; i < 4; ++i) readImageRef("panelBorder", i, w.panelBorder[i]);
            for (int i = 0; i < 4; ++i) readImageRef("panelCorner", i, w.panelCorner[i]);

            auto readButtonState = [&](const char* key, GuiButtonStateStyle& st)
            {
                if (!jw.contains(key) || !jw[key].is_object()) return;
                const auto& js = jw[key];
                auto readArr4 = [&](const char* k, float out[4])
                {
                    if (js.contains(k) && js[k].is_array() && js[k].size() == 4)
                        for (int i = 0; i < 4; ++i) out[i] = js[k][i].get<float>();
                };
                st.enabled = js.value("enabled", false);
                st.textureUuid = js.value("textureUuid", std::string());
                st.imageFit = (GuiImageFit)ImClamp(js.value("imageFit", 2), 0, 4);
                st.imageCropEnabled = js.value("imageCropEnabled", false);
                readArr4("imageCropRect", st.imageCropRect);
                readArr4("color", st.color);
                readArr4("borderColor", st.borderColor);
                readArr4("textColor", st.textColor);
                readArr4("textBorderColor", st.textBorderColor);
                st.textBorderSize = js.value("textBorderSize", 0.0f);
                if (js.contains("textOffset") && js["textOffset"].is_array() &&
                    js["textOffset"].size() == 2)
                    for (int i = 0; i < 2; ++i)
                        st.textOffset[i] = js["textOffset"][i].get<float>();
                st.textFont = js.value("textFont", std::string());
                st.textBold = js.value("textBold", false);
                st.textItalic = js.value("textItalic", false);
                st.textUnderline = js.value("textUnderline", false);
                st.textStrikethrough = js.value("textStrikethrough", false);
                st.textEffects.glow = js.value("textGlow", false);
                readArr4("textGlowColor", st.textEffects.glowColor);
                st.textEffects.glowSize = js.value("textGlowSize", 4.0f);
                st.textEffects.dropShadow = js.value("textDropShadow", false);
                readArr4("textShadowColor", st.textEffects.shadowColor);
                if (js.contains("textShadowOffset") && js["textShadowOffset"].is_array() &&
                    js["textShadowOffset"].size() == 2)
                    for (int i = 0; i < 2; ++i)
                        st.textEffects.shadowOffset[i] = js["textShadowOffset"][i].get<float>();
                st.textEffects.emboss = ImClamp(js.value("textEmboss", 0), 0, 2);
            };
            readButtonState("hoverStyle", w.hoverStyle);
            readButtonState("pressedStyle", w.pressedStyle);
            readButtonState("disabledStyle", w.disabledStyle);
            w.hoverAudioUuid = jw.value("hoverAudioUuid", std::string());
            w.pressedAudioUuid = jw.value("pressedAudioUuid", std::string());
            w.actionTarget = (GuiButtonActionTarget)ImClamp(jw.value("actionTarget", 0), 0, 2);
            w.actionObjectUuid = jw.value("actionObjectUuid", std::string());
            w.actionFunctionName = jw.value("actionFunctionName", std::string());

            widgets.push_back(w);
        }
    }

    // Rebuild child lists and make sure the id counter stays ahead.
    for (auto& w : widgets) w.children.clear();
    for (auto& w : widgets)
    {
        if (w.parentId >= 0)
        {
            if (GuiWidget* parent = findWidget(w.parentId))
                parent->children.push_back(w.id);
            else
                w.parentId = -1;
        }
        if (w.id >= nextId) nextId = w.id + 1;
    }

    dirty = false;
}

// ===========================================================================
// PanelGui — construction / file I/O
// ===========================================================================

PanelGui::PanelGui(kGuiManager* setGui, Manager* setManager)
    : gui(setGui), manager(setManager)
{
    newLayout();
}

std::string PanelGui::generateUuid()
{
    using namespace std::chrono;
    auto seed = (uint64_t)duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<uint64_t> dist;
    auto r1 = dist(rng), r2 = dist(rng);
    char buf[33];
    snprintf(buf, sizeof(buf), "%016llx%016llx",
             (unsigned long long)r1, (unsigned long long)r2);
    return std::string(buf);
}

void PanelGui::newLayout()
{
    layout = GuiLayout{};
    layout.uuid = generateUuid();
    layout.name = "NewIngameUI";
    layout.dirty = false;
    filePath.clear();

    selectedWidget   = -1;
    dragWidget       = -1;
    isDraggingWidget = false;
    isPanning        = false;
    canvasZoom       = 1.0f;
    canvasOffset     = ImVec2(0.0f, 0.0f);

    // Start with a full-screen panel so there is something to edit.
    int panelId = layout.addWidget(GuiWidgetType::Panel, -1);
    if (GuiWidget* p = layout.findWidget(panelId))
    {
        p->name = "Panel";
        p->x = 0.0f; p->y = 0.0f;
        p->width  = (float)layout.canvasWidth;
        p->height = (float)layout.canvasHeight;
        p->anchor = GuiAnchor::TopLeft;
        p->cornerRadius = 0.0f;
        p->color[3] = 0.0f; // fully transparent background by default
    }
}

void PanelGui::openFile(const std::string& path)
{
    loadLayout(path);
}

void PanelGui::loadLayout(const std::string& path)
{
    std::ifstream f(path);
    if (!f.is_open()) return;
    try
    {
        json j; f >> j;
        layout.fromJson(j);
        filePath = path;
        layout.name = fs::path(path).stem().string();
        layout.dirty = false;
        selectedWidget   = -1;
        dragWidget       = -1;
        isDraggingWidget = false;
        isPanning        = false;
        canvasZoom       = 1.0f;
        canvasOffset     = ImVec2(0.0f, 0.0f);
    }
    catch (...) {}
}

void PanelGui::saveLayout()
{
    if (filePath.empty()) { saveLayoutAs(); return; }

    layout.name = fs::path(filePath).stem().string();
    layout.dirty = false;

    json j = layout.toJson();
    std::ofstream f(filePath);
    if (!f.is_open()) return;
    f << j.dump(4);
}

void SDLCALL PanelGui::saveGuiCallback(void* userdata, const char* const* filelist, int /*filter*/)
{
    if (!filelist || !*filelist) return;
    PanelGui* self = static_cast<PanelGui*>(userdata);

    std::string path = filelist[0];
    if (path.size() < 3 || path.substr(path.size() - 3) != ".ui")
        path += ".ui";

    self->filePath = path;
    self->saveLayout();
}

void PanelGui::saveLayoutAs()
{
    if (!manager->projectOpened) return;

    fs::path assetsDir = fs::path(manager->projectPath.c_str()) / "Assets" / "UI";
    fs::create_directories(assetsDir);

    std::string defaultName = (layout.name.empty() ? "NewIngameUI" : layout.name) + ".ui";

    SDL_DialogFileFilter filters[] = {
        { "UI files", "ui"  },
        { "All files", "*"  }
    };

    SDL_ShowSaveFileDialog(
        saveGuiCallback,
        this,
        manager->getWindow()->getSdlWindow(),
        filters,
        SDL_arraysize(filters),
        (assetsDir / defaultName).string().c_str()
    );
}

// ===========================================================================
// Geometry
// ===========================================================================

// Anchor fractions of a widget: 0 = left/top, 0.5 = centre, 1 = right/bottom.
// Stretch anchors ignore the fraction on their stretched axis(es); the
// remaining axis behaves like TopLeft (0), i.e. top for a horizontal stretch
// and left for a vertical one.
static ImVec2 anchorFractions(GuiAnchor anchor)
{
    switch (anchor)
    {
        case GuiAnchor::TopLeft:      return ImVec2(0.0f, 0.0f);
        case GuiAnchor::Top:          return ImVec2(0.5f, 0.0f);
        case GuiAnchor::TopRight:     return ImVec2(1.0f, 0.0f);
        case GuiAnchor::MiddleLeft:   return ImVec2(0.0f, 0.5f);
        case GuiAnchor::MiddleCenter: return ImVec2(0.5f, 0.5f);
        case GuiAnchor::MiddleRight:  return ImVec2(1.0f, 0.5f);
        case GuiAnchor::BottomLeft:   return ImVec2(0.0f, 1.0f);
        case GuiAnchor::Bottom:       return ImVec2(0.5f, 1.0f);
        case GuiAnchor::BottomRight:  return ImVec2(1.0f, 1.0f);
        case GuiAnchor::StretchHorizontal:
        case GuiAnchor::StretchVertical:
        case GuiAnchor::StretchAll:   return ImVec2(0.0f, 0.0f);
    }
    return ImVec2(0.0f, 0.0f);
}

/** @brief True when the anchor stretches the widget along X (fills parent width). */
static bool guiAnchorStretchX(GuiAnchor anchor)
{
    return anchor == GuiAnchor::StretchHorizontal || anchor == GuiAnchor::StretchAll;
}

/** @brief True when the anchor stretches the widget along Y (fills parent height). */
static bool guiAnchorStretchY(GuiAnchor anchor)
{
    return anchor == GuiAnchor::StretchVertical || anchor == GuiAnchor::StretchAll;
}

/**
 * @brief Resolve a widget's rectangle inside its parent's rectangle.
 *
 * Every argument and output uses one consistent space: reference units for the
 * editor preview, pixels for the runtime viewport. @p scaleX / @p scaleY convert
 * the authored reference-unit offsets and sizes into that space, which is how
 * the runtime stretches a layout to a different aspect ratio per axis.
 *
 * A stretch anchor ignores the authored size on the stretched axis(es): the
 * widget fills the parent rect there and the offsetLeft/Right/Top/Bottom margins
 * pull its edges inward. Because root widgets' parent rect is the canvas in the
 * editor and the whole viewport at runtime, a stretched root widget tracks the
 * viewport as it resizes.
 *
 * @param effX,effY Post-override position offsets (reference units).
 */
static void guiResolveWidgetRect(const GuiWidget& w, ImVec2 parentPos, ImVec2 parentSize,
                                 float effX, float effY, float scaleX, float scaleY,
                                 ImVec2& outP0, ImVec2& outP1)
{
    const ImVec2 af = anchorFractions(w.anchor);

    float left, right, top, bottom;
    if (guiAnchorStretchX(w.anchor))
    {
        left  = w.offsetLeft * scaleX;
        right = parentSize.x - w.offsetRight * scaleX;
        // Negative margins collapse the widget instead of inverting it.
        if (right < left) right = left;
    }
    else
    {
        const float width = w.width * scaleX;
        left  = af.x * parentSize.x + effX * scaleX - af.x * width;
        right = left + width;
    }

    if (guiAnchorStretchY(w.anchor))
    {
        top    = w.offsetTop * scaleY;
        bottom = parentSize.y - w.offsetBottom * scaleY;
        if (bottom < top) bottom = top;
    }
    else
    {
        const float height = w.height * scaleY;
        top    = af.y * parentSize.y + effY * scaleY - af.y * height;
        bottom = top + height;
    }

    outP0 = ImVec2(parentPos.x + left, parentPos.y + top);
    outP1 = ImVec2(parentPos.x + right, parentPos.y + bottom);
}

void PanelGui::widgetRefRect(const GuiWidget& w, ImVec2 parentRefPos, ImVec2 parentSize,
                             ImVec2& outPos, ImVec2& outSize) const
{
    ImVec2 p0, p1;
    guiResolveWidgetRect(w, parentRefPos, parentSize, w.x, w.y, 1.0f, 1.0f, p0, p1);
    outPos  = p0;
    outSize = ImVec2(p1.x - p0.x, p1.y - p0.y);
}

ImVec2 PanelGui::widgetRefPos(const GuiWidget& w, ImVec2 parentRefPos, ImVec2 parentSize) const
{
    ImVec2 pos, size;
    widgetRefRect(w, parentRefPos, parentSize, pos, size);
    return pos;
}

// ===========================================================================
// Widget animation helpers: flipbook + UI particles
// ===========================================================================

/**
 * @brief Resolve the spritesheet crop rect for a flipbook-enabled widget.
 *
 * Frame selection order: explicit override frame (cinematic UiFrame track),
 * otherwise time-based from the UI render clock. Returns false when flipbook
 * is disabled or the sheet has a single frame.
 */
static bool guiResolveFlipbookCrop(const GuiWidget& w, bool hasFrameOverride, float frameOverride,
                                   float clockTime, float outCrop[4])
{
    if (!w.flipbookEnabled) return false;
    const int cols = ImMax(1, w.flipbookColumns);
    const int rows = ImMax(1, w.flipbookRows);
    const int total = cols * rows;
    if (total <= 1) return false;

    int frame = 0;
    if (hasFrameOverride)
    {
        frame = (int)std::floor(frameOverride + 0.5f);
    }
    else
    {
        const float start = w.flipbookRandomStart
            ? (float)((uint32_t)(w.id * 2654435761u) % (uint32_t)total)
            : (float)w.flipbookStartFrame;
        const float f = clockTime * w.flipbookFps + start;
        if (w.flipbookLoop)
        {
            float m = std::fmod(f, (float)total);
            if (m < 0.0f) m += (float)total;
            frame = (int)std::floor(m);
        }
        else
        {
            frame = (int)std::floor(f);
        }
    }
    frame = ImClamp(frame, 0, total - 1);
    const int col = frame % cols;
    const int row = frame / cols;
    outCrop[0] = (float)col / (float)cols;
    outCrop[1] = (float)row / (float)rows;
    outCrop[2] = (float)(col + 1) / (float)cols;
    outCrop[3] = (float)(row + 1) / (float)rows;
    return true;
}

/** @brief Cache entry for a project .particle asset resolved for the UI. */
struct GuiParticleAssetEntry
{
    fs::file_time_type mtime{};
    bool valid = false;
    std::vector<kParticle> emitters;
};

/** @brief Parsed .particle assets for UI Particle widgets, keyed by asset UUID. */
static std::unordered_map<std::string, GuiParticleAssetEntry> g_guiParticleAssetCache;

void invalidateGuiParticleAssetCache(const std::string& assetUuid)
{
    if (assetUuid.empty())
        g_guiParticleAssetCache.clear();
    else
        g_guiParticleAssetCache.erase(assetUuid);
}

/**
 * @brief Map a .particle sprite path to the matching project image asset UUID.
 *
 * .particle documents store the sprite as a path relative to the project's
 * Assets/ folder (what the Particle editor writes), while the UI runtime
 * resolves textures by asset UUID. Accepts an exact Assets-relative path, a
 * path with an "Assets/" or absolute prefix, and finally a unique filename
 * match so a moved/renamed folder still resolves.
 */
static std::string guiFindImageAssetUuidForPath(Manager* manager, const std::string& spritePath)
{
    if (!manager || spritePath.empty())
        return {};

    auto normalize = [](const std::string& s)
    {
        std::string out = toLower(s);
        std::replace(out.begin(), out.end(), '\\', '/');
        return out;
    };

    std::string needle = normalize(spritePath);
    // Strip a leading project/Assets prefix so "C:/.../Assets/Tex/a.png" (or
    // "Assets/Tex/a.png") compares equal to the fileMap's "Tex/a.png".
    if (!manager->projectPath.empty())
    {
        const std::string assetsPrefix = normalize(fs::path(manager->projectPath.c_str()).generic_string() +
                                                   "/Assets/");
        if (needle.compare(0, assetsPrefix.size(), assetsPrefix) == 0)
            needle = needle.substr(assetsPrefix.size());
    }
    if (needle.compare(0, 7, "assets/") == 0)
        needle = needle.substr(7);

    const std::string needleFile = fs::path(needle).filename().string();
    std::string fileFallback;
    int fileMatches = 0;

    for (const auto& kv : manager->fileMap)
    {
        if (kv.second.type != "image")
            continue;
        const std::string cand = normalize(kv.second.path);
        if (cand == needle)
            return kv.first;
        // Tolerate either side carrying extra leading folders.
        if (cand.size() > needle.size() &&
            cand.compare(cand.size() - needle.size(), needle.size(), needle) == 0)
            return kv.first;
        if (needle.size() > cand.size() &&
            needle.compare(needle.size() - cand.size(), cand.size(), cand) == 0)
            return kv.first;
        if (!needleFile.empty() && fs::path(cand).filename().string() == needleFile)
        {
            fileFallback = kv.first;
            ++fileMatches;
        }
    }
    return fileMatches == 1 ? fileFallback : std::string();
}

const std::vector<kParticle>* resolveGuiParticleAsset(Manager* manager, const std::string& assetUuid)
{
    auto& cache = g_guiParticleAssetCache;
    if (!manager || assetUuid.empty())
        return nullptr;

    auto itFile = manager->fileMap.find(assetUuid);
    if (itFile == manager->fileMap.end() || itFile->second.type != "particle")
        return nullptr;

    // fileMap paths are relative to the project's Assets/ directory, so resolve
    // them against the project root before reading the document.
    fs::path path(itFile->second.path.c_str());
    if (path.is_relative() && !manager->projectPath.empty())
        path = fs::path(manager->projectPath.c_str()) / "Assets" / path;
    std::error_code ec;
    const fs::file_time_type mtime = fs::last_write_time(path, ec);

    auto it = cache.find(assetUuid);
    if (it != cache.end() && it->second.valid)
    {
        if (ec || it->second.mtime == mtime)
            return &it->second.emitters;
        cache.erase(it);
    }

    ParticleDoc doc;
    if (!loadParticleDocFromFile(path.string(), doc))
        return nullptr;

    GuiParticleAssetEntry entry;
    entry.mtime = mtime;
    entry.emitters = buildParticleRuntimeEmitters(doc,
        [manager](const std::string& meshUuid) -> std::string
        {
            auto mit = manager->fileMap.find(meshUuid);
            if (mit == manager->fileMap.end())
                return std::string();
            fs::path mp(mit->second.path.c_str());
            if (mp.is_relative() && !manager->projectPath.empty())
                mp = fs::path(manager->projectPath.c_str()) / "Assets" / mp;
            return mp.string();
        });
    // The UI draws particles with the project texture of each emitter's sprite;
    // remap the authored sprite path to that image asset's UUID so the widget
    // texture resolver can find it (otherwise the effect falls back to plain
    // white circles).
    for (kParticle& emitter : entry.emitters)
    {
        if (emitter.texturePath.empty())
            continue;
        const std::string spriteUuid = guiFindImageAssetUuidForPath(manager, emitter.texturePath);
        if (!spriteUuid.empty())
            emitter.texturePath = spriteUuid;
    }
    entry.valid = true;
    auto inserted = cache.emplace(assetUuid, std::move(entry));
    return &inserted.first->second.emitters;
}

/** @brief One live 2D particle in a UI Particle widget (reference units). */
struct UiParticleInstance
{
    float x = 0.0f, y = 0.0f;         ///< Position relative to the widget centre.
    float vx = 0.0f, vy = 0.0f;       ///< Velocity in reference units per second.
    float age = 0.0f, maxLife = 1.0f;
    float sizeStart = 1.0f, sizeEnd = 0.0f;
    float r0 = 1.0f, g0 = 1.0f, b0 = 1.0f, a0 = 1.0f;
    float r1 = 1.0f, g1 = 1.0f, b1 = 1.0f, a1 = 0.0f;
    float rot = 0.0f, angVel = 0.0f;   ///< Rotation in radians.
    float startFrame = 0.0f;
    int   emitter = 0;
};

struct UiParticleEmitterState
{
    float emitAccum = 0.0f;
    float cycleTime = 0.0f;
    std::vector<unsigned char> burstFired;
};

struct UiParticleWidgetState
{
    std::string assetUuid;
    std::vector<kParticle> emitters;
    uint64_t emitterFingerprint = 0;   ///< Hash of the emitters last loaded.
    std::vector<UiParticleEmitterState> emitterState;
    std::vector<UiParticleInstance> particles;
    bool initialized = false;
};

static std::unordered_map<uint64_t, UiParticleWidgetState> g_uiParticleStates;
static std::mt19937 g_uiParticleRng(0xC0FFEEu);

static float uiRand01()
{
    return std::uniform_real_distribution<float>(0.0f, 1.0f)(g_uiParticleRng);
}

static float uiCurveValue(const std::vector<kParticle::CurveKey>& keys, float t, float fallback)
{
    if (keys.empty()) return fallback;
    if (t <= keys.front().time) return keys.front().value;
    if (t >= keys.back().time) return keys.back().value;
    for (size_t i = 0; i + 1 < keys.size(); ++i)
    {
        const auto& a = keys[i];
        const auto& b = keys[i + 1];
        if (t >= a.time && t <= b.time)
        {
            const float dt = b.time - a.time;
            if (dt < 1e-5f) return a.value;
            return a.value + (b.value - a.value) * ((t - a.time) / dt);
        }
    }
    return keys.back().value;
}

static kVec4 uiColorCurve(const std::vector<kParticle::ColorKey>& keys, float t, kVec4 fallback)
{
    if (keys.empty()) return fallback;
    if (t <= keys.front().time) return keys.front().value;
    if (t >= keys.back().time) return keys.back().value;
    for (size_t i = 0; i + 1 < keys.size(); ++i)
    {
        const auto& a = keys[i];
        const auto& b = keys[i + 1];
        if (t >= a.time && t <= b.time)
        {
            const float dt = b.time - a.time;
            if (dt < 1e-5f) return a.value;
            const float k = (t - a.time) / dt;
            return kVec4(a.value.x + (b.value.x - a.value.x) * k,
                         a.value.y + (b.value.y - a.value.y) * k,
                         a.value.z + (b.value.z - a.value.z) * k,
                         a.value.w + (b.value.w - a.value.w) * k);
        }
    }
    return keys.back().value;
}

static void uiSpawnParticle(UiParticleWidgetState& state, int emitterIdx)
{
    if (emitterIdx < 0 || emitterIdx >= (int)state.emitters.size())
        return;
    const kParticle& def = state.emitters[emitterIdx];

    UiParticleInstance p;
    p.emitter = emitterIdx;

    // Emission shape flattened to the widget plane (reference units).
    const float ux = def.shapeSize.x;
    const float uy = def.shapeSize.y;
    switch (def.emissionShape)
    {
        case kParticle::SHAPE_POINT:
            break;
        case kParticle::SHAPE_BOX:
        case kParticle::SHAPE_CYLINDER:
            p.x = (uiRand01() * 2.0f - 1.0f) * ux;
            p.y = (uiRand01() * 2.0f - 1.0f) * uy;
            break;
        case kParticle::SHAPE_LINE:
            p.x = (uiRand01() * 2.0f - 1.0f) * ux;
            p.y = 0.0f;
            break;
        case kParticle::SHAPE_RING:
        {
            const float a = uiRand01() * 6.28318530718f;
            const float r = def.shapeSurface ? ux : ux * std::sqrt(uiRand01());
            p.x = std::cos(a) * r;
            p.y = std::sin(a) * r;
            break;
        }
        case kParticle::SHAPE_CIRCLE:
        case kParticle::SHAPE_SPHERE:
        case kParticle::SHAPE_HEMISPHERE:
        default:
        {
            const float a = uiRand01() * 6.28318530718f;
            const float r = def.shapeSurface ? ux : ux * std::sqrt(uiRand01());
            p.x = std::cos(a) * r;
            p.y = std::sin(a) * r * (def.emissionShape == kParticle::SHAPE_HEMISPHERE ? 0.5f : 1.0f);
            break;
        }
    }

    const float speedMul = 1.0f + (uiRand01() * 2.0f - 1.0f) * def.speedVar;
    p.vx = def.startVelocity.x * def.startSpeed * speedMul +
           (uiRand01() * 2.0f - 1.0f) * def.velocityVariance.x;
    p.vy = def.startVelocity.y * def.startSpeed * speedMul +
           (uiRand01() * 2.0f - 1.0f) * def.velocityVariance.y;

    p.maxLife = ImMax(0.05f, def.lifetime + (uiRand01() * 2.0f - 1.0f) * def.lifetimeVar);
    p.sizeStart = def.sizeStart;
    p.sizeEnd = def.sizeEnd;
    p.r0 = def.colorStart.x; p.g0 = def.colorStart.y; p.b0 = def.colorStart.z; p.a0 = def.colorStart.w;
    p.r1 = def.colorEnd.x;   p.g1 = def.colorEnd.y;   p.b1 = def.colorEnd.z;   p.a1 = def.colorEnd.w;
    const float d2r = 0.01745329252f;
    p.rot    = (def.startRotation + (uiRand01() * 2.0f - 1.0f) * def.rotationVar) * d2r;
    p.angVel = (def.angularVelocity + (uiRand01() * 2.0f - 1.0f) * def.angularVelocityVar) * d2r;

    const int frames = ImMax(1, def.spriteColumns) * ImMax(1, def.spriteRows);
    p.startFrame = def.spriteRandomFrame
        ? (float)((int)(uiRand01() * (float)frames) % frames)
        : 0.0f;

    state.particles.push_back(p);
}

static void uiStepParticles(UiParticleWidgetState& state, float delta)
{
    if (delta <= 0.0f || state.emitters.empty()) return;
    const float dt = ImMin(delta, 0.1f);

    // ---- Emission ---------------------------------------------------------
    for (int ei = 0; ei < (int)state.emitters.size(); ++ei)
    {
        const kParticle& def = state.emitters[ei];
        UiParticleEmitterState& es = state.emitterState[ei];
        if (!def.isActive) continue;

        es.cycleTime += dt;
        if (def.duration > 0.0f && es.cycleTime >= def.duration)
        {
            if (def.looping)
            {
                es.cycleTime = std::fmod(es.cycleTime, def.duration);
                std::fill(es.burstFired.begin(), es.burstFired.end(), (unsigned char)0);
            }
            else
            {
                es.cycleTime = def.duration;
            }
        }

        auto liveForEmitter = [&]() -> int
        {
            int n = 0;
            for (const UiParticleInstance& p : state.particles)
                if (p.emitter == ei) ++n;
            return n;
        };

        const bool emitting = def.forever ||
            (es.cycleTime >= def.startTime && (def.endTime <= 0.0f || es.cycleTime <= def.endTime));
        if (emitting)
        {
            es.emitAccum += ImMax(0.0f, def.emissionRate) * dt;
            int count = (int)es.emitAccum;
            if (count > 0) es.emitAccum -= (float)count;
            const int room = ImMax(0, def.maxParticles - liveForEmitter());
            count = ImMin(count, room);
            for (int i = 0; i < count; ++i)
                uiSpawnParticle(state, ei);
        }

        for (int bi = 0; bi < (int)def.bursts.size(); ++bi)
        {
            if (bi < (int)es.burstFired.size() && !es.burstFired[bi] &&
                es.cycleTime >= def.bursts[bi].time)
            {
                es.burstFired[bi] = 1;
                const int room = ImMax(0, def.maxParticles - liveForEmitter());
                const int count = ImMin(ImMax(0, def.bursts[bi].count), room);
                for (int i = 0; i < count; ++i)
                    uiSpawnParticle(state, ei);
            }
        }
    }

    // ---- Integrate --------------------------------------------------------
    for (size_t i = 0; i < state.particles.size(); )
    {
        UiParticleInstance& p = state.particles[i];
        p.age += dt;
        if (p.age >= p.maxLife)
        {
            state.particles[i] = state.particles.back();
            state.particles.pop_back();
            continue;
        }

        const int ei = ImClamp(p.emitter, 0, (int)state.emitters.size() - 1);
        const kParticle& def = state.emitters[ei];
        const float t = ImClamp(p.age / p.maxLife, 0.0f, 1.0f);

        // Gravity acts along +Y (UI space: +Y is down).
        p.vy += 9.81f * def.gravityScale * dt;

        for (const auto& a : def.affectors)
        {
            if (!a.enabled) continue;
            switch (a.type)
            {
                case kParticle::AffectorType::Gravity:
                case kParticle::AffectorType::Wind:
                    p.vx += a.vector.x * a.strength * dt;
                    p.vy += a.vector.y * a.strength * dt;
                    break;
                case kParticle::AffectorType::Drag:
                {
                    const float damp = ImMax(0.0f, 1.0f - a.strength * dt);
                    p.vx *= damp;
                    p.vy *= damp;
                    break;
                }
                case kParticle::AffectorType::Attractor:
                case kParticle::AffectorType::Repulsor:
                {
                    const float dx = a.vector.x - p.x;
                    const float dy = a.vector.y - p.y;
                    const float dist = std::sqrt(dx * dx + dy * dy);
                    if (dist > 1e-4f && dist <= a.radius)
                    {
                        const float sign = (a.type == kParticle::AffectorType::Attractor) ? 1.0f : -1.0f;
                        const float f = sign * a.strength * (1.0f - dist / a.radius) * dt;
                        p.vx += (dx / dist) * f;
                        p.vy += (dy / dist) * f;
                    }
                    break;
                }
                case kParticle::AffectorType::Vortex:
                {
                    const float dx = p.x - a.vector.x;
                    const float dy = p.y - a.vector.y;
                    const float dist = std::sqrt(dx * dx + dy * dy);
                    if (dist > 1e-4f && dist <= a.radius)
                    {
                        const float f = a.strength * (1.0f - dist / a.radius) * dt;
                        p.vx += (-dy / dist) * f;
                        p.vy += ( dx / dist) * f;
                    }
                    break;
                }
                case kParticle::AffectorType::Turbulence:
                {
                    const float ph = p.age * a.frequency + (float)(ei * 17);
                    p.vx += std::sin(ph * 3.1f + p.y * 0.7f) * a.strength * dt;
                    p.vy += std::cos(ph * 2.7f + p.x * 0.7f) * a.strength * dt;
                    break;
                }
                default:
                    break;
            }
        }

        const float speedScale = uiCurveValue(def.speedOverLifetime, t, 1.0f);
        p.x += p.vx * dt * speedScale;
        p.y += p.vy * dt * speedScale;
        p.rot += p.angVel * dt;
        ++i;
    }
}

static uint64_t uiMixHash(uint64_t h, uint64_t v)
{
    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    return h;
}

/**
 * @brief Cheap hash of every emitter field the 2D UI simulation reads.
 *
 * Lets a widget's particle state detect that its .particle asset was re-saved
 * (in the Particle Editor or externally) and restart with the new document.
 */
static uint64_t uiParticleEmittersFingerprint(const std::vector<kParticle>& emitters)
{
    uint64_t h = 0xCBF29CE484222325ULL;
    auto mixF = [&h](float f)
    {
        uint32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        h = uiMixHash(h, bits);
    };
    auto mixI = [&h](int i) { h = uiMixHash(h, (uint64_t)(uint32_t)i); };
    auto mixB = [&h](bool b) { h = uiMixHash(h, b ? 1u : 0u); };
    auto mixS = [&h](const std::string& s) { h = uiMixHash(h, (uint64_t)std::hash<std::string>{}(s)); };

    mixI((int)emitters.size());
    for (const kParticle& e : emitters)
    {
        mixS(e.texturePath);
        mixB(e.isActive); mixB(e.looping);
        mixF(e.duration); mixF(e.startTime); mixF(e.endTime);
        mixB(e.forever); mixF(e.prewarm); mixI(e.preEmitCount);
        mixI((int)e.bursts.size());
        for (const auto& b : e.bursts) { mixF(b.time); mixI(b.count); }
        mixI(e.maxParticles); mixF(e.emissionRate);
        mixF(e.lifetime); mixF(e.lifetimeVar); mixF(e.gravityScale);
        mixF(e.startSpeed); mixF(e.speedVar);
        mixF(e.startVelocity.x); mixF(e.startVelocity.y); mixF(e.startVelocity.z);
        mixF(e.velocityVariance.x); mixF(e.velocityVariance.y); mixF(e.velocityVariance.z);
        mixF(e.colorStart.x); mixF(e.colorStart.y); mixF(e.colorStart.z); mixF(e.colorStart.w);
        mixF(e.colorEnd.x); mixF(e.colorEnd.y); mixF(e.colorEnd.z); mixF(e.colorEnd.w);
        mixF(e.sizeStart); mixF(e.sizeEnd);
        mixF(e.startRotation); mixF(e.rotationVar);
        mixF(e.angularVelocity); mixF(e.angularVelocityVar);
        mixI((int)e.emissionShape); mixB(e.shapeSurface);
        mixF(e.shapeSize.x); mixF(e.shapeSize.y); mixF(e.shapeSize.z);
        mixB(e.localSpace);
        mixI((int)e.renderMode); mixI((int)e.blendMode);
        mixI(e.spriteColumns); mixI(e.spriteRows);
        mixF(e.spriteFps); mixB(e.spriteAnimate); mixB(e.spriteRandomFrame);
        mixB(e.spriteCropEnabled);
        mixF(e.spriteCropRect.x); mixF(e.spriteCropRect.y);
        mixF(e.spriteCropRect.z); mixF(e.spriteCropRect.w);
        mixI((int)e.affectors.size());
        for (const auto& a : e.affectors)
        {
            mixB(a.enabled); mixI((int)a.type); mixF(a.strength);
            mixF(a.radius); mixF(a.frequency);
            mixF(a.vector.x); mixF(a.vector.y); mixF(a.vector.z);
        }
        mixI((int)e.sizeOverLifetime.size());
        for (const auto& k : e.sizeOverLifetime) { mixF(k.time); mixF(k.value); }
        mixI((int)e.speedOverLifetime.size());
        for (const auto& k : e.speedOverLifetime) { mixF(k.time); mixF(k.value); }
        mixI((int)e.colorOverLifetime.size());
        for (const auto& k : e.colorOverLifetime)
        {
            mixF(k.time); mixF(k.value.x); mixF(k.value.y); mixF(k.value.z); mixF(k.value.w);
        }
    }
    return h;
}

static UiParticleWidgetState& uiEnsureParticleState(uint64_t stateKey, const GuiWidget& w,
                                                    const std::vector<kParticle>* emitters)
{
    UiParticleWidgetState& state = g_uiParticleStates[stateKey];
    if (!emitters)
    {
        if (state.initialized)
            state = UiParticleWidgetState{};
        state.assetUuid = w.particleAssetUuid;
        return state;
    }

    // Re-init when the asset changes or its content was edited and re-saved.
    const uint64_t fingerprint = uiParticleEmittersFingerprint(*emitters);
    const bool reset = !state.initialized || state.assetUuid != w.particleAssetUuid ||
                       state.emitters.size() != emitters->size() ||
                       state.emitterFingerprint != fingerprint;
    if (reset)
    {
        state = UiParticleWidgetState{};
        state.assetUuid = w.particleAssetUuid;
        state.emitters = *emitters;
        state.emitterFingerprint = fingerprint;
        state.emitterState.resize(state.emitters.size());

        float prewarm = 0.0f;
        for (size_t i = 0; i < state.emitters.size(); ++i)
        {
            const kParticle& def = state.emitters[i];
            state.emitterState[i].burstFired.assign(def.bursts.size(), 0);
            prewarm = ImMax(prewarm, ImMax(0.0f, def.prewarm));
            if (!def.isActive) continue;
            const int pre = ImMax(0, def.preEmitCount);
            for (int k = 0; k < pre && state.particles.size() < 4096; ++k)
                uiSpawnParticle(state, (int)i);
        }
        state.initialized = true;

        // Pre-warm by stepping the simulation so the effect starts established.
        const float step = 1.0f / 30.0f;
        for (float t = 0.0f; t < prewarm; t += step)
            uiStepParticles(state, step);
    }
    return state;
}

/**
 * @brief Simulate and draw a Particle widget's effect into the UI draw list.
 *
 * Positions are emitted in the widget's local screen space and sized by a
 * uniform pixels-per-reference-unit factor so circular emitters stay circular
 * under the per-axis viewport stretch. Widget transform/opacity is applied by
 * the caller (renderGuiWidgetRuntime / drawWidget) over the emitted vertices.
 */
static void uiPaintParticles(ImDrawList* dl, const GuiWidget& w,
                             ImVec2 rectMin, ImVec2 rectMax,
                             float scaleX, float scaleY,
                             const std::vector<kParticle>* emitters,
                             uint64_t stateKey,
                             const GuiTextureResolver* resolveTexture,
                             const GuiRenderClock* clock)
{
    if (!dl) return;
    UiParticleWidgetState& state = uiEnsureParticleState(stateKey, w, emitters);
    if (!state.initialized || state.emitters.empty())
        return;

    const float speed = ImClamp(w.particleSpeed, 0.0f, 10.0f);
    if (clock && clock->delta > 0.0f && speed > 0.0f)
        uiStepParticles(state, clock->delta * speed);
    if (state.particles.empty())
        return;

    // Sprite texture: the widget's own "Particle Sprite" overrides the effect;
    // otherwise each emitter draws with the sprite authored in the .particle
    // asset (resolveGuiParticleAsset remaps that sprite path to an image asset
    // UUID). Only when nothing resolves do particles fall back to plain circles.
    GuiTextureInfo widgetTex;
    if (!w.textureUuid.empty() && resolveTexture && *resolveTexture)
        widgetTex = (*resolveTexture)(w.textureUuid);
    std::vector<GuiTextureInfo> emitterTex;
    if (widgetTex.glId == 0 && resolveTexture && *resolveTexture)
    {
        emitterTex.reserve(state.emitters.size());
        for (const kParticle& e : state.emitters)
        {
            GuiTextureInfo info;
            if (!e.texturePath.empty())
                info = (*resolveTexture)(e.texturePath);
            emitterTex.push_back(info);
        }
    }

    // The simulation runs in the particle's authored world units (metres), which
    // are far too small for the UI reference canvas. Map one world unit to a
    // sensible number of reference units so the effect is actually visible in
    // the UI editor and in-game overlays.
    constexpr float kWorldUnitsToRef = 100.0f;
    // Uniform scale keeps the emitter shape circular regardless of the widget rect stretch.
    const float k = ImMax(0.0001f, ImMin(scaleX, scaleY)) * kWorldUnitsToRef;
    const float cx = (rectMin.x + rectMax.x) * 0.5f;
    const float cy = (rectMin.y + rectMax.y) * 0.5f;

    // Widget colour tints the effect; its alpha acts as an overall opacity.
    const float wr = ImClamp(w.color[0], 0.0f, 1.0f);
    const float wg = ImClamp(w.color[1], 0.0f, 1.0f);
    const float wb = ImClamp(w.color[2], 0.0f, 1.0f);
    const float wa = ImClamp(w.color[3], 0.0f, 1.0f);

    for (const UiParticleInstance& p : state.particles)
    {
        if (p.emitter < 0 || p.emitter >= (int)state.emitters.size()) continue;
        const kParticle& def = state.emitters[p.emitter];
        const GuiTextureInfo tex = (widgetTex.glId != 0)
            ? widgetTex
            : (p.emitter < (int)emitterTex.size() ? emitterTex[p.emitter] : GuiTextureInfo{});
        const float t = ImClamp(p.age / p.maxLife, 0.0f, 1.0f);

        const float baseSize = p.sizeStart + (p.sizeEnd - p.sizeStart) * t;
        const float sizePx = baseSize * uiCurveValue(def.sizeOverLifetime, t, 1.0f) * k;
        if (sizePx <= 0.01f) continue;

        const kVec4 col = uiColorCurve(def.colorOverLifetime, t,
            kVec4(p.r0 + (p.r1 - p.r0) * t,
                  p.g0 + (p.g1 - p.g0) * t,
                  p.b0 + (p.b1 - p.b0) * t,
                  p.a0 + (p.a1 - p.a0) * t));
        const float cr = ImClamp(col.x * wr, 0.0f, 1.0f);
        const float cg = ImClamp(col.y * wg, 0.0f, 1.0f);
        const float cb = ImClamp(col.z * wb, 0.0f, 1.0f);
        const float ca = ImClamp(col.w * wa, 0.0f, 1.0f);
        if (ca <= 0.002f) continue;

        const ImU32 tint = IM_COL32((int)(cr * 255.0f + 0.5f),
                                    (int)(cg * 255.0f + 0.5f),
                                    (int)(cb * 255.0f + 0.5f),
                                    (int)(ca * 255.0f + 0.5f));
        const float px = cx + p.x * k;
        const float py = cy + p.y * k;
        const float half = sizePx * 0.5f;

        if (tex.glId != 0)
        {
            const float c = std::cos(p.rot);
            const float s = std::sin(p.rot);
            auto corner = [&](float lx, float ly) -> ImVec2
            {
                return ImVec2(px + lx * c - ly * s, py + lx * s + ly * c);
            };
            const ImVec2 a = corner(-half, -half);
            const ImVec2 b = corner( half, -half);
            const ImVec2 d = corner( half,  half);
            const ImVec2 e = corner(-half,  half);

            const int cols = ImMax(1, def.spriteColumns);
            const int rows = ImMax(1, def.spriteRows);
            const int frames = cols * rows;
            int frame = (int)p.startFrame;
            if (def.spriteAnimate && def.spriteFps > 0.0f)
                frame += (int)(p.age * def.spriteFps);
            frame = ((frame % frames) + frames) % frames;
            const int col = frame % cols;
            const int row = frame / cols;
            ImVec2 uv0((float)col / (float)cols, (float)row / (float)rows);
            ImVec2 uv1((float)(col + 1) / (float)cols, (float)(row + 1) / (float)rows);
            if (def.spriteCropEnabled)
            {
                float cu0 = ImClamp(def.spriteCropRect.x, 0.0f, 1.0f);
                float cv0 = ImClamp(def.spriteCropRect.y, 0.0f, 1.0f);
                float cu1 = ImClamp(def.spriteCropRect.z, 0.0f, 1.0f);
                float cv1 = ImClamp(def.spriteCropRect.w, 0.0f, 1.0f);
                if (cu1 < cu0) { const float t = cu0; cu0 = cu1; cu1 = t; }
                if (cv1 < cv0) { const float t = cv0; cv0 = cv1; cv1 = t; }
                if (cu1 - cu0 > 0.0001f && cv1 - cv0 > 0.0001f)
                {
                    const float cw = cu1 - cu0;
                    const float ch = cv1 - cv0;
                    uv0 = ImVec2(cu0 + uv0.x * cw, cv0 + uv0.y * ch);
                    uv1 = ImVec2(cu0 + uv1.x * cw, cv0 + uv1.y * ch);
                }
            }

            dl->AddImageQuad((ImTextureRef)(intptr_t)tex.glId, a, b, d, e,
                             ImVec2(uv0.x, uv0.y), ImVec2(uv1.x, uv0.y),
                             ImVec2(uv1.x, uv1.y), ImVec2(uv0.x, uv1.y), tint);
        }
        else
        {
            dl->AddCircleFilled(ImVec2(px, py), half, tint);
        }
    }
}

// ===========================================================================
// Preview rendering
// ===========================================================================

void PanelGui::drawWidget(ImDrawList* dl, const GuiWidget& w,
                          ImVec2 parentRefPos, ImVec2 parentSize,
                          const GuiAffine& accWorld, float accOpacity)
{
    if (!w.visible) return;

    // Everything emitted from here until the end of this call belongs to this
    // widget's subtree, so its own rotation/scale/shear can be baked in after.
    const int vtxBegin = dl->VtxBuffer.Size;

    const float scale = previewScale;
    ImVec2 refPos, refSize;
    widgetRefRect(w, parentRefPos, parentSize, refPos, refSize);
    const ImVec2 p0 = refToScreen(refPos);
    const ImVec2 p1 = refToScreen(ImVec2(refPos.x + refSize.x, refPos.y + refSize.y));

    // Rotation/scale/shear pivot the widget rectangle about its own centre; the
    // accumulated transform lets clip rects stay in sync with the geometry.
    const ImVec2 pivot((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
    const bool transformed = hasGuiTransform(w) || !isIdentityXf(accWorld);
    const GuiAffine ownXf = accWorld.compose(
        GuiAffine::fromTransform(pivot, w.scale, w.rotation, w.shearX, w.shearY,
                                 w.tiltX, w.tiltY, w.tiltZ));
    const float alpha = ImClamp(accOpacity * ImClamp(w.opacity, 0.0f, 1.0f), 0.0f, 1.0f);

    // Editor canvas has no cinematic override map: the flipbook runs purely on
    // the preview clock (time-based).
    float flipCrop[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    const bool hasFlipCrop = guiResolveFlipbookCrop(w, false, 0.0f, previewClockTime, flipCrop);

    const float cr = w.cornerRadius * scale;
    const float bw = ImMax(1.0f, w.borderWidth * scale);

    // Resolve the active Button state (disabled/hover/pressed style) for the preview.
    const GuiButtonStateStyle* btnState = nullptr;
    if (w.type == GuiWidgetType::Button)
    {
        bool btnHovered = false;
        bool btnPressed = false;
        if (!w.enabled)
        {
            if (w.disabledStyle.enabled) btnState = &w.disabledStyle;
        }
        else
        {
            const ImVec2 localMouse = ownXf.inverse().transform(ImGui::GetMousePos());
            btnHovered = w.interactable && alpha > 0.001f &&
                         localMouse.x >= p0.x && localMouse.x <= p1.x &&
                         localMouse.y >= p0.y && localMouse.y <= p1.y;
            btnPressed = btnHovered && ImGui::IsMouseDown(ImGuiMouseButton_Left);
            if (btnPressed && w.pressedStyle.enabled) btnState = &w.pressedStyle;
            else if (btnHovered && w.hoverStyle.enabled) btnState = &w.hoverStyle;
        }

        // Editor preview: play hover/pressed audio once per state entry. The
        // state still updates while the preview is not hovered so leaving and
        // re-entering a button retriggers the sound.
        const bool active = manager && ImGui::IsWindowHovered();
        const bool hoverNow = active && btnHovered;
        const bool pressNow = active && btnPressed;
        auto itAudio = previewButtonAudioState.find(w.id);
        const bool prevHover = itAudio != previewButtonAudioState.end() && (itAudio->second & 1);
        const bool prevPress = itAudio != previewButtonAudioState.end() && (itAudio->second & 2);
        if (hoverNow && !prevHover && !w.hoverAudioUuid.empty())
            manager->playUiSound(w.hoverAudioUuid);
        if (pressNow && !prevPress && !w.pressedAudioUuid.empty())
            manager->playUiSound(w.pressedAudioUuid);
        const unsigned char audioSt = (hoverNow ? 1 : 0) | (pressNow ? 2 : 0);
        if (audioSt) previewButtonAudioState[w.id] = audioSt;
        else previewButtonAudioState.erase(w.id);
    }
    const float* activeColor       = btnState ? btnState->color       : w.color;
    const float* activeBorderColor = btnState ? btnState->borderColor : w.borderColor;
    const ImU32 bgCol     = colorU32(activeColor);
    const ImU32 borderCol = colorU32(activeBorderColor);
    const ImU32 textCol   = colorU32(btnState ? btnState->textColor : w.textColor);

    const std::string& activeTextureUuid      = btnState ? btnState->textureUuid      : w.textureUuid;
    const GuiImageFit  activeImageFit         = btnState ? btnState->imageFit         : w.imageFit;
    const bool         activeImageCropEnabled = btnState ? btnState->imageCropEnabled : w.imageCropEnabled;
    const float*       activeImageCropRect    = btnState ? btnState->imageCropRect    : w.imageCropRect;

    // Images keep their source colours but honour the widget colour's alpha, so
    // the Image/Button "Color" alpha acts as an opacity control. Panel skin
    // images stay opaque because a Panel's fill alpha controls only its solid
    // background (and transparent root panels are common).
    const ImU32 imageTint = (w.type == GuiWidgetType::Panel)
        ? IM_COL32(255, 255, 255, 255)
        : IM_COL32(255, 255, 255,
                   (int)(ImClamp(activeColor[3], 0.0f, 1.0f) * 255.0f + 0.5f));

    const float fontPx = ImMax(1.0f, w.fontSize * scale);
    const float fscale = fontPx / ImGui::GetFontSize();
    const float pad    = ImMax(2.0f, 6.0f * scale);

    // Text style (normal fields, or the active Button state's overrides).
    GuiTextRenderStyle textStyle;
    textStyle.font = resolveGuiFont(btnState ? btnState->textFont : w.textFont);
    textStyle.color = textCol;
    textStyle.borderColor = colorU32(btnState ? btnState->textBorderColor : w.textBorderColor);
    textStyle.borderSize = (btnState ? btnState->textBorderSize : w.textBorderSize) * scale;
    const float* textOff = btnState ? btnState->textOffset : w.textOffset;
    textStyle.offset = ImVec2(textOff[0] * scale, textOff[1] * scale);
    textStyle.bold = btnState ? btnState->textBold : w.textBold;
    textStyle.italic = btnState ? btnState->textItalic : w.textItalic;
    textStyle.underline = btnState ? btnState->textUnderline : w.textUnderline;
    textStyle.strikethrough = btnState ? btnState->textStrikethrough : w.textStrikethrough;
    const GuiTextEffects& fx = btnState ? btnState->textEffects : w.textEffects;
    textStyle.glow = fx.glow;
    textStyle.glowColor = colorU32(fx.glowColor);
    textStyle.glowSize = fx.glowSize * scale;
    textStyle.dropShadow = fx.dropShadow;
    textStyle.shadowColor = colorU32(fx.shadowColor);
    textStyle.shadowOffset = ImVec2(fx.shadowOffset[0] * scale, fx.shadowOffset[1] * scale);
    textStyle.emboss = fx.emboss;

    auto textSize = [&](const std::string& s) -> ImVec2
    {
        ImVec2 ts = ImGui::CalcTextSize(s.c_str());
        return ImVec2(ts.x * fscale, ts.y * fscale);
    };

    auto drawTextAligned = [&](const std::string& s, ImU32 col)
    {
        GuiTextRenderStyle st = textStyle;
        st.color = col;
        guiDrawAlignedText(dl, p0, p1, pad, w.textAlign, s, fontPx, st);
    };

    auto drawSolid = [&]()
    {
        if (w.fillBackground)
            dl->AddRectFilled(p0, p1, bgCol, cr);
        if (w.showBorder)
            dl->AddRect(p0, p1, borderCol, cr, 0, bw);
    };

    // Draws the widget's texture (when one is assigned) fitted inside p0..p1
    // according to the widget's image fit mode. Returns true when a texture was
    // actually drawn.
    auto drawTextureFitted = [&]() -> bool
    {
        if (activeTextureUuid.empty())
            return false;
        GuiTextureInfo tex = resolveWidgetTexture(activeTextureUuid);
        if (tex.glId == 0)
            return false;

        // Cover / None can overflow the widget — clip to its rect.
        ImVec2 cmin, cmax;
        guiClipRect(p0, p1, ownXf, transformed, cmin, cmax);
        const bool cropEnabled = hasFlipCrop ? true : activeImageCropEnabled;
        const float* cropRect = hasFlipCrop ? flipCrop : activeImageCropRect;
        drawGuiImageFitted(dl, tex.glId, tex.size, p0, p1, activeImageFit,
                           cropEnabled, cropRect, imageTint, &cmin, &cmax);
        return true;
    };

    // Draws a placeholder "image" (checkerboard-ish cross + label).
    auto drawImagePlaceholder = [&](const char* label)
    {
        if (w.fillBackground) dl->AddRectFilled(p0, p1, bgCol, cr);
        if (w.showBorder)     dl->AddRect(p0, p1, borderCol, cr, 0, bw);
        dl->AddLine(ImVec2(p0.x, p0.y), ImVec2(p1.x, p1.y), IM_COL32(255,255,255,40), ImMax(1.0f, scale));
        dl->AddLine(ImVec2(p0.x, p1.y), ImVec2(p1.x, p0.y), IM_COL32(255,255,255,40), ImMax(1.0f, scale));
        if (w.imageMode == GuiImageMode::Sliced)
        {
            float sl = w.sliceLeft * scale, sr = w.sliceRight * scale;
            float st = w.sliceTop  * scale, sb = w.sliceBottom * scale;
            ImU32 guide = IM_COL32(255, 220, 120, 90);
            dl->AddLine(ImVec2(p0.x + sl, p0.y), ImVec2(p0.x + sl, p1.y), guide);
            dl->AddLine(ImVec2(p1.x - sr, p0.y), ImVec2(p1.x - sr, p1.y), guide);
            dl->AddLine(ImVec2(p0.x, p0.y + st), ImVec2(p1.x, p0.y + st), guide);
            dl->AddLine(ImVec2(p0.x, p1.y - sb), ImVec2(p1.x, p1.y - sb), guide);
        }
        std::string lbl = label;
        if (!w.textureUuid.empty()) lbl += " (" + w.textureUuid.substr(0, 8) + ")";
        ImVec2 ts = textSize(lbl);
        dl->AddText(NULL, ImMax(1.0f, 13.0f * scale),
                    ImVec2(p0.x + ((p1.x - p0.x) - ts.x) * 0.5f,
                           p0.y + ((p1.y - p0.y) - ts.y) * 0.5f),
                    IM_COL32(255,255,255,140), lbl.c_str());
    };

    switch (w.type)
    {
        case GuiWidgetType::Text:
        {
            if (w.fillBackground) dl->AddRectFilled(p0, p1, bgCol, cr);
            if (w.showBorder)     dl->AddRect(p0, p1, borderCol, cr, 0, bw);
            drawTextAligned(w.text, textCol);
            break;
        }
        case GuiWidgetType::Button:
        {
            drawSolid();
            drawTextureFitted();
            drawTextAligned(w.text, textCol);
            break;
        }
        case GuiWidgetType::Panel:
        {
            drawSolid();
            // Optional background image (textureUuid) fitted over the fill.
            drawTextureFitted();
            // Border and corner skin images drawn around the edges.
            drawGuiPanelBorderImages(dl, w, p0, p1, scale, imageTint,
                                     [&](const std::string& u) { return resolveWidgetTexture(u); });
            if (w.showCorners)
            {
                float sl = w.sliceLeft * scale, sr = w.sliceRight * scale;
                float st = w.sliceTop  * scale, sb = w.sliceBottom * scale;
                ImU32 cc = IM_COL32(255, 200, 80, 170);
                float t = ImMax(1.0f, 1.5f * scale);
                // Top-left
                dl->AddLine(ImVec2(p0.x, p0.y), ImVec2(p0.x + sl, p0.y), cc, t);
                dl->AddLine(ImVec2(p0.x, p0.y), ImVec2(p0.x, p0.y + st), cc, t);
                // Top-right
                dl->AddLine(ImVec2(p1.x - sr, p0.y), ImVec2(p1.x, p0.y), cc, t);
                dl->AddLine(ImVec2(p1.x, p0.y), ImVec2(p1.x, p0.y + st), cc, t);
                // Bottom-left
                dl->AddLine(ImVec2(p0.x, p1.y - sb), ImVec2(p0.x, p1.y), cc, t);
                dl->AddLine(ImVec2(p0.x, p1.y), ImVec2(p0.x + sl, p1.y), cc, t);
                // Bottom-right
                dl->AddLine(ImVec2(p1.x - sr, p1.y), ImVec2(p1.x, p1.y), cc, t);
                dl->AddLine(ImVec2(p1.x, p1.y - sb), ImVec2(p1.x, p1.y), cc, t);
            }
            break;
        }
        case GuiWidgetType::Image:
        {
            if (!drawTextureFitted())
                drawImagePlaceholder("Image");
            break;
        }
        case GuiWidgetType::Spacer:
        {
            ImU32 col = IM_COL32(140, 140, 150, 70);
            const float dash = ImMax(3.0f, 6.0f * scale);
            auto dashedLine = [&](ImVec2 a, ImVec2 b)
            {
                float len = (b.x - a.x) + (b.y - a.y);
                float step = dash * 2.0f;
                for (float t = 0; t < len; t += step)
                {
                    float e = ImMin(t + dash, len);
                    ImVec2 s = a, u = a;
                    if (a.y == b.y) { s.x = a.x + t; u.x = a.x + e; }
                    else            { s.y = a.y + t; u.y = a.y + e; }
                    dl->AddLine(s, u, col, ImMax(1.0f, scale));
                }
            };
            dashedLine(ImVec2(p0.x, p0.y), ImVec2(p1.x, p0.y));
            dashedLine(ImVec2(p0.x, p1.y), ImVec2(p1.x, p1.y));
            dashedLine(ImVec2(p0.x, p0.y), ImVec2(p0.x, p1.y));
            dashedLine(ImVec2(p1.x, p0.y), ImVec2(p1.x, p1.y));
            ImVec2 ts = textSize("Spacer");
            dl->AddText(NULL, ImMax(1.0f, 12.0f * scale),
                        ImVec2(p0.x + ((p1.x - p0.x) - ts.x) * 0.5f,
                               p0.y + ((p1.y - p0.y) - ts.y) * 0.5f),
                        IM_COL32(170,170,180,160), "Spacer");
            break;
        }
        case GuiWidgetType::Line:
        {
            ImU32 c = colorU32(w.color);
            if (w.vertical)
            {
                float cx = (p0.x + p1.x) * 0.5f;
                // Thickness is the resolved width so a horizontally stretched
                // line keeps its authored thickness.
                float t = ImMax(1.0f, p1.x - p0.x);
                dl->AddRectFilled(ImVec2(cx - t * 0.5f, p0.y), ImVec2(cx + t * 0.5f, p1.y), c);
            }
            else
            {
                float cy = (p0.y + p1.y) * 0.5f;
                float t = ImMax(1.0f, p1.y - p0.y);
                dl->AddRectFilled(ImVec2(p0.x, cy - t * 0.5f), ImVec2(p1.x, cy + t * 0.5f), c);
            }
            break;
        }
        case GuiWidgetType::ScrollView:
        {
            drawSolid();
            bool vert = (w.scrollDirection == GuiScrollDirection::Vertical ||
                         w.scrollDirection == GuiScrollDirection::Both);
            bool horz = (w.scrollDirection == GuiScrollDirection::Horizontal ||
                         w.scrollDirection == GuiScrollDirection::Both);
            if (w.showScrollbar && vert)
            {
                float gw = ImMax(4.0f, 7.0f * scale);
                dl->AddRectFilled(ImVec2(p1.x - gw, p0.y), ImVec2(p1.x, p1.y), IM_COL32(0,0,0,90));
                float hs = (p1.y - p0.y) * 0.35f;
                float hy = p0.y + ((p1.y - p0.y) - hs) * ImClamp(w.scrollPosition, 0.0f, 1.0f);
                dl->AddRectFilled(ImVec2(p1.x - gw, hy), ImVec2(p1.x, hy + hs), IM_COL32(160,160,170,200), 3.0f);
            }
            if (w.showScrollbar && horz)
            {
                float gh = ImMax(4.0f, 7.0f * scale);
                dl->AddRectFilled(ImVec2(p0.x, p1.y - gh), ImVec2(p1.x, p1.y), IM_COL32(0,0,0,90));
                float ws = (p1.x - p0.x) * 0.35f;
                float wx = p0.x + ((p1.x - p0.x) - ws) * ImClamp(w.scrollPosition, 0.0f, 1.0f);
                dl->AddRectFilled(ImVec2(wx, p1.y - gh), ImVec2(wx + ws, p1.y), IM_COL32(160,160,170,200), 3.0f);
            }
            break;
        }
        case GuiWidgetType::ProgressBar:
        {
            float frac = (w.maxValue > w.minValue)
                             ? (w.value - w.minValue) / (w.maxValue - w.minValue) : 0.0f;
            frac = ImClamp(frac, 0.0f, 1.0f);
            dl->AddRectFilled(p0, p1, IM_COL32(40,40,48,255), cr);
            ImVec2 fillMax(p0.x + (p1.x - p0.x) * frac, p1.y);
            dl->AddRectFilled(p0, fillMax, colorU32(w.color), cr);
            if (w.showBorder) dl->AddRect(p0, p1, borderCol, cr, 0, bw);
            char buf[32]; snprintf(buf, sizeof(buf), "%d%%", (int)(frac * 100.0f + 0.5f));
            ImVec2 ts = textSize(buf);
            dl->AddText(NULL, fontPx, ImVec2(p0.x + ((p1.x - p0.x) - ts.x) * 0.5f,
                                             p0.y + ((p1.y - p0.y) - ts.y) * 0.5f),
                        textCol, buf);
            break;
        }
        case GuiWidgetType::Toggle:
        {
            float r = (p1.y - p0.y) * 0.5f;
            ImU32 track = w.checked ? colorU32(w.color) : IM_COL32(70,70,78,255);
            dl->AddRectFilled(p0, p1, track, r);
            float kr = ImMax(2.0f, r - 2.0f * scale);
            float kx = w.checked ? (p1.x - r) : (p0.x + r);
            dl->AddCircleFilled(ImVec2(kx, (p0.y + p1.y) * 0.5f), kr, IM_COL32(240,240,240,255));
            break;
        }
        case GuiWidgetType::Slider:
        {
            float frac = (w.maxValue > w.minValue)
                             ? (w.value - w.minValue) / (w.maxValue - w.minValue) : 0.0f;
            frac = ImClamp(frac, 0.0f, 1.0f);
            float cy = (p0.y + p1.y) * 0.5f;
            float th = ImMax(2.0f, 6.0f * scale);
            dl->AddRectFilled(ImVec2(p0.x, cy - th * 0.5f), ImVec2(p1.x, cy + th * 0.5f),
                              IM_COL32(45,45,52,255), th * 0.5f);
            float hx = p0.x + (p1.x - p0.x) * frac;
            dl->AddRectFilled(ImVec2(p0.x, cy - th * 0.5f), ImVec2(hx, cy + th * 0.5f),
                              colorU32(w.color), th * 0.5f);
            float kr = ImMax(4.0f, 8.0f * scale);
            dl->AddCircleFilled(ImVec2(hx, cy), kr, IM_COL32(235,235,240,255));
            break;
        }
        case GuiWidgetType::InputField:
        {
            drawSolid();
            drawTextAligned(w.text, textCol);
            break;
        }

        case GuiWidgetType::Particle:
        {
            // Optional background/border (off by default for Particle widgets).
            drawSolid();
            const std::vector<kParticle>* emitters = manager
                ? resolveGuiParticleAsset(manager, w.particleAssetUuid) : nullptr;
            if (emitters && !emitters->empty())
            {
                const GuiRenderClock clock{ previewClockTime, previewDeltaTime };
                const uint64_t layoutHash = !layout.uuid.empty()
                    ? (uint64_t)std::hash<std::string>{}(layout.uuid)
                    : (uint64_t)(uintptr_t)&layout;
                const uint64_t key = (layoutHash ^ 0xD1B54A32D192ED03ULL) ^
                                     ((uint64_t)(uint32_t)w.id * 0x9E3779B97F4A7C15ULL);
                GuiTextureResolver texRes;
                if (manager)
                    texRes = [this](const std::string& u) { return resolveWidgetTexture(u); };
                uiPaintParticles(dl, w, p0, p1, scale, scale, emitters, key, &texRes, &clock);
            }
            else
            {
                drawImagePlaceholder("Particle");
            }
            break;
        }
    }

    // Children are rendered as separate globally-sorted items by drawPreview().
    // Apply this widget's full accumulated transform (its own rotation/scale/shear
    // composed with ancestor transforms) to the geometry emitted above.
    if (transformed)
        transformDrawVerticesAffine(dl, vtxBegin, dl->VtxBuffer.Size, ownXf);
    // The opacity override fades this widget's own visuals; children receive the
    // accumulated opacity from drawPreview() and fade with it.
    if (alpha < 0.9999f)
        applyVertexOpacity(dl, vtxBegin, dl->VtxBuffer.Size, alpha);
}

int PanelGui::hitTestWidgets(const GuiWidget& w, ImVec2 parentRefPos, ImVec2 parentSize,
                             ImVec2 mouse, const GuiAffine& accWorld) const
{
    if (!w.visible) return -1;

    ImVec2 refPos, refSize;
    widgetRefRect(w, parentRefPos, parentSize, refPos, refSize);
    const ImVec2 p0 = refToScreen(refPos);
    const ImVec2 p1 = refToScreen(ImVec2(refPos.x + refSize.x, refPos.y + refSize.y));

    // Mirror the draw path: this widget's own rotation/scale/shear/tilt is applied
    // about the rect centre, on top of the transform inherited from its ancestors.
    const ImVec2 pivot((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
    const GuiAffine ownXf = accWorld.compose(
        GuiAffine::fromTransform(pivot, w.scale, w.rotation, w.shearX, w.shearY,
                                 w.tiltX, w.tiltY, w.tiltZ));

    // Higher-order children render in front, so test them first.
    const std::vector<int> kids = sortedByDrawOrder(layout, w.children);
    for (auto it = kids.rbegin(); it != kids.rend(); ++it)
    {
        if (const GuiWidget* child = layout.findWidget(*it))
        {
            int hit = hitTestWidgets(*child, refPos, refSize, mouse, ownXf);
            if (hit >= 0) return hit;
        }
    }

    // Map the mouse back into the widget's untransformed rect before testing.
    const ImVec2 localMouse = ownXf.inverse().transform(mouse);
    if (localMouse.x >= p0.x && localMouse.x <= p1.x &&
        localMouse.y >= p0.y && localMouse.y <= p1.y)
        return w.id;
    return -1;
}

void PanelGui::drawPreview()
{
    // Clock driving time-based widget animation in the editor canvas.
    previewClockTime = (float)ImGui::GetTime();
    previewDeltaTime = ImGui::GetIO().DeltaTime;

    ImGui::BeginChild("##guipreview", ImVec2(0.0f, 0.0f), true);

    ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.x < 1.0f) avail.x = 1.0f;
    if (avail.y < 1.0f) avail.y = 1.0f;

    ImVec2 canvasPos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##guicanvas", avail,
                           ImGuiButtonFlags_MouseButtonLeft |
                           ImGuiButtonFlags_MouseButtonRight |
                           ImGuiButtonFlags_MouseButtonMiddle);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // Backdrop behind the reference canvas.
    dl->AddRectFilled(canvasPos, ImVec2(canvasPos.x + avail.x, canvasPos.y + avail.y),
                      IM_COL32(26, 26, 30, 255));

    // Fit the reference resolution into the available area, then apply user zoom.
    const float pad = 36.0f;
    float fit = ImMin((avail.x - pad * 2.0f) / (float)layout.canvasWidth,
                      (avail.y - pad * 2.0f) / (float)layout.canvasHeight);
    if (fit <= 0.0f) fit = 0.0001f;
    previewScale = fit * canvasZoom;

    ImVec2 canvasSize(layout.canvasWidth * previewScale, layout.canvasHeight * previewScale);
    previewOrigin = ImVec2(canvasPos.x + (avail.x - canvasSize.x) * 0.5f + canvasOffset.x,
                           canvasPos.y + (avail.y - canvasSize.y) * 0.5f + canvasOffset.y);
    ImVec2 canvasEnd(previewOrigin.x + canvasSize.x, previewOrigin.y + canvasSize.y);

    // Canvas background + grid.
    dl->AddRectFilled(previewOrigin, canvasEnd, colorU32(layout.canvasColor));
    if (layout.showCanvasGrid)
    {
        ImU32 gcol = IM_COL32(255, 255, 255, 14);
        for (int i = 1; i < 12; ++i)
        {
            float x = previewOrigin.x + canvasSize.x * (i / 12.0f);
            float y = previewOrigin.y + canvasSize.y * (i / 12.0f);
            dl->AddLine(ImVec2(x, previewOrigin.y), ImVec2(x, canvasEnd.y), gcol);
            dl->AddLine(ImVec2(previewOrigin.x, y), ImVec2(canvasEnd.x, y), gcol);
        }
    }
    dl->AddRect(previewOrigin, canvasEnd, IM_COL32(95, 95, 105, 255), 0, 0, 2.0f);

    // Collect every visible widget with resolved geometry, inherited clip and
    // accumulated transform, then draw globally ordered by widget order.
    const ImVec2 rootParentPos(0.0f, 0.0f);
    const ImVec2 rootParentSize((float)layout.canvasWidth, (float)layout.canvasHeight);

    struct PreviewDrawItem
    {
        const GuiWidget* w = nullptr;
        ImVec2 parentRefPos = ImVec2(0.0f, 0.0f);
        ImVec2 parentSize = ImVec2(0.0f, 0.0f);
        ImVec2 p0 = ImVec2(0.0f, 0.0f);
        ImVec2 p1 = ImVec2(0.0f, 0.0f);
        GuiAffine accWorld;
        GuiAffine ownXf;
        float accOpacity = 1.0f;
        bool transformed = false;
        bool hasClip = false;
        ImVec2 clipMin = ImVec2(0.0f, 0.0f);
        ImVec2 clipMax = ImVec2(0.0f, 0.0f);
        int preIndex = 0;
    };
    std::vector<PreviewDrawItem> drawItems;
    int preIndex = 0;
    std::function<void(const GuiWidget&, ImVec2, ImVec2, const GuiAffine&, float,
                       bool, ImVec2, ImVec2)> collectItems;
    collectItems = [&](const GuiWidget& w, ImVec2 parentRefPos, ImVec2 parentSize,
                       const GuiAffine& accWorld, float accOpacity,
                       bool hasClip, ImVec2 clipMin, ImVec2 clipMax)
    {
        if (!w.visible) return;
        ImVec2 refPos, refSize;
        widgetRefRect(w, parentRefPos, parentSize, refPos, refSize);
        const ImVec2 p0 = refToScreen(refPos);
        const ImVec2 p1 = refToScreen(ImVec2(refPos.x + refSize.x, refPos.y + refSize.y));
        const ImVec2 pivot((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
        const bool transformed = hasGuiTransform(w) || !isIdentityXf(accWorld);
        const GuiAffine ownXf = accWorld.compose(
            GuiAffine::fromTransform(pivot, w.scale, w.rotation, w.shearX, w.shearY,
                                     w.tiltX, w.tiltY, w.tiltZ));
        const float effOpacity =
            ImClamp(accOpacity * ImClamp(w.opacity, 0.0f, 1.0f), 0.0f, 1.0f);

        PreviewDrawItem item;
        item.w = &w;
        item.parentRefPos = parentRefPos;
        item.parentSize = parentSize;
        item.p0 = p0; item.p1 = p1;
        item.accWorld = accWorld;
        item.ownXf = ownXf;
        item.accOpacity = accOpacity;
        item.transformed = transformed;
        item.hasClip = hasClip;
        item.clipMin = clipMin; item.clipMax = clipMax;
        item.preIndex = preIndex++;
        drawItems.push_back(item);

        // Scroll views clip their descendants (their own visuals stay unclipped).
        bool childClip = hasClip;
        ImVec2 cmin = clipMin, cmax = clipMax;
        if (w.type == GuiWidgetType::ScrollView)
        {
            ImVec2 smin, smax;
            guiClipRect(p0, p1, ownXf, transformed, smin, smax);
            if (childClip)
            {
                cmin.x = ImMax(cmin.x, smin.x); cmin.y = ImMax(cmin.y, smin.y);
                cmax.x = ImMin(cmax.x, smax.x); cmax.y = ImMin(cmax.y, smax.y);
            }
            else
            {
                cmin = smin; cmax = smax;
            }
            childClip = true;
        }
        ImVec2 childParentPos = refPos;
        if (w.type == GuiWidgetType::ScrollView)
        {
            if (w.scrollDirection != GuiScrollDirection::Horizontal)
                childParentPos.y -= w.scrollPosition * refSize.y * 0.5f;
            if (w.scrollDirection != GuiScrollDirection::Vertical)
                childParentPos.x -= w.scrollPosition * refSize.x * 0.5f;
        }
        for (int cid : w.children)
            if (const GuiWidget* child = layout.findWidget(cid))
                collectItems(*child, childParentPos, refSize,
                             ownXf, effOpacity, childClip, cmin, cmax);
    };
    for (int rid : layout.rootIds())
        if (const GuiWidget* w = layout.findWidget(rid))
            collectItems(*w, rootParentPos, rootParentSize, GuiAffine{}, 1.0f, false,
                         ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f));

    // Global draw order: higher order renders later (in front). Equal order
    // keeps hierarchy pre-order position as the tie-breaker.
    std::stable_sort(drawItems.begin(), drawItems.end(),
        [](const PreviewDrawItem& a, const PreviewDrawItem& b)
        {
            if (a.w->order != b.w->order) return a.w->order < b.w->order;
            return a.preIndex < b.preIndex;
        });

    for (const PreviewDrawItem& item : drawItems)
    {
        if (item.hasClip) dl->PushClipRect(item.clipMin, item.clipMax, true);
        drawWidget(dl, *item.w, item.parentRefPos, item.parentSize,
                   item.accWorld, item.accOpacity);
        if (item.hasClip) dl->PopClipRect();
    }

    // Editor-only selection outline drawn on top after all widgets.
    if (selectedWidget >= 0)
    {
        for (const PreviewDrawItem& item : drawItems)
        {
            if (item.w->id != selectedWidget) continue;
            if (item.hasClip) dl->PushClipRect(item.clipMin, item.clipMax, true);
            const int vb = dl->VtxBuffer.Size;
            const float cr = item.w->cornerRadius * previewScale;
            dl->AddRect(ImVec2(item.p0.x - 2.0f, item.p0.y - 2.0f),
                        ImVec2(item.p1.x + 2.0f, item.p1.y + 2.0f),
                        IM_COL32(255, 170, 40, 255), cr, 0, 2.0f);
            if (item.transformed)
                transformDrawVerticesAffine(dl, vb, dl->VtxBuffer.Size, item.ownXf);
            if (item.hasClip) dl->PopClipRect();
            break;
        }
    }

    // ---- Interaction -----------------------------------------------------
    bool hovered = ImGui::IsItemHovered();
    ImVec2 mouse = ImGui::GetIO().MousePos;
    ImVec2 mdelta = ImGui::GetIO().MouseDelta;
    bool ctrl = ImGui::GetIO().KeyCtrl;

    // Pan with middle or right mouse button.
    if (ImGui::IsItemActive() &&
        (ImGui::IsMouseDragging(ImGuiMouseButton_Middle) ||
         ImGui::IsMouseDragging(ImGuiMouseButton_Right)))
    {
        canvasOffset.x += mdelta.x;
        canvasOffset.y += mdelta.y;
    }

    // Zoom with the wheel while hovering.
    if (hovered)
    {
        float wheel = ImGui::GetIO().MouseWheel;
        if (wheel != 0.0f)
            canvasZoom = ImClamp(canvasZoom * (1.0f + wheel * 0.12f), 0.1f, 8.0f);
    }

    // Pick the frontmost widget under the cursor using the same global order.
    int hit = -1;
    if (hovered)
    {
        for (auto it = drawItems.rbegin(); it != drawItems.rend(); ++it)
        {
            if (it->hasClip &&
                (mouse.x < it->clipMin.x || mouse.x > it->clipMax.x ||
                 mouse.y < it->clipMin.y || mouse.y > it->clipMax.y))
                continue;
            const ImVec2 local = it->ownXf.inverse().transform(mouse);
            if (local.x >= it->p0.x && local.x <= it->p1.x &&
                local.y >= it->p0.y && local.y <= it->p1.y)
            {
                hit = it->w->id;
                break;
            }
        }
    }

    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    {
        selectedWidget = hit;
        isDraggingWidget = false;
        if (hit >= 0)
            if (const GuiWidget* hw = layout.findWidget(hit))
                isDraggingWidget = hw->interactable;
    }

    // Drag the selected widget to reposition it.
    if (isDraggingWidget && selectedWidget >= 0 &&
        ImGui::IsMouseDragging(ImGuiMouseButton_Left))
    {
        if (GuiWidget* w = layout.findWidget(selectedWidget))
        {
            float s = (previewScale > 0.0f) ? previewScale : 1.0f;
            const float dx = mdelta.x / s;
            const float dy = mdelta.y / s;
            // A stretched axis has no free position: dragging it edits the
            // leading edge offset so the trailing edge stays put.
            if (guiAnchorStretchX(w->anchor)) w->offsetLeft += dx;
            else                              w->x += dx;
            if (guiAnchorStretchY(w->anchor)) w->offsetTop += dy;
            else                              w->y += dy;
            layout.dirty = true;
        }
    }
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        isDraggingWidget = false;

    // Ctrl+click on empty space deselects; double-click empty space re-fits.
    if (hovered && ctrl && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && hit < 0)
        selectedWidget = -1;

    // Overlay hint (bottom-left corner of the preview).
    char info[128];
    snprintf(info, sizeof(info), "%dx%d  |  zoom %.0f%%", layout.canvasWidth,
             layout.canvasHeight, canvasZoom * fit * 100.0f);
    dl->AddText(ImVec2(canvasPos.x + 8.0f, canvasPos.y + avail.y - 20.0f),
                IM_COL32(150, 150, 160, 200), info);

    ImGui::EndChild();
}

// ===========================================================================
// Hierarchy panel
// ===========================================================================

static bool subtreeMatches(const GuiLayout& lay, const GuiWidget& w, const std::string& q)
{
    if (containsCI(w.name, q)) return true;
    for (int c : w.children)
        if (const GuiWidget* cw = lay.findWidget(c))
            if (subtreeMatches(lay, *cw, q)) return true;
    return false;
}

/** @brief True when @p id is @p ancestorId itself or lives inside its subtree. */
static bool isWidgetInSubtree(const GuiLayout& lay, int ancestorId, int id)
{
    if (ancestorId == id) return true;
    const GuiWidget* a = lay.findWidget(ancestorId);
    if (!a) return false;
    std::vector<int> stack = a->children;
    while (!stack.empty())
    {
        int cur = stack.back();
        stack.pop_back();
        if (cur == id) return true;
        if (const GuiWidget* n = lay.findWidget(cur))
            stack.insert(stack.end(), n->children.begin(), n->children.end());
    }
    return false;
}

void PanelGui::drawHierarchyNode(int id, int depth)
{
    GuiWidget* w = layout.findWidget(id);
    if (!w) return;

    const std::string q = searchBuf;
    if (!q.empty() && !subtreeMatches(layout, *w, q))
        return;

    ImGui::PushID(id);

    // Latch whether the node is a leaf before any drag-drop delivery mutates
    // children this frame, so the tree push/pop stays balanced.
    const bool isLeafNode = w->children.empty();

    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow |
                               ImGuiTreeNodeFlags_SpanAvailWidth |
                               ImGuiTreeNodeFlags_DefaultOpen |
                               ImGuiTreeNodeFlags_FramePadding |
                               ImGuiTreeNodeFlags_AllowOverlap;
    if (isLeafNode)
        flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
    if (selectedWidget == id)
        flags |= ImGuiTreeNodeFlags_Selected;

    std::string label = w->name;
    if (!w->visible) label += "  (hidden)";

    if (!w->visible) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
    bool open = ImGui::TreeNodeEx("##node", flags, "%s", label.c_str());
    if (!w->visible) ImGui::PopStyleColor();

    bool clicked = ImGui::IsItemClicked();
    bool toggled = ImGui::IsItemToggledOpen();

    // Defer selection to mouse release so starting a drag never changes the
    // selection or the Inspector.
    if (clicked && !toggled)
        pendingWidgetClick = id;

    // Drag source: every widget (including root-level ones) can be dragged onto
    // another widget to become its child, or to empty space to become a root.
    if (ImGui::BeginDragDropSource())
    {
        pendingWidgetClick = -1;
        ImGui::SetDragDropPayload("GUI_WIDGET", &id, sizeof(int));
        ImGui::TextUnformatted(w->name.c_str());
        ImGui::EndDragDropSource();
    }

    // Drop target: dropping onto any row makes the dragged widget a child of
    // that widget (appended to its children).
    if (ImGui::BeginDragDropTarget())
    {
        const ImGuiDragDropFlags hoverFlags =
            ImGuiDragDropFlags_AcceptBeforeDelivery |
            ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
        if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("GUI_WIDGET", hoverFlags))
        {
            const int draggedId = *(const int*)p->Data;
            const bool valid = draggedId != id &&
                               layout.findWidget(draggedId) != nullptr &&
                               !isWidgetInSubtree(layout, draggedId, id);
            if (valid)
            {
                // Outline the whole row to signal "becomes a child of this widget".
                const ImU32 col = ImGui::GetColorU32(ImGuiCol_DragDropTarget);
                ImGui::GetForegroundDrawList()->AddRect(
                    ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                    col, 0.0f, 0, 2.0f);

                if (p->IsDelivery())
                {
                    if (layout.reparentWidget(draggedId, id))
                        layout.dirty = true;
                }
            }
        }
        ImGui::EndDragDropTarget();
    }

    // Context menu attached to the row.
    if (ImGui::BeginPopupContextItem("##nodectx"))
    {
        if (ImGui::MenuItem("Rename"))
        {
            renameTarget = id;
            copyToBuf(renameBuf, sizeof(renameBuf), w->name);
            openRenamePopup = true;
        }
        if (ImGui::MenuItem("Duplicate"))
        {
            GuiWidget copy = *w;
            copy.id = layout.newId();
            copy.children.clear();
            copy.name = uniqueName(w->name);
            if (copy.parentId >= 0)
                if (GuiWidget* parent = layout.findWidget(copy.parentId))
                    parent->children.push_back(copy.id);
            layout.widgets.push_back(copy);
            selectedWidget = copy.id;
            layout.dirty = true;
        }
        if (ImGui::MenuItem("Delete"))
        {
            int removing = id;
            if (selectedWidget == removing) selectedWidget = -1;
            ImGui::EndPopup();
            if (open && !isLeafNode) ImGui::TreePop();
            layout.removeWidget(removing);
            layout.dirty = true;
            ImGui::PopID();
            return;
        }
        if (guiWidgetTypeIsContainer(w->type) && ImGui::BeginMenu("Add Child"))
        {
            for (GuiWidgetType t : guiWidgetTypes())
                if (ImGui::MenuItem(guiWidgetTypeName(t)))
                {
                    int newId = layout.addWidget(t, id);
                    if (GuiWidget* nw = layout.findWidget(newId))
                        nw->name = uniqueName(guiWidgetTypeName(t));
                    selectedWidget = newId;
                    layout.dirty = true;
                }
            ImGui::EndMenu();
        }
        ImGui::EndPopup();
    }

    // Commit a plain click on release (a drag cancels the pending click).
    if (pendingWidgetClick == id)
    {
        if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        {
            if (ImGui::IsItemHovered())
                selectedWidget = id;
            pendingWidgetClick = -1;
        }
    }

    // Trailing delete button, right-aligned on the same row. Root widgets
    // (parentId < 0) represent the canvas-level layout and cannot be deleted
    // from the list, so they omit the button entirely.
    if (w->parentId >= 0)
    {
        const float bh = ImGui::GetFrameHeight();
        ImGui::SameLine(ImGui::GetContentRegionMax().x - bh);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
        if (ImGui::Button("x", ImVec2(bh, bh)))
        {
            int removing = id;
            if (selectedWidget == removing) selectedWidget = -1;
            ImGui::PopStyleVar(2);
            if (open && !isLeafNode) ImGui::TreePop();
            ImGui::PopID();
            layout.removeWidget(removing);
            layout.dirty = true;
            return;
        }
        ImGui::PopStyleVar(2);
    }

    if (open && !isLeafNode)
    {
        // Copy the child list: recursion may add/remove widgets.
        std::vector<int> kids = w->children;
        for (int c : kids)
            drawHierarchyNode(c, depth + 1);
        ImGui::TreePop();
    }

    ImGui::PopID();
}

void PanelGui::drawAddWidgetMenu()
{
    if (!ImGui::BeginPopup("##addwidgetpopup"))
        return;

    ImGui::TextDisabled("Add Widget");
    ImGui::Separator();
    for (GuiWidgetType t : guiWidgetTypes())
    {
        ImGui::PushID((int)t);
        if (ImGui::MenuItem(guiWidgetTypeName(t)))
            addWidget(t);
        ImGui::PopID();
    }
    ImGui::EndPopup();
}

void PanelGui::drawTexturePickerPopup()
{
    // Centered modal picker styled after the Inspector's "Select Texture" modal:
    // large thumbnail grid, search box, double-click to apply.
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(440, 500), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("Select Image##guitexturepick", nullptr))
        return;

    // Resolve the image slot that opened the picker.
    GuiWidget* w = layout.findWidget(texturePickerWidgetId);
    std::string* targetUuid = nullptr;
    if (w)
    {
        if (texturePickerSlot == 0)
            targetUuid = &w->textureUuid;
        else if (texturePickerSlot >= 1 && texturePickerSlot <= 4)
            targetUuid = &w->panelBorder[texturePickerSlot - 1].uuid;
        else if (texturePickerSlot >= 5 && texturePickerSlot <= 8)
            targetUuid = &w->panelCorner[texturePickerSlot - 5].uuid;
        else if (texturePickerSlot == 9)
            targetUuid = &w->hoverStyle.textureUuid;
        else if (texturePickerSlot == 10)
            targetUuid = &w->pressedStyle.textureUuid;
        else if (texturePickerSlot == 11)
            targetUuid = &w->disabledStyle.textureUuid;
    }
    if (!targetUuid)
    {
        ImGui::TextDisabled("No image slot selected.");
        if (ImGui::Button("Close"))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    if (ImGui::IsWindowAppearing())
    {
        texturePickerSelected = *targetUuid;
        ImGui::SetKeyboardFocusHere();
    }

    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##texsearch", "Search...", textureSearchBuf, sizeof(textureSearchBuf));

    bool doApply = false;
    bool doClear = false;

    if (!manager->projectOpened)
    {
        ImGui::TextDisabled("No project open.");
    }
    else
    {
        // Collect every project image whose import settings use the "GUI" image
        // type, optionally filtered by the search box, then sort by name so the
        // list order stays stable between frames.
        // The Particle widget's sprite slot accepts any project image (matching
        // the Particle editor's sprite list, where sprites are usually plain
        // "Texture" assets rather than GUI images).
        const bool anyImage = (w && w->type == GuiWidgetType::Particle && texturePickerSlot == 0);
        struct Entry { kString uuid; std::string name; };
        std::vector<Entry> entries;
        for (const auto& kv : manager->fileMap)
        {
            if (kv.second.type != "image")
                continue;
            if (!anyImage && !isGuiImageAsset(fs::path(manager->projectPath.c_str()), kv.first))
                continue;

            std::string name = fs::path(kv.second.path.c_str()).stem().string();
            if (!containsCI(name, textureSearchBuf))
                continue;
            entries.push_back({ kv.first, name });
        }
        std::sort(entries.begin(), entries.end(),
                  [](const Entry& a, const Entry& b) { return a.name < b.name; });

        // Scrollable thumbnail grid; leave room for the buttons row.
        float footer = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().WindowPadding.y;
        ImGui::BeginChild("##guitexgrid", ImVec2(0, -footer), true);
        {
            if (entries.empty())
            {
                ImGui::TextDisabled("No GUI images found");
                ImGui::TextWrapped("Set an image's Import Settings > Image Type to \"GUI\" to list it here.");
            }
            else
            {
                const float thumb = 72.0f;
                const float cellW = thumb + 12.0f;
                const float cellH = thumb + ImGui::GetTextLineHeightWithSpacing() + 6.0f;
                float availw = ImGui::GetContentRegionAvail().x;
                int cols = ImMax(1, (int)(availw / cellW));
                int col = 0;

                for (const auto& e : entries)
                {
                    ImGui::PushID(e.uuid.c_str());
                    const bool selected = (texturePickerSelected == e.uuid);
                    ImVec2 cur0 = ImGui::GetCursorScreenPos();

                    if (ImGui::Selectable("##cell", selected,
                                          ImGuiSelectableFlags_AllowDoubleClick, ImVec2(cellW - 4.0f, cellH)))
                    {
                        texturePickerSelected = e.uuid;
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                            doApply = true;
                    }

                    // Thumbnail: project thumbnail first, then the imported
                    // texture itself, else a plain framed placeholder.
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    float ix = cur0.x + (cellW - 4.0f - thumb) * 0.5f;
                    float iy = cur0.y + 3.0f;
                    const uint32_t thumbTex = resolveThumbnail(e.uuid);
                    const GuiTextureInfo texInfo = (thumbTex == 0) ? resolveWidgetTexture(e.uuid)
                                                                  : GuiTextureInfo{};
                    if (thumbTex != 0)
                    {
                        ImTextureRef img = (ImTextureRef)(intptr_t)thumbTex;
                        dl->AddImage(img, ImVec2(ix, iy), ImVec2(ix + thumb, iy + thumb));
                    }
                    else if (texInfo.glId != 0)
                    {
                        ImTextureRef img = (ImTextureRef)(intptr_t)texInfo.glId;
                        dl->AddImage(img, ImVec2(ix, iy), ImVec2(ix + thumb, iy + thumb));
                    }
                    else
                    {
                        dl->AddRect(ImVec2(ix, iy), ImVec2(ix + thumb, iy + thumb),
                                    IM_COL32(120, 120, 130, 180));
                    }

                    // Centered, ellipsized name under the thumbnail.
                    std::string nm = fitTextWithEllipsisUtf8(gui, e.name, cellW - 6.0f);
                    float tw = ImGui::CalcTextSize(nm.c_str()).x;
                    dl->AddText(ImVec2(cur0.x + (cellW - 4.0f - tw) * 0.5f, iy + thumb + 3.0f),
                                ImGui::GetColorU32(ImGuiCol_Text), nm.c_str());

                    if (e.name != nm && ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", e.name.c_str());

                    ImGui::PopID();
                    if (++col < cols)
                        ImGui::SameLine();
                    else
                        col = 0;
                }
            }
        }
        ImGui::EndChild();
    }

    if (ImGui::Button("Select", ImVec2(110.0f, 0.0f)))
        doApply = true;
    ImGui::SameLine();
    if (ImGui::Button("Clear", ImVec2(110.0f, 0.0f)))
        doClear = true;
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(110.0f, 0.0f)))
        ImGui::CloseCurrentPopup();

    if (doClear)
    {
        targetUuid->clear();
        layout.dirty = true;
        ImGui::CloseCurrentPopup();
    }
    else if (doApply)
    {
        *targetUuid = texturePickerSelected;
        layout.dirty = true;
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

void PanelGui::syncTextureReloadCaches()
{
    if (!manager) return;
    if (manager->textureReloadGeneration == lastTextureReloadGeneration)
        return;
    // Cached GL ids may point at textures the manager has dropped and reloaded.
    guiTextureCache.clear();
    guiThumbnailCache.clear();
    lastTextureReloadGeneration = manager->textureReloadGeneration;
}

GuiTextureInfo PanelGui::resolveWidgetTexture(const std::string& assetUuid)
{
    GuiTextureInfo info;
    if (assetUuid.empty() || !manager)
        return info;

    syncTextureReloadCaches();

    auto it = guiTextureCache.find(assetUuid);
    if (it != guiTextureCache.end())
        return GuiTextureInfo{ it->second.glId, it->second.size };

    GuiTexEntry entry;
    if (kTexture2D* tex = manager->getProjectTexture(assetUuid, "uiImage"))
    {
        if (tex->getTextureID() != 0)
        {
            entry.glId = tex->getTextureID();
            entry.size = ImVec2((float)tex->getWidth(), (float)tex->getHeight());
        }
    }

    // Only cache successes: a texture imported later in the session should still
    // show up without restarting the editor.
    if (entry.glId != 0)
        guiTextureCache[assetUuid] = entry;

    return GuiTextureInfo{ entry.glId, entry.size };
}

uint32_t PanelGui::resolveThumbnail(const std::string& assetUuid)
{
    if (assetUuid.empty())
        return 0;

    syncTextureReloadCaches();

    auto it = guiThumbnailCache.find(assetUuid);
    if (it != guiThumbnailCache.end())
        return it->second;

    uint32_t glId = 0;
    fs::path thumbPath = fs::path(manager->projectPath.c_str()) /
                         "Library" / "Thumbnails" / (assetUuid + ".png");
    if (fs::exists(thumbPath))
    {
        if (kAssetManager* am = manager->getAssetManager())
        {
            kTexture2D* tex = am->loadTexture2D(thumbPath.string(),
                                                assetUuid + "_ui_thumb",
                                                kTextureFormat::TEX_FORMAT_RGBA, false);
            if (tex && tex->getTextureID() != 0)
                glId = tex->getTextureID();
        }
    }

    // Only cache hits — thumbnails may be generated later by the project panel.
    if (glId != 0)
        guiThumbnailCache[assetUuid] = glId;
    return glId;
}

std::string PanelGui::uniqueName(const std::string& base) const
{
    auto taken = [&](const std::string& n) -> bool
    {
        for (const auto& w : layout.widgets)
            if (w.name == n) return true;
        return false;
    };

    if (!taken(base)) return base;

    // Strip a trailing " N" so duplicates become "Name 1", "Name 2", ...
    std::string stem = base;
    size_t sp = stem.find_last_of(' ');
    if (sp != std::string::npos && sp + 1 < stem.size() &&
        stem.find_first_not_of("0123456789", sp + 1) == std::string::npos)
        stem = stem.substr(0, sp);

    int counter = 1;
    std::string candidate;
    do { candidate = stem + " " + std::to_string(counter++); } while (taken(candidate));
    return candidate;
}

int PanelGui::addWidget(GuiWidgetType type)
{
    // Nested when a container is selected, otherwise added at the root.
    int parentId = -1;
    if (GuiWidget* sel = layout.findWidget(selectedWidget))
        if (guiWidgetTypeIsContainer(sel->type))
            parentId = selectedWidget;

    int id = layout.addWidget(type, parentId);
    if (GuiWidget* w = layout.findWidget(id))
        w->name = uniqueName(guiWidgetTypeName(type));

    selectedWidget = id;
    layout.dirty = true;
    return id;
}

void PanelGui::drawHierarchyPanel()
{
    ImGui::BeginChild("##guihierarchy", ImVec2(hierarchyPanelWidth, 0.0f), true);

    // "Add Widget" dropdown (replaces the Animator's "Add Variable" button).
    if (ImGui::Button("Add Widget", ImVec2(-1.0f, 0.0f)))
        ImGui::OpenPopup("##addwidgetpopup");
    drawAddWidgetMenu();

    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##guisearch", "Search...", searchBuf, sizeof(searchBuf));

    ImGui::Separator();

    if (layout.widgets.empty())
    {
        const char* msg = "No widget defined";
        float tw = ImGui::CalcTextSize(msg).x;
        float aw = ImGui::GetContentRegionAvail().x;
        if (aw > tw) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (aw - tw) * 0.5f);
        ImGui::TextDisabled("%s", msg);
    }
    else
    {
        std::vector<int> roots = layout.rootIds();
        for (int rid : roots)
            drawHierarchyNode(rid, 0);
    }

    // Root drop area: the whole hierarchy panel is a fallback drop target, so
    // dropping away from any widget row detaches the dragged widget to the root
    // level (parentId = -1). Row targets win because they have smaller rects.
    if (!layout.widgets.empty())
    {
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        const ImRect panelRect(winPos, ImVec2(winPos.x + winSize.x, winPos.y + winSize.y));
        if (ImGui::BeginDragDropTargetCustom(panelRect, ImGui::GetID("##guirootdrop")))
        {
            const ImGuiDragDropFlags hoverFlags =
                ImGuiDragDropFlags_AcceptBeforeDelivery |
                ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("GUI_WIDGET", hoverFlags))
            {
                const int draggedId = *(const int*)p->Data;
                if (const GuiWidget* dragged = layout.findWidget(draggedId))
                {
                    const ImU32 col = ImGui::GetColorU32(ImGuiCol_DragDropTarget);
                    ImDrawList* fg = ImGui::GetForegroundDrawList();
                    fg->AddRect(panelRect.Min, panelRect.Max, col, 0.0f, 0, 2.0f);
                    fg->AddText(ImVec2(panelRect.Min.x + 8.0f, panelRect.Min.y + 4.0f),
                                col, "Drop here to make root");

                    if (p->IsDelivery() && dragged->parentId >= 0)
                    {
                        if (layout.reparentWidget(draggedId, -1))
                            layout.dirty = true;
                    }
                }
            }
            ImGui::EndDragDropTarget();
        }
    }

    // Clear any pending click that was not resolved by its own row.
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        pendingWidgetClick = -1;

    ImGui::EndChild();
}

void PanelGui::drawHierarchySplitter()
{
    const float splitterWidth = 6.0f;
    const float minWidth      = 180.0f;
    const float maxWidth      = 560.0f;

    ImGui::SameLine();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));

    ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.y < 1.0f) avail.y = 1.0f;
    ImGui::InvisibleButton("##guihsplit", ImVec2(splitterWidth, avail.y));

    if (ImGui::IsItemActive())
        hierarchyPanelWidth = ImClamp(hierarchyPanelWidth + ImGui::GetIO().MouseDelta.x,
                                      minWidth, maxWidth);
    if (ImGui::IsItemHovered())
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);

    ImDrawList* dl   = ImGui::GetWindowDrawList();
    ImVec2      rect = ImGui::GetItemRectMin();
    ImVec2      mx   = ImGui::GetItemRectMax();
    ImU32       col  = ImGui::IsItemHovered() || ImGui::IsItemActive()
                           ? IM_COL32(120, 160, 220, 255)
                           : IM_COL32(70, 70, 70, 255);
    dl->AddRectFilled(ImVec2(rect.x + 2.0f, rect.y), ImVec2(mx.x - 2.0f, mx.y), col);

    ImGui::PopStyleVar();
    ImGui::SameLine();
}

// ===========================================================================
// Toolbar
// ===========================================================================

void PanelGui::drawToolbar()
{
    bool hasProject = manager->projectOpened;

    if (ImGui::Button("New"))
        newLayout();
    ImGui::SameLine();
    if (ImGui::Button("Open") && hasProject)
    {
        SDL_DialogFileFilter filters[] = {
            { "UI files", "ui"  },
            { "All files", "*"  }
        };
        fs::path dir = fs::path(manager->projectPath.c_str()) / "Assets" / "UI";
        fs::create_directories(dir);
        SDL_ShowOpenFileDialog(
            [](void* userdata, const char* const* filelist, int)
            {
                if (!filelist || !*filelist) return;
                static_cast<PanelGui*>(userdata)->openFile(filelist[0]);
            },
            this,
            manager->getWindow()->getSdlWindow(),
            filters,
            SDL_arraysize(filters),
            dir.string().c_str(),
            false);
    }
    ImGui::SameLine();
    if (ImGui::Button("Save") && hasProject)
        saveLayout();
    ImGui::SameLine();
    if (ImGui::Button("Save As") && hasProject)
        saveLayoutAs();

    ImGui::SameLine();
    ImGui::SeparatorEx(ImGuiSeparatorFlags_Vertical);
    ImGui::SameLine();

    if (ImGui::Button("Fit View"))
    {
        canvasZoom = 1.0f;
        canvasOffset = ImVec2(0.0f, 0.0f);
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    ImGui::DragInt("##canvasw", &layout.canvasWidth, 1.0f, 64, 8192, "W %d");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(140.0f);
    ImGui::DragInt("##canvash", &layout.canvasHeight, 1.0f, 64, 8192, "H %d");

    ImGui::SameLine();
    if (layout.dirty)
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "*");
    else
        ImGui::TextDisabled("saved");
}

void PanelGui::drawRenamePopup()
{
    if (openRenamePopup)
    {
        ImGui::OpenPopup("Rename Widget");
        openRenamePopup = false;
    }

    if (ImGui::BeginPopupModal("Rename Widget", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::Text("New name:");
        ImGui::SetNextItemWidth(280.0f);
        ImGui::InputText("##renamebuf", renameBuf, sizeof(renameBuf));

        if (ImGui::Button("OK", ImVec2(120.0f, 0.0f)))
        {
            if (GuiWidget* w = layout.findWidget(renameTarget))
            {
                if (renameBuf[0] != '\0')
                {
                    w->name = renameBuf;
                    layout.dirty = true;
                }
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

// ===========================================================================
// Inspector (drawn inside the Inspector panel)
// ===========================================================================

/**
 * @brief Interactive normalized (u0, v0, u1, v1) crop-rect editor.
 *
 * Shows the full texture with the area outside the crop dimmed, an outline for
 * the crop box and eight grab handles (corners/edges) plus drag-to-move. Also
 * exposes numeric DragFloat4 fields for precise values.
 *
 * @return true when @p crop was modified.
 */
static bool drawGuiImageCropControls(uint32_t glId, ImVec2 texSize, float crop[4])
{
    bool changed = false;
    const float minSize = 0.02f;
    const float original[4] = { crop[0], crop[1], crop[2], crop[3] };

    if (ImGui::DragFloat4("Crop Rect", crop, 0.005f, 0.0f, 1.0f, "%.3f"))
        changed = true;
    normalizeGuiCropRect(crop, minSize);

    // Preview area sized to the texture's aspect ratio.
    float availW = ImGui::GetContentRegionAvail().x;
    if (availW < 32.0f) availW = 32.0f;
    const float aspect = (texSize.x > 0.0f && texSize.y > 0.0f) ? (texSize.x / texSize.y) : 1.0f;
    float dispW = availW;
    float dispH = dispW / aspect;
    const float maxH = 220.0f;
    if (dispH > maxH)
    {
        dispH = maxH;
        dispW = dispH * aspect;
    }
    const ImVec2 areaMin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##croparea", ImVec2(availW, dispH));
    const ImVec2 imgMin(areaMin.x + (availW - dispW) * 0.5f, areaMin.y);
    const ImVec2 imgMax(imgMin.x + dispW, imgMin.y + dispH);
    const ImVec2 imgSize(dispW, dispH);

    auto toScreen = [&](float u, float v) -> ImVec2
    {
        return ImVec2(imgMin.x + u * imgSize.x, imgMin.y + v * imgSize.y);
    };
    ImVec2 c0 = toScreen(crop[0], crop[1]);
    ImVec2 c1 = toScreen(crop[2], crop[3]);

    // Determine which handle is under the cursor.
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const float hit = 8.0f;
    enum Handle { None, Move, Left, Right, Top, Bottom, TopLeft, TopRight, BottomLeft, BottomRight };
    Handle over = None;
    if (glId != 0)
    {
        const bool nearX = mouse.x >= c0.x - hit && mouse.x <= c1.x + hit;
        const bool nearY = mouse.y >= c0.y - hit && mouse.y <= c1.y + hit;
        if (nearX && nearY)
        {
            const bool onL = fabsf(mouse.x - c0.x) <= hit;
            const bool onR = fabsf(mouse.x - c1.x) <= hit;
            const bool onT = fabsf(mouse.y - c0.y) <= hit;
            const bool onB = fabsf(mouse.y - c1.y) <= hit;
            if (onL && onT) over = TopLeft;
            else if (onR && onT) over = TopRight;
            else if (onL && onB) over = BottomLeft;
            else if (onR && onB) over = BottomRight;
            else if (onL) over = Left;
            else if (onR) over = Right;
            else if (onT) over = Top;
            else if (onB) over = Bottom;
            else if (mouse.x > c0.x && mouse.x < c1.x &&
                     mouse.y > c0.y && mouse.y < c1.y)
                over = Move;
        }
    }

    static ImGuiID activeCropItem = 0;
    static Handle activeHandle = None;
    const ImGuiID itemId = ImGui::GetItemID();
    if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && over != None)
    {
        activeCropItem = itemId;
        activeHandle = over;
    }
    if (activeCropItem == itemId && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
    {
        activeCropItem = 0;
        activeHandle = None;
    }
    if (activeCropItem == itemId && activeHandle != None)
    {
        if (activeHandle == Move)
        {
            const ImVec2 d = ImGui::GetIO().MouseDelta;
            const float cw = crop[2] - crop[0];
            const float ch = crop[3] - crop[1];
            const float nx = ImClamp(crop[0] + d.x / imgSize.x, 0.0f, 1.0f - cw);
            const float ny = ImClamp(crop[1] + d.y / imgSize.y, 0.0f, 1.0f - ch);
            crop[0] = nx; crop[1] = ny;
            crop[2] = nx + cw; crop[3] = ny + ch;
        }
        else
        {
            const float nx = ImClamp((mouse.x - imgMin.x) / imgSize.x, 0.0f, 1.0f);
            const float ny = ImClamp((mouse.y - imgMin.y) / imgSize.y, 0.0f, 1.0f);
            if (activeHandle == Left || activeHandle == TopLeft || activeHandle == BottomLeft)
                crop[0] = ImMin(nx, crop[2] - minSize);
            if (activeHandle == Right || activeHandle == TopRight || activeHandle == BottomRight)
                crop[2] = ImMax(nx, crop[0] + minSize);
            if (activeHandle == Top || activeHandle == TopLeft || activeHandle == TopRight)
                crop[1] = ImMin(ny, crop[3] - minSize);
            if (activeHandle == Bottom || activeHandle == BottomLeft || activeHandle == BottomRight)
                crop[3] = ImMax(ny, crop[1] + minSize);
        }
        normalizeGuiCropRect(crop, minSize);
        c0 = toScreen(crop[0], crop[1]);
        c1 = toScreen(crop[2], crop[3]);
    }

    const bool cropHovered = ImGui::IsItemHovered() ||
                             (activeCropItem == itemId && activeHandle != None);
    if (cropHovered)
    {
        if (over == Left || over == Right)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        else if (over == Top || over == Bottom)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        else if (over == TopLeft || over == BottomRight)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
        else if (over == TopRight || over == BottomLeft)
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNESW);
    }

    // Draw the full texture, dim everything outside the crop box, outline it
    // and draw grab handles so the crop area reads as an adjustable box.
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (glId != 0)
        dl->AddImage((ImTextureRef)(intptr_t)glId, imgMin, imgMax);
    else
        dl->AddRectFilled(imgMin, imgMax, IM_COL32(35, 35, 42, 255));
    dl->AddRect(imgMin, imgMax, IM_COL32(120, 120, 130, 200));
    const ImU32 shade = IM_COL32(0, 0, 0, 150);
    dl->AddRectFilled(imgMin, ImVec2(imgMax.x, c0.y), shade);
    dl->AddRectFilled(ImVec2(imgMin.x, c1.y), imgMax, shade);
    dl->AddRectFilled(ImVec2(imgMin.x, c0.y), ImVec2(c0.x, c1.y), shade);
    dl->AddRectFilled(ImVec2(c1.x, c0.y), ImVec2(imgMax.x, c1.y), shade);
    dl->AddRect(c0, c1, IM_COL32(255, 200, 80, 255), 0.0f, 0, 2.0f);
    const float hs = 4.0f;
    const ImU32 hc = IM_COL32(255, 220, 120, 255);
    const ImVec2 mids[4] = {
        ImVec2((c0.x + c1.x) * 0.5f, c0.y),
        ImVec2((c0.x + c1.x) * 0.5f, c1.y),
        ImVec2(c0.x, (c0.y + c1.y) * 0.5f),
        ImVec2(c1.x, (c0.y + c1.y) * 0.5f)
    };
    const ImVec2 corners[4] = {
        c0, ImVec2(c1.x, c0.y), ImVec2(c0.x, c1.y), c1
    };
    for (const ImVec2& h : mids)
        dl->AddRectFilled(ImVec2(h.x - hs, h.y - hs), ImVec2(h.x + hs, h.y + hs), hc);
    for (const ImVec2& h : corners)
        dl->AddRectFilled(ImVec2(h.x - hs, h.y - hs), ImVec2(h.x + hs, h.y + hs), hc);

    if (ImGui::Button("Reset Crop"))
    {
        crop[0] = 0.0f; crop[1] = 0.0f; crop[2] = 1.0f; crop[3] = 1.0f;
        changed = true;
    }
    for (int i = 0; i < 4; ++i)
        if (crop[i] != original[i]) changed = true;
    return changed;
}

void PanelGui::drawImageSlotEditor(GuiWidget* w, int slot, const char* label,
                                   const std::string& uuid, bool& cropEnabled, float crop[4])
{
    if (!w) return;
    ImGui::PushID(slot);

    std::string texName = "Select Texture...";
    if (!uuid.empty())
    {
        auto itTex = manager->fileMap.find(uuid);
        if (itTex != manager->fileMap.end())
            texName = fs::path(itTex->second.path.c_str()).stem().string();
        else
            texName = uuid.substr(0, 8) + "...";
    }

    // Resolve the actual texture once: used for the thumbnail row and crop editor.
    GuiTextureInfo tex = resolveWidgetTexture(uuid);
    uint32_t texPreview = tex.glId;
    if (texPreview == 0 && !uuid.empty())
        texPreview = resolveThumbnail(uuid);

    const float texRowH = ImGui::GetFrameHeight() * 1.5f;
    if (texPreview != 0)
    {
        ImGui::Image((ImTextureRef)(intptr_t)texPreview, ImVec2(texRowH, texRowH));
        ImGui::SameLine();
    }
    std::string buttonLabel = std::string(label) + ": " + texName;
    if (ImGui::Button(buttonLabel.c_str(), ImVec2(-FLT_MIN, texRowH)))
    {
        texturePickerWidgetId = w->id;
        texturePickerSlot = slot;
        texturePickerSelected = uuid;
        // OpenPopup must run at the same ID scope as BeginPopupModal, so defer
        // it to the end of drawSelectedInspector().
        texturePickerOpenRequested = true;
    }

    if (!uuid.empty())
    {
        if (ImGui::Checkbox("Crop Texture", &cropEnabled))
            layout.dirty = true;
        if (cropEnabled)
        {
            if (drawGuiImageCropControls(tex.glId, tex.size, crop))
                layout.dirty = true;
        }
    }

    ImGui::PopID();
}

void PanelGui::drawAudioAssetCombo(const char* label, std::string& uuid)
{
    if (!manager) return;

    std::string preview = "(None)";
    if (!uuid.empty())
    {
        auto it = manager->fileMap.find(uuid);
        if (it != manager->fileMap.end())
            preview = fs::path(it->second.path.c_str()).stem().string();
        else
            preview = uuid.substr(0, 8) + "...";
    }

    ImGui::PushID(label);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo(label, preview.c_str()))
    {
        if (ImGui::Selectable("(None)", uuid.empty()))
        {
            uuid.clear();
            layout.dirty = true;
        }
        if (manager->projectOpened)
        {
            struct Entry { std::string uuid; std::string name; };
            std::vector<Entry> entries;
            for (const auto& kv : manager->fileMap)
                if (kv.second.type == "audio")
                    entries.push_back({ kv.first,
                                        fs::path(kv.second.path.c_str()).stem().string() });
            std::sort(entries.begin(), entries.end(),
                      [](const Entry& a, const Entry& b) { return a.name < b.name; });
            for (const Entry& e : entries)
            {
                ImGui::PushID(e.uuid.c_str());
                if (ImGui::Selectable(e.name.c_str(), uuid == e.uuid))
                {
                    uuid = e.uuid;
                    layout.dirty = true;
                }
                ImGui::PopID();
            }
        }
        ImGui::EndCombo();
    }
    ImGui::PopID();
}

void PanelGui::drawTextStyleControls(int widgetId, int fontSlot,
                                     float textColor[4], float textBorderColor[4],
                                     float& textBorderSize, float textOffset[2],
                                     std::string& textFont,
                                     bool& bold, bool& italic, bool& underline, bool& strikethrough,
                                     GuiTextEffects& fx)
{
    ImGui::PushID(100 + fontSlot);

    if (ImGui::ColorEdit4("Text Color", textColor)) layout.dirty = true;

    float off[2] = { textOffset[0], textOffset[1] };
    if (ImGui::DragFloat2("Text Offset", off, 0.5f, -4096.0f, 4096.0f))
    {
        textOffset[0] = off[0];
        textOffset[1] = off[1];
        layout.dirty = true;
    }
    if (ImGui::DragFloat("Text Border Size", &textBorderSize, 0.1f, 0.0f, 32.0f, "%.2f"))
        layout.dirty = true;
    if (ImGui::ColorEdit4("Text Border Color", textBorderColor)) layout.dirty = true;

    ImGui::TextUnformatted("Text Font");
    char fontBuf[512];
    copyToBuf(fontBuf, sizeof(fontBuf), textFont);
    ImGui::SetNextItemWidth(ImMax(60.0f, ImGui::GetContentRegionAvail().x - 90.0f));
    if (ImGui::InputTextWithHint("##textfont", "Default font (path or name)",
                                 fontBuf, sizeof(fontBuf)))
    {
        textFont = fontBuf;
        layout.dirty = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Browse...", ImVec2(-FLT_MIN, 0.0f)))
    {
        fontPickerWidgetId = widgetId;
        fontPickerSlot = fontSlot;
        SDL_DialogFileFilter filters[] = {
            { "Font files", "ttf;otf" },
            { "All files", "*" }
        };
        fs::path dir = manager->projectOpened
                           ? fs::path(manager->projectPath.c_str())
                           : fs::current_path();
        SDL_ShowOpenFileDialog(fontPickedCallback, this,
                               manager->getWindow()->getSdlWindow(),
                               filters, SDL_arraysize(filters),
                               dir.string().c_str(), false);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Font file (.ttf / .otf). Empty = default UI font.");

    bool changed = false;
    changed |= ImGui::Checkbox("Bold", &bold);
    ImGui::SameLine();
    changed |= ImGui::Checkbox("Italic", &italic);
    ImGui::SameLine();
    changed |= ImGui::Checkbox("Underline", &underline);
    ImGui::SameLine();
    changed |= ImGui::Checkbox("Strikethrough", &strikethrough);
    if (changed) layout.dirty = true;

    ImGui::SeparatorText("Effects");
    if (ImGui::Checkbox("Glow", &fx.glow)) layout.dirty = true;
    if (fx.glow)
    {
        if (ImGui::ColorEdit4("Glow Color", fx.glowColor)) layout.dirty = true;
        if (ImGui::DragFloat("Glow Size", &fx.glowSize, 0.1f, 0.0f, 64.0f, "%.2f"))
            layout.dirty = true;
    }
    if (ImGui::Checkbox("Drop Shadow", &fx.dropShadow)) layout.dirty = true;
    if (fx.dropShadow)
    {
        if (ImGui::ColorEdit4("Shadow Color", fx.shadowColor)) layout.dirty = true;
        float so[2] = { fx.shadowOffset[0], fx.shadowOffset[1] };
        if (ImGui::DragFloat2("Shadow Offset", so, 0.25f, -256.0f, 256.0f))
        {
            fx.shadowOffset[0] = so[0];
            fx.shadowOffset[1] = so[1];
            layout.dirty = true;
        }
    }
    const char* embossNames[] = { "None", "Raised", "Sunken" };
    if (ImGui::Combo("Emboss", &fx.emboss, embossNames, IM_ARRAYSIZE(embossNames)))
        layout.dirty = true;

    ImGui::PopID();
}

void SDLCALL PanelGui::fontPickedCallback(void* userdata, const char* const* filelist, int /*filter*/)
{
    if (!userdata || !filelist || !*filelist) return;
    PanelGui* self = static_cast<PanelGui*>(userdata);
    GuiWidget* w = self->layout.findWidget(self->fontPickerWidgetId);
    if (!w) return;

    const std::string path = filelist[0];
    if (self->fontPickerSlot == 1)
        w->hoverStyle.textFont = path;
    else if (self->fontPickerSlot == 2)
        w->pressedStyle.textFont = path;
    else if (self->fontPickerSlot == 3)
        w->disabledStyle.textFont = path;
    else
        w->textFont = path;
    self->layout.dirty = true;
}

// ===========================================================================
// Button On Click — script / logic-graph function detection (editor helper)
// ===========================================================================

namespace
{
    struct GuiButtonFunctionEntry
    {
        std::string name;   ///< Function name (e.g. "OnClicked").
        std::string source; ///< Script / logic-graph display label.
    };

    // Strip comments and string literals so braces/parentheses/function-like
    // text inside them do not confuse the top-level function scanner.
    void stripAsNonCode(const std::string& src, std::string& out)
    {
        out.clear();
        out.reserve(src.size());
        size_t i = 0, n = src.size();
        bool lineComment = false, blockComment = false;
        while (i < n)
        {
            char c = src[i];
            if (lineComment)
            {
                if (c == '\n') { lineComment = false; out.push_back('\n'); }
                ++i;
                continue;
            }
            if (blockComment)
            {
                if (c == '*' && i + 1 < n && src[i + 1] == '/')
                {
                    blockComment = false;
                    i += 2;
                }
                else
                {
                    if (c == '\n') out.push_back('\n');
                    ++i;
                }
                continue;
            }
            if (c == '/' && i + 1 < n && src[i + 1] == '/')
            {
                lineComment = true;
                i += 2;
                continue;
            }
            if (c == '/' && i + 1 < n && src[i + 1] == '*')
            {
                blockComment = true;
                i += 2;
                continue;
            }
            if (c == '"' || c == '\'')
            {
                char quote = c;
                out.push_back(' ');
                ++i;
                while (i < n)
                {
                    char d = src[i];
                    if (d == '\\' && i + 1 < n) { i += 2; continue; }
                    if (d == quote) { ++i; break; }
                    if (d == '\n') { out.push_back('\n'); ++i; break; }
                    ++i;
                }
                out.push_back(' ');
                continue;
            }
            out.push_back(c);
            ++i;
        }
    }

    bool asParamsAreEmpty(const std::string& raw)
    {
        size_t a = 0, b = raw.size();
        while (a < b && std::isspace((unsigned char)raw[a])) ++a;
        while (b > a && std::isspace((unsigned char)raw[b - 1])) --b;
        const std::string p = raw.substr(a, b - a);
        return p.empty() || p == "void";
    }

    // Extract zero-argument top-level AngelScript function names from source.
    void collectAsCallableFunctions(const std::string& src, const std::string& sourceLabel,
                                    std::vector<GuiButtonFunctionEntry>& out)
    {
        std::string clean;
        stripAsNonCode(src, clean);

        // Matches: <return type> <name>(<params>) [const] [{|end of line]
        static const std::regex fnRe(
            R"(^\s*(?:[A-Za-z_][A-Za-z0-9_]*(?:@)?\s+)([A-Za-z_][A-Za-z0-9_:]*)\s*\(([^)]*)\)\s*(?:const\s*)?(?:\{|$))");

        static const std::unordered_set<std::string> notFunctions = {
            "if", "else", "for", "while", "switch", "case", "return",
            "class", "struct", "interface", "enum", "namespace",
            "import", "funcdef", "mixin", "shared", "external"
        };

        std::istringstream ss(clean);
        std::string line;
        int depth = 0;
        while (std::getline(ss, line))
        {
            if (depth == 0)
            {
                std::smatch m;
                if (std::regex_match(line, m, fnRe))
                {
                    const std::string name   = m[1].str();
                    const std::string params = m[2].str();
                    if (!notFunctions.count(name) && asParamsAreEmpty(params))
                        out.push_back({ name, sourceLabel });
                }
            }
            for (char c : line)
            {
                if (c == '{') ++depth;
                else if (c == '}') depth = depth > 0 ? depth - 1 : 0;
            }
        }
    }

    // Logic-graph event nodes become top-level AngelScript functions. Only the
    // zero-argument events are callable from a button.
    const char* logicEventFunctionName(kScriptNodeType type)
    {
        switch (type)
        {
            case kScriptNodeType::EventAwake:       return "Awake";
            case kScriptNodeType::EventStart:       return "Start";
            case kScriptNodeType::EventUpdate:      return "Update";
            case kScriptNodeType::EventFixedUpdate: return "FixedUpdate";
            case kScriptNodeType::EventLateUpdate:  return "LateUpdate";
            case kScriptNodeType::EventOnDestroy:   return "OnDestroy";
            default:                                return nullptr;
        }
    }

    void collectLogicGraphFunctions(const fs::path& logicPath,
                                    const std::string& sourceLabel,
                                    std::vector<GuiButtonFunctionEntry>& out)
    {
        std::ifstream f(logicPath);
        if (!f.is_open()) return;
        try
        {
            json j;
            f >> j;
            kScriptGraph graph;
            graph.fromJson(j);
            std::unordered_set<std::string> seen;
            for (const auto& n : graph.nodes)
            {
                const char* fn = logicEventFunctionName(n.type);
                if (fn && seen.insert(fn).second)
                    out.push_back({ fn, sourceLabel });
            }
        }
        catch (...) { }
    }

    // Locate the source .logic asset whose uuid matches a generated .as name.
    fs::path findLogicFileForUuid(Manager* manager, const std::string& uuid)
    {
        if (!manager || manager->projectPath.empty() || uuid.empty())
            return {};
        fs::path assetsDir = manager->projectPath / "Assets";
        std::error_code ec;
        if (!fs::exists(assetsDir, ec)) return {};
        for (auto it = fs::recursive_directory_iterator(assetsDir, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            if (ec) break;
            if (!it->is_regular_file() || it->path().extension() != ".logic")
                continue;
            try
            {
                std::ifstream f(it->path());
                if (!f.is_open()) continue;
                json j;
                f >> j;
                if (j.value("uuid", std::string()) == uuid)
                    return it->path();
            }
            catch (...) { }
        }
        return {};
    }

    struct GuiActionFunctionCacheEntry
    {
        std::string signature;
        std::vector<GuiButtonFunctionEntry> functions;
    };
    std::unordered_map<std::string, GuiActionFunctionCacheEntry> g_actionFunctionCache;

    // Collect the target objects and a signature over their attached scripts so
    // the (disk-reading) function scan can be cached until something changes.
    void collectActionTargets(kObject* obj, bool includeChildren,
                              std::vector<kObject*>& targets,
                              std::string& signature)
    {
        if (obj)
        {
            if (includeChildren)
            {
                std::function<void(kObject*)> walk = [&](kObject* node)
                {
                    if (!node) return;
                    for (kObject* c : node->getChildren())
                    {
                        if (!c) continue;
                        targets.push_back(c);
                        walk(c);
                    }
                };
                walk(obj);
            }
            else
            {
                targets.push_back(obj);
            }
        }

        std::ostringstream sig;
        for (kObject* target : targets)
        {
            if (!target) continue;
            sig << target->getUuid() << ";";
            for (kScript& s : target->getScripts())
            {
                sig << s.fileName << "|";
                if (!s.fileName.empty())
                {
                    std::error_code ec;
                    auto mt = fs::last_write_time(fs::path(s.fileName), ec);
                    sig << (ec ? 0 : (long long)mt.time_since_epoch().count());
                }
                sig << ";";
            }
        }
        signature = sig.str();
    }

    void parseActionFunctions(Manager* manager, const std::vector<kObject*>& targets,
                              std::vector<GuiButtonFunctionEntry>& out)
    {
        std::unordered_set<std::string> seen;
        for (kObject* target : targets)
        {
            if (!target) continue;
            for (kScript& s : target->getScripts())
            {
                if (s.fileName.empty()) continue;
                fs::path p(s.fileName);
                std::string ext = p.extension().string();
                std::string label = p.filename().string();
                std::error_code ec;
                bool exists = fs::exists(p, ec);

                if (exists && ext == ".as")
                {
                    std::ifstream f(p, std::ios::binary);
                    if (f.is_open())
                    {
                        std::ostringstream ss;
                        ss << f.rdbuf();
                        std::vector<GuiButtonFunctionEntry> found;
                        collectAsCallableFunctions(ss.str(), label, found);
                        for (auto& e : found)
                            if (seen.insert(e.name).second) out.push_back(e);
                    }
                }
                else if (exists && ext == ".logic")
                {
                    std::vector<GuiButtonFunctionEntry> found;
                    collectLogicGraphFunctions(p, label, found);
                    for (auto& e : found)
                        if (seen.insert(e.name).second) out.push_back(e);
                }

                // Logic graphs attach through Library/GeneratedScripts/<uuid>.as;
                // also inspect the source .logic so functions are detected even
                // before the generated script has been written.
                if (manager && !manager->projectPath.empty() && ext == ".as")
                {
                    fs::path genDir = manager->projectPath / "Library" / "GeneratedScripts";
                    if (p.parent_path() == genDir)
                    {
                        fs::path logicPath = findLogicFileForUuid(manager, p.stem().string());
                        if (!logicPath.empty())
                        {
                            std::vector<GuiButtonFunctionEntry> found;
                            collectLogicGraphFunctions(logicPath,
                                                       logicPath.filename().string(), found);
                            for (auto& e : found)
                                if (seen.insert(e.name).second) out.push_back(e);
                        }
                    }
                }
            }
        }
        std::sort(out.begin(), out.end(),
                  [](const GuiButtonFunctionEntry& a, const GuiButtonFunctionEntry& b)
                  { return a.name < b.name; });
    }

    std::vector<GuiButtonFunctionEntry> getButtonFunctions(Manager* manager, kObject* obj,
                                                           bool includeChildren)
    {
        std::vector<GuiButtonFunctionEntry> out;
        if (!manager || !obj) return out;
        std::vector<kObject*> targets;
        std::string signature;
        collectActionTargets(obj, includeChildren, targets, signature);
        const std::string key = (includeChildren ? "C:" : "O:") + obj->getUuid();
        auto it = g_actionFunctionCache.find(key);
        if (it != g_actionFunctionCache.end() && it->second.signature == signature)
            return it->second.functions;
        parseActionFunctions(manager, targets, out);
        g_actionFunctionCache[key] = { signature, out };
        return out;
    }
}

void PanelGui::drawSelectedInspector()
{
    GuiWidget* w = layout.findWidget(selectedWidget);

    if (!w)
    {
        // No widget selected — expose the canvas/layout properties instead.
        ImGui::SeparatorText("Ingame UI");
        if (ImGui::Button("Add Widget...", ImVec2(-1.0f, 0.0f)))
            addWidget(GuiWidgetType::Panel);

        ImGui::SeparatorText("Canvas");
        if (ImGui::DragInt("Width", &layout.canvasWidth, 1.0f, 64, 8192))
            layout.dirty = true;
        if (ImGui::DragInt("Height", &layout.canvasHeight, 1.0f, 64, 8192))
            layout.dirty = true;
        if (ImGui::ColorEdit4("Background", layout.canvasColor))
            layout.dirty = true;
        if (ImGui::Checkbox("Show Grid", &layout.showCanvasGrid))
            layout.dirty = true;

        ImGui::SeparatorText("Layout");
        char nameBuf[128];
        copyToBuf(nameBuf, sizeof(nameBuf), layout.name);
        if (ImGui::InputText("Name", nameBuf, sizeof(nameBuf)))
        {
            layout.name = nameBuf;
            layout.dirty = true;
        }
        ImGui::LabelText("File", "%s", filePath.empty() ? "(unsaved)" : filePath.c_str());
        ImGui::TextDisabled("Select a widget in the hierarchy to edit its properties.");
        return;
    }

    ImGui::SeparatorText(guiWidgetTypeName(w->type));

    // ---- Identity --------------------------------------------------------
    char nameBuf[128];
    copyToBuf(nameBuf, sizeof(nameBuf), w->name);
    if (ImGui::InputText("Name", nameBuf, sizeof(nameBuf)))
    {
        w->name = nameBuf;
        layout.dirty = true;
    }
    ImGui::LabelText("Type", "%s", guiWidgetTypeName(w->type));
    ImGui::LabelText("ID", "%d", w->id);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Stable widget id used by script functions and UI animation tracks.");

    // ---- Transform -------------------------------------------------------
    if (ImGui::CollapsingHeader("Transform", ImGuiTreeNodeFlags_DefaultOpen))
    {
        int anchor = (int)w->anchor;
        if (ImGui::Combo("Anchor", &anchor, kAnchorNames, IM_ARRAYSIZE(kAnchorNames)))
        {
            w->anchor = (GuiAnchor)anchor;
            layout.dirty = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Which point of the parent (the viewport for root widgets) the widget is\n"
                              "placed from. Stretch anchors make the widget fill the parent on the\n"
                              "stretched axis(es); the Left/Right/Top/Bottom offsets inset its edges.");

        // Stretch anchors derive their size from the parent (the viewport for
        // root widgets), so the stretched axis(es) are driven by edge offsets
        // while any unstretched axis keeps the plain Position/Size controls.
        const bool stretchX = guiAnchorStretchX(w->anchor);
        const bool stretchY = guiAnchorStretchY(w->anchor);
        if (!stretchX && !stretchY)
        {
            float xy[2] = { w->x, w->y };
            if (ImGui::DragFloat2("Position", xy, 1.0f))
            {
                w->x = xy[0]; w->y = xy[1];
                layout.dirty = true;
            }
            float wh[2] = { w->width, w->height };
            if (ImGui::DragFloat2("Size", wh, 1.0f, 0.0f, 20000.0f))
            {
                w->width = wh[0]; w->height = wh[1];
                layout.dirty = true;
            }
        }
        else
        {
            if (stretchX)
            {
                if (ImGui::DragFloat("Left Offset", &w->offsetLeft, 1.0f, 0.0f, 20000.0f))
                    layout.dirty = true;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Distance from the parent's left edge.");
                if (ImGui::DragFloat("Right Offset", &w->offsetRight, 1.0f, 0.0f, 20000.0f))
                    layout.dirty = true;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Distance from the parent's right edge.");
            }
            if (stretchY)
            {
                if (ImGui::DragFloat("Top Offset", &w->offsetTop, 1.0f, 0.0f, 20000.0f))
                    layout.dirty = true;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Distance from the parent's top edge.");
                if (ImGui::DragFloat("Bottom Offset", &w->offsetBottom, 1.0f, 0.0f, 20000.0f))
                    layout.dirty = true;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Distance from the parent's bottom edge.");
            }
            if (!stretchX)
            {
                if (ImGui::DragFloat("Position X", &w->x, 1.0f)) layout.dirty = true;
                if (ImGui::DragFloat("Width", &w->width, 1.0f, 0.0f, 20000.0f))
                    layout.dirty = true;
            }
            if (!stretchY)
            {
                if (ImGui::DragFloat("Position Y", &w->y, 1.0f)) layout.dirty = true;
                if (ImGui::DragFloat("Height", &w->height, 1.0f, 0.0f, 20000.0f))
                    layout.dirty = true;
            }
        }
        if (ImGui::DragFloat("Rotation", &w->rotation, 0.5f, -360.0f, 360.0f, "%.1f deg"))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Rotation in degrees about the widget centre. Children follow.");
        if (ImGui::DragFloat("Scale", &w->scale, 0.01f, 0.01f, 100.0f))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Uniform scale about the widget centre. Children follow.");
        if (ImGui::DragFloat("Shear X", &w->shearX, 0.5f, -89.0f, 89.0f, "%.1f deg"))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Horizontal shear/skew in degrees. Children follow the widget.");
        if (ImGui::DragFloat("Shear Y", &w->shearY, 0.5f, -89.0f, 89.0f, "%.1f deg"))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Vertical shear/skew in degrees. Children follow the widget.");
        if (ImGui::DragFloat("Tilt X", &w->tiltX, 0.5f, -89.0f, 89.0f, "%.1f deg"))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Tilts the widget around its horizontal (X) axis in 3D with perspective.\n"
                              "Children follow the widget.");
        if (ImGui::DragFloat("Tilt Y", &w->tiltY, 0.5f, -89.0f, 89.0f, "%.1f deg"))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Tilts the widget around its vertical (Y) axis in 3D with perspective.\n"
                              "Children follow the widget.");
        if (ImGui::DragFloat("Tilt Z", &w->tiltZ, 0.5f, -360.0f, 360.0f, "%.1f deg"))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Spins the widget around its view (Z) axis in degrees.\n"
                              "Children follow the widget.");
        if (ImGui::DragFloat("Opacity", &w->opacity, 0.01f, 0.0f, 1.0f, "%.2f"))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Transparency override for this widget and all of its children.\n"
                              "0 = fully transparent, 1 = fully opaque (multiplied down the hierarchy).");
        if (ImGui::DragInt("Order", &w->order, 1, -100000, 100000))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Higher order renders in front. Same order keeps hierarchy position.");

        if (ImGui::Checkbox("Visible", &w->visible))      layout.dirty = true;
        ImGui::SameLine();
        if (ImGui::Checkbox("Interactable", &w->interactable)) layout.dirty = true;
        if (ImGui::Checkbox("Enabled", &w->enabled)) layout.dirty = true;
    }

    // ---- Appearance ------------------------------------------------------
    if (ImGui::CollapsingHeader("Appearance", ImGuiTreeNodeFlags_DefaultOpen))
    {
        if (ImGui::Checkbox("Fill Background", &w->fillBackground)) layout.dirty = true;
        if (ImGui::ColorEdit4("Color", w->color)) layout.dirty = true;

        if (ImGui::Checkbox("Border", &w->showBorder)) layout.dirty = true;
        if (w->showBorder || w->borderWidth > 0.0f)
        {
            if (ImGui::ColorEdit4("Border Color", w->borderColor)) layout.dirty = true;
            if (ImGui::DragFloat("Border Width", &w->borderWidth, 0.1f, 0.0f, 64.0f))
                layout.dirty = true;
        }
        if (ImGui::DragFloat("Corner Radius", &w->cornerRadius, 0.1f, 0.0f, 512.0f))
            layout.dirty = true;
    }

    // ---- Nine-slice (Panel or Sliced image) ------------------------------
    bool nineSlice = (w->type == GuiWidgetType::Panel ||
                      (w->type == GuiWidgetType::Image && w->imageMode == GuiImageMode::Sliced));
    if (nineSlice && ImGui::CollapsingHeader("Nine-Slice / Corners", ImGuiTreeNodeFlags_DefaultOpen))
    {
        if (ImGui::DragFloat("Left",   &w->sliceLeft,   0.5f, 0.0f, 1024.0f)) layout.dirty = true;
        if (ImGui::DragFloat("Right",  &w->sliceRight,  0.5f, 0.0f, 1024.0f)) layout.dirty = true;
        if (ImGui::DragFloat("Top",    &w->sliceTop,    0.5f, 0.0f, 1024.0f)) layout.dirty = true;
        if (ImGui::DragFloat("Bottom", &w->sliceBottom, 0.5f, 0.0f, 1024.0f)) layout.dirty = true;
        if (w->type == GuiWidgetType::Panel)
            if (ImGui::Checkbox("Show Corner Guides", &w->showCorners)) layout.dirty = true;
    }

    // ---- Text ------------------------------------------------------------
    bool hasText = (w->type == GuiWidgetType::Text ||
                    w->type == GuiWidgetType::Button ||
                    w->type == GuiWidgetType::InputField);
    if (hasText && ImGui::CollapsingHeader("Text", ImGuiTreeNodeFlags_DefaultOpen))
    {
        char textBuf[512];
        copyToBuf(textBuf, sizeof(textBuf), w->text);
        if (ImGui::InputTextMultiline("Content", textBuf, sizeof(textBuf), ImVec2(-FLT_MIN, 60.0f)))
        {
            w->text = textBuf;
            layout.dirty = true;
        }
        if (ImGui::DragFloat("Font Size", &w->fontSize, 0.5f, 1.0f, 512.0f)) layout.dirty = true;
        int align = (int)w->textAlign;
        if (ImGui::Combo("Alignment", &align, kTextAlignNames, IM_ARRAYSIZE(kTextAlignNames)))
        {
            w->textAlign = (GuiTextAlign)align;
            layout.dirty = true;
        }
        drawTextStyleControls(w->id, 0, w->textColor, w->textBorderColor,
                              w->textBorderSize, w->textOffset, w->textFont,
                              w->textBold, w->textItalic, w->textUnderline,
                              w->textStrikethrough, w->textEffects);
        if (ImGui::Checkbox("Word Wrap", &w->wordWrap)) layout.dirty = true;

        if (w->type == GuiWidgetType::Text)
        {
            ImGui::SeparatorText("Typewriter");
            if (ImGui::Checkbox("Enable Typewriter Effect", &w->typewriterEnabled))
                layout.dirty = true;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Show the text one character at a time when a script calls\n"
                                  "playUiTypewriter(widgetId). The text stays fully visible until\n"
                                  "then. Setting new text from script cancels typing; call play\n"
                                  "again to replay it.");

            if (w->typewriterEnabled)
            {
                if (ImGui::DragFloat("Characters / Second", &w->typewriterCharsPerSecond,
                                     0.5f, 0.1f, 1000.0f, "%.1f cps"))
                    layout.dirty = true;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Reveal speed. One character is revealed every 1 / speed seconds.");

                if (ImGui::DragFloat("Start Delay (s)", &w->typewriterStartDelay,
                                     0.05f, 0.0f, 60.0f, "%.2f s"))
                    layout.dirty = true;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Delay after play before the first character appears.");

                if (ImGui::DragFloat("Punctuation Pause (s)", &w->typewriterPunctuationPause,
                                     0.05f, 0.0f, 10.0f, "%.2f s"))
                    layout.dirty = true;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Extra pause after ., !, ?, ,, ; and : before the next character.");

                ImGui::TextDisabled("Script: playUiTypewriter(%d) / completeUiTypewriter(%d)",
                                    w->id, w->id);
            }
        }
    }

    // ---- Image -----------------------------------------------------------
    bool hasImage = (w->type == GuiWidgetType::Image ||
                     w->type == GuiWidgetType::Button ||
                     w->type == GuiWidgetType::Panel ||
                     w->type == GuiWidgetType::Particle);
    const char* imageHeader = (w->type == GuiWidgetType::Particle) ? "Particle Sprite"
                            : (w->type == GuiWidgetType::Panel ? "Background Image" : "Image");
    if (hasImage && ImGui::CollapsingHeader(imageHeader, ImGuiTreeNodeFlags_DefaultOpen))
    {
        drawImageSlotEditor(w, 0,
                            w->type == GuiWidgetType::Panel ? "Background" : "Texture",
                            w->textureUuid, w->imageCropEnabled, w->imageCropRect);

        if (w->type != GuiWidgetType::Panel && w->type != GuiWidgetType::Particle)
        {
            int mode = (int)w->imageMode;
            if (ImGui::Combo("Image Mode", &mode, kImageModeNames, IM_ARRAYSIZE(kImageModeNames)))
            {
                w->imageMode = (GuiImageMode)mode;
                layout.dirty = true;
            }
        }

        // How the texture is fitted inside the widget rect.
        if (w->type != GuiWidgetType::Particle)
        {
            int fit = (int)w->imageFit;
            if (ImGui::Combo("Image Fit", &fit, kImageFitNames, IM_ARRAYSIZE(kImageFitNames)))
            {
                w->imageFit = (GuiImageFit)fit;
                layout.dirty = true;
            }
            if (w->type != GuiWidgetType::Panel && w->imageMode == GuiImageMode::Filled)
                if (ImGui::SliderFloat("Fill Amount", &w->fillAmount, 0.0f, 1.0f))
                    layout.dirty = true;
        }
    }

    // ---- Flipbook (spritesheet animation of the widget's texture) --------
    if (hasImage && ImGui::CollapsingHeader("Flipbook (Sprite Sheet)"))
    {
        if (ImGui::Checkbox("Enable Flipbook", &w->flipbookEnabled))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Animate the widget texture as a sprite sheet.\n"
                              "Frames advance with the UI clock; a cinematic 'UiFrame' UI track\n"
                              "can pin the frame instead (0..frames-1).");
        if (w->flipbookEnabled)
        {
            int cols = w->flipbookColumns;
            if (ImGui::DragInt("Columns", &cols, 0.1f, 1, 64))
            {
                w->flipbookColumns = ImClamp(cols, 1, 64);
                layout.dirty = true;
            }
            int rows = w->flipbookRows;
            if (ImGui::DragInt("Rows", &rows, 0.1f, 1, 64))
            {
                w->flipbookRows = ImClamp(rows, 1, 64);
                layout.dirty = true;
            }
            if (ImGui::DragFloat("Frames / Second", &w->flipbookFps, 0.25f, 0.0f, 120.0f, "%.1f"))
                layout.dirty = true;
            if (ImGui::Checkbox("Loop", &w->flipbookLoop))
                layout.dirty = true;
            if (ImGui::Checkbox("Random Start Frame", &w->flipbookRandomStart))
                layout.dirty = true;
            if (!w->flipbookRandomStart)
            {
                const int frameMax = ImMax(0, w->flipbookColumns * w->flipbookRows - 1);
                int sf = w->flipbookStartFrame;
                if (ImGui::DragInt("Start Frame", &sf, 0.1f, 0, frameMax))
                {
                    w->flipbookStartFrame = ImClamp(sf, 0, frameMax);
                    layout.dirty = true;
                }
            }
            ImGui::TextDisabled("%d frames (%d x %d)",
                                w->flipbookColumns * w->flipbookRows,
                                w->flipbookColumns, w->flipbookRows);
        }
    }

    // ---- Particle effect (Particle widget) -------------------------------
    if (w->type == GuiWidgetType::Particle &&
        ImGui::CollapsingHeader("Particle Effect", ImGuiTreeNodeFlags_DefaultOpen))
    {
        std::string preview = "(None)";
        if (!w->particleAssetUuid.empty())
        {
            if (manager)
            {
                auto it = manager->fileMap.find(w->particleAssetUuid);
                if (it != manager->fileMap.end())
                    preview = fs::path(it->second.path.c_str()).stem().string();
                else
                    preview = w->particleAssetUuid.substr(0, 8) + "...";
            }
            else
            {
                preview = w->particleAssetUuid.substr(0, 8) + "...";
            }
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("Particle Asset", preview.c_str()))
        {
            if (ImGui::Selectable("(None)", w->particleAssetUuid.empty()))
            {
                w->particleAssetUuid.clear();
                layout.dirty = true;
            }
            if (manager && manager->projectOpened)
            {
                struct Entry { std::string uuid; std::string name; };
                std::vector<Entry> entries;
                for (const auto& kv : manager->fileMap)
                    if (kv.second.type == "particle")
                        entries.push_back({ kv.first,
                                            fs::path(kv.second.path.c_str()).stem().string() });
                std::sort(entries.begin(), entries.end(),
                          [](const Entry& a, const Entry& b) { return a.name < b.name; });
                for (const Entry& e : entries)
                {
                    ImGui::PushID(e.uuid.c_str());
                    if (ImGui::Selectable(e.name.c_str(), w->particleAssetUuid == e.uuid))
                    {
                        w->particleAssetUuid = e.uuid;
                        layout.dirty = true;
                    }
                    ImGui::PopID();
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Project .particle asset played in 2D around the widget centre.");
        if (ImGui::DragFloat("Speed", &w->particleSpeed, 0.01f, 0.0f, 10.0f, "%.2fx"))
            layout.dirty = true;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Simulation time scale. 0 freezes the effect.");
        ImGui::TextDisabled("Emitters are simulated in 2D (reference units) around the widget centre.");
        ImGui::TextDisabled("Sprites come from the .particle asset; Particle Sprite overrides them.");
        ImGui::TextDisabled("Color tints the effect and its alpha acts as an overall opacity.");
    }

    // ---- Panel border / corner images ------------------------------------
    if (w->type == GuiWidgetType::Panel &&
        ImGui::CollapsingHeader("Borders & Corners", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::TextDisabled("Slice sizes define edge thickness and corner size.");
        static const char* borderLabels[4] = {
            "Top Border", "Bottom Border", "Left Border", "Right Border"
        };
        for (int i = 0; i < 4; ++i)
        {
            const ImGuiTreeNodeFlags hflags = w->panelBorder[i].uuid.empty()
                                                  ? 0 : ImGuiTreeNodeFlags_DefaultOpen;
            if (ImGui::CollapsingHeader(borderLabels[i], hflags))
                drawImageSlotEditor(w, 1 + i, borderLabels[i],
                                    w->panelBorder[i].uuid,
                                    w->panelBorder[i].cropEnabled,
                                    w->panelBorder[i].cropRect);
        }
        static const char* cornerLabels[4] = {
            "Top-Left Corner", "Top-Right Corner",
            "Bottom-Left Corner", "Bottom-Right Corner"
        };
        for (int i = 0; i < 4; ++i)
        {
            const ImGuiTreeNodeFlags hflags = w->panelCorner[i].uuid.empty()
                                                  ? 0 : ImGuiTreeNodeFlags_DefaultOpen;
            if (ImGui::CollapsingHeader(cornerLabels[i], hflags))
                drawImageSlotEditor(w, 5 + i, cornerLabels[i],
                                    w->panelCorner[i].uuid,
                                    w->panelCorner[i].cropEnabled,
                                    w->panelCorner[i].cropRect);
        }
    }

    // ---- Button hover / pressed states -----------------------------------
    if (w->type == GuiWidgetType::Button &&
        ImGui::CollapsingHeader("Button States", ImGuiTreeNodeFlags_DefaultOpen))
    {
        auto drawState = [&](const char* title, GuiButtonStateStyle& st,
                             int imageSlot, int fontSlot)
        {
            ImGui::PushID(imageSlot * 16 + fontSlot);
            bool en = st.enabled;
            if (ImGui::Checkbox(("Enable " + std::string(title)).c_str(), &en))
            {
                if (en)
                {
                    // Initialise the state from the widget's normal style so the
                    // user starts from the current look and tweaks from there.
                    st.textureUuid = w->textureUuid;
                    st.imageFit = w->imageFit;
                    st.imageCropEnabled = w->imageCropEnabled;
                    for (int i = 0; i < 4; ++i)
                    {
                        st.imageCropRect[i] = w->imageCropRect[i];
                        st.color[i] = w->color[i];
                        st.borderColor[i] = w->borderColor[i];
                        st.textColor[i] = w->textColor[i];
                        st.textBorderColor[i] = w->textBorderColor[i];
                    }
                    st.textBorderSize = w->textBorderSize;
                    st.textOffset[0] = w->textOffset[0];
                    st.textOffset[1] = w->textOffset[1];
                    st.textFont = w->textFont;
                    st.textBold = w->textBold;
                    st.textItalic = w->textItalic;
                    st.textUnderline = w->textUnderline;
                    st.textStrikethrough = w->textStrikethrough;
                    st.textEffects = w->textEffects;
                }
                st.enabled = en;
                layout.dirty = true;
            }
            if (st.enabled)
            {
                ImGui::Indent();
                ImGui::SeparatorText("Image");
                drawImageSlotEditor(w, imageSlot, title, st.textureUuid,
                                    st.imageCropEnabled, st.imageCropRect);
                int fit = (int)st.imageFit;
                if (ImGui::Combo("Image Fit", &fit, kImageFitNames, IM_ARRAYSIZE(kImageFitNames)))
                {
                    st.imageFit = (GuiImageFit)fit;
                    layout.dirty = true;
                }
                if (ImGui::ColorEdit4("Background Color", st.color)) layout.dirty = true;
                if (ImGui::ColorEdit4("Border Color", st.borderColor)) layout.dirty = true;

                ImGui::SeparatorText("Text");
                drawTextStyleControls(w->id, fontSlot, st.textColor, st.textBorderColor,
                                      st.textBorderSize, st.textOffset, st.textFont,
                                      st.textBold, st.textItalic, st.textUnderline,
                                      st.textStrikethrough, st.textEffects);
                ImGui::Unindent();
            }
            ImGui::PopID();
        };
        drawState("Hover Style", w->hoverStyle, 9, 1);
        drawState("Pressed Style", w->pressedStyle, 10, 2);
        drawState("Disabled Style", w->disabledStyle, 11, 3);

        ImGui::SeparatorText("Audio");
        drawAudioAssetCombo("Hover Sound", w->hoverAudioUuid);
        drawAudioAssetCombo("Pressed Sound", w->pressedAudioUuid);
        ImGui::TextDisabled("Volume = Global Volume x Global Sound Volume");
    }

    // ---- Button On Click action ------------------------------------------
    if (w->type == GuiWidgetType::Button &&
        ImGui::CollapsingHeader("On Click (Script Function)", ImGuiTreeNodeFlags_DefaultOpen))
    {
        static const char* kActionTargetNames[] = { "Self", "Children", "Scene Object" };
        int target = (int)w->actionTarget;
        if (ImGui::Combo("Target", &target, kActionTargetNames, IM_ARRAYSIZE(kActionTargetNames)))
        {
            w->actionTarget = (GuiButtonActionTarget)target;
            layout.dirty = true;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Self: the object displaying this UI\n"
                              "Children: first descendant defining the function\n"
                              "Scene Object: a specific object in the scene");

        kObject* detectObj = nullptr;

        if (w->actionTarget == GuiButtonActionTarget::SceneObject)
        {
            // Pick the target object from the scene (or drag one in from the Hierarchy).
            kObject* currentObj = w->actionObjectUuid.empty()
                ? nullptr : manager->findObjectByUuid(w->actionObjectUuid);
            std::string currentLabel = "(None)";
            if (currentObj)
                currentLabel = currentObj->getName().empty()
                    ? currentObj->getUuid() : currentObj->getName();

            if (ImGui::BeginCombo("Object", currentLabel.c_str()))
            {
                if (ImGui::Selectable("(None)", w->actionObjectUuid.empty()))
                {
                    w->actionObjectUuid.clear();
                    w->actionFunctionName.clear();
                    layout.dirty = true;
                }
                if (kWorld* world = manager->getWorld())
                {
                    std::vector<kObject*> objects;
                    for (kObject* obj : world->getAllObjects())
                        if (obj) objects.push_back(obj);
                    std::sort(objects.begin(), objects.end(),
                              [](kObject* a, kObject* b)
                              { return a->getName() < b->getName(); });
                    for (kObject* obj : objects)
                    {
                        const kString nm = obj->getName();
                        // Skip internal objects (same rule as the Hierarchy panel).
                        if (!nm.empty() && nm[0] == '_') continue;
                        const std::string label = (nm.empty() ? obj->getUuid() : nm) +
                                                  "##actobj" + obj->getUuid();
                        if (ImGui::Selectable(label.c_str(), obj == currentObj))
                        {
                            w->actionObjectUuid = obj->getUuid();
                            layout.dirty = true;
                        }
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::BeginDragDropTarget())
            {
                if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("SCENE_OBJECT"))
                {
                    std::string dropped((const char*)payload->Data, payload->DataSize);
                    if (kObject* droppedObj = manager->findObjectByUuid(dropped))
                    {
                        w->actionObjectUuid = droppedObj->getUuid();
                        layout.dirty = true;
                    }
                }
                ImGui::EndDragDropTarget();
            }
            detectObj = currentObj;
            if (!w->actionObjectUuid.empty() && !currentObj)
                ImGui::TextDisabled("Target object not found in the current scene.");
        }
        else
        {
            // Self / Children resolve against the UI's owning object at runtime.
            // For function detection, use the scene object selected in the editor.
            detectObj = manager->selectedObject;
            if (detectObj)
            {
                const std::string nm = detectObj->getName();
                ImGui::TextDisabled("Detecting from selected object: %s",
                                    nm.empty() ? detectObj->getUuid().c_str() : nm.c_str());
            }
            else
            {
                ImGui::TextDisabled("Select a scene object to auto-detect its functions.");
            }
        }

        // Function selector — auto-detected from scripts/logic graphs attached
        // to the selected object (or its descendants for Children mode).
        std::vector<GuiButtonFunctionEntry> funcs;
        if (detectObj)
        {
            funcs = getButtonFunctions(manager, detectObj,
                                       w->actionTarget == GuiButtonActionTarget::Children);
        }

        std::vector<std::string> names;
        for (const auto& f : funcs) names.push_back(f.name);
        // Keep a previously chosen (now undetected) function visible/selectable.
        if (!w->actionFunctionName.empty() &&
            std::find(names.begin(), names.end(), w->actionFunctionName) == names.end())
            names.push_back(w->actionFunctionName);

        const std::string currentFn = w->actionFunctionName.empty()
            ? "(None)" : w->actionFunctionName;
        if (ImGui::BeginCombo("Function", currentFn.c_str()))
        {
            if (ImGui::Selectable("(None)", w->actionFunctionName.empty()))
            {
                w->actionFunctionName.clear();
                layout.dirty = true;
            }
            for (const std::string& n : names)
            {
                if (ImGui::Selectable(n.c_str(), w->actionFunctionName == n))
                {
                    w->actionFunctionName = n;
                    layout.dirty = true;
                }
            }
            ImGui::EndCombo();
        }
        if (funcs.empty())
        {
            ImGui::TextDisabled(detectObj
                ? "No public zero-argument functions detected."
                : "Select an object first to detect functions.");
        }
        else
        {
            ImGui::TextDisabled("%d public function(s) detected. Only zero-argument functions are callable.",
                                (int)funcs.size());
        }
    }

    // ---- Scroll View -----------------------------------------------------
    if (w->type == GuiWidgetType::ScrollView &&
        ImGui::CollapsingHeader("Scroll View", ImGuiTreeNodeFlags_DefaultOpen))
    {
        int dir = (int)w->scrollDirection;
        if (ImGui::Combo("Direction", &dir, kScrollDirNames, IM_ARRAYSIZE(kScrollDirNames)))
        {
            w->scrollDirection = (GuiScrollDirection)dir;
            layout.dirty = true;
        }
        if (ImGui::Checkbox("Show Scrollbar", &w->showScrollbar)) layout.dirty = true;
        if (ImGui::SliderFloat("Scroll Position", &w->scrollPosition, 0.0f, 1.0f))
            layout.dirty = true;
    }

    // ---- Value (ProgressBar / Slider) ------------------------------------
    if ((w->type == GuiWidgetType::ProgressBar || w->type == GuiWidgetType::Slider) &&
        ImGui::CollapsingHeader("Value", ImGuiTreeNodeFlags_DefaultOpen))
    {
        if (ImGui::DragFloat("Min", &w->minValue, 0.1f)) layout.dirty = true;
        if (ImGui::DragFloat("Max", &w->maxValue, 0.1f)) layout.dirty = true;
        float step = 0.01f * ImMax(1.0f, w->maxValue - w->minValue);
        if (ImGui::SliderFloat("Value", &w->value, w->minValue, w->maxValue, "%.3f"))
            layout.dirty = true;
        (void)step;
    }

    // ---- Toggle ----------------------------------------------------------
    if (w->type == GuiWidgetType::Toggle &&
        ImGui::CollapsingHeader("Toggle", ImGuiTreeNodeFlags_DefaultOpen))
    {
        if (ImGui::Checkbox("Checked", &w->checked)) layout.dirty = true;
    }

    // ---- Line ------------------------------------------------------------
    if (w->type == GuiWidgetType::Line &&
        ImGui::CollapsingHeader("Line", ImGuiTreeNodeFlags_DefaultOpen))
    {
        if (ImGui::Checkbox("Vertical", &w->vertical)) layout.dirty = true;
        if (ImGui::ColorEdit4("Line Color", w->color)) layout.dirty = true;
    }

    if (texturePickerOpenRequested)
    {
        ImGui::OpenPopup("Select Image##guitexturepick");
        texturePickerOpenRequested = false;
    }
    drawTexturePickerPopup();

    ImGui::Separator();
    if (ImGui::Button("Delete Widget", ImVec2(-1.0f, 0.0f)))
    {
        layout.removeWidget(selectedWidget);
        selectedWidget = -1;
        layout.dirty = true;
    }
}

// ===========================================================================
// Main draw
// ===========================================================================

void PanelGui::draw(bool& isOpened)
{
    visible = isOpened;
    if (!isOpened) return;

    ImGui::SetNextWindowSize({ 1100, 720 }, ImGuiCond_FirstUseEver);

    kString title = layout.dirty ? "Ingame UI *" : "Ingame UI";
    title += "###IngameUI";

    ImGuiWindowFlags wflags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
    if (!ImGui::Begin(title.c_str(), &isOpened, wflags))
    {
        focused = false;
        ImGui::End();
        return;
    }

    focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

    // Drop cached GL handles when a different project is opened — those
    // textures belonged to the previous project and are no longer valid.
    if (manager->projectOpened)
    {
        const std::string proj = manager->projectPath.string();
        if (proj != lastProjectPath)
        {
            guiTextureCache.clear();
            guiThumbnailCache.clear();
            lastProjectPath = proj;
            lastTextureReloadGeneration = manager->textureReloadGeneration;
        }
    }

    drawToolbar();
    drawHierarchyPanel();
    drawHierarchySplitter();
    drawPreview();
    drawRenamePopup();

    ImGui::End();
}

// ===========================================================================
// Runtime rendering (used by the Game panel to show .ui layouts in the scene)
// ===========================================================================

bool loadGuiLayoutFromFile(const std::string& path, GuiLayout& outLayout)
{
    std::ifstream f(path);
    if (!f.is_open())
        return false;
    try
    {
        json j;
        f >> j;
        outLayout.fromJson(j);
        if (outLayout.name.empty())
            outLayout.name = fs::path(path).stem().string();
        return true;
    }
    catch (...)
    {
        return false;
    }
}

// Recursive runtime widget painter (no interaction, no selection UI).
//
// Layout rule — the .ui's reference canvas is only an authoring guide: at
// runtime renderGuiLayout stretches the layout to fill the whole game view, so
// the two axes arrive with independent factors:
//   * POSITIONS resolve anchor fractions against the parent's on-screen rect and
//     scale free offsets with the matching axis, so a widget anchored to the
//     bottom-right really lands in the bottom-right corner of the viewport.
//   * SIZES scale per axis with the same factors, so a full-screen panel really
//     covers the viewport even when its aspect ratio differs from the reference.
//   * STRETCH anchors bypass both: the widget fills the parent rect on the
//     stretched axis(es) minus its edge offsets, so a root widget tracks the
//     viewport size directly.
// ---------------------------------------------------------------------------
// Animated widget overrides (cinematic UI tracks)
// ---------------------------------------------------------------------------

/**
 * @brief Effective (post-override) local values used to draw one widget.
 *
 * The static layout stays untouched; cinematic UI tracks replace individual
 * fields for the duration of a frame through GuiWidgetOverrideMap.
 */
struct GuiWidgetEffective
{
    float x = 0.0f;
    float y = 0.0f;
    float scale = 1.0f;
    float rotation = 0.0f;
    float opacity = 1.0f;
    bool  hasFrame = false;      ///< A cinematic UiFrame override is present.
    float frame = 0.0f;          ///< Frame value (rounded to a spritesheet cell).
    bool  hasCrop = false;       ///< True when a flipbook crop rect was resolved.
    float crop[4] = { 0.0f, 0.0f, 1.0f, 1.0f }; ///< Normalized sprite-sheet crop (u0, v0, u1, v1).
};

void guiApplyWidgetOverride(GuiWidgetOverrideMap& map, int widgetId, int channel, float value)
{
    if (widgetId < 0) return;
    GuiWidgetOverride& o = map[widgetId];
    switch (channel)
    {
        case (int)GuiWidgetChannel::X:        o.hasX = true;        o.x = value; break;
        case (int)GuiWidgetChannel::Y:        o.hasY = true;        o.y = value; break;
        case (int)GuiWidgetChannel::Scale:    o.hasScale = true;    o.scale = value; break;
        case (int)GuiWidgetChannel::Rotation: o.hasRotation = true; o.rotation = value; break;
        case (int)GuiWidgetChannel::Opacity:  o.hasOpacity = true;  o.opacity = value; break;
        case (int)GuiWidgetChannel::Frame:    o.hasFrame = true;    o.frame = value; break;
        default: break;
    }
}

/** @brief Resolve the effective local values for @p w from @p overrides (if any). */
static GuiWidgetEffective guiResolveEffective(const GuiWidget& w,
                                              const GuiWidgetOverrideMap* overrides)
{
    GuiWidgetEffective eff;
    eff.x = w.x;
    eff.y = w.y;
    eff.scale = w.scale;
    eff.rotation = w.rotation;
    eff.opacity = w.opacity;
    if (!overrides) return eff;
    auto it = overrides->find(w.id);
    if (it == overrides->end()) return eff;
    const GuiWidgetOverride& o = it->second;
    if (o.hasX)        eff.x = o.x;
    if (o.hasY)        eff.y = o.y;
    if (o.hasScale)    eff.scale = o.scale;
    if (o.hasRotation) eff.rotation = o.rotation;
    if (o.hasOpacity)  eff.opacity = o.opacity;
    if (o.hasFrame) { eff.hasFrame = true; eff.frame = o.frame; }
    return eff;
}

// Virtual pointer state for world-space (render-target) GUI rendering.
static const GuiPointerInput* g_guiPointerInput = nullptr;

// Global gate for runtime widget interaction. Disabled by the Game panel while
// the game is not Playing so HUD buttons stay inert in the editor view.
static bool g_guiRuntimeInputEnabled = true;

void setGuiPointerInput(const GuiPointerInput* input)
{
    g_guiPointerInput = input;
}

void setGuiRuntimeInputEnabled(bool enabled)
{
    g_guiRuntimeInputEnabled = enabled;
}

static ImVec2 guiPointerMousePos()
{
    if (!g_guiRuntimeInputEnabled)
        return ImVec2(-1.0e6f, -1.0e6f);
    return g_guiPointerInput ? g_guiPointerInput->mousePos : ImGui::GetMousePos();
}

static bool guiPointerMouseDown(int button)
{
    if (!g_guiRuntimeInputEnabled)
        return false;
    if (g_guiPointerInput)
        return button >= 0 && button < 3 && g_guiPointerInput->mouseDown[button];
    return ImGui::IsMouseDown((ImGuiMouseButton)button);
}

static bool guiPointerMouseClicked(int button)
{
    if (!g_guiRuntimeInputEnabled)
        return false;
    if (g_guiPointerInput)
        return button >= 0 && button < 3 && g_guiPointerInput->mouseClicked[button];
    return ImGui::IsMouseClicked((ImGuiMouseButton)button);
}

static bool guiPointerMouseReleased(int button)
{
    if (!g_guiRuntimeInputEnabled)
        return false;
    if (g_guiPointerInput)
        return button >= 0 && button < 3 && g_guiPointerInput->mouseReleased[button];
    return ImGui::IsMouseReleased((ImGuiMouseButton)button);
}

static bool guiPointerWindowHovered(ImGuiHoveredFlags flags = 0)
{
    if (!g_guiRuntimeInputEnabled)
        return false;
    return g_guiPointerInput ? g_guiPointerInput->windowHovered
                             : ImGui::IsWindowHovered(flags);
}

static void renderGuiWidgetRuntime(ImDrawList* dl, const GuiWidget& w,
                                   ImVec2 parentPxMin, ImVec2 parentPxSize,
                                   float scaleX, float scaleY,
                                   const GuiTextureResolver& resolveTexture,
                                   const GuiAffine& accWorld,
                                   float accOpacity,
                                   const GuiWidgetEffective& eff,
                                   const GuiSoundPlayer& playSound,
                                   const GuiButtonActionHandler& onButtonAction,
                                   const GuiParticleResolver& resolveParticle,
                                   const GuiRenderClock* clock,
                                   uint64_t audioKeyBase,
                                   const std::string* alignText = nullptr)
{
    if (!w.visible) return;

    // Tracks which runtime button received the most recent mouse-down so the
    // On Click action fires only when the release lands on the same button.
    static uint64_t s_runtimeHudPressedButtonKey = 0;
    static uint64_t s_runtimeVirtualPressedButtonKey = 0;
    uint64_t &runtimePressedButtonKey = g_guiPointerInput
                                            ? s_runtimeVirtualPressedButtonKey
                                            : s_runtimeHudPressedButtonKey;

    // Vertices emitted below are this widget's own visuals and receive its full
    // accumulated transform (own rotation/scale/shear plus ancestors) at the end.
    const int vtxBegin = dl->VtxBuffer.Size;

    // Uniform factor for details that must never stretch (corner radii, border
    // thickness, font size), averaged over the two axes.
    const float scale = (scaleX + scaleY) * 0.5f;

    // Resolve the widget rect: fixed anchors scale the authored size per axis
    // (what lets a right/bottom anchored widget reach the real viewport edge
    // instead of stopping at the letterbox of the saved ratio), while stretch
    // anchors fill the parent (the viewport for root widgets) minus their edge
    // offsets.
    ImVec2 p0, p1;
    guiResolveWidgetRect(w, parentPxMin, parentPxSize, eff.x, eff.y, scaleX, scaleY, p0, p1);
    const ImVec2 size(p1.x - p0.x, p1.y - p0.y);

    // Widget size in reference units for detail sizes (corner radii, borders,
    // line thickness, image boxes). Stretched axes take their extent from the
    // resolved rect so those details follow the stretch as well.
    const ImVec2 refSize(guiAnchorStretchX(w.anchor) ? size.x / scaleX : w.width,
                         guiAnchorStretchY(w.anchor) ? size.y / scaleY : w.height);

    const ImVec2 pivot((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
    const bool localTransformed = eff.rotation != 0.0f || eff.scale != 1.0f ||
                                  w.shearX != 0.0f || w.shearY != 0.0f ||
                                  w.tiltX != 0.0f || w.tiltY != 0.0f || w.tiltZ != 0.0f;
    const bool transformed = localTransformed || !isIdentityXf(accWorld);
    const GuiAffine ownXf = accWorld.compose(
        GuiAffine::fromTransform(pivot, eff.scale, eff.rotation, w.shearX, w.shearY,
                                 w.tiltX, w.tiltY, w.tiltZ));
    const float alpha = ImClamp(accOpacity * ImClamp(eff.opacity, 0.0f, 1.0f), 0.0f, 1.0f);

    // Radii/borders/fonts follow the same uniform factor as the sizes.
    const float cr        = w.cornerRadius * scale;
    const float bw        = ImMax(1.0f, w.borderWidth * scale);

    // Resolve the active Button state from the live mouse position.
    const GuiButtonStateStyle* btnState = nullptr;
    if (w.type == GuiWidgetType::Button)
    {
        bool btnHovered = false;
        bool btnPressed = false;
        if (!w.enabled)
        {
            if (w.disabledStyle.enabled) btnState = &w.disabledStyle;
        }
        else
        {
            const ImVec2 localMouse = ownXf.inverse().transform(guiPointerMousePos());
            btnHovered = w.interactable && alpha > 0.001f &&
                         localMouse.x >= p0.x && localMouse.x <= p1.x &&
                         localMouse.y >= p0.y && localMouse.y <= p1.y;
            btnPressed = btnHovered && guiPointerMouseDown(ImGuiMouseButton_Left);
            if (btnPressed && w.pressedStyle.enabled) btnState = &w.pressedStyle;
            else if (btnHovered && w.hoverStyle.enabled) btnState = &w.hoverStyle;
        }

        const bool active = guiPointerWindowHovered(
            ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
        const uint64_t key = audioKeyBase ^
            ((uint64_t)(uint32_t)w.id * 0x9E3779B97F4A7C15ULL);

        // Button On Click action dispatch. A press must begin and end on this
        // button so dragging off before releasing cancels the click.
        if (w.enabled && w.interactable)
        {
            if (active && btnHovered && guiPointerMouseClicked(ImGuiMouseButton_Left))
                runtimePressedButtonKey = key;
            if (guiPointerMouseReleased(ImGuiMouseButton_Left) && runtimePressedButtonKey == key)
            {
                if (active && btnHovered && onButtonAction && !w.actionFunctionName.empty())
                    onButtonAction(w);
                runtimePressedButtonKey = 0;
            }
        }
        else if (guiPointerMouseReleased(ImGuiMouseButton_Left) && runtimePressedButtonKey == key)
        {
            runtimePressedButtonKey = 0;
        }

        if (playSound)
        {
            const bool hoverNow = active && btnHovered;
            const bool pressNow = active && btnPressed;
            static std::unordered_map<uint64_t, unsigned char> runtimeAudioState;
            auto it = runtimeAudioState.find(key);
            const bool prevHover = it != runtimeAudioState.end() && (it->second & 1);
            const bool prevPress = it != runtimeAudioState.end() && (it->second & 2);
            if (hoverNow && !prevHover && !w.hoverAudioUuid.empty())
                playSound(w.hoverAudioUuid);
            if (pressNow && !prevPress && !w.pressedAudioUuid.empty())
                playSound(w.pressedAudioUuid);
            const unsigned char st = (hoverNow ? 1 : 0) | (pressNow ? 2 : 0);
            if (st) runtimeAudioState[key] = st;
            else runtimeAudioState.erase(key);
        }
    }
    const float* activeColor       = btnState ? btnState->color       : w.color;
    const float* activeBorderColor = btnState ? btnState->borderColor : w.borderColor;
    const ImU32 bgCol     = colorU32(activeColor);
    const ImU32 borderCol = colorU32(activeBorderColor);
    const ImU32 textCol   = colorU32(btnState ? btnState->textColor : w.textColor);
    const std::string& activeTextureUuid      = btnState ? btnState->textureUuid      : w.textureUuid;
    const GuiImageFit  activeImageFit         = btnState ? btnState->imageFit         : w.imageFit;
    const bool         activeImageCropEnabled = btnState ? btnState->imageCropEnabled : w.imageCropEnabled;
    const float*       activeImageCropRect    = btnState ? btnState->imageCropRect    : w.imageCropRect;

    // Honour the widget colour's alpha so images can be faded at runtime.
    // Panel skin images stay opaque (see the preview path for the rationale).
    const ImU32 imageTint = (w.type == GuiWidgetType::Panel)
        ? IM_COL32(255, 255, 255, 255)
        : IM_COL32(255, 255, 255,
                   (int)(ImClamp(activeColor[3], 0.0f, 1.0f) * 255.0f + 0.5f));
    const float fontPx    = ImMax(1.0f, w.fontSize * scale);
    const float fscale    = fontPx / ImGui::GetFontSize();
    const float pad       = ImMax(2.0f, 6.0f * scale);

    GuiTextRenderStyle textStyle;
    textStyle.font = resolveGuiFont(btnState ? btnState->textFont : w.textFont);
    textStyle.color = textCol;
    textStyle.borderColor = colorU32(btnState ? btnState->textBorderColor : w.textBorderColor);
    textStyle.borderSize = (btnState ? btnState->textBorderSize : w.textBorderSize) * scale;
    const float* textOff = btnState ? btnState->textOffset : w.textOffset;
    textStyle.offset = ImVec2(textOff[0] * scale, textOff[1] * scale);
    textStyle.bold = btnState ? btnState->textBold : w.textBold;
    textStyle.italic = btnState ? btnState->textItalic : w.textItalic;
    textStyle.underline = btnState ? btnState->textUnderline : w.textUnderline;
    textStyle.strikethrough = btnState ? btnState->textStrikethrough : w.textStrikethrough;
    const GuiTextEffects& fx = btnState ? btnState->textEffects : w.textEffects;
    textStyle.glow = fx.glow;
    textStyle.glowColor = colorU32(fx.glowColor);
    textStyle.glowSize = fx.glowSize * scale;
    textStyle.dropShadow = fx.dropShadow;
    textStyle.shadowColor = colorU32(fx.shadowColor);
    textStyle.shadowOffset = ImVec2(fx.shadowOffset[0] * scale, fx.shadowOffset[1] * scale);
    textStyle.emboss = fx.emboss;

    auto textSize = [&](const std::string& s) -> ImVec2
    {
        ImVec2 ts = ImGui::CalcTextSize(s.c_str());
        return ImVec2(ts.x * fscale, ts.y * fscale);
    };
    auto drawTextAligned = [&](const std::string& s, ImU32 col)
    {
        GuiTextRenderStyle st = textStyle;
        st.color = col;
        guiDrawAlignedText(dl, p0, p1, pad, w.textAlign, s, fontPx, st, alignText);
    };
    auto drawSolid = [&]()
    {
        if (w.fillBackground) dl->AddRectFilled(p0, p1, bgCol, cr);
        if (w.showBorder)     dl->AddRect(p0, p1, borderCol, cr, 0, bw);
    };

    switch (w.type)
    {
        case GuiWidgetType::Text:
            if (w.fillBackground) dl->AddRectFilled(p0, p1, bgCol, cr);
            if (w.showBorder)     dl->AddRect(p0, p1, borderCol, cr, 0, bw);
            drawTextAligned(w.text, textCol);
            break;

        case GuiWidgetType::Button:
        {
            drawSolid();
            // Background texture (normal, hover or pressed), drawn under the label.
            if (resolveTexture && !activeTextureUuid.empty())
            {
                GuiTextureInfo tex = resolveTexture(activeTextureUuid);
                if (tex.glId != 0)
                {
                    ImVec2 cmin, cmax;
                    guiClipRect(p0, p1, ownXf, transformed, cmin, cmax);
                    const bool cropEnabled = eff.hasCrop ? true : activeImageCropEnabled;
                    const float* cropRect = eff.hasCrop ? eff.crop : activeImageCropRect;
                    drawGuiImageFitted(dl, tex.glId, tex.size, p0, p1, activeImageFit,
                                       cropEnabled, cropRect, imageTint,
                                       &cmin, &cmax);
                }
            }
            drawTextAligned(w.text, textCol);
            break;
        }

        case GuiWidgetType::Panel:
        {
            drawSolid();
            // Optional background image (textureUuid) fitted over the fill.
            if (resolveTexture && !w.textureUuid.empty())
            {
                GuiTextureInfo tex = resolveTexture(w.textureUuid);
                if (tex.glId != 0)
                {
                    ImVec2 cmin, cmax;
                    guiClipRect(p0, p1, ownXf, transformed, cmin, cmax);
                    const bool cropEnabled = eff.hasCrop ? true : w.imageCropEnabled;
                    const float* cropRect = eff.hasCrop ? eff.crop : w.imageCropRect;
                    drawGuiImageFitted(dl, tex.glId, tex.size, p0, p1, w.imageFit,
                                       cropEnabled, cropRect, imageTint,
                                       &cmin, &cmax);
                }
            }
            if (resolveTexture)
                drawGuiPanelBorderImages(dl, w, p0, p1, scale, imageTint, resolveTexture);
            if (w.showCorners)
            {
                float sl = w.sliceLeft * scale, sr = w.sliceRight * scale;
                float st = w.sliceTop * scale,  sb = w.sliceBottom * scale;
                ImU32 cc = IM_COL32(255, 200, 80, 150);
                float t = ImMax(1.0f, 1.5f * scale);
                dl->AddLine(ImVec2(p0.x, p0.y), ImVec2(p0.x + sl, p0.y), cc, t);
                dl->AddLine(ImVec2(p0.x, p0.y), ImVec2(p0.x, p0.y + st), cc, t);
                dl->AddLine(ImVec2(p1.x - sr, p0.y), ImVec2(p1.x, p0.y), cc, t);
                dl->AddLine(ImVec2(p1.x, p0.y), ImVec2(p1.x, p0.y + st), cc, t);
                dl->AddLine(ImVec2(p0.x, p1.y - sb), ImVec2(p0.x, p1.y), cc, t);
                dl->AddLine(ImVec2(p0.x, p1.y), ImVec2(p0.x + sl, p1.y), cc, t);
                dl->AddLine(ImVec2(p1.x - sr, p1.y), ImVec2(p1.x, p1.y), cc, t);
                dl->AddLine(ImVec2(p1.x, p1.y - sb), ImVec2(p1.x, p1.y), cc, t);
            }
            break;
        }

        case GuiWidgetType::Image:
        {
            bool drawn = false;
            if (resolveTexture && !w.textureUuid.empty())
            {
                GuiTextureInfo tex = resolveTexture(w.textureUuid);
                if (tex.glId != 0)
                {
                    // ---- Viewport aspect compensation ----------------------
                    // The widget rect is stretched on each axis to fill the
                    // viewport, so a Fill image would inherit that stretch and
                    // look squashed whenever the viewport ratio differs from the
                    // document's reference canvas. Draw it into a box that keeps
                    // the authored (reference-space) proportions, sized to stay
                    // inside the widget rect, so the image looks exactly as it
                    // did in the editor at any viewport aspect ratio.
                    //
                    // Sizing uses min(scaleX, scaleY), i.e. the largest uniform
                    // scale that still fits the widget rect, so the box never
                    // overflows and needs no clipping. When the two scales match
                    // (reference ratio) the box equals the widget rect and this
                    // is a no-op.
                    //
                    // Only Fill needs this: Cover/Contain/ScaleDown/None already
                    // derive their size from the texture's own aspect ratio, so
                    // they can safely keep the full widget rect.
                    ImVec2 boxMin = p0;
                    ImVec2 boxMax = p1;
                    if (w.imageFit == GuiImageFit::Fill)
                    {
                        const float k  = ImMin(scaleX, scaleY);
                        const float bw = refSize.x * k;
                        const float bh = refSize.y * k;
                        boxMin = ImVec2((p0.x + p1.x) * 0.5f - bw * 0.5f,
                                        (p0.y + p1.y) * 0.5f - bh * 0.5f);
                        boxMax = ImVec2(boxMin.x + bw, boxMin.y + bh);
                    }

                    ImVec2 cmin, cmax;
                    guiClipRect(p0, p1, ownXf, transformed, cmin, cmax);
                    const bool cropEnabled = eff.hasCrop ? true : w.imageCropEnabled;
                    const float* cropRect = eff.hasCrop ? eff.crop : w.imageCropRect;
                    drawGuiImageFitted(dl, tex.glId, tex.size, boxMin, boxMax, w.imageFit,
                                       cropEnabled, cropRect, imageTint,
                                       &cmin, &cmax);
                    drawn = true;
                }
            }
            if (!drawn)
                drawSolid();
            break;
        }

        case GuiWidgetType::Spacer:
            // Invisible layout spacer — occupies space, draws nothing.
            break;

        case GuiWidgetType::Line:
        {
            ImU32 c = colorU32(w.color);
            if (w.vertical)
            {
                float cx = (p0.x + p1.x) * 0.5f;
                float t = ImMax(1.0f, refSize.x * scale);
                dl->AddRectFilled(ImVec2(cx - t * 0.5f, p0.y), ImVec2(cx + t * 0.5f, p1.y), c);
            }
            else
            {
                float cy = (p0.y + p1.y) * 0.5f;
                float t = ImMax(1.0f, refSize.y * scale);
                dl->AddRectFilled(ImVec2(p0.x, cy - t * 0.5f), ImVec2(p1.x, cy + t * 0.5f), c);
            }
            break;
        }

        case GuiWidgetType::ScrollView:
        {
            drawSolid();
            bool vert = (w.scrollDirection == GuiScrollDirection::Vertical ||
                         w.scrollDirection == GuiScrollDirection::Both);
            bool horz = (w.scrollDirection == GuiScrollDirection::Horizontal ||
                         w.scrollDirection == GuiScrollDirection::Both);
            if (w.showScrollbar && vert)
            {
                float gw = ImMax(4.0f, 7.0f * scale);
                dl->AddRectFilled(ImVec2(p1.x - gw, p0.y), ImVec2(p1.x, p1.y), IM_COL32(0, 0, 0, 90));
                float hs = (p1.y - p0.y) * 0.35f;
                float hy = p0.y + ((p1.y - p0.y) - hs) * ImClamp(w.scrollPosition, 0.0f, 1.0f);
                dl->AddRectFilled(ImVec2(p1.x - gw, hy), ImVec2(p1.x, hy + hs),
                                  IM_COL32(160, 160, 170, 200), 3.0f);
            }
            if (w.showScrollbar && horz)
            {
                float gh = ImMax(4.0f, 7.0f * scale);
                dl->AddRectFilled(ImVec2(p0.x, p1.y - gh), ImVec2(p1.x, p1.y), IM_COL32(0, 0, 0, 90));
                float ws = (p1.x - p0.x) * 0.35f;
                float wx = p0.x + ((p1.x - p0.x) - ws) * ImClamp(w.scrollPosition, 0.0f, 1.0f);
                dl->AddRectFilled(ImVec2(wx, p1.y - gh), ImVec2(wx + ws, p1.y),
                                  IM_COL32(160, 160, 170, 200), 3.0f);
            }
            break;
        }

        case GuiWidgetType::ProgressBar:
        {
            float frac = (w.maxValue > w.minValue)
                             ? (w.value - w.minValue) / (w.maxValue - w.minValue) : 0.0f;
            frac = ImClamp(frac, 0.0f, 1.0f);
            dl->AddRectFilled(p0, p1, IM_COL32(40, 40, 48, 255), cr);
            dl->AddRectFilled(p0, ImVec2(p0.x + (p1.x - p0.x) * frac, p1.y),
                              colorU32(w.color), cr);
            if (w.showBorder) dl->AddRect(p0, p1, borderCol, cr, 0, bw);
            break;
        }

        case GuiWidgetType::Toggle:
        {
            float r = (p1.y - p0.y) * 0.5f;
            ImU32 track = w.checked ? colorU32(w.color) : IM_COL32(70, 70, 78, 255);
            dl->AddRectFilled(p0, p1, track, r);
            float kr = ImMax(2.0f, r - 2.0f * scale);
            float kx = w.checked ? (p1.x - r) : (p0.x + r);
            dl->AddCircleFilled(ImVec2(kx, (p0.y + p1.y) * 0.5f), kr, IM_COL32(240, 240, 240, 255));
            break;
        }

        case GuiWidgetType::Slider:
        {
            float frac = (w.maxValue > w.minValue)
                             ? (w.value - w.minValue) / (w.maxValue - w.minValue) : 0.0f;
            frac = ImClamp(frac, 0.0f, 1.0f);
            float cy = (p0.y + p1.y) * 0.5f;
            float th = ImMax(2.0f, 6.0f * scale);
            dl->AddRectFilled(ImVec2(p0.x, cy - th * 0.5f), ImVec2(p1.x, cy + th * 0.5f),
                              IM_COL32(45, 45, 52, 255), th * 0.5f);
            float hx = p0.x + (p1.x - p0.x) * frac;
            dl->AddRectFilled(ImVec2(p0.x, cy - th * 0.5f), ImVec2(hx, cy + th * 0.5f),
                              colorU32(w.color), th * 0.5f);
            dl->AddCircleFilled(ImVec2(hx, cy), ImMax(4.0f, 8.0f * scale),
                                IM_COL32(235, 235, 240, 255));
            break;
        }

        case GuiWidgetType::InputField:
            drawSolid();
            drawTextAligned(w.text, textCol);
            break;

        case GuiWidgetType::Particle:
        {
            // Optional background/border (off by default for Particle widgets).
            drawSolid();
            const std::vector<kParticle>* emitters = nullptr;
            if (resolveParticle && !w.particleAssetUuid.empty())
                emitters = resolveParticle(w.particleAssetUuid);
            if (emitters && !emitters->empty())
            {
                const uint64_t stateKey = audioKeyBase ^
                    ((uint64_t)(uint32_t)w.id * 0x9E3779B97F4A7C15ULL);
                uiPaintParticles(dl, w, p0, p1, scaleX, scaleY, emitters, stateKey,
                                 &resolveTexture, clock);
            }
            break;
        }
    }

    // Children are rendered as separate globally-sorted items by renderGuiLayout().
    // Apply this widget's full accumulated transform to the vertices emitted above.
    if (transformed)
        transformDrawVerticesAffine(dl, vtxBegin, dl->VtxBuffer.Size, ownXf);
    // The opacity override fades this widget's own visuals; children receive the
    // accumulated opacity from renderGuiLayout() and fade with it.
    if (alpha < 0.9999f)
        applyVertexOpacity(dl, vtxBegin, dl->VtxBuffer.Size, alpha);
}

void renderGuiLayout(ImDrawList* dl, const GuiLayout& layout, ImVec2 rectMin, ImVec2 rectMax,
                     const GuiTextureResolver& resolveTexture,
                     const GuiSoundPlayer& playSound,
                     const GuiButtonActionHandler& onButtonAction,
                     const GuiWidgetOverrideMap* overrides,
                     const GuiParticleResolver& resolveParticle,
                     const GuiRenderClock* clock,
                     const GuiWidgetRuntimeTextMap* runtimeText)
{
    const float rectW = rectMax.x - rectMin.x;
    const float rectH = rectMax.y - rectMin.y;
    if (!dl || rectW <= 0.0f || rectH <= 0.0f) return;
    if (layout.canvasWidth <= 0 || layout.canvasHeight <= 0) return;

    // The reference canvas is only an authoring resolution: stretch the layout to
    // fill the destination rect so widgets reach the real viewport edges at any
    // aspect ratio. The saved canvas ratio is no longer enforced by letterboxing —
    // it is used purely to derive the two per-axis scales.
    const float scaleX = rectW / (float)layout.canvasWidth;
    const float scaleY = rectH / (float)layout.canvasHeight;
    if (scaleX <= 0.0f || scaleY <= 0.0f) return;

    // Collect all visible widgets with resolved geometry, inherited scroll clip
    // and accumulated transform; draw them in a global order (higher order sits
    // in front even across different parents).
    struct RuntimeDrawItem
    {
        const GuiWidget* w = nullptr;
        ImVec2 parentPxMin = ImVec2(0.0f, 0.0f);
        ImVec2 parentPxSize = ImVec2(0.0f, 0.0f);
        GuiAffine accWorld;
        float accOpacity = 1.0f;
        GuiWidgetEffective eff;
        bool hasClip = false;
        ImVec2 clipMin = ImVec2(0.0f, 0.0f);
        ImVec2 clipMax = ImVec2(0.0f, 0.0f);
        int preIndex = 0;
    };
    std::vector<RuntimeDrawItem> items;
    int preIndex = 0;
    const float uniformScale = (scaleX + scaleY) * 0.5f;
    std::function<void(const GuiWidget&, ImVec2, ImVec2, const GuiAffine&, float,
                       bool, ImVec2, ImVec2)> collect;
    collect = [&](const GuiWidget& w, ImVec2 parentPxMin, ImVec2 parentPxSize,
                  const GuiAffine& accWorld, float accOpacity,
                  bool hasClip, ImVec2 clipMin, ImVec2 clipMax)
    {
        if (!w.visible) return;
        // Cinematic UI tracks replace individual widget fields for this frame
        // without touching the cached layout; children inherit the effective
        // transform and opacity exactly like the authored values.
        GuiWidgetEffective eff = guiResolveEffective(w, overrides);
        // Flipbook spritesheet: resolve the frame from the UiFrame override or
        // the UI render clock so the crop propagates into the widget painter.
        if (guiResolveFlipbookCrop(w, eff.hasFrame, eff.frame,
                                   clock ? clock->time : 0.0f, eff.crop))
            eff.hasCrop = true;
        ImVec2 p0, p1;
        guiResolveWidgetRect(w, parentPxMin, parentPxSize, eff.x, eff.y, scaleX, scaleY, p0, p1);
        const ImVec2 size(p1.x - p0.x, p1.y - p0.y);
        const ImVec2 pivot((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
        const bool localTransformed = eff.rotation != 0.0f || eff.scale != 1.0f ||
                                      w.shearX != 0.0f || w.shearY != 0.0f ||
                                      w.tiltX != 0.0f || w.tiltY != 0.0f || w.tiltZ != 0.0f;
        const bool transformed = localTransformed || !isIdentityXf(accWorld);
        const GuiAffine ownXf = accWorld.compose(
            GuiAffine::fromTransform(pivot, eff.scale, eff.rotation, w.shearX, w.shearY,
                                     w.tiltX, w.tiltY, w.tiltZ));
        const float effOpacity =
            ImClamp(accOpacity * ImClamp(eff.opacity, 0.0f, 1.0f), 0.0f, 1.0f);

        RuntimeDrawItem item;
        item.w = &w;
        item.parentPxMin = parentPxMin;
        item.parentPxSize = parentPxSize;
        item.accWorld = accWorld;
        item.accOpacity = accOpacity;
        item.eff = eff;
        item.hasClip = hasClip;
        item.clipMin = clipMin; item.clipMax = clipMax;
        item.preIndex = preIndex++;
        items.push_back(item);

        bool childClip = hasClip;
        ImVec2 cmin = clipMin, cmax = clipMax;
        if (w.type == GuiWidgetType::ScrollView)
        {
            ImVec2 smin, smax;
            guiClipRect(p0, p1, ownXf, transformed, smin, smax);
            if (childClip)
            {
                cmin.x = ImMax(cmin.x, smin.x); cmin.y = ImMax(cmin.y, smin.y);
                cmax.x = ImMin(cmax.x, smax.x); cmax.y = ImMin(cmax.y, smax.y);
            }
            else
            {
                cmin = smin; cmax = smax;
            }
            childClip = true;
        }
        ImVec2 childParentPos = p0;
        if (w.type == GuiWidgetType::ScrollView)
        {
            if (w.scrollDirection != GuiScrollDirection::Horizontal)
                childParentPos.y -= w.scrollPosition * size.y * 0.5f;
            if (w.scrollDirection != GuiScrollDirection::Vertical)
                childParentPos.x -= w.scrollPosition * size.x * 0.5f;
        }
        for (int cid : w.children)
            if (const GuiWidget* child = layout.findWidget(cid))
                collect(*child, childParentPos, size, ownXf, effOpacity,
                        childClip, cmin, cmax);
    };
    for (int rid : layout.rootIds())
        if (const GuiWidget* w = layout.findWidget(rid))
            collect(*w, rectMin, ImVec2(rectW, rectH), GuiAffine{}, 1.0f, false,
                    ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f));

    std::stable_sort(items.begin(), items.end(),
        [](const RuntimeDrawItem& a, const RuntimeDrawItem& b)
        {
            if (a.w->order != b.w->order) return a.w->order < b.w->order;
            return a.preIndex < b.preIndex;
        });

    const uint64_t audioKeyBase = !layout.uuid.empty()
        ? (uint64_t)std::hash<std::string>{}(layout.uuid)
        : (uint64_t)(uintptr_t)&layout;

    (void)uniformScale;
    for (const RuntimeDrawItem& item : items)
    {
        if (item.hasClip) dl->PushClipRect(item.clipMin, item.clipMax, true);
        // Per-instance text (script-set text / typewriter prefix) is applied
        // by drawing a temporary copy; the cached layout is never mutated.
        const GuiWidget* drawWidget = item.w;
        GuiWidget runtimeCopy;
        const std::string* alignText = nullptr;
        if (runtimeText != nullptr)
        {
            auto textIt = runtimeText->find(item.w->id);
            if (textIt != runtimeText->end())
            {
                runtimeCopy = *item.w;
                runtimeCopy.text = textIt->second.visible;
                // Align against the full text so a revealed prefix stays put.
                alignText = &textIt->second.full;
                drawWidget = &runtimeCopy;
            }
        }
        renderGuiWidgetRuntime(dl, *drawWidget, item.parentPxMin, item.parentPxSize,
                               scaleX, scaleY, resolveTexture, item.accWorld,
                               item.accOpacity, item.eff, playSound, onButtonAction,
                               resolveParticle, clock, audioKeyBase, alignText);
        if (item.hasClip) dl->PopClipRect();
    }
}
