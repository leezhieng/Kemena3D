#pragma once
#include "kemena/kemena.h"
#include "manager.h"
#include "gui_animation.h"
#include <string>
#include <vector>
#include <filesystem>
#include <functional>
#include <unordered_map>

// Forward-declared so this header can be included from manager.h (which includes
// it before `class Manager` is defined) without tripping over the include cycle.
class Manager;

using namespace kemena;
namespace fs = std::filesystem;

// ===========================================================================
// In-game GUI (PanelGui) data model
//
// A .ui document describes a flat list of widgets (each storing its parent
// id and its ordered child ids). Storing the tree flat keeps serialization and
// recursive removal trivial while still allowing arbitrary nesting via the
// hierarchy panel. Layout values are authored in the document's reference
// resolution and scaled at draw time so the preview always fits the panel.
// ===========================================================================

/**
 * @brief The kind of widget a node represents.
 */
enum class GuiWidgetType
{
    Text,        ///< A plain text label.
    Button,      ///< Image button (background texture + optional text).
    Panel,       ///< Image background with nine-slice corners.
    Image,       ///< A standalone image.
    Spacer,      ///< Invisible layout spacer (occupies space, draws nothing).
    Line,        ///< Horizontal or vertical divider line.
    ScrollView,  ///< Clipping container with scrollbars over its children.
    ProgressBar, ///< Value bar between min and max.
    Toggle,      ///< Boolean checkbox.
    Slider,      ///< Float slider between min and max.
    InputField,  ///< Single-line text input field.
    Particle     ///< 2D particle effect (simulated in the UI draw list from a .particle asset).
};

/** @brief Human-readable name for a widget type (used by menus and inspector). */
const char* guiWidgetTypeName(GuiWidgetType t);

/** @brief True when the type can visually contain child widgets. */
bool guiWidgetTypeIsContainer(GuiWidgetType t);

/** @brief Widget types offered by the "Add Widget" dropdown, in menu order. */
const std::vector<GuiWidgetType>& guiWidgetTypes();

/**
 * @brief Where a widget anchors inside its parent's (or the canvas') rect.
 *
 * The first nine anchors place the widget at a fixed point of the parent and
 * keep its authored size. The last three are *stretch* anchors: the widget
 * fills the parent (at runtime, the whole viewport) on the stretched axis(es)
 * and GuiWidget::offsetLeft/Right/Top/Bottom pull its edges inward, so a
 * stretched widget follows the viewport as it resizes.
 */
enum class GuiAnchor
{
    TopLeft, Top, TopRight,
    MiddleLeft, MiddleCenter, MiddleRight,
    BottomLeft, Bottom, BottomRight,
    StretchHorizontal,  ///< Fill the parent's width; Y behaves like Top (uses y/height).
    StretchVertical,    ///< Fill the parent's height; X behaves like TopLeft (uses x/width).
    StretchAll          ///< Fill the parent on both axes (all four edge offsets apply).
};

/** @brief Horizontal alignment of a widget's text. */
enum class GuiTextAlign { Left, Center, Right };

/** @brief How an image is stretched into its rect. */
enum class GuiImageMode { Simple, Sliced, Tiled, Filled };

/**
 * @brief How a texture is fitted inside a widget's rectangle.
 *
 * Mirrors the familiar CSS/Unity image fit modes:
 *  - Cover:     scale to fill the rect, preserving aspect; overflow is cropped.
 *  - Contain:   scale to fit inside the rect, preserving aspect (letterboxed).
 *  - Fill:      stretch to the rect (aspect may change).
 *  - ScaleDown: like Contain but never scales above the texture's native size.
 *  - None:      draw at native pixel size, centred (overflow is cropped).
 */
enum class GuiImageFit { Cover, Contain, Fill, ScaleDown, None };

/** @brief Human-readable name for an image fit mode. */
const char* guiImageFitName(GuiImageFit f);

/** @brief GPU texture plus its pixel size, resolved for a .ui image asset. */
struct GuiTextureInfo
{
    uint32_t glId = 0;                           ///< GL texture id (0 = none available).
    ImVec2   size = ImVec2(0.0f, 0.0f);          ///< Texture size in pixels.
};

/**
 * @brief Callback that resolves a .ui image asset UUID to its GPU texture.
 *
 * Lets the runtime renderer (a free function with no Manager access) draw real
 * images without depending on the editor's asset system.
 */
