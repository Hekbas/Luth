#include "lepch.h"
#include "luthien/panels/HierarchyPanel.h"
#include "luthien/EditorColors.h"
#include "luthien/EditorSelection.h"
#include "luthien/EditorSnapshot.h"
#include "luthien/commands/Commands.h"
#include "luthien/CommandHistory.h"
#include "luth/scene/Components.h"
#include "luth/scene/systems/SystemRegistry.h"
#include "luthien/widgets/Icons.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/FileSystem.h"
#include "luth/renderer/resources/Model.h"

#include <imgui.h>
#include <imgui_internal.h>

namespace Luth
{
    using namespace Component;
    HierarchyPanel::HierarchyPanel()
    {
        m_WindowID = "Hierarchy";
        LH_LOG(Editor, info, "Created Hierarchy panel");
    }

    void HierarchyPanel::OnInit()
    {
    }

    void HierarchyPanel::OnGather(EditorSnapshotBuilder& builder)
    {
        // Worker fiber. No ImGui, no Vulkan recording (V3). Only safe ECS reads.
        // The snapshot carries change-detection versions so the panel can later
        // short-circuit gather when nothing changed. The actual tree pre-walk
        // still runs inline in OnDraw against the live Scene.
        auto* snap = builder.Add<HierarchySnapshot>();
        if (m_Context) snap->hierarchyVersion = m_Context->GetHierarchyVersion();
        snap->selectionVersion = EditorSelection::GetVersion();
    }

