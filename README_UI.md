# Kemena3D Editor UI Rules

**Status: binding invariants.** These rules describe behaviour that must not change when
new editor UI is added. If a task appears to require breaking one of them, stop and get
explicit approval before changing it.

The rules apply to every panel in `Kemena3D/src/` (`panel_hierarchy`, `panel_world`,
`panel_project`, `panel_inspector`, `panel_logicgraph`, `panel_animator`, `panel_animation`,
`panel_particle`, `panel_gui`, `panel_prefab`, `panel_mcp`, and the menu bar).

---

## 1. Drag-and-drop must NEVER change selection or the Inspector

This is the most important rule. Picking up an item to drag it is not a selection action.

### 1.1 The rule
When the user presses the primary mouse button on a draggable item — in the Hierarchy,
Project browser, World viewport, Logic Graph, Animator, or any other panel — the editor
must **not**:

- change the current selection,
- change which object/asset the Inspector is displaying,
- change `lastFocusedPanel`, `selectedObject(s)`, `selectedScene`, or `worldSelected`,
- switch the active editing mode,
- push an undo step or mark the project dirty.

Those things may happen **only** when the primary button is released **without the drag
threshold being crossed**. A press that becomes a drag must leave the entire selection and
Inspector context exactly as it was.

Hovering is also side-effect free: moving the cursor over a row, viewport object, or drop
target only draws highlight/tooltip visuals.

### 1.2 Required behaviour
- **Mouse down:** remember the pressed item (a pending click). Do not commit.
- **Mouse moved past the drag threshold:** cancel the pending click and start the drag.
  The drag payload is built from the *existing* selection (or the pressed item when nothing
  is selected), never by rewriting the selection first.
- **Mouse released over a valid drop target:** deliver the payload. Selection does not
  change unless the drop action itself semantically means "select the result", and even
  then the selection change happens after delivery.
- **Mouse released without dragging:** now apply the normal click semantics (plain, Ctrl,
  Shift) using the modifier state at release time.
- **Released outside / drag cancelled (Esc):** selection and Inspector are unchanged.
- **Right click:** opens a context menu; it must not change selection on mouse-down. If the
  menu needs to act on an unselected item, select it on button-up or make the menu action
  operate on the clicked item without touching the global selection.

### 1.3 Inspector
The Inspector is driven by `Manager`'s selection and `lastFocusedPanel`. A drag must never
mutate either. Do not call `selectObject()`, `clearSelection()`, `setEditorMode()`, or
equivalent functions from a drag-begin, drag-hover, or `AcceptDragDropPayload(...)`
before-delivery path.

Dropping an asset onto an Inspector field changes **only that field's value**, as a single
undo step. It must not switch the Inspector to show the dropped asset.

### 1.4 Viewport picking
Clicking in the World / Game / Prefab viewport selects an object only on button release and
only if the press did not orbit/pan the camera, move a gizmo, or start any other drag. An
orbit/pan that happens to end over an object must not select it.

### 1.5 Reference implementation pattern
The deferred-click pattern already used by the Project browser tree
(`Kemena3D/src/panel_project.cpp`, the `clickPendingUuid` block) is the canonical shape:

```cpp
// On press: remember, do not commit.
if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
    pendingClickId = item.id;              // no selection change here

// ImGui starts the drag after its own threshold. If a drag is active, the
// pending click is abandoned so releasing over a drop target changes nothing.
if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID))
{
    pendingClickId.clear();
    SetDragDropPayload(...);               // built from the existing selection
    /* drag preview */
    ImGui::EndDragDropSource();
}

// On release without a drag: commit the click semantics now.
if (!pendingClickId.empty() && ImGui::IsMouseReleased(ImGuiMouseButton_Left))
{
    if (ImGui::IsItemHovered())
        CommitSelection(item, ImGui::GetIO().KeyCtrl, ImGui::GetIO().KeyShift);
    pendingClickId.clear();
}
```

If a widget cannot defer selection (e.g. `ImGui::Selectable` toggling `selected` on press),
do not use its automatic selection for draggable rows; draw the row and drive selection
yourself as above. Existing immediate-selection paths on draggable rows are legacy and
should be migrated to this pattern when touched.

---

## 2. One active selection context at a time

- Selecting a scene object in the Hierarchy clears the Project browser selection, and
  selecting a project asset clears the scene selection. Never leave both active.
- `Manager::lastFocusedPanel` determines what the Inspector edits. It is derived centrally
  in the main render loop from each panel's per-frame `focused` flag — panels must not
  assign it directly.
- Selection changes are not undoable and never set the dirty flag.

---

## 3. Inspector rules

- The Inspector always reflects the current selection; it is never repurposed as a
  "preview" of a hovered or dragged item.
- A field that accepts drops highlights only while a compatible payload is hovering, and
  applies the value only on delivery.
- Do not rebuild the Inspector's widget tree because of hover or drag state. Conditional
  insertion/removal of widgets during a drag can change ImGui IDs and cancel the drag.
- Use stable IDs for rows and fields (`PushID` on the object/component identity, not on a
  list index that can shift).
- Multi-selection edits apply to every selected object as one undo step; mixed values are
  shown as a neutral/"—" state, never by silently collapsing the selection.