using GuiTextureResolver = std::function<GuiTextureInfo(const std::string& assetUuid)>;

/**
 * @brief Callback that plays a UI sound once, given a project audio asset UUID.
 *
 * Used by the runtime renderer so Button hover/pressed sounds can be played
 * without the renderer depending on the editor's Manager.
 */
using GuiSoundPlayer = std::function<void(const std::string& audioAssetUuid)>;

/**
 * @brief 3x3 homogeneous 2D transform used to rotate/scale/shear/tilt a widget's subtree.
 *
 * Stored row-major as
 *   x' = (m[0]*x + m[1]*y + m[2]) / w
 *   y' = (m[3]*x + m[4]*y + m[5]) / w
 *   w  =  m[6]*x + m[7]*y + m[8]
 * A pure 2D transform keeps the bottom row at (0, 0, 1); tilting a widget out of
 * the screen plane fills it in, which yields a perspective divide. A widget's
 * own transform is applied about its rectangle centre so rotation, scale, shear
 * and tilt never move the widget's authored anchor position.
 */
struct GuiAffine
{
    float m[9] = { 1.0f, 0.0f, 0.0f,
                   0.0f, 1.0f, 0.0f,
                   0.0f, 0.0f, 1.0f };

    /** @brief Build a scale-then-rotate transform about @p pivot. */
    static GuiAffine fromRotScale(ImVec2 pivot, float scale, float rotationDeg);

    /**
     * @brief Build a tilt -> shear -> scale -> rotate transform about @p pivot.
     *
     * The in-plane part is `R(rotationDeg) * scale * K(shearXDeg, shearYDeg)`
     * with the shear matrix `[[1, tan(shearX)], [tan(shearY), 1]]`; shear angles
     * are clamped just short of ±90° so the tangent stays finite.
     *
     * The tilt angles rotate the widget about the pivot's X / Y / Z axes in 3D
     * (degrees) and the result is projected with a perspective divide, so the
     * widget visibly tips in depth instead of just being squashed. All three
     * default to 0, which reduces the result to the plain 2D affine transform.
     */
    static GuiAffine fromTransform(ImVec2 pivot, float scale, float rotationDeg,
                                   float shearXDeg, float shearYDeg,
                                   float tiltXDeg = 0.0f, float tiltYDeg = 0.0f,
                                   float tiltZDeg = 0.0f);

    /** @brief Compose transforms; the result applies @p rhs first, then `*this`. */
    GuiAffine compose(const GuiAffine& rhs) const;

    /** @brief Apply the transform to a point (perspective divide included). */
    ImVec2 transform(ImVec2 p) const;

    /** @brief Inverse transform (identity when the matrix is singular). */
    GuiAffine inverse() const;
};

/** @brief Which axes a scroll view scrolls along. */
enum class GuiScrollDirection { Vertical, Horizontal, Both };

/**
 * @brief Texture reference with an optional normalized crop rectangle.
 *
 * cropRect is stored as (u0, v0, u1, v1) in 0..1 texture space, so a widget can
 * display a sub-region of an icon sheet/atlas instead of the whole image.
 */
struct GuiImageRef
{
    std::string uuid;                                      ///< Project image asset UUID ("" = none).
    bool        cropEnabled = false;                       ///< Draw only cropRect when true.
    float       cropRect[4] = { 0.0f, 0.0f, 1.0f, 1.0f };  ///< Normalized (u0, v0, u1, v1).
};

/**
 * @brief Extra text effects shared by all text-rendering widgets.
 */
struct GuiTextEffects
{
    bool  glow = false;                                   ///< Draw a soft halo around text.
    float glowColor[4] = { 1.0f, 1.0f, 1.0f, 0.65f };    ///< Glow halo colour.
    float glowSize = 4.0f;                                ///< Glow radius in reference units.
    bool  dropShadow = false;                             ///< Draw an offset shadow behind text.
    float shadowColor[4] = { 0.0f, 0.0f, 0.0f, 0.75f };   ///< Drop shadow colour.
    float shadowOffset[2] = { 2.0f, 2.0f };               ///< Shadow offset in reference units.
    int   emboss = 0;                                     ///< 0 = none, 1 = raised, 2 = sunken.
};

/**
 * @brief Hover/pressed/disabled style overrides for a Button widget.
 *
 * When @ref enabled is true these values replace the widget's normal image,
 * colours and text style while the Button is hovered, pressed or disabled.
 */
struct GuiButtonStateStyle
{
    bool enabled = false;

