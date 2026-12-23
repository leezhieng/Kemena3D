#pragma once
#include <unordered_map>
#include <string>

// ===========================================================================
// In-game GUI animation overrides
//
// Cinematic UI tracks never mutate a .ui document: the evaluated widget values
// are handed to renderGuiLayout() as a per-frame override map keyed by widget
// id. Keeping these plain value types in a dependency-free header lets both the
// GUI runtime (panel_gui.h) and the cinematic document model (panel_animation.h)
// share them without an include cycle.
// ===========================================================================

/**
 * @brief Per-frame absolute value overrides for one widget (used by animation).
 *
 * Each enabled field replaces the widget's authored value for the duration of
 * the draw and propagates to its children exactly like the authored value
 * would. The cached GuiLayout is never modified.
 */
struct GuiWidgetOverride
{
    bool  hasX = false;        float x = 0.0f;          ///< Replaces the widget's authored x.
    bool  hasY = false;        float y = 0.0f;          ///< Replaces the widget's authored y.
    bool  hasScale = false;    float scale = 1.0f;      ///< Replaces the widget's authored scale.
    bool  hasRotation = false; float rotation = 0.0f;   ///< Replaces the widget's authored rotation (degrees).
    bool  hasOpacity = false;  float opacity = 1.0f;    ///< Replaces the widget's authored opacity (0..1).
    bool  hasFrame = false;    float frame = 0.0f;      ///< Pins the flipbook spritesheet frame (rounded to a cell).
};

/** @brief Override map keyed by GuiWidget::id. */
using GuiWidgetOverrideMap = std::unordered_map<int, GuiWidgetOverride>;

/**
 * @brief Per-instance text override for one widget.
 *
 * @c visible is the text actually drawn (script-set text or the currently
 * revealed typewriter prefix). @c full is the complete text for this frame;
 * horizontal alignment is measured against @c full so centred/right-aligned
 * text does not shift sideways as characters are revealed. The cached .ui
 * layout is never modified.
 */
struct GuiWidgetRuntimeText
{
    std::string visible;
    std::string full;
};

/** @brief Runtime text overrides keyed by GuiWidget::id. */
using GuiWidgetRuntimeTextMap = std::unordered_map<int, GuiWidgetRuntimeText>;

/** @brief Animation channel ids shared with the cinematic UI track properties. */
enum class GuiWidgetChannel
{
    X = 0,         ///< Widget x in reference units.
    Y = 1,         ///< Widget y in reference units.
    Scale = 2,     ///< Uniform widget scale.
    Rotation = 3,  ///< Widget rotation in degrees.
    Opacity = 4,   ///< Widget opacity (0..1), multiplies the subtree.
    Frame = 5      ///< Flipbook spritesheet frame (rounded to the nearest cell).
};

/**
 * @brief Per-frame animation clock handed to the UI renderer.
 *
 * time advances with the gameplay/editor clock and drives time-based widget
 * animation (Image flipbook frames). delta is the step applied to stateful UI
 * simulations (the Particle widget); delta == 0 freezes them (paused game).
 */
struct GuiRenderClock
{
    float time  = 0.0f; ///< Absolute animation clock in seconds.
    float delta = 0.0f; ///< Frame delta in seconds (0 = frozen simulation).
};

/** @brief Write one animated channel value into @p map for @p widgetId. */
void guiApplyWidgetOverride(GuiWidgetOverrideMap& map, int widgetId, int channel, float value);
