#include "panel_hierarchy.h"
#include "panel_project.h"
#include "commands.h"

using namespace kemena;

PanelHierarchy::PanelHierarchy(kGuiManager *setGuiManager, Manager *setManager, kAssetManager *assetManager, kWorld *setWorld)
	: root("World", "world", 0, "world")
{
	gui = setGuiManager;
	manager = setManager;
	manager->panelHierarchy = this;

	kTexture2D *tex_add = assetManager->loadTexture2DFromResource("ICON_ADD_ROUND_BUTTON", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconAdd = tex_add->getTextureID();

	kTexture2D *tex_mag = assetManager->loadTexture2DFromResource("ICON_MAGNIFIER_LABEL", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconMag = tex_mag->getTextureID();

	// Object type icons
	kTexture2D *tex_world = assetManager->loadTexture2DFromResource("ICON_OBJECT_WORLD", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconWorld = tex_world->getTextureID();

	kTexture2D *tex_scene = assetManager->loadTexture2DFromResource("ICON_OBJECT_SCENE", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconScene = tex_scene->getTextureID();

	kTexture2D *tex_mesh = assetManager->loadTexture2DFromResource("ICON_OBJECT_MESH", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconMesh = tex_mesh->getTextureID();

	kTexture2D *tex_empty = assetManager->loadTexture2DFromResource("ICON_OBJECT_EMPTY", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconEmpty = tex_empty->getTextureID();

	kTexture2D *tex_light = assetManager->loadTexture2DFromResource("ICON_OBJECT_LIGHT", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconLight = tex_light->getTextureID();

	kTexture2D *tex_camera = assetManager->loadTexture2DFromResource("ICON_OBJECT_CAMERA", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconCamera = tex_camera->getTextureID();

	kTexture2D *tex_audio = assetManager->loadTexture2DFromResource("ICON_OBJECT_AUDIO", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconAudio = tex_audio->getTextureID();

	kTexture2D *tex_audio_listener = assetManager->loadTexture2DFromResource("ICON_OBJECT_AUDIO_LISTENER", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconAudioListener = tex_audio_listener->getTextureID();

	kTexture2D *tex_prefab = assetManager->loadTexture2DFromResource("ICON_OBJECT_PREFAB", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconPrefab = tex_prefab->getTextureID();

	kTexture2D *tex_prefab_edited = assetManager->loadTexture2DFromResource("ICON_OBJECT_PREFAB_EDITED", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconPrefabEdited = tex_prefab_edited->getTextureID();

	kTexture2D *tex_terrain = assetManager->loadTexture2DFromResource("ICON_OBJECT_TERRAIN", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconTerrain = tex_terrain->getTextureID();

	kTexture2D *tex_particle = assetManager->loadTexture2DFromResource("ICON_OBJECT_PARTICLE", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconParticle = tex_particle->getTextureID();

	kTexture2D *tex_gui = assetManager->loadTexture2DFromResource("ICON_OBJECT_GUI", "icon", kTextureFormat::TEX_FORMAT_RGBA);
	iconGui = tex_gui->getTextureID();

	world = setWorld;

	root = Node("World", "world", iconWorld, "world");
}

void PanelHierarchy::deselectAll(Node &root)
{
	root.isSelected = false;
	for (auto &child : root.children)
	{
		deselectAll(*child);
	}
}

void PanelHierarchy::drawNode(Node &node, Node &root, int level)
{
	// Sync selection state from the active panel's selection.
	auto &activeSel = manager->getActiveSelectedObjects();
	node.isSelected = std::find(activeSel.begin(), activeSel.end(),
	                             node.uuid) != activeSel.end();

	// Terrain is presented as a single row for the whole tile grid, so it also
	// reads as selected while any of its tiles is the active selection (e.g.
	// after picking a tile in the World viewport).
	bool isTerrainRow = (node.type == "terrain");
	if (!node.isSelected && isTerrainRow && manager->panelTerrain &&
	    manager->panelTerrain->getSelectedTerrainTile(manager->terrainManager))
		node.isSelected = true;

	ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
	if (node.isSelected)
		flags |= ImGuiTreeNodeFlags_Selected;
	if (node.children.empty())
		flags |= ImGuiTreeNodeFlags_Leaf;

	// Only expand world and scene by default
	if (level <= 1)
	{
		flags |= ImGuiTreeNodeFlags_DefaultOpen;
	}

	// Dirty prefab instance roots show a different icon (cube-orange) AND
	// orange text to indicate non-transform changes (e.g. active/static).
	uint32_t drawIcon = node.icon;
	bool isPrefabRoot = false;
	if (!node.isPrefabDescendant && node.type == "prefab")
	{
		// Check if this node corresponds to a dirty prefab instance.
		if (manager->objectMap.count(node.uuid))
		{
			kObject *obj = manager->objectMap[node.uuid].object;
			if (obj && !obj->getPrefabRef().empty() && manager->isPrefabDirty(obj))
			{
				drawIcon = iconPrefabEdited;
				isPrefabRoot = true;
			}
		}
	}

	// Draw the icon
	gui->image(drawIcon, kVec2(16, 16));

	gui->sameLine();

	// Dirty prefab instance root: yellow text. Prefab children are editable in
	// place now (select them and use the Inspector); changes make the instance
	// root dirty, which is what turns this row yellow.
	if (isPrefabRoot)
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.75f, 0.0f, 1.0f)); // yellow/orange

	bool nodeOpen = gui->treeStartEx(node.uuid, node.name, flags);

	if (isPrefabRoot)
		ImGui::PopStyleColor();

	// In prefab mode the hierarchy is flattened (no World/Scene wrapper),
	// so objects start at level 1 instead of level 2.
	int  objectStartLevel = manager->hierarchyShowsPrefab ? 1 : 2;
	bool isObjectRow = (level >= objectStartLevel);

	// Drag source: only for real scene objects, never prefab descendants or the
	// synthetic Terrain row (its tiles are owned by the terrain manager and must
	// not be reparented/reordered).
	if (isObjectRow && !node.isPrefabDescendant && !isTerrainRow &&
		ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID))
	{
		ImGui::SetDragDropPayload("SCENE_OBJECT",
								  node.uuid.c_str(), node.uuid.size() + 1);
		ImGui::TextUnformatted(node.name.c_str());
		ImGui::EndDragDropSource();
	}

	// Drop target: split the row vertically into a top "drop-before"
	// (reorder as preceding sibling) and a bottom "drop-as-child" (reparent).
	// We use AcceptBeforeDelivery so the payload is accessible during hover,
	// letting us draw a custom indicator (line for drop-before, rect for
	// drop-as-child) rather than ImGui's default highlight.
	if (!node.isPrefabDescendant && !isTerrainRow && ImGui::BeginDragDropTarget())
	{
		ImVec2 rmin = ImGui::GetItemRectMin();
		ImVec2 rmax = ImGui::GetItemRectMax();
		float midY = (rmin.y + rmax.y) * 0.5f;
		bool dropBefore = isObjectRow && (ImGui::GetMousePos().y < midY);

		const ImGuiDragDropFlags hoverFlags =
			ImGuiDragDropFlags_AcceptBeforeDelivery |
			ImGuiDragDropFlags_AcceptNoDrawDefaultRect;

		const ImGuiPayload *pProj = ImGui::AcceptDragDropPayload("PROJECT_ASSET", hoverFlags);
		const ImGuiPayload *pScn = ImGui::AcceptDragDropPayload("SCENE_OBJECT", hoverFlags);
		const ImGuiPayload *p = pProj ? pProj : pScn;

		if (p)
		{
			// --- Visual indicator -----------------------------------------
			ImU32 col = ImGui::GetColorU32(ImGuiCol_DragDropTarget);
			if (dropBefore)
			{
				// Thin horizontal line above the row → "insert as previous sibling".
				ImGui::GetForegroundDrawList()->AddLine(
					ImVec2(rmin.x, rmin.y), ImVec2(rmax.x, rmin.y),
					col, 2.0f);
			}
			else
			{
				// Outlined rectangle around the row → "drop as child".
				ImGui::GetForegroundDrawList()->AddRect(
					rmin, rmax, col, 0.0f, 0, 2.0f);
			}

			// --- Delivery -------------------------------------------------
			if (p->IsDelivery())
			{
				if (pProj)
				{
					kString assetUuid((const char *)p->Data);
					// Multi-file project drags pack newline-separated UUIDs; spawn the first.
					{
						auto nl = assetUuid.find('\n');
						if (nl != kString::npos)
							assetUuid = assetUuid.substr(0, nl);
					}
					kObject *spawned = manager->instantiateAssetFromUuid(assetUuid);
					if (spawned && isObjectRow)
					{
						if (dropBefore && manager->objectMap.count(node.uuid))
						{
							kObject *target = manager->objectMap[node.uuid].object;
							kObject *targetParent = target ? target->getParent() : nullptr;
							kString parentUuid = (targetParent && targetParent != manager->getScene()->getRootNode())
													 ? targetParent->getUuid()
													 : kString("");
							manager->reparentObject(spawned->getUuid(), parentUuid);
							manager->reorderBefore(spawned->getUuid(), node.uuid);
						}
						else
						{
							manager->reparentObject(spawned->getUuid(), node.uuid);
						}
					}
				}
				else /* pScn */
				{
					kString draggedUuid((const char *)p->Data);
					if (isObjectRow)
					{
						if (dropBefore && manager->objectMap.count(node.uuid))
						{
							kObject *target = manager->objectMap[node.uuid].object;
							kObject *targetParent = target ? target->getParent() : nullptr;
							kString parentUuid = (targetParent && targetParent != manager->getScene()->getRootNode())
													 ? targetParent->getUuid()
													 : kString("");
							manager->reparentObject(draggedUuid, parentUuid);
							manager->reorderBefore(draggedUuid, node.uuid);
						}
						else
						{
							manager->reparentObject(draggedUuid, node.uuid);
						}
					}
					else if (level == 1)
					{
						// Dropped onto a scene row → reparent to scene root.
						manager->reparentObject(draggedUuid, kString(""));
					}
				}
			}
		}

		ImGui::EndDragDropTarget();
	}

	// Item clicked — commit the click on mouse release instead of press so that
	// starting a drag on a row (e.g. dragging the object onto the inspector
	// panel) doesn't change the selection / inspector contents before the drag
	// has finished. Requiring the row to have just been deactivated (released)
	// while still hovered also prevents a drag-and-drop release over another
	// row from selecting that drop target.
	// Prefab children can be selected and edited directly in the scene. Any
	// change they receive marks the instance root dirty (yellow) and can be
	// written back to the prefab asset with the Inspector's Apply button.
	if (gui->isItemHovered() && gui->isItemDeactivated())
	{
		// Clicking a scene object in particle/animator preview mode returns to GameWorld.
		// PrefabPreview is NOT switched here — the hierarchy shows the prefab scene
		// graph when editing a prefab, and clicking objects there is intentional.
		if (manager->activeMode != Manager::EditorMode::GameWorld &&
		    manager->activeMode != Manager::EditorMode::PrefabPreview)
			manager->setEditorMode(Manager::EditorMode::GameWorld);

		// Disable terrain sculpt mode when selecting a non-terrain object from the
		// hierarchy. Selecting a terrain tile must keep the brush state intact so
		// the Inspector shows exactly the same terrain editor as picking the tile
		// in the World viewport.
		if (manager->panelTerrain && node.type != "terrain")
			manager->panelTerrain->sculpt.active = false;

		// Snapshot selection before change (for undo)
		auto selBefore = manager->getActiveSelectedObjects();
		auto selObjBefore = manager->getActiveSelectedObject();

		if (manager->panelProject != nullptr)
			manager->panelProject->clearSelection();

		const bool ctrl  = gui->isKeyCtrl();
		const bool shift = gui->isKeyShift();
		auto &activeSel = manager->getActiveSelectedObjects();

		// Depth-first display order of selectable rows (skipping the synthetic
		// World/Scene wrapper rows). Used for Shift-click range selection.
		std::vector<Node *> selectableOrder;
		{
			std::function<void(Node &)> walk = [&](Node &n)
			{
				if (!n.uuid.empty() && n.type != "world" && n.type != "scene")
					selectableOrder.push_back(&n);
				for (auto &c : n.children)
					walk(*c);
			};
			walk(root);
		}

		const bool selectableRow = isObjectRow && node.type != "world" &&
		                           node.type != "scene" && !node.uuid.empty();

		if (shift && selectableRow)
		{
			// Shift-click selects the inclusive range between the anchor row
			// and the clicked row. Ctrl+Shift extends the current selection
			// instead of replacing it.
			int anchorIdx = -1;
			int clickIdx  = -1;
			for (int i = 0; i < (int)selectableOrder.size(); ++i)
			{
				if (anchorIdx < 0 && !selectionAnchorUuid.empty() &&
				    selectableOrder[i]->uuid == selectionAnchorUuid)
					anchorIdx = i;
				if (selectableOrder[i] == &node)
					clickIdx = i;
			}

			if (anchorIdx >= 0 && clickIdx >= 0)
			{
				if (!ctrl)
				{
					activeSel.clear();
					for (Node *n : selectableOrder)
						n->isSelected = false;
				}
				int lo = std::min(anchorIdx, clickIdx);
				int hi = std::max(anchorIdx, clickIdx);
				for (int i = lo; i <= hi; ++i)
				{
					if (std::find(activeSel.begin(), activeSel.end(),
					              selectableOrder[i]->uuid) == activeSel.end())
						activeSel.push_back(selectableOrder[i]->uuid);
					selectableOrder[i]->isSelected = true;
				}
				node.isSelected = true;
			}
			else
			{
				// No valid anchor yet: behave like a plain selection and set
				// this row as the new anchor.
				deselectAll(root);
				activeSel.clear();
				activeSel.push_back(node.uuid);
				node.isSelected = true;
				selectionAnchorUuid = node.uuid;
			}
		}
		else if (ctrl && selectableRow)
		{
			// Ctrl-click toggles the clicked row without touching the rest.
			auto it = std::find(activeSel.begin(), activeSel.end(), node.uuid);
			if (it != activeSel.end())
			{
				activeSel.erase(it);
				node.isSelected = false;
			}
			else
			{
				activeSel.push_back(node.uuid);
				node.isSelected = true;
			}
			selectionAnchorUuid = node.uuid;
		}
		else
		{
			// Plain click (or a modifier click on a wrapper row): single select.
			deselectAll(root);
			activeSel.clear();
			activeSel.push_back(node.uuid);
			node.isSelected = true;
			selectionAnchorUuid = node.uuid;
		}

		const bool clickedSelected =
			std::find(activeSel.begin(), activeSel.end(), node.uuid) != activeSel.end();

		std::cout << "Object clicked: " << node.uuid.c_str() << " ,Level:" << level << std::endl;

		kObject *newSelObj = manager->getActiveSelectedObject();

		if (level == 0)
		{
			// Root node.
			if (manager->hierarchyShowsPrefab)
			{
				// In prefab mode, the root IS the first prefab object — select it.
				manager->worldSelected = false;
				manager->selectedScene = nullptr;
				if (manager->objectMap.count(node.uuid))
					manager->getActiveSelectedObject() = manager->objectMap[node.uuid].object;
			}
			else
			{
				manager->worldSelected = true;
				manager->selectedObject = nullptr;
				manager->selectedScene = nullptr;
			}
		}
		else if (level == 1 && !manager->hierarchyShowsPrefab)
		{
			// Scene node clicked (game world only — prefab mode has no scene level).
			manager->worldSelected = false;
			manager->selectedObject = nullptr;
			manager->selectedScene = nullptr;
			kWorld *hWorld = manager->getHierarchyWorld();
			if (hWorld)
			{
				for (kScene *s : hWorld->getScenes())
				{
					if (s->getUuid() == node.uuid)
					{
						manager->selectedScene = s;
						break;
					}
				}
			}
		}
		else
		{
			// Objects
			manager->worldSelected = false;
			manager->selectedScene = nullptr;

			// Resolve through the cached map first (the Hierarchy repopulates it on
			// every refresh), then fall back to a scene-graph lookup. Terrain tiles
			// re-create their mesh when rebuilt, so relying on a single cached
			// pointer made a row click select a dead object (and the Inspector then
			// failed to show the terrain editor).
			kObject *clickedObj = nullptr;
			auto mapIt = manager->objectMap.find(node.uuid);
			if (mapIt != manager->objectMap.end())
				clickedObj = mapIt->second.object;
			if (clickedObj == nullptr)
				clickedObj = manager->findObjectByUuid(node.uuid);

			if (clickedObj != nullptr)
			{
				std::cout << "FOUND: " << node.uuid.c_str() << std::endl;
				if (clickedSelected)
				{
					manager->getActiveSelectedObject() = clickedObj;
				}
				else
				{
					// Ctrl-click removed this row from the selection — point the
					// singular selection at another still-selected object (or
					// clear it) so the Inspector follows the remaining set.
					kObject *fallback = nullptr;
					for (auto it = activeSel.rbegin(); it != activeSel.rend(); ++it)
					{
						auto mapIt2 = manager->objectMap.find(*it);
						if (mapIt2 != manager->objectMap.end() && mapIt2->second.object)
						{
							fallback = mapIt2->second.object;
							break;
						}
						fallback = manager->findObjectByUuid(*it);
						if (fallback)
							break;
					}
					manager->getActiveSelectedObject() = fallback;
				}
				newSelObj = manager->getActiveSelectedObject();
			}
			else
			{
				std::cout << "NOT FOUND: " << node.uuid.c_str() << std::endl;
			}
		}

		// Push selection undo command
		auto selAfter = manager->getActiveSelectedObjects();
		auto selObjAfter = newSelObj;
		if (selBefore != selAfter || selObjBefore != selObjAfter)
		{
			manager->undoRedo.push(std::make_unique<SelectCommand>(
				manager,
				selBefore, selObjBefore,
				selAfter, selObjAfter));
		}
	}

	// Right-click context menu for object rows.
	// A per-node popup ID is required: with a shared ID, every collapsed child
	// of the clicked node (which doesn't push its own ID onto ImGui's ID stack)
	// resolves to the same popup ID, so each of them re-emits the menu items
	// and the context menu shows duplicated Rename/Duplicate/Delete entries.
	if (isObjectRow && !node.isPrefabDescendant && !isTerrainRow)
	{
		const kString ctxPopupId = kString("##HierarchyCtx_") + node.uuid;
		if (ImGui::BeginPopupContextItem(ctxPopupId.c_str()))
		{
			kObject *ctxObj = nullptr;
			if (manager->objectMap.count(node.uuid))
				ctxObj = manager->objectMap[node.uuid].object;

			bool isPrefabRoot = (ctxObj && !ctxObj->getPrefabRef().empty());

			if (isPrefabRoot)
			{
				// Prefab instance root — only show Unpack Prefab.
				if (ImGui::MenuItem("Unpack Prefab"))
					manager->unpackPrefabInstance(ctxObj);
			}
			else
			{
				// Regular object — show Rename, Duplicate, Delete.
				if (ImGui::MenuItem("Rename"))
				{
					strncpy_s(renameBuffer, sizeof(renameBuffer), node.name.c_str(), _TRUNCATE);
					renameNodeUuid = node.uuid;
					manager->selectObject(node.uuid, true);
				}

				if (ImGui::MenuItem("Duplicate"))
				{
					manager->selectObject(node.uuid, true);
					manager->duplicateSelectedObjects();
				}

				if (ImGui::MenuItem("Delete"))
				{
					manager->selectObject(node.uuid, true);
					manager->deleteSelectedObjects();
				}
			}

			ImGui::EndPopup();
		}
	}

	if (nodeOpen)
	{
		level++;

		for (auto &child : node.children)
		{
			drawNode(*child, root, level);
		}
		gui->treePop();
	}
}

void PanelHierarchy::drawHierarchyPanel(Node &root, bool *opened)
{
	// Apply any refresh that was deferred because refreshList() was called
	// while drawNode was still iterating the tree (e.g. from a context-menu
	// action like Duplicate / Delete).
	if (pendingRefresh)
		refreshList();

	gui->beginDisabled(!manager->projectOpened);

	gui->windowStart("Hierarchy", opened);
	{
		focused = gui->isWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

		gui->pushStyleColor(ImGuiCol_Button, kVec4(0, 0, 0, 0));		// Background
		gui->pushStyleColor(ImGuiCol_ButtonHovered, kVec4(0, 0, 0, 0)); // Hover
		gui->pushStyleColor(ImGuiCol_ButtonActive, kVec4(0, 0, 0, 0));	// Pressed

		gui->pushStyleVar(ImGuiStyleVar_ItemSpacing, kVec2(2, 0)); // smaller gap (2px horizontal, 0 vertical)
		gui->pushStyleVar(ImGuiStyleVar_FramePadding, kVec2(3, 3)); // square icon button

		// Add button
		{
			if (gui->imageButton("AddButton", iconAdd, kVec2(20, 20), kVec2(0, 0), kVec2(1, 1), addTint))
			{
			}
			addTint = gui->isItemActive() ? kVec4(1, 1, 1, 0.5f) : kVec4(1, 1, 1, 1);
		}

		gui->popStyleVar(); // FramePadding
		gui->popStyleVar(); // ItemSpacing
		gui->popStyleColor(3);

		// Put search box on the same line
		gui->sameLine(0.0f, 2.0f);

		// Search bar
		gui->pushStyleVar(ImGuiStyleVar_FramePadding, kVec2(4, (26 - gui->getFontSize()) * 0.5f));
		gui->pushItemWidth(-FLT_MIN);

		gui->groupStart();
		{
			float iconSize = gui->getFontSize(); // scale relative to text height
			kVec2 cursor = gui->getCursorScreenPos();

			// Draw the icon over the input box (aligned left-center)
			gui->drawListAddImage(
				iconMag,
				kVec2(cursor.x + 4, cursor.y + (gui->getFrameHeight() - iconSize) * 0.5f),
				kVec2(cursor.x + 4 + iconSize, cursor.y + (gui->getFrameHeight() + iconSize) * 0.5f));

			gui->pushStyleVar(ImGuiStyleVar_FramePadding, kVec2(iconSize + 8, (26 - gui->getFontSize()) * 0.5f));

			// Input aligned with button height
			gui->setNextItemWidth(-FLT_MIN);
			gui->inputTextWithHint("##SearchHierarchy", "Search...", searchBuffer);
		}
		gui->groupEnd();

		gui->popItemWidth();
		gui->popStyleVar(2);

		// Tree view
		{
			float availableHeight = gui->getContentRegionAvail().y - 4; // 4 px spacing

			gui->childStart("HierarchyTree", kVec2(0, availableHeight), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
			{
				if (manager->projectOpened)
					{
						drawingTree = true;
						drawNode(root, root, 0);
						drawingTree = false;
					}
				else
				{
					kString text = "No active world";
					float textWidth = gui->calcTextSize(text).x;
					float columnWidth = gui->getColumnWidth();
					float textX = gui->getCursorPosX() + (columnWidth - textWidth) * 0.5f; // center horizontally
					gui->setCursorPosX(textX);

					gui->text(text);
				}
			}
			gui->childEnd();
		}

		// Inline rename popup — opened from the right-click context menu.
		if (!renameNodeUuid.empty())
		{
			ImGui::OpenPopup("##RenameObject");
			ImVec2 center = ImGui::GetMainViewport()->GetCenter();
			ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
			if (ImGui::BeginPopup("##RenameObject"))
			{
				ImGui::Text("Rename object:");
				ImGui::SetNextItemWidth(250.0f);
				if (ImGui::InputText("##RenameInput", renameBuffer, sizeof(renameBuffer),
									 ImGuiInputTextFlags_EnterReturnsTrue))
				{
					// Apply rename
					if (manager->objectMap.count(renameNodeUuid))
					{
						kObject *obj = manager->objectMap[renameNodeUuid].object;
						if (obj && renameBuffer[0] != '\0')
						{
							obj->setName(kString(renameBuffer));
							refreshList();
						}
					}
					renameNodeUuid.clear();
					ImGui::CloseCurrentPopup();
				}
				ImGui::SameLine();
				if (ImGui::Button("OK"))
				{
					if (manager->objectMap.count(renameNodeUuid))
					{
						kObject *obj = manager->objectMap[renameNodeUuid].object;
						if (obj && renameBuffer[0] != '\0')
						{
							obj->setName(kString(renameBuffer));
							refreshList();
						}
					}
					renameNodeUuid.clear();
					ImGui::CloseCurrentPopup();
				}
				ImGui::SameLine();
				if (ImGui::Button("Cancel"))
				{
					renameNodeUuid.clear();
					ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}
		}
	}
	gui->windowEnd();

	gui->endDisabled();
}

void PanelHierarchy::draw(bool &opened)
{
	if (opened)
		drawHierarchyPanel(root, &opened);
}

void PanelHierarchy::refreshList()
{
	// If called while the tree is being drawn (e.g. from a right-click
	// context-menu action like Duplicate or Delete), defer the rebuild
	// until the next frame.  Destroying the Node tree mid-iteration is a
	// use-after-free that crashes inside drawNode().
	if (drawingTree)
	{
		pendingRefresh = true;
		return;
	}
	pendingRefresh = false;

	manager->objectMap.clear();
	root.children.clear();

	auto pickIcon = [&](kObject *obj, kString &outType) -> uint32_t
	{
		// Prefab-instance roots use the prefab icon regardless of the
		// underlying object type, so they're visually distinct in the tree.
		if (!obj->getPrefabRef().empty())
		{
			outType = "prefab";
			return iconPrefab;
		}

		// Ingame UI layout hosts and particle systems are plain kObjects whose
		// role lives in the editor-side registries / components. Give them their
		// own type + icon instead of showing them as empty objects.
		if (!manager->getObjectUiAsset(obj->getUuid()).empty())
		{
			outType = "ui";
			return iconGui;
		}
		if (!obj->getParticles().empty())
		{
			outType = "particle";
			return iconParticle;
		}
		switch (obj->getType())
		{
		case kNodeType::NODE_TYPE_TERRAIN:
			outType = "terrain";
			return iconTerrain;
		case kNodeType::NODE_TYPE_OBJECT:
		{
			// Check for mesh-based terrain tiles (getSerializeType == "terrain")
			kMesh *mesh = dynamic_cast<kMesh *>(obj);
			if (mesh && mesh->getSerializeType() == "terrain")
			{
				outType = "terrain";
				return iconTerrain;
			}
			outType = "object";
			return iconEmpty;
		}
		case kNodeType::NODE_TYPE_MESH:
		{
			// Check for mesh-based terrain tiles (getSerializeType == "terrain")
			kMesh *mesh = dynamic_cast<kMesh *>(obj);
			if (mesh && mesh->getSerializeType() == "terrain")
			{
				outType = "terrain";
				return iconTerrain;
			}
			outType = "mesh";
			return iconMesh;
		}
		case kNodeType::NODE_TYPE_LIGHT:
			outType = "light";
			return iconLight;
		case kNodeType::NODE_TYPE_CAMERA:
			outType = "camera";
			return iconCamera;
		case kNodeType::NODE_TYPE_DECAL:
			outType = "decal";
			return iconMesh;
		case kNodeType::NODE_TYPE_LIGHT_PROBE_GROUP:
			outType = "light_probe_group";
			return iconEmpty;
		case kNodeType::NODE_TYPE_LIGHT_PROBE:
			outType = "light_probe";
			return iconLight;
		case kNodeType::NODE_TYPE_REFLECTION_PROBE_GROUP:
			outType = "reflection_probe_group";
			return iconEmpty;
		case kNodeType::NODE_TYPE_REFLECTION_PROBE:
			outType = "reflection_probe";
			return iconLight;
		case kNodeType::NODE_TYPE_AUDIO:
			if (!obj->getAudioListeners().empty() && obj->getAudioSources().empty())
			{
				outType = "audio_listener";
				return iconAudioListener;
			}
			outType = "audio";
			return iconAudio;
		default:
			outType = "unknown";
			return iconEmpty;
		}
	};

	// Number of terrain tiles found while walking the current scene. The tiles
	// are internal to the terrain system, so they are collapsed into one
	// "Terrain" row per scene instead of one row each.
	int sceneTerrainTiles = 0;

	// Walk the scene-graph subtree below `obj` and mirror it into the
	// hierarchy panel. `insidePrefab` propagates the disabled state down to
	// every descendant of a prefab instance root.
	std::function<void(Node *, kObject *, bool)> addObject =
		[&](Node *parent, kObject *obj, bool insidePrefab)
	{
		// Skip internal objects whose names start with '_' (e.g. _SunLight_).
		const kString &objName = obj->getName();
		if (!objName.empty() && objName[0] == '_')
			return;

		// Terrain tiles never get their own rows: the whole grid is shown as a
		// single "Terrain" object (appendTerrainRow below).
		if (kMesh *tileMesh = dynamic_cast<kMesh *>(obj))
		{
			if (tileMesh->getSerializeType() == "terrain")
			{
				++sceneTerrainTiles;
				return;
			}
		}

		kString type;
		uint32_t icon = pickIcon(obj, type);

		auto childNode = std::make_unique<Node>(objName, obj->getUuid(), icon, type);
		childNode->isPrefabDescendant = insidePrefab;
		Node *raw = childNode.get();
		parent->children.emplace_back(std::move(childNode));

		manager->objectMap[obj->getUuid()] = ObjectInfo{obj};

		// Anything below a prefab instance root is a prefab descendant.
		bool nextInside = insidePrefab || !obj->getPrefabRef().empty();

		for (kObject *c : obj->getChildren())
			addObject(raw, c, nextInside);
	};

	// Appends the single "Terrain" row for a scene whose walk found tiles. The
	// row selects the tile currently being edited (or the grid's first tile), so
	// clicking it opens the terrain editor in the Inspector.
	auto appendTerrainRow = [&](Node *sceneNode)
	{
		if (sceneTerrainTiles <= 0 || !manager->terrainManager || sceneNode == nullptr)
			return;

		kTerrain *tile = nullptr;
		if (manager->panelTerrain)
			tile = manager->panelTerrain->getSelectedTerrainTile(manager->terrainManager);
		if (tile == nullptr && !manager->terrainManager->getTiles().empty())
			tile = manager->terrainManager->getTiles().begin()->second.get();

		kMesh *tileMesh = tile ? tile->getMesh() : nullptr;
		if (tileMesh == nullptr)
			return;

		auto terrainNode = std::make_unique<Node>(
			"Terrain", tileMesh->getUuid(), iconTerrain, "terrain");
		manager->objectMap[tileMesh->getUuid()] = ObjectInfo{tileMesh};
		sceneNode->children.emplace_back(std::move(terrainNode));
	};

	// Use the manager's active hierarchy world — this switches between the
	// game world and the prefab world depending on which panel is focused.
	kWorld *hWorld = manager->getHierarchyWorld();
	if (!hWorld) return;

	// Filter out internal/editor-overlay scenes (names starting with "_").
	const auto &scenes = hWorld->getScenes();
	std::vector<kScene *> visibleScenes;
	for (kScene *s : scenes)
	{
		if (s && !s->getName().empty() && s->getName()[0] == '_')
			continue;
		visibleScenes.push_back(s);
	}

	bool isPrefab = manager->hierarchyShowsPrefab;

	if (isPrefab && !visibleScenes.empty())
	{
		// Prefab mode: the first top-level prefab object becomes the hierarchy
		// root (replacing "World"), and its children appear recursively beneath.
		kScene *scene0 = visibleScenes[0];
		kObject *sceneRoot = scene0->getRootNode();
		if (sceneRoot && !sceneRoot->getChildren().empty())
		{
			kObject *firstObj = sceneRoot->getChildren()[0];
			kString type;
			uint32_t icon = pickIcon(firstObj, type);
			root.name = firstObj->getName();
			root.uuid = firstObj->getUuid();
			root.icon = icon;
			root.type = type;
			manager->objectMap[firstObj->getUuid()] = ObjectInfo{firstObj};

			// Children of the first object go under the root.
			sceneTerrainTiles = 0;
			for (kObject *child : firstObj->getChildren())
				addObject(&root, child, /*insidePrefab*/ false);
		}
	}
	else
	{
		// Game world mode: standard World → Scene → Objects tree.
		root.name = "World";

		if (!visibleScenes.empty())
		{
			kScene *scene0 = visibleScenes[0];

			auto &sceneNode = root.children.emplace_back(
				std::make_unique<Node>(scene0->getName(), scene0->getUuid(), iconScene, "scene"));

			sceneTerrainTiles = 0;
			kObject *rootNode = scene0->getRootNode();
			if (rootNode != nullptr)
			{
				for (kObject *child : rootNode->getChildren())
					addObject(sceneNode.get(), child, /*insidePrefab*/ false);
			}
			appendTerrainRow(sceneNode.get());
		}

		for (size_t i = 1; i < visibleScenes.size(); ++i)
		{
			kScene *scene = visibleScenes[i];

			auto &sceneNode = root.children.emplace_back(
				std::make_unique<Node>(scene->getName(), scene->getUuid(), iconScene, "scene"));

			sceneTerrainTiles = 0;
			kObject *rootNode = scene->getRootNode();
			if (rootNode == nullptr)
				continue;
			for (kObject *child : rootNode->getChildren())
				addObject(sceneNode.get(), child, /*insidePrefab*/ false);
			appendTerrainRow(sceneNode.get());
		}
	}
}