    // --- Image / background ------------------------------------------------
    std::string textureUuid;                              ///< State image ("" = none).
    GuiImageFit imageFit = GuiImageFit::Fill;             ///< Fit mode for the state image.
    bool        imageCropEnabled = false;                 ///< Use only imageCropRect.
    float       imageCropRect[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    float       color[4]       = { 0.20f, 0.22f, 0.26f, 1.00f }; ///< Background/tint colour.
    float       borderColor[4] = { 0.35f, 0.38f, 0.42f, 1.00f }; ///< Border colour.

    // --- Text --------------------------------------------------------------
    float       textColor[4]       = { 1.00f, 1.00f, 1.00f, 1.00f };
    float       textBorderColor[4] = { 0.00f, 0.00f, 0.00f, 1.00f };
    float       textBorderSize     = 0.0f;
    float       textOffset[2]      = { 0.0f, 0.0f };
    std::string textFont;                                 ///< Font file path ("" = default).
    bool        textBold          = false;
    bool        textItalic        = false;
    bool        textUnderline     = false;
    bool        textStrikethrough = false;
    GuiTextEffects textEffects;                           ///< Glow/shadow/emboss effects.
};

/**
 * @brief Where a Button's On Click action looks for the target script object.
 */
enum class GuiButtonActionTarget
{
    Self,        ///< The scene object that owns/displays the .ui layout.
    Children,    ///< A descendant of the owning object (first one with the function).
    SceneObject  ///< A specific scene object picked by UUID.
};

/**
 * @brief A single in-game GUI widget.
 *
 * Position/size are authored relative to the parent's content rect (or the
 * canvas for root widgets) in reference-resolution units. `anchor` decides
 * which point of the parent the widget's position is measured from, which is
 * what makes HUDs stick to screen edges/corners.
 */
struct GuiWidget
{
    int           id       = -1;             ///< Unique id within the layout.
    int           parentId = -1;             ///< Owning widget id, or -1 for a root widget.
    std::vector<int> children;               ///< Ordered child ids.
    GuiWidgetType type     = GuiWidgetType::Panel;
    std::string   name     = "Widget";

    // --- Layout -----------------------------------------------------------
    float x        = 0.0f;   ///< Position along X (relative to the anchor point).
    float y        = 0.0f;   ///< Position along Y (relative to the anchor point).
    float width    = 200.0f; ///< Width in reference units (ignored on a stretched axis).
    float height   = 100.0f; ///< Height in reference units (ignored on a stretched axis).
    GuiAnchor anchor = GuiAnchor::TopLeft; ///< Anchor used to place the widget.

    // --- Stretch margins (Stretch* anchors only) ---------------------------
    float offsetLeft   = 0.0f; ///< Inward margin from the parent's left edge.
    float offsetRight  = 0.0f; ///< Inward margin from the parent's right edge.
    float offsetTop    = 0.0f; ///< Inward margin from the parent's top edge.
    float offsetBottom = 0.0f; ///< Inward margin from the parent's bottom edge.

    float rotation = 0.0f;   ///< Rotation in degrees about the widget centre.
    float scale    = 1.0f;   ///< Uniform content/local scale.
    float shearX   = 0.0f;   ///< Horizontal shear/skew in degrees (children follow).
    float shearY   = 0.0f;   ///< Vertical shear/skew in degrees (children follow).
    float tiltX    = 0.0f;   ///< Tilt about the X axis in degrees (3D, perspective).
    float tiltY    = 0.0f;   ///< Tilt about the Y axis in degrees (3D, perspective).
    float tiltZ    = 0.0f;   ///< Tilt about the Z axis in degrees (spin in the widget plane).
    float opacity  = 1.0f;   ///< Opacity override multiplying this widget and all children.
    int   order    = 0;      ///< Draw order among siblings (higher renders in front).
    bool  visible  = true;   ///< Hidden widgets are skipped in the preview.
    bool  interactable = true; ///< Disables hit-testing when false.
    bool  enabled  = true;   ///< Disabled widgets can use the Button disabled style.

    // --- Appearance -------------------------------------------------------
    float color[4]       = { 0.20f, 0.22f, 0.26f, 1.00f }; ///< Background/tint colour.
    float textColor[4]   = { 1.00f, 1.00f, 1.00f, 1.00f }; ///< Text colour.
    float borderColor[4] = { 0.35f, 0.38f, 0.42f, 1.00f }; ///< Border colour.
    float borderWidth    = 0.0f;   ///< Border thickness in reference units.
    float cornerRadius   = 0.0f;   ///< Rounded-corner radius in reference units.
    bool  fillBackground = true;   ///< Draw the background rect.
    bool  showBorder     = false;  ///< Draw the border rect.