---

## 4. Panel visibility, opening, and focus

- Panel visibility is owned exclusively by the global `showPanel` flags. Nothing else may
  force a panel visible or hidden behind that system.
- Opening an asset records intent, it does not grab focus directly:
  set `showPanel.<panel> = true` and set `pendingFocusWindow = "<window id>"`. The render
  loop applies the focus with `SetNextWindowFocus` immediately before that panel draws.
- A panel sets its own `focused` flag from
  `ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)` during its draw. A hidden
  or closed panel must clear `focused`.
- Never call `ImGui::SetNextWindowFocus()` from inside a panel.
- Closing a panel via its X must also release any mode/state it owns (for example leaving
  isolated cinematic editing), not just hide the window.

---

## 5. Window identity and layout

- Window IDs are part of saved layout state (`layout.ini`, `Config/workspace.ini`,
  `Config/project.json`). Never rename an existing panel window; a rename loses its dock
  position and tab state.
- When the visible title changes (file name, dirty `*`, status), keep the identity stable
  with an explicit `###StableId` (for example `"Cinematic *###CinematicEditor"`).
- Default position/size only: use `ImGuiCond_FirstUseEver` so a user's saved layout always
  wins. New panels must dock into an existing dock node or the default layout, not float.
- Balance every `PushStyleColor` / `PushStyleVar` / `PushID` / `Begin` with its matching
  `Pop` / `End` on all exit paths.

---

## 6. Drag payload conventions

Payload type names are a shared contract between panels. Never reuse a name with a
different memory layout.

| Payload | Contents |
| --- | --- |
| `SCENE_OBJECT` | NUL-terminated scene-object UUID string. |
| `PROJECT_ASSET` | Newline-separated asset UUIDs (multi-selection moves/drags). |

- Copy data out of the payload during the drag callback; the payload pointer is only valid
  there.
- Use `ImGuiDragDropFlags_AcceptBeforeDelivery` for hover highlighting, and apply changes
  only when `payload->IsDelivery()` is true.
- Use `ImGuiDragDropFlags_AcceptNoDrawDefaultRect` when drawing a custom drop indicator
  (insertion line vs. child outline).
- Never begin a drag from a mouse-down handler that already changed state. Let ImGui's drag
  threshold decide whether the gesture is a drag.

---

## 7. Undo and dirty-state rules

- A completed drag-and-drop is **exactly one** undo command, pushed after release.
- A click that only changes selection is never an undo step and never sets `dirty`.
- Never push undo snapshots per frame during a drag. Canvas/graph editors snapshot only
  after the gesture settles.
- Play-mode and isolated-preview edits are temporary: they must not mark the project dirty,
  and the pre-session state must be restored on Stop/Exit.
- Restoring a snapshot must also reconcile selection so it never references a removed or
  disabled object.

---

## 8. Modes are exclusive and owned by one authority

- Game Play, Prefab editing, isolated Cinematic editing, Particle preview, and Animator
  preview cannot be active at the same time.
- Transitions go through the owning panel/manager's public API. A panel must not poke
  another panel's internal mode flag.
- Entering a preview captures the scene once and restores it on exit, including transforms,
  play state, and the project `dirty` flag.

---

## 9. Hover, focus, and side effects

- Hover changes visuals only: highlight, outline, cursor shape, tooltip. It must never
  mutate documents, selection, files, or mode state.
- Do not steal keyboard focus on hover or during a drag.
- Keyboard shortcuts are routed by the focused panel (`focused`) and must respect text
  input state (`getWantTextInput()`): Ctrl+S saves the focused editor's document; Delete,
  Ctrl+C/Ctrl+V and undo/redo act on the focused context.
- Expensive work (disk scans, previews, recompiles) never runs per-frame from hover;
  throttle or cache it.

---

## 10. Container and interaction safety

- Never erase from or insert into a container while iterating it. Record removal indices or
  uuids, then apply after the loop.
- Defer `OpenPopup` requests that originate inside a tab/child to the window's root ID scope
  if the matching `BeginPopup` lives there.
- Canvas-style panels that draw custom content over an invisible background button must
  submit the background first and use `SetNextItemAllowOverlap()` so node/widgets submitted
  afterwards still receive input.
- Every user-visible mutation of a document must be recoverable: either undoable or
  explicitly transient (preview/play).

---

## 11. Review checklist for new editor UI

Copy this into the PR/review when adding or changing UI:

- [ ] Pressing on a draggable item does not change selection or the Inspector.
- [ ] Dragging from an item keeps the original selection and Inspector context.
- [ ] Click (release without movement) commits selection exactly once.
- [ ] Drop targets change only the targeted field/value on delivery.
- [ ] Hover only draws visuals.
- [ ] Drag/drop produces one undo step and one dirty transition, not one per frame.
- [ ] Opening a panel uses `showPanel` + `pendingFocusWindow`, never direct focus steals.
- [ ] Existing window IDs and `###StableId` suffixes are unchanged.
- [ ] All ImGui push/pop and begin/end pairs are balanced on early returns.
- [ ] Mode transitions go through the owning panel/manager API and restore prior state.