    void HierarchyPanel::OnDraw(const EditorSnapshot& /*snapshot*/)
    {
        LH_PROFILE_FUNCTION();
        ImGui::PushFont(Editor::GetIconRegular());
        if (BeginWindow(ICON_LIST "  Hierarchy") && m_Context)
        {
            // Sync primary selection from EditorSelection (may have changed via viewport)
            m_Selection = EditorSelection::GetSelectedEntity();

            DrawTopBar();
            ImGui::Separator();

            // Hierarchy shortcuts (F2, Esc). Delete is centralized in Editor::ProcessShortcuts
            // so it also fires from the Scene viewport and acts on the whole selection.
            if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
            {
                if (ImGui::IsKeyPressed(ImGuiKey_F2) && m_Selection)
                    RenameEntity(m_Selection);

                if (ImGui::IsKeyPressed(ImGuiKey_Escape))
                {
                    m_IsRenaming = false;
                    m_RenamingEntity = {};
                    EditorSelection::ClearSelection();
                    m_Selection = {};
                }
            }
            
            // Create New Entity Shortcut (Ctrl + Shift + N)
            if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                ImGui::IsKeyDown(ImGuiKey_LeftCtrl) && ImGui::IsKeyDown(ImGuiKey_LeftShift) && ImGui::IsKeyPressed(ImGuiKey_N))
            {
                auto cmd = std::make_unique<EntityCreateCommand>(m_Context.get(), "New Entity");
                auto* rawCmd = static_cast<decltype(cmd.get())>(CommandHistory::Execute(std::move(cmd)));
                SetSelectedEntity((rawCmd ? rawCmd->GetCreatedEntity() : Entity{}));
            }

            // Main Hierarchy Area
            if (ImGui::BeginChild("EntityList"))
            {
                // Iterate root entities in order. m_VisibleOrder is rebuilt here in display
                // order so a deferred shift-range select can resolve the span after the full walk.
                m_VisibleOrder.clear();
                for (auto entity : m_Context->GetRootEntities()) {
                    DrawEntityNode(entity);
                }

                // Click on empty space deselects
                if (ImGui::IsMouseDown(0) && ImGui::IsWindowHovered())
                {
                    // Only deselect if we didn't click an item (ImGui handles this via IsItemClicked check inside DrawEntityNode)
                    // But since we are after the loop, we check if we are hovering the window background
                    if (!ImGui::IsAnyItemHovered()) {
                        EditorSelection::ClearSelection();
                        m_Selection = {};
                        m_IsRenaming = false;
                    }
                }

                // Context menu on empty space
                if (ImGui::BeginPopupContextWindow("HierarchyContextMenu", ImGuiPopupFlags_MouseButtonRight | ImGuiPopupFlags_NoOpenOverItems))
                {
                    DrawContextMenu({}); // No parent when clicking on empty space
                    ImGui::EndPopup();
                }

                // Drop target for unparenting (making root)
                HandleRootDragDropTarget();
            }
            ImGui::EndChild();

            // Process pending instantiations (Async Loading)
            for (auto it = m_PendingInstantiations.begin(); it != m_PendingInstantiations.end(); ) {
                if (AssetManager::IsLoaded(it->ModelUUID)) {
                    InstantiateModel(it->ModelUUID, it->Parent);
                    it = m_PendingInstantiations.erase(it);
                } else {
                    ++it;
                }
            }
            
            // Execute deferred actions to avoid iterator invalidation during rendering
            for (auto& action : m_DeferredActions)
                action();
            m_DeferredActions.clear();
        }
        ImGui::End();
        ImGui::PopFont();
    }

    void HierarchyPanel::DrawTopBar()
    {
        ImGui::AlignTextToFramePadding();
        if (ImGui::Button(ICON_PLUS))
            ImGui::OpenPopup("HierarchyCreateMenu");

        if (ImGui::BeginPopup("HierarchyCreateMenu"))
        {
            DrawContextMenu(m_Selection); // Use selection as parent for the top bar button
            ImGui::EndPopup();
        }

        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        ImGui::InputTextWithHint("##Search", ICON_SEARCH " Search...", m_SearchFilter, IM_ARRAYSIZE(m_SearchFilter));
    }

    void HierarchyPanel::DrawEntityNode(Entity entity)
    {
        if (!entity.IsValid()) return;

        // Use pointer-based ID to ensure uniqueness for 32-bit/64-bit entity handles
        ImGui::PushID((void*)(uintptr_t)(uint32_t)entity.GetComponent<ID>().Value.GetHalf0());

        const std::string& name = entity.GetName();

        // Icon + category tint from the entity's defining component. Order is priority:
        // bone/camera/light identify the entity; animation outranks mesh (skinned
        // characters read as animated); physics/FX are fallbacks. Default = neutral cube.
        const char* icon       = ICON_CUBE;
        ImVec4      iconTint    = ImGui::GetStyleColorVec4(ImGuiCol_Text);
        bool        iconFilled  = false;   // lights + camera read better in the Fill weight
        if      (entity.HasComponent<Bone>())               { icon = ICON_BONE_FILL;              iconTint = EditorColors::EntityBone;    iconFilled = true; }
        else if (entity.HasComponent<Camera>())             { icon = ICON_VIDEO_CAMERA_FILL;      iconTint = EditorColors::EntityCamera;  iconFilled = true; }
        else if (entity.HasComponent<DirectionalLight>())   { icon = ICON_LIGHT_DIRECTIONAL_FILL; iconTint = EditorColors::EntityLight;   iconFilled = true; }
        else if (entity.HasComponent<PointLight>())         { icon = ICON_LIGHT_POINT_FILL;       iconTint = EditorColors::EntityLight;   iconFilled = true; }
        else if (entity.HasComponent<SpotLight>())          { icon = ICON_LIGHT_SPOT_FILL;        iconTint = EditorColors::EntityLight;   iconFilled = true; }
        else if (entity.HasComponent<AreaLight>())          { icon = ICON_LIGHT_AREA_FILL;        iconTint = EditorColors::EntityLight;   iconFilled = true; }
        else if (entity.HasComponent<Animation>() ||
                 entity.HasComponent<AnimationController>()) { icon = ICON_ANIMATION;              iconTint = EditorColors::EntityAnim; }
        else if (entity.HasComponent<MeshRenderer>())       { icon = ICON_MESH;                   iconTint = EditorColors::EntityMesh; }
        else if (entity.HasComponent<RigidBody>() ||
                 entity.HasComponent<Collider>() ||
                 entity.HasComponent<CharacterController>()) { icon = ICON_PHYSICS;                iconTint = EditorColors::EntityPhysics; }
        else if (entity.HasComponent<FogVolume>())          { icon = ICON_FOG;                    iconTint = EditorColors::EntityFX; }
        else if (entity.HasComponent<Wind>())               { icon = ICON_WIND;                   iconTint = EditorColors::EntityFX; }
        
        // Filter: skip subtrees with no matching descendants
        if (strlen(m_SearchFilter) > 0 && !SubtreeMatchesFilter(entity, m_SearchFilter))
        {
            ImGui::PopID();
            return;
        }

        // Record this row in display order (pre-order) for shift-range select.
        m_VisibleOrder.push_back(entity);

        ImGuiTreeNodeFlags flags =
            ImGuiTreeNodeFlags_OpenOnArrow |
            ImGuiTreeNodeFlags_SpanAvailWidth |
            ImGuiTreeNodeFlags_FramePadding |
            ImGuiTreeNodeFlags_AllowItemOverlap;

        if (EditorSelection::IsSelected(entity)) flags |= ImGuiTreeNodeFlags_Selected;

        bool hasChildren = !entity.GetChildren().empty();
        if (!hasChildren) flags |= ImGuiTreeNodeFlags_Leaf;

        // Force open if this node doesn't match but a descendant does
        if (strlen(m_SearchFilter) > 0 && hasChildren)
        {
            std::string nameLower = name;
            std::string filterLower = m_SearchFilter;
            std::transform(nameLower.begin(), nameLower.end(), nameLower.begin(), ::tolower);
            std::transform(filterLower.begin(), filterLower.end(), filterLower.begin(), ::tolower);
            if (nameLower.find(filterLower) == std::string::npos)
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);
        }

        // Handle Renaming State
        bool isRenamingThis = (m_IsRenaming && m_RenamingEntity == entity);

        // Dim text + icon for inactive entities (shared ImGuiCol_Text). Skip when
        // renaming so the InputText stays legible.
        const bool isActive   = entity.IsActive();
        const bool dimThisRow = !isActive && !isRenamingThis;
        if (dimThisRow) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));

        bool opened = false;

        if (isRenamingThis)
        {
            // Draw the arrow (if children) but no text label
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
            opened = ImGui::TreeNodeEx("##Node", flags, "");
            ImGui::PopStyleVar();

            ImGui::SameLine();

            // Input Text
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
            if (m_FocusRename) {
                ImGui::SetKeyboardFocusHere();
                m_FocusRename = false;
            }

            if (ImGui::InputText("##Rename", m_RenameBuffer, sizeof(m_RenameBuffer), ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll))
            {
                std::string oldName = entity.GetName();
                std::string newName = m_RenameBuffer;
                if (oldName != newName) {
                    CommandHistory::Execute(std::make_unique<EntityRenameCommand>(
                        entity.GetScene(), (entt::entity)entity, oldName, newName));
                }
                m_IsRenaming = false;
            }
            ImGui::PopStyleVar();

            // Stop renaming if we click elsewhere
            if (!ImGui::IsItemActive() && (ImGui::IsMouseClicked(0) || ImGui::IsMouseClicked(1))) {
                m_IsRenaming = false;
            }
        }
        else
        {
            // Arrow-only node spans the row and stays the "last item" for the hover /
            // context-menu / drag-drop logic below. Glyph (category-tinted) and name are
            // drawn via the window draw list so neither becomes an ImGui item.
            opened = ImGui::TreeNodeEx("##Node", flags, "");

            const ImVec2 rMin = ImGui::GetItemRectMin();
            const float  gx   = rMin.x + ImGui::GetTreeNodeToLabelSpacing();
            const float  gy   = rMin.y + (ImGui::GetItemRectSize().y - ImGui::GetFontSize()) * 0.5f;
            const ImU32  iconCol = dimThisRow ? ImGui::GetColorU32(ImGuiCol_TextDisabled) : ImGui::GetColorU32(iconTint);
            const ImU32  nameCol = dimThisRow ? ImGui::GetColorU32(ImGuiCol_TextDisabled) : ImGui::GetColorU32(ImGuiCol_Text);
            ImFont*      gFont = iconFilled ? Editor::GetIconFill() : Editor::GetIconRegular();
            ImDrawList*  dl   = ImGui::GetWindowDrawList();
            dl->AddText(gFont, gFont->FontSize, ImVec2(gx, gy), iconCol, icon);
            ImGui::PushFont(gFont);
            const float iconW = ImGui::CalcTextSize(icon).x;
            ImGui::PopFont();
            dl->AddText(ImVec2(gx + iconW + ImGui::GetStyle().ItemInnerSpacing.x, gy), nameCol, name.c_str());
        }

        // invariant: hover-gated selection is required because TreeNodeEx fires
        // IsItemClicked on press while SmallButton fires on release. Capturing
        // here keeps IsItemHovered tied to the tree node before the eye renders.
        const bool nodeHovered       = ImGui::IsItemHovered();
        const bool toggledOpen       = ImGui::IsItemToggledOpen();
        const bool nodeDoubleClicked = ImGui::IsMouseDoubleClicked(0);

        if (dimThisRow) ImGui::PopStyleColor();

        // Context Menu (still tied to the tree-node "last item")
        if (ImGui::BeginPopupContextItem())
        {
            // Right-clicking a member of a multi-selection keeps that selection (so context-menu
            // Delete acts on all); right-clicking elsewhere selects just this entity.
            if (!EditorSelection::IsSelected(entity))
                SetSelectedEntity(entity);
            DrawContextMenu(entity);   // Pass clicked entity as parent
            ImGui::EndPopup();
        }

        // Drag & Drop (also tied to the tree-node "last item")
        HandleDragDropSource(entity);
        HandleDragDropTarget(entity);

        // Right-aligned visibility eye; overlaps the tree node via AllowItemOverlap.
        const float eyeBtnW = ImGui::CalcTextSize(ICON_EYE).x + ImGui::GetStyle().FramePadding.x * 2.0f;
        ImGui::SameLine(ImGui::GetContentRegionMax().x - eyeBtnW);
        const char* eyeIcon = isActive ? ICON_EYE : ICON_EYE_SLASH;
        if (!isActive) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        const bool eyeClicked = ImGui::SmallButton(eyeIcon);
        if (!isActive) ImGui::PopStyleColor();
        const bool eyeHovered = ImGui::IsItemHovered();
        if (eyeHovered)
            ImGui::SetTooltip(isActive ? "Hide in scene" : "Show in scene");
        if (eyeClicked)
        {
            CommandHistory::Execute(std::make_unique<EntityActiveCommand>(
                entity.GetScene(), (entt::entity)entity, isActive, !isActive));
        }

        // Selection (Ctrl/Shift multi-select). Suppressed when the cursor is over
        // the eye's hit-rect; the eye's release-fire wouldn't suppress selection
        // on the press frame otherwise.
        if (nodeHovered && !eyeHovered && !toggledOpen && ImGui::IsMouseClicked(0))
        {
            bool ctrlHeld  = ImGui::IsKeyDown(ImGuiKey_LeftCtrl)  || ImGui::IsKeyDown(ImGuiKey_RightCtrl);
            bool shiftHeld = ImGui::IsKeyDown(ImGuiKey_LeftShift) || ImGui::IsKeyDown(ImGuiKey_RightShift);

            if (ctrlHeld) {
                EditorSelection::ToggleEntity(entity);
                m_RangeAnchor = entity;
            }
            else if (shiftHeld) {
                // Deferred: the full visible-row list isn't built until the tree walk finishes.
                Entity target = entity;
                m_DeferredActions.push_back([this, target]() { SelectRangeTo(target); });
            }
            else {
                SetSelectedEntity(entity);
                m_RangeAnchor = entity;
            }

            m_Selection = EditorSelection::GetSelectedEntity();

            // Double click to rename (Unity style)
            if (nodeDoubleClicked) {
                RenameEntity(entity);
            }
        }

        // Recursion
        if (opened)
        {
            // Vertical-only tree connector line (matches ProjectPanel style)
            const ImColor treeLineColor = EditorColors::TreeLine;
            const float smallOffsetX = -6.0f;
            ImVec2 verticalLineStart = ImGui::GetCursorScreenPos();
            verticalLineStart.x += smallOffsetX;
            ImVec2 verticalLineEnd = verticalLineStart;
            ImDrawList* drawList = ImGui::GetWindowDrawList();

            auto children = entity.GetChildren(); // Copy to avoid iterator invalidation if reordered
            for (auto child : children)
            {
                ImVec2 currentPos = ImGui::GetCursorScreenPos();
                DrawEntityNode(child);
                verticalLineEnd.y = currentPos.y + ImGui::GetFontSize() * 0.5f;
            }

            // Draw vertical trunk line
            if (!children.empty())
                drawList->AddLine(verticalLineStart, verticalLineEnd, treeLineColor);

            ImGui::TreePop();
        }

        ImGui::PopID();
    }

    void HierarchyPanel::HandleDragDropSource(Entity entity)
    {
        if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID))
        {
            // We pass the Entity handle (uint32_t) as payload
            // In a real engine with UUIDs, pass the UUID.
            ImGui::SetDragDropPayload("HIERARCHY_ENTITY", &entity, sizeof(Entity));
            
            // Preview
            ImGui::Text(ICON_CUBE " %s", entity.GetName().c_str());
            
            ImGui::EndDragDropSource();
        }
    }

    void HierarchyPanel::HandleDragDropTarget(Entity targetEntity)
    {
        if (ImGui::BeginDragDropTarget())
        {
            const ImGuiPayload* payload = ImGui::GetDragDropPayload();
            if (payload && payload->IsDataType("HIERARCHY_ENTITY"))
            {
                Entity payloadEntity = *(Entity*)payload->Data;

                // Prevent parenting to self or descendants
                if (payloadEntity != targetEntity && !IsDescendant(targetEntity, payloadEntity))
                {
                    // Visual Feedback Logic
                    // Determine if we are dropping ON the node (parenting) or BETWEEN nodes (reordering)
                    
                    float cursorY = ImGui::GetMousePos().y;
                    float itemMinY = ImGui::GetItemRectMin().y;
                    float itemMaxY = ImGui::GetItemRectMax().y;
                    float height = itemMaxY - itemMinY;
                    
                    // Top 25% = Insert Before
                    // Bottom 25% = Insert After
                    // Middle 50% = Parent
                    
                    bool isReorderingTop = (cursorY < itemMinY + height * 0.25f);
                    bool isReorderingBot = (cursorY > itemMaxY - height * 0.25f);
                    
                    // Draw visual indicators
                    ImDrawList* drawList = ImGui::GetWindowDrawList();
                    ImU32 highlightColor = EditorColors::DragHighlight;

                    if (isReorderingTop)
                    {
                        drawList->AddLine(ImVec2(ImGui::GetItemRectMin().x, itemMinY), ImVec2(ImGui::GetItemRectMax().x, itemMinY), highlightColor, 2.0f);
                        if (ImGui::AcceptDragDropPayload("HIERARCHY_ENTITY"))
                        {
                            CommandHistory::Execute(std::make_unique<EntityReorderCommand>(
                                m_Context.get(), payloadEntity, targetEntity, false));
                        }
                    }
                    else if (isReorderingBot)
                    {
                        drawList->AddLine(ImVec2(ImGui::GetItemRectMin().x, itemMaxY), ImVec2(ImGui::GetItemRectMax().x, itemMaxY), highlightColor, 2.0f);
                        if (ImGui::AcceptDragDropPayload("HIERARCHY_ENTITY"))
                        {
                            CommandHistory::Execute(std::make_unique<EntityReorderCommand>(
                                m_Context.get(), payloadEntity, targetEntity, true));
                        }
                    }
                    else
                    {
                        // Parenting
                        drawList->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), highlightColor, 0.0f, 0, 2.0f);

                        if (ImGui::AcceptDragDropPayload("HIERARCHY_ENTITY"))
                        {
                            CommandHistory::Execute(std::make_unique<EntityReparentCommand>(
                                m_Context.get(), payloadEntity, targetEntity));
                        }
                    }
                }
            }
            // Handle Asset Drop (Parenting new model to target)
            else if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("ASSET_UUID"))
            {
                const UUID assetUuid = *static_cast<const UUID*>(payload->Data);
                const auto& meta = AssetDatabase::GetMetadata(assetUuid);

                if (meta.Type == AssetType::Model)
                {
                    if (AssetManager::IsLoaded(assetUuid))
                    {
                        InstantiateModel(assetUuid, targetEntity);
                    }
                    else {
                        AssetManager::LoadAsync(assetUuid);
                        m_PendingInstantiations.push_back({ assetUuid, targetEntity });
                    }
                }
            }
            ImGui::EndDragDropTarget();
        }
    }

    void HierarchyPanel::HandleRootDragDropTarget()
    {
        // Create a dummy item filling the rest of the space to catch drops to root
        ImVec2 available = ImGui::GetContentRegionAvail();
        if (available.y < 50.0f) available.y = 50.0f;
        
        ImGui::Dummy(available);
        
        if (ImGui::BeginDragDropTarget())
        {
            if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("HIERARCHY_ENTITY"))
            {
                Entity payloadEntity = *(Entity*)payload->Data;
                CommandHistory::Execute(std::make_unique<EntityReparentCommand>(
                    m_Context.get(), payloadEntity, Entity{})); // Make Root
            }
            
            // Also handle asset drops (Prefabs/Models)
            if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("ASSET_UUID"))
            {
                const UUID assetUuid = *static_cast<const UUID*>(payload->Data);
                const auto& meta = AssetDatabase::GetMetadata(assetUuid);

                if (meta.Type == AssetType::Model)
                {
                    if (AssetManager::IsLoaded(assetUuid))
                    {
                        InstantiateModel(assetUuid, {});
                    }
                    else {
                        AssetManager::LoadAsync(assetUuid);
                        m_PendingInstantiations.push_back({ assetUuid, {} });
                    }
                }
            }
            
            ImGui::EndDragDropTarget();
        }
    }

    void HierarchyPanel::DrawContextMenu(Entity parent)
    {
        if (ImGui::MenuItem("Create Empty"))
        {
            UUID parentUUID = (parent && parent.IsValid())
                ? parent.GetComponent<Component::ID>().Value : UUID::Invalid();
            m_DeferredActions.push_back([this, parentUUID]() {
                auto cmd = std::make_unique<EntityCreateCommand>(m_Context.get(), "New Entity", parentUUID);
                auto* rawCmd = static_cast<decltype(cmd.get())>(CommandHistory::Execute(std::move(cmd)));
                SetSelectedEntity((rawCmd ? rawCmd->GetCreatedEntity() : Entity{}));
            });
        }

        if (ImGui::BeginMenu("3D Object"))
        {
            auto spawnPrimitive = [this](const char* relPath, const char* name, Entity parent) {
                UUID uuid = AssetDatabase::GetUUID(FileSystem::EngineAssetsPath(relPath));
                if (!uuid.IsValid()) return;
                if (AssetManager::IsLoaded(uuid))
                    InstantiateModel(uuid, parent);
                else {
                    AssetManager::LoadAsync(uuid);
                    m_PendingInstantiations.push_back({ uuid, parent });
                }
            };

            if (ImGui::MenuItem("Plane")) {
                m_DeferredActions.push_back([this, parent, spawnPrimitive]() {
                    spawnPrimitive("models/primitives/Plane.fbx", "Plane", parent);
                });
            }
            if (ImGui::MenuItem("Cube")) {
                m_DeferredActions.push_back([this, parent, spawnPrimitive]() {
                    spawnPrimitive("models/primitives/Cube.fbx", "Cube", parent);
                });
            }
            if (ImGui::MenuItem("Sphere")) {
                m_DeferredActions.push_back([this, parent, spawnPrimitive]() {
                    spawnPrimitive("models/primitives/Sphere.fbx", "Sphere", parent);
                });
            }
            if (ImGui::MenuItem("Icosphere")) {
                m_DeferredActions.push_back([this, parent, spawnPrimitive]() {
                    spawnPrimitive("models/primitives/Icosphere.fbx", "Icosphere", parent);
                });
            }
            if (ImGui::MenuItem("Cylinder")) {
                m_DeferredActions.push_back([this, parent, spawnPrimitive]() {
                    spawnPrimitive("models/primitives/Cylinder.fbx", "Cylinder", parent);
                });
            }
            if (ImGui::MenuItem("Cone")) {
                m_DeferredActions.push_back([this, parent, spawnPrimitive]() {
                    spawnPrimitive("models/primitives/Cone.fbx", "Cone", parent);
                });
            }
            if (ImGui::MenuItem("Torus")) {
                m_DeferredActions.push_back([this, parent, spawnPrimitive]() {
                    spawnPrimitive("models/primitives/Torus.fbx", "Torus", parent);
                });
            }
            
            ImGui::EndMenu();
        }
        
        if (ImGui::MenuItem("Camera"))
        {
            UUID parentUUID = (parent && parent.IsValid())
                ? parent.GetComponent<Component::ID>().Value : UUID::Invalid();
            m_DeferredActions.push_back([this, parentUUID]() {
                CommandHistory::BeginCompound("Create Camera");
                auto cmd = std::make_unique<EntityCreateCommand>(m_Context.get(), "Camera", parentUUID);
                auto* rawCmd = static_cast<decltype(cmd.get())>(CommandHistory::Execute(std::move(cmd)));
                Entity cam = (rawCmd ? rawCmd->GetCreatedEntity() : Entity{});
                if (cam.IsValid())
                    CommandHistory::Execute(std::make_unique<ComponentAddCommand<Camera>>(
                        "Add Camera", m_Context.get(), (entt::entity)cam));
                CommandHistory::EndCompound();
                SetSelectedEntity(cam);
            });
        }

        if (ImGui::BeginMenu("Light"))
        {
            if (ImGui::MenuItem("Directional Light")) {
                UUID parentUUID = (parent && parent.IsValid())
                    ? parent.GetComponent<Component::ID>().Value : UUID::Invalid();
                m_DeferredActions.push_back([this, parentUUID]() {
                    CommandHistory::BeginCompound("Create Directional Light");
                    auto cmd = std::make_unique<EntityCreateCommand>(m_Context.get(), "Directional Light", parentUUID);
                    auto* rawCmd = static_cast<decltype(cmd.get())>(CommandHistory::Execute(std::move(cmd)));
                    Entity light = (rawCmd ? rawCmd->GetCreatedEntity() : Entity{});
                    if (light.IsValid()) {
                        CommandHistory::Execute(std::make_unique<ComponentAddCommand<DirectionalLight>>(
                            "Add DirectionalLight", m_Context.get(), (entt::entity)light));
                        auto& tc = light.GetComponent<Transform>();
                        auto oldRot = tc.Rotation;
                        tc.Rotation = Vec3(-45.0f, 0.0f, 0.0f);
                        tc.IsDirty = true;
                        CommandHistory::Execute(std::make_unique<ComponentPropertyCommand<Transform, Vec3>>(
                            "Set Rotation", m_Context.get(), (entt::entity)light,
                            &Transform::Rotation, oldRot, tc.Rotation));
                    }
                    CommandHistory::EndCompound();
                    SetSelectedEntity(light);
                });
            }
            if (ImGui::MenuItem("Point Light"))
            {
                UUID parentUUID = (parent && parent.IsValid())
                    ? parent.GetComponent<Component::ID>().Value : UUID::Invalid();
                m_DeferredActions.push_back([this, parentUUID]() {
                    CommandHistory::BeginCompound("Create Point Light");
                    auto cmd = std::make_unique<EntityCreateCommand>(m_Context.get(), "Point Light", parentUUID);
                    auto* rawCmd = static_cast<decltype(cmd.get())>(CommandHistory::Execute(std::move(cmd)));
                    Entity light = (rawCmd ? rawCmd->GetCreatedEntity() : Entity{});
                    if (light.IsValid())
                        CommandHistory::Execute(std::make_unique<ComponentAddCommand<PointLight>>(
                            "Add PointLight", m_Context.get(), (entt::entity)light));
                    CommandHistory::EndCompound();
                    SetSelectedEntity(light);
                });
            }
            if (ImGui::MenuItem("Spot Light"))
            {
                UUID parentUUID = (parent && parent.IsValid())
                    ? parent.GetComponent<Component::ID>().Value : UUID::Invalid();
                m_DeferredActions.push_back([this, parentUUID]() {
                    CommandHistory::BeginCompound("Create Spot Light");
                    auto cmd = std::make_unique<EntityCreateCommand>(m_Context.get(), "Spot Light", parentUUID);
                    auto* rawCmd = static_cast<decltype(cmd.get())>(CommandHistory::Execute(std::move(cmd)));
                    Entity light = (rawCmd ? rawCmd->GetCreatedEntity() : Entity{});
                    if (light.IsValid())
                        CommandHistory::Execute(std::make_unique<ComponentAddCommand<SpotLight>>(
                            "Add SpotLight", m_Context.get(), (entt::entity)light));
                    CommandHistory::EndCompound();
                    SetSelectedEntity(light);
                });
            }
            if (ImGui::MenuItem("Area Light"))
            {
                UUID parentUUID = (parent && parent.IsValid())
                    ? parent.GetComponent<Component::ID>().Value : UUID::Invalid();
                m_DeferredActions.push_back([this, parentUUID]() {
                    CommandHistory::BeginCompound("Create Area Light");
                    auto cmd = std::make_unique<EntityCreateCommand>(m_Context.get(), "Area Light", parentUUID);
                    auto* rawCmd = static_cast<decltype(cmd.get())>(CommandHistory::Execute(std::move(cmd)));
                    Entity light = (rawCmd ? rawCmd->GetCreatedEntity() : Entity{});
                    if (light.IsValid())
                        CommandHistory::Execute(std::make_unique<ComponentAddCommand<AreaLight>>(
                            "Add AreaLight", m_Context.get(), (entt::entity)light));
                    CommandHistory::EndCompound();
                    SetSelectedEntity(light);
                });
            }
            ImGui::EndMenu();
        }

        ImGui::Separator();

        if (ImGui::MenuItem("Rename", "F2", false, m_Selection.operator bool()))
        {
            RenameEntity(m_Selection);
        }

        if (ImGui::MenuItem("Delete", "Del", false, m_Selection.operator bool()))
        {
            // Deferred: deletion runs after the tree walk to avoid mutating the scene mid-iteration.
            // Routes through the shared helper so it removes the whole selection as one undo.
            m_DeferredActions.push_back([]() { Editor::DeleteSelectedEntities(); });
        }
    }

    void HierarchyPanel::SetSelectedEntity(Entity entity)
    {
        m_Selection = entity;
        EditorSelection::SelectEntity(entity);
    }

    void HierarchyPanel::SelectRangeTo(Entity target)
    {
        auto indexOf = [&](Entity e) -> int {
            for (int i = 0; i < (int)m_VisibleOrder.size(); ++i)
                if (m_VisibleOrder[i] == e) return i;
            return -1;
        };

        const int ti = indexOf(target);
        const int ai = (m_RangeAnchor && m_RangeAnchor.IsValid()) ? indexOf(m_RangeAnchor) : -1;
        if (ti < 0) return;

        // No usable anchor (first action, or anchor scrolled into a collapsed/filtered subtree):
        // fall back to a plain single select and seed the anchor here.
        if (ai < 0) { SetSelectedEntity(target); m_RangeAnchor = target; return; }

        // Replace selection with the inclusive span; add anchor->target so the target ends primary.
        // Anchor stays put so a subsequent shift-click re-pivots from the same row.
        EditorSelection::ClearSelection();
        const int step = (ti >= ai) ? 1 : -1;
        for (int i = ai; ; i += step) {
            if (m_VisibleOrder[i].IsValid())
                EditorSelection::AddEntity(m_VisibleOrder[i]);
            if (i == ti) break;
        }
        m_Selection = EditorSelection::GetSelectedEntity();
    }

    void HierarchyPanel::RenameEntity(Entity entity)
    {
        m_IsRenaming = true;
        m_RenamingEntity = entity;
        m_FocusRename = true;
        
        // Copy current name to buffer
        std::string name = entity.GetName();
        memset(m_RenameBuffer, 0, sizeof(m_RenameBuffer));
        strncpy_s(m_RenameBuffer, name.c_str(), sizeof(m_RenameBuffer) - 1);
    }

    void HierarchyPanel::DeleteSelectedEntity()
    {
        if (m_Selection) {
            m_Context->DestroyEntity(m_Selection);
            SetSelectedEntity({});
        }
    }

    bool HierarchyPanel::IsDescendant(Entity potentialDescendant, Entity potentialAncestor)
    {
        return potentialDescendant.IsDescendantOf(potentialAncestor);
    }

    bool HierarchyPanel::SubtreeMatchesFilter(Entity entity, const char* filter)
    {
        std::string nameLower = entity.GetName();
        std::string filterLower = filter;
        std::transform(nameLower.begin(), nameLower.end(), nameLower.begin(), ::tolower);
        std::transform(filterLower.begin(), filterLower.end(), filterLower.begin(), ::tolower);
        if (nameLower.find(filterLower) != std::string::npos)
            return true;

        for (auto child : entity.GetChildren())
        {
            if (SubtreeMatchesFilter(child, filter))
                return true;
        }
        return false;
    }

    void HierarchyPanel::InstantiateModel(UUID assetUuid, Entity parent)
    {
        UUID parentUUID = (parent && parent.IsValid())
            ? parent.GetComponent<Component::ID>().Value : UUID::Invalid();

        auto cmd = std::make_unique<ModelInstantiateCommand>(m_Context.get(), assetUuid, parentUUID);
        auto* rawCmd = static_cast<decltype(cmd.get())>(CommandHistory::Execute(std::move(cmd)));
        Entity root = (rawCmd ? rawCmd->GetRootEntity() : Entity{});
        if (root.IsValid())
            SetSelectedEntity(root);
    }
}