    // --- Nine-slice (Panel / Sliced images) -------------------------------
    float sliceLeft   = 8.0f;  ///< Left border slice width.
    float sliceRight  = 8.0f;  ///< Right border slice width.
    float sliceTop    = 8.0f;  ///< Top border slice height.
    float sliceBottom = 8.0f;  ///< Bottom border slice height.
    bool  showCorners = true;  ///< Draw the nine-slice corner guides in the preview.

    // --- Text -------------------------------------------------------------
    std::string  text      = "Text";  ///< Label / placeholder content.
    float        fontSize  = 16.0f;   ///< Font size in reference units.
    GuiTextAlign textAlign = GuiTextAlign::Center; ///< Horizontal text alignment.
    bool         wordWrap  = false;   ///< Wrap text inside the widget rect.
    float        textOffset[2] = { 0.0f, 0.0f }; ///< Extra text offset in reference units.
    float        textBorderSize = 0.0f;          ///< Text outline thickness in reference units.
    float        textBorderColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f }; ///< Text outline colour.
    std::string  textFont;             ///< Font file path ("" = default UI font).
    bool         textBold          = false; ///< Faux-bold text.
    bool         textItalic        = false; ///< Italic (oblique) text.
    bool         textUnderline     = false; ///< Underlined text.
    bool         textStrikethrough = false; ///< Strikethrough text.
    GuiTextEffects textEffects;              ///< Glow/shadow/emboss effects.

    // --- Typewriter effect (Text widgets; started from script) ------------
    bool  typewriterEnabled = false;            ///< Enables the effect; it does not auto-play.
    float typewriterCharsPerSecond = 30.0f;     ///< Reveal speed in characters per second.
    float typewriterStartDelay = 0.0f;          ///< Seconds before the first character appears.
    float typewriterPunctuationPause = 0.0f;    ///< Extra seconds after punctuation.

    // --- Image / Button (Panel reuses textureUuid as its background) ------
    std::string   textureUuid;                          ///< Project image asset UUID ("" = none).
    GuiImageMode  imageMode = GuiImageMode::Simple;     ///< How the texture fills the rect.
    GuiImageFit   imageFit  = GuiImageFit::Fill;        ///< How the texture is fitted into the rect.
    float         fillAmount = 1.0f;                    ///< Filled image mode amount (0..1).
    bool          imageCropEnabled = false;             ///< Use only imageCropRect of the texture.
    float         imageCropRect[4] = { 0.0f, 0.0f, 1.0f, 1.0f }; ///< Normalized (u0, v0, u1, v1).

    // --- Flipbook (spritesheet animation of the widget's texture) ----------
    bool  flipbookEnabled     = false; ///< Animate the texture as a sprite sheet.
    int   flipbookColumns     = 1;     ///< Sprite sheet columns (>= 1).
    int   flipbookRows        = 1;     ///< Sprite sheet rows (>= 1).
    float flipbookFps         = 12.0f; ///< Frames per second.
    bool  flipbookLoop        = true;  ///< Repeat when the last frame is reached.
    bool  flipbookRandomStart = false; ///< Start at a random frame (stable per widget id).
    int   flipbookStartFrame  = 0;     ///< First frame when Random Start is off.

    // --- Particle effect (2D, emitted from the widget centre) --------------
    std::string particleAssetUuid;     ///< Project .particle asset UUID ("" = none).
    float       particleSpeed   = 1.0f;///< Simulation time scale (0 freezes, 1 = authored speed).

    // --- Panel skin images (order: Top, Bottom, Left, Right) --------------
    GuiImageRef   panelBorder[4]; ///< Border images for the four edges.
    // --- Panel skin corners (order: TopLeft, TopRight, BottomLeft, BottomRight)
    GuiImageRef   panelCorner[4]; ///< Corner images for the four corners.

    // --- Button hover / pressed / disabled states -------------------------
    GuiButtonStateStyle hoverStyle;    ///< Style used while hovered.
    GuiButtonStateStyle pressedStyle;  ///< Style used while pressed.
    GuiButtonStateStyle disabledStyle; ///< Style used while disabled.

    // --- Button audio (played once per state enter) -----------------------
    std::string hoverAudioUuid;   ///< Sound played once on mouse-over ("" = none).
    std::string pressedAudioUuid; ///< Sound played once on press ("" = none).

    // --- Button On Click action (calls a public script/logic-graph function)
    GuiButtonActionTarget actionTarget = GuiButtonActionTarget::Self; ///< Object resolution mode.
    std::string actionObjectUuid;   ///< Target object UUID for SceneObject mode.
    std::string actionFunctionName; ///< Public function to call ("" = no action).

    // --- ScrollView -------------------------------------------------------
    GuiScrollDirection scrollDirection = GuiScrollDirection::Vertical;
    bool  showScrollbar = true; ///< Draw a scrollbar gutter in the preview.
    float scrollPosition = 0.0f; ///< Normalised scroll offset (0..1) shown in the preview.

    // --- ProgressBar / Slider ---------------------------------------------
    float minValue = 0.0f; ///< Range minimum.
    float maxValue = 1.0f; ///< Range maximum.
    float value    = 0.5f; ///< Current value / fill fraction.

    // --- Toggle -----------------------------------------------------------
    bool checked = true;   ///< Toggle state shown in the preview.

    // --- Line -------------------------------------------------------------
    bool vertical = false; ///< Draw the divider vertically instead of horizontally.
};

/**
 * @brief A whole in-game GUI document (.ui).
 */
struct GuiLayout
{
    std::string uuid;             ///< Unique identifier of this layout.
    std::string name;             ///< Display name.
    bool        dirty = false;    ///< True when unsaved changes exist.

    int canvasWidth  = 1920;      ///< Reference canvas width.
    int canvasHeight = 1080;      ///< Reference canvas height;
    float canvasColor[4] = { 0.10f, 0.11f, 0.13f, 1.00f }; ///< Preview background colour.
    bool  showCanvasGrid = true;  ///< Draw a thirds/grid overlay in the preview.

    std::vector<GuiWidget> widgets; ///< Flat list of all widgets.
    int nextId = 1;                 ///< Id counter for new widgets.

    /** @brief Generate a new unique widget id. */
    int newId() { return nextId++; }

    /** @brief Find a widget by id, or nullptr. */
    GuiWidget* findWidget(int id);
    const GuiWidget* findWidget(int id) const;

    /** @brief Return the root widget (parentId == -1) at or below @p index. */
    std::vector<int> rootIds() const;

    /**
     * @brief Create a widget of @p type under @p parentId (or the canvas when -1).
     * @return The id of the newly created widget.
     */
    int addWidget(GuiWidgetType type, int parentId);

    /** @brief Remove a widget and every descendant of it. */
    void removeWidget(int id);

    /**
     * @brief Detach @p id from its current parent and re-parent it.
     * @param insertBeforeId Optional sibling id to insert before (default -1 = append).
     */
    bool reparentWidget(int id, int newParentId, int insertBeforeId = -1);

    /** @brief Serialize to JSON. */
    nlohmann::json toJson() const;

    /** @brief Deserialize from JSON. */
    void fromJson(const nlohmann::json& j);
};

// ===========================================================================
// PanelGui — the in-game GUI editor panel
// ===========================================================================

/**
 * @brief Editor panel for authoring in-game GUI layouts (.ui files).
 *
 * Layout mirrors the Animator panel: a top toolbar, a left hierarchy column
 * with an "Add Widget" dropdown, a resizable splitter, and a right-hand
 * preview canvas that renders the layout and supports selecting/dragging
 * widgets. The Inspector panel shows the selected widget's properties.
 */
class PanelGui
{
public:
    bool focused = false;  ///< Set each draw() — used by main.cpp's Ctrl+S routing.
    bool visible = false;  ///< True while the GUI editor window is open.

    PanelGui(kGuiManager* setGui, Manager* setManager);

    /** @brief Draw the panel and handle interaction. */
    void draw(bool& isOpened);

    /** @brief Open a .ui file into the editor. */
    void openFile(const std::string& path);

    /** @brief Returns the currently open .ui file path ("" when unsaved). */
    std::string getFilePath() const { return filePath; }

    /** @brief Save the current GUI layout. */
    void saveCurrent() { saveLayout(); }

    /** @brief True when a widget is currently selected. */
    bool hasSelectedWidget() const { return selectedWidget >= 0; }

    /** @brief Id of the currently selected widget, or -1 when none. */
    int getSelectedWidget() const { return selectedWidget; }

    /** @brief Draw the property form for the selected widget (called from the Inspector panel). */
    void drawSelectedInspector();

private:
    // -----------------------------------------------------------------------
    // Core state
    // -----------------------------------------------------------------------
    kGuiManager* gui     = nullptr;
    Manager*     manager = nullptr;

    GuiLayout   layout;   ///< The GUI document being edited.
    std::string filePath; ///< Current .ui file path (empty = unsaved).

    // -----------------------------------------------------------------------
    // Layout / interaction state
    // -----------------------------------------------------------------------
    float hierarchyPanelWidth = 260.0f; ///< Width of the left hierarchy column.
    int   selectedWidget      = -1;     ///< Selected widget id, or -1.
    int   pendingWidgetClick  = -1;     ///< Widget pressed in the list; selected on release.
    int   dragWidget          = -1;     ///< Widget currently being dragged in the preview.
    bool  isDraggingWidget    = false;
    char  searchBuf[128]      = { 0 };  ///< Hierarchy filter text.
    char  textureSearchBuf[128] = { 0 };///< Filter text for the GUI texture picker.
    std::string texturePickerSelected;  ///< Asset UUID highlighted in the GUI image picker modal.
    int   texturePickerWidgetId = -1;   ///< Widget owning the image slot being picked for.
    int   texturePickerSlot = 0;        ///< 0=main, 1..4 borders, 5..8 corners, 9=hover, 10=pressed image.
    bool  texturePickerOpenRequested = false; ///< Defer OpenPopup to the popup's ID scope.
    int   fontPickerWidgetId = -1;      ///< Widget owning the font path being browsed for.
    int   fontPickerSlot = 0;           ///< 0 = normal, 1 = hover, 2 = pressed, 3 = disabled text.
    /// Previous hover/pressed bits per widget id for editor-preview button audio.
    std::unordered_map<int, unsigned char> previewButtonAudioState;

    /// Resolved GPU textures for .ui image widgets, keyed by asset UUID.
    struct GuiTexEntry
    {
        uint32_t glId     = 0;            ///< GL texture id (0 when unavailable).
        ImVec2   size     = ImVec2(0, 0); ///< Texture size in pixels.
        bool     resolved = false;        ///< True once a load was attempted.
    };
    std::unordered_map<std::string, GuiTexEntry> guiTextureCache;
    std::unordered_map<std::string, uint32_t> guiThumbnailCache; ///< GL ids of picker thumbnails.
    std::string lastProjectPath;            ///< Project the texture caches belong to.
    uint64_t lastTextureReloadGeneration = 0; ///< Manager texture reload counter last seen.

    // Rename popup
    int  renameTarget = -1;                 ///< Widget being renamed; -1 = none.
    char renameBuf[128] = { 0 };            ///< Rename text buffer.
    bool openRenamePopup = false;           ///< Request to open the rename modal.

    // Canvas navigation
    ImVec2 canvasOffset = { 0.0f, 0.0f };   ///< Pannable preview offset in screen pixels.
    float  canvasZoom   = 1.0f;             ///< Additional user zoom on top of fit-to-panel.
    bool   isPanning    = false;
    ImVec2 panStartMouse;
    ImVec2 panStartOffset;

    // Cached preview transform for the current frame (set by drawPreview).
    ImVec2 previewOrigin = { 0.0f, 0.0f };  ///< Screen-space top-left of the canvas.
    float  previewScale  = 1.0f;            ///< Reference units -> screen pixels.

    // UI animation clock for the editor preview canvas (set by drawPreview).
    float previewClockTime  = 0.0f; ///< Absolute time in seconds (flipbook frames).
    float previewDeltaTime  = 0.0f; ///< Frame delta in seconds (preview particle step).

    // -----------------------------------------------------------------------
    // Private helpers
    // -----------------------------------------------------------------------
    void drawToolbar();
    void drawHierarchyPanel();
    void drawHierarchySplitter();
    void drawPreview();

    /**
     * @brief Recursively draw a widget (and its children) into the preview.
     * @param accWorld   Transform accumulated from the widget's ancestors (applied
     *                   after this widget's own rotation/scale/shear).
     * @param accOpacity Opacity accumulated from the widget's ancestors, multiplied
     *                   by this widget's own opacity for its whole subtree.
     */
    void drawWidget(ImDrawList* dl, const GuiWidget& w,
                    ImVec2 parentRefPos, ImVec2 parentSize,
                    const GuiAffine& accWorld = GuiAffine{},
                    float accOpacity = 1.0f);

    /**
     * @brief Recursively hit-test widgets, returning the topmost id under @p mouse.
     * @param accWorld Transform accumulated from the widget's ancestors, used to
     *                 map the mouse back into the widget's untransformed rect.
     */
    int hitTestWidgets(const GuiWidget& w, ImVec2 parentRefPos, ImVec2 parentSize,
                       ImVec2 mouse, const GuiAffine& accWorld = GuiAffine{}) const;

    /** @brief Compute a widget's top-left in reference space, honouring its anchor. */
    ImVec2 widgetRefPos(const GuiWidget& w, ImVec2 parentRefPos, ImVec2 parentSize) const;

    /**
     * @brief Compute a widget's rect in reference space, honouring its anchor.
     *
     * Stretch anchors derive the size from the parent size minus the widget's
     * edge margins, so the resolved size can differ from width/height.
     *
     * @param outPos  Receives the top-left corner in reference space.
     * @param outSize Receives the resolved size in reference space.
     */
    void widgetRefRect(const GuiWidget& w, ImVec2 parentRefPos, ImVec2 parentSize,
                       ImVec2& outPos, ImVec2& outSize) const;

    /** @brief Convert a reference-space point to screen space using the cached preview transform. */
    ImVec2 refToScreen(ImVec2 ref) const
    {
        return ImVec2(previewOrigin.x + ref.x * previewScale,
                      previewOrigin.y + ref.y * previewScale);
    }

    /** @brief Recursively draw one row of the hierarchy tree. */
    void drawHierarchyNode(int id, int depth);

    /** @brief Add a child widget to the current selection (or the canvas). */
    int addWidget(GuiWidgetType type);

    /** @brief Build a unique default name for a widget type. */
    std::string uniqueName(const std::string& base) const;

    void drawRenamePopup();
    void drawAddWidgetMenu();

    /**
     * @brief Texture picker popup for the image slot chosen in the Inspector.
     *
     * Lists only project images imported with the "GUI" image type and assigns
     * the chosen asset UUID to the slot recorded by texturePickerWidgetId /
     * texturePickerSlot.
     */
    void drawTexturePickerPopup();

    /** @brief Draw the texture row + crop editor for one image slot of a widget. */
    void drawImageSlotEditor(GuiWidget* w, int slot, const char* label,
                             const std::string& uuid, bool& cropEnabled, float crop[4]);

    /** @brief Combo box listing project audio assets; stores the chosen UUID. */
    void drawAudioAssetCombo(const char* label, std::string& uuid);

    /** @brief Draw text colour/border/offset/font/style/effects controls for one style block. */
    void drawTextStyleControls(int widgetId, int fontSlot,
                               float textColor[4], float textBorderColor[4],
                               float& textBorderSize, float textOffset[2],
                               std::string& textFont,
                               bool& bold, bool& italic, bool& underline, bool& strikethrough,
                               GuiTextEffects& fx);

    /** @brief Drop cached texture ids when the manager reloads textures. */
    void syncTextureReloadCaches();

    /** @brief Resolve a .ui image asset UUID to its GPU texture (cached). */
    GuiTextureInfo resolveWidgetTexture(const std::string& assetUuid);

    /** @brief Resolve an asset UUID to its project thumbnail GL id (cached, 0 = none). */
    uint32_t resolveThumbnail(const std::string& assetUuid);

    // File I/O
    void newLayout();
    void saveLayout();
    void saveLayoutAs();
    void loadLayout(const std::string& path);

    static std::string generateUuid();

    /** @brief SDL file-dialog callback for Save As. */
    static void SDLCALL saveGuiCallback(void* userdata, const char* const* filelist, int filter);

    /** @brief SDL file-dialog callback for picking a text font file. */
    static void SDLCALL fontPickedCallback(void* userdata, const char* const* filelist, int filter);
};

// ===========================================================================
// Runtime helpers — used by the Game panel to display .ui layouts placed in
// the scene (see Manager::getObjectUiAssets / getGuiLayoutForAsset).
// Declared after GuiLayout so the type is complete.
// ===========================================================================

/**
 * @brief Callback invoked when a Button with a configured On Click action is clicked.
 *
 * The runtime renderer (a free function) has no Manager access, so the Game
 * panel supplies this handler to dispatch the widget's script/logic-graph call.
 */
using GuiButtonActionHandler = std::function<void(const GuiWidget& widget)>;

/**
 * @brief Virtual pointer state used when the 2D GUI is rendered off-screen
 *        (world-space 3D GUI panels).
 *
 * When set, the GUI runtime reads hover/press/click state from this struct
 * instead of the global ImGui mouse. Mouse coordinates are in the render
 * target's pixel space, with the same top-left origin ImGui uses.
 */
struct GuiPointerInput
{
    ImVec2 mousePos = ImVec2(-1.0e6f, -1.0e6f);
    ImVec2 mouseDelta = ImVec2(0.0f, 0.0f);
    float  wheel = 0.0f;
    bool   mouseDown[3] = {false, false, false};
    bool   mouseClicked[3] = {false, false, false};
    bool   mouseReleased[3] = {false, false, false};
    bool   windowHovered = false;
};

/** @brief Sets/clears the virtual pointer state used by the 2D GUI runtime. */
void setGuiPointerInput(const GuiPointerInput* input);

/**
 * @brief Enables/disables pointer input for the 2D GUI runtime.
 *
 * When disabled the runtime ignores hover/press/click state entirely: widgets
 * draw in their normal (un-hovered) style, no button hover/press sounds play
 * and no actions fire. The Game panel disables it while the game is not in the
 * Playing state so the HUD stays inert in the stopped/paused editor view.
 * Enabled by default.
 */
void setGuiRuntimeInputEnabled(bool enabled);

/**
 * @brief Callback resolving a .particle project asset to its runtime emitters.
 *
 * The UI renderer has no Manager access, so the Game panel / GUI panel supply
 * this handler to play .particle assets inside a Particle widget. Return
 * nullptr when the asset cannot be resolved.
 */
using GuiParticleResolver = std::function<const std::vector<kParticle>*(const std::string& assetUuid)>;

/**
 * @brief Resolve a project .particle asset into cached runtime emitters.
 *
 * Looks the asset up in Manager::fileMap (type "particle"), parses the file
 * with loadParticleDocFromFile() and converts it with
 * buildParticleRuntimeEmitters(). Results are cached per asset file and
 * reloaded when the file's modification time changes.
 *
 * @return Pointer to the cached emitter list, or nullptr when unavailable.
 */
const std::vector<kParticle>* resolveGuiParticleAsset(Manager* manager, const std::string& assetUuid);

/**
 * @brief Drops the cached emitters of one .particle asset (or all, with "").
 *
 * Called after the Particle Editor saves a .particle file so the next UI paint
 * re-reads the document instead of serving the previous cached emitters.
 */
void invalidateGuiParticleAssetCache(const std::string& assetUuid = std::string());

/** @brief Load a .ui layout from disk. @return false when the file cannot be parsed. */
bool loadGuiLayoutFromFile(const std::string& path, GuiLayout& outLayout);

/**
 * @brief Render a layout into an ImGui draw list, stretched to fill a screen rect.
 *
 * Used at runtime (Game panel) where the layout must scale to the viewport
 * rather than to the editor's preview transform. The document's reference canvas
 * size is only an authoring guide: the layout is scaled independently on each
 * axis to fill the whole destination rect, so widgets land on the true viewport
 * edges instead of being letterboxed to the saved aspect ratio.
 *
 * @param dl              Target draw list.
 * @param layout          Layout to render.
 * @param rectMin         Screen-space top-left of the destination rectangle.
 * @param rectMax         Screen-space bottom-right of the destination rectangle.
 * @param overrides       Optional per-widget value overrides (cinematic UI animation).
 * @param resolveParticle Optional .particle asset resolver for Particle widgets.
 * @param clock           Optional UI animation clock (flipbook frames + particle step).
 * @param runtimeText     Optional per-instance text overrides (script text / typewriter prefix).
 */
void renderGuiLayout(ImDrawList* dl, const GuiLayout& layout, ImVec2 rectMin, ImVec2 rectMax,
                     const GuiTextureResolver& resolveTexture = {},
                     const GuiSoundPlayer& playSound = {},
                     const GuiButtonActionHandler& onButtonAction = {},
                     const GuiWidgetOverrideMap* overrides = nullptr,
                     const GuiParticleResolver& resolveParticle = {},
                     const GuiRenderClock* clock = nullptr,
                     const GuiWidgetRuntimeTextMap* runtimeText = nullptr);
