#include "lepch.h"
#include "luthien/panels/ProjectPanel.h"
#include "luthien/EditorColors.h"
#include "luthien/EditorSelection.h"
#include "luthien/EditorSnapshot.h"
#include "luthien/Editor.h"
#include "luth/resources/AssetDatabase.h"
#include "luth/resources/AssetManager.h"
#include "luth/resources/MetaFile.h"
#include "luth/renderer/material/Material.h"
#include "luthien/widgets/ImGuiUtils.h"
#include "luthien/widgets/Icons.h"
#include "luthien/widgets/ThumbnailCache.h"

#include <nlohmann/json.hpp>
#include <fstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#pragma comment(lib, "Shell32.lib")
#endif

namespace Luth
{
    ProjectPanel::ProjectPanel()
    {
        m_WindowID = "Project";
        LH_LOG(Editor, info, "Created Project panel");
    }

    void ProjectPanel::OnInit()
    {
        // OnInit runs once at startup (often pre-project) and never re-runs on load, so register up front.
        AssetDatabase::AddChangeCallback([this]() { m_NeedsRefresh = true; });

        if (!FileSystem::HasProject()) return;

        m_AssetsPath = FileSystem::AssetsPath();
        Refresh();
        AssetDatabase::StartWatching();
    }

    static DirectoryNode* FindNodeByPath(DirectoryNode* root, const fs::path& target)
    {
        if (!root || target.empty()) return nullptr;
        if (root->Path == target) return root;
        for (auto& sub : root->SubDirectories) {
            if (auto* found = FindNodeByPath(sub.get(), target))
                return found;
        }
        return nullptr;
    }

    void ProjectPanel::Refresh()
    {
        // may have changed on a project switch
        m_AssetsPath = FileSystem::AssetsPath();
        m_RenamingNode = nullptr;   // points into the tree about to be rebuilt

        // preserve navigation position across tree rebuilds
        fs::path currentPath = m_CurrentDirNode ? m_CurrentDirNode->Path : fs::path{};

        m_RootNode = BuildDirectoryTree(m_AssetsPath, nullptr);

        m_CurrentDirNode = FindNodeByPath(m_RootNode.get(), currentPath);
        if (!m_CurrentDirNode)
            m_CurrentDirNode = m_RootNode.get();

        if (m_IsSearching)
            UpdateSearchResults();
    }

    void ProjectPanel::OnGather(EditorSnapshotBuilder& builder)
    {
        // BuildDirectoryTree (recursive filesystem walk on Refresh) + UpdateSearchResults (lowercase +
        // substring per keystroke) run inside OnDraw today and dominate Tracy captures.
        builder.Add<ProjectSnapshot>();
    }

    void ProjectPanel::OnDraw(const EditorSnapshot& /*snapshot*/)
    {
        LH_PROFILE_FUNCTION();
        ImGui::PushFont(Editor::GetIconRegular());
        std::string project = ICON_FOLDER + std::string("  Project");

        // Outer project window: 0 padding so child borders sit flush against
        // the panel chrome. Child windows below set their own internal padding.
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        const bool windowOpen = BeginWindow(project.c_str());
        ImGui::PopStyleVar();
        if (windowOpen)
        {
            if (!FileSystem::HasProject())
            {
                ImGui::PopFont();
                float avail = ImGui::GetContentRegionAvail().y;
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + avail * 0.4f);
                float w = ImGui::CalcTextSize("No project loaded").x;
                ImGui::SetCursorPosX((ImGui::GetContentRegionAvail().x - w) * 0.5f);
                ImGui::TextDisabled("No project loaded");
                ImGui::End();
                return;
            }

            if (m_NeedsRefresh) {
                Refresh();
                m_NeedsRefresh = false;
            }
            float availWidth = ImGui::GetContentRegionAvail().x;
            float spacing = ImGui::GetStyle().ItemSpacing.x;
            float sliderWidth = std::min(availWidth * 0.1f, 100.0f);
            float pathBarWidth = availWidth - sliderWidth - spacing;
            if (pathBarWidth < 10.0f) pathBarWidth = 10.0f;

            DrawPathBar(pathBarWidth);
            ImGui::SameLine();
            
            ImGui::BeginChild("##SliderBar", ImVec2(sliderWidth, ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.y * 2), ImGuiChildFlags_Border);
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
            ImGui::SliderFloat("##Size", &m_ThumbnailSize, 16.0f, 96.0f, "");
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Icon Size");
            ImGui::EndChild();

            // left panel: directory tree
            ImGui::BeginChild("##ProjectTree", ImVec2(ImGui::GetWindowWidth() * 0.2f, 0), ImGuiChildFlags_Border | ImGuiChildFlags_ResizeX);
            
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
            if (ImGui::InputTextWithHint("##Search", ICON_SEARCH " Search...", m_SearchBuffer, sizeof(m_SearchBuffer))) {
                m_IsSearching = strlen(m_SearchBuffer) > 0;
                UpdateSearchResults();
            }
            ImGui::Separator();

            ImGui::BeginChild("##TreeScroll", ImVec2(0, 0));
            DrawTree();
            ImGui::EndChild();

            ImGui::EndChild();

            ImGui::SameLine();

            // right panel: directory contents. Internal WindowPadding gives the grid breathing room
            // from the child border; ItemSpacing.y adds a small gap between rows.
            const ImVec2 prevSpacing = ImGui::GetStyle().ItemSpacing;
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 8.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,   ImVec2(prevSpacing.x, 4.0f));
            ImGui::BeginChild("##ProjectContent", ImVec2(0, 0), ImGuiChildFlags_Border);

            if (ImGui::IsWindowHovered() && ImGui::GetIO().KeyCtrl)
            {
                float zoom = ImGui::GetIO().MouseWheel * 4.0f;
                if (zoom != 0.0f)
                {
                    m_ThumbnailSize = std::clamp(m_ThumbnailSize + zoom, 16.0f, 96.0f);
                }
            }

            DrawContent();
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
        }
        ProcessPendingFileOps();
        ImGui::End();
        ImGui::PopFont();
    }

    std::unique_ptr<DirectoryNode> ProjectPanel::BuildDirectoryTree(const fs::path& path, DirectoryNode* parent)
    {
        auto node = std::make_unique<DirectoryNode>();
        node->Path = path;
        node->Name = path.filename().string();
        node->Parent = parent;

        if (node->Name.empty()) {
            node->Name = "Assets";
            node->IsOpen = true;
        }

        try {
            for (const auto& entry : fs::directory_iterator(path)) {
                if (entry.path().extension() == ".meta") continue;
                
                if (entry.is_directory()) {
                    auto child = BuildDirectoryTree(entry.path(), node.get());
                    node->SubDirectories.push_back(std::move(child));
                }
                else {
                    AssetType fileType = FileSystem::ClassifyFileType(entry.path());
                    if (fileType != AssetType::None) {
						auto fileNode = std::make_unique<DirectoryNode>();
                        fileNode->Path = entry.path();
                        fileNode->Name = entry.path().filename().stem().string();
                        fileNode->Type = fileType;
                        fileNode->Handle = AssetDatabase::GetUUID(entry.path());
                        fileNode->Parent = node.get();
                        node->Files.push_back(std::move(fileNode));
                    }
                }
            }
        }
        catch (...) {
            // swallow filesystem iteration errors; return the partial tree
        }

        return node;
    }

    void ProjectPanel::UpdateSearchResults()
    {
        m_SearchResults.clear();
        if (m_IsSearching && m_RootNode) {
            std::string query = m_SearchBuffer;
            std::transform(query.begin(), query.end(), query.begin(), ::tolower);
            RecursiveSearch(m_RootNode.get(), query);
        }
    }

    void ProjectPanel::RecursiveSearch(DirectoryNode* node, const std::string& query)
    {
        for (auto& dir : node->SubDirectories) {
            std::string dirName = dir->Name;
            std::transform(dirName.begin(), dirName.end(), dirName.begin(), ::tolower);
            if (dirName.find(query) != std::string::npos)
                m_SearchResults.push_back(dir.get());
            RecursiveSearch(dir.get(), query);
        }
        for (auto& file : node->Files) {
            std::string name = file->Name;
            std::transform(name.begin(), name.end(), name.begin(), ::tolower);
            if (name.find(query) != std::string::npos)
                m_SearchResults.push_back(file.get());
        }
    }

    void ProjectPanel::DrawTree()
    {
        if (m_RootNode) {
            ImGui::SetNextItemOpen(true, ImGuiCond_FirstUseEver);
            DrawTreeNode(m_RootNode.get());
        }
    }

    void ProjectPanel::DrawTreeNode(DirectoryNode* node)
    {
        ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_SpanFullWidth |
            ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick;
        
        if (node->SubDirectories.empty()) flags |= ImGuiTreeNodeFlags_Leaf;
        if (node == m_CurrentDirNode) flags |= ImGuiTreeNodeFlags_Selected;
        if (node->Name == "Assets") flags |= ImGuiTreeNodeFlags_Framed;

        if (node->IsOpen) ImGui::SetNextItemOpen(true);

        const char* icon = ICON_FOLDER;
        if (node->SubDirectories.empty() && node->Files.empty()) {
            ImGui::PushFont(Editor::GetIconRegular());
        }
        else if (node->IsOpen && !node->SubDirectories.empty()) {
            icon = ICON_FOLDER_OPEN;
            ImGui::PushFont(Editor::GetIconRegular());
		}
		else {
			icon = ICON_FOLDER_FILL; ImGui::PushFont(Editor::GetIconFill());
        }
            
        node->IsOpen = ImGui::TreeNodeEx((void*)node, flags, "%s", icon);
        ImGui::PopFont();

        if (ImGui::IsItemClicked()) {
            m_CurrentDirNode = node;
            m_SelectedPath = node->Path;
        }

        ImGui::SameLine();
        ImGui::Text(node->Name.c_str());

        const ImColor treeLineColor = EditorColors::TreeLineProject;
        const float smallOffsetX = -6.0f;
        ImVec2 verticalLineStart = ImGui::GetCursorScreenPos();
        ImDrawList* drawList = ImGui::GetWindowDrawList();

        if (node->IsOpen) {
            verticalLineStart.x += smallOffsetX; // nudge the guide line left to align under the arrow
            ImVec2 verticalLineEnd = verticalLineStart;

            for (auto& child : node->SubDirectories) {
                auto currentPos = ImGui::GetCursorScreenPos();
                DrawTreeNode(child.get());
                verticalLineEnd.y = currentPos.y + ImGui::GetFontSize() * 0.5f;
            }

            drawList->AddLine(verticalLineStart, verticalLineEnd, treeLineColor);

            ImGui::TreePop();
        }
    }

    void ProjectPanel::DrawPathBar(float width)
    {
        if (!m_CurrentDirNode) return;

        ImGui::BeginChild("##PathBar", ImVec2(width, ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.y * 2), ImGuiChildFlags_Border);

        // collect segments current-to-root, then reverse for root-to-current display
        std::vector<DirectoryNode*> pathSegments;
        for (DirectoryNode* node = m_CurrentDirNode; node != nullptr; node = node->Parent) {
            pathSegments.push_back(node);
        }

        std::reverse(pathSegments.begin(), pathSegments.end());

        bool isFirst = true;
        for (auto* segment : pathSegments) {
            if (!isFirst) {
                ImGui::SameLine();
                ImGui::Text(">");
                ImGui::SameLine();
            }

            // root (Assets) gets a button; deeper segments are selectables
            if (segment->Name == "Assets") {
                if (ImGui::Button("Assets", ImVec2(0, 0))) {
                    m_CurrentDirNode = segment;
                }
            }
            else {
                const ImVec2 textSize = ImGui::CalcTextSize(segment->Name.c_str());
                if (ImGui::Selectable(segment->Name.c_str(), false, 0, textSize)) {
                    m_CurrentDirNode = segment;
                }
            }

            isFirst = false;
        }

        ImGui::EndChild();
    }

    void ProjectPanel::DrawContent()
    {
        if (!m_CurrentDirNode && !m_IsSearching) return;

        if (ImGui::BeginPopupContextWindow("ProjectContextMenu")) {
            if (ImGui::MenuItem("Create Folder")) CreateNewFolder();
            if (ImGui::MenuItem("Create Material")) CreateNewMaterial();
            if (ImGui::MenuItem("Create Physics Material")) CreateNewPhysicsMaterial();
            ImGui::EndPopup();
        }

        const bool  isListView  = m_ThumbnailSize <= k_ListModeThreshold;
        const float cellSize    = m_ThumbnailSize + m_Padding;
        const float panelWidth  = ImGui::GetContentRegionAvail().x;
        const int   columnCount = std::max(1, (int)(panelWidth / cellSize));

        // Flatten the iteration source so a single ImGuiListClipper covers grid /
        // list / search paths uniformly. Pointer copy is cheap relative to skipping
        // off-screen DrawItem calls (thumbnail lookup + Selectable + drag-drop bind).
        std::vector<DirectoryNode*> entries;
        if (m_IsSearching) {
            entries.assign(m_SearchResults.begin(), m_SearchResults.end());
        }
        else {
            entries.reserve(m_CurrentDirNode->SubDirectories.size() + m_CurrentDirNode->Files.size());
            for (auto& d : m_CurrentDirNode->SubDirectories) entries.push_back(d.get());
            for (auto& f : m_CurrentDirNode->Files)          entries.push_back(f.get());
        }

        if (entries.empty()) {
            if (m_IsSearching) ImGui::TextDisabled("No results found.");
            return;
        }

        // DrawItem's cellH (uniform across rows; clipper requires this).
        const float lineH      = ImGui::GetTextLineHeight();
        const float listThumbH = std::max(20.0f, lineH + 4.0f);
        const float spacingY   = ImGui::GetStyle().ItemSpacing.y;
        const float gridRowH   = m_ThumbnailSize + lineH * (float)k_MaxNameLines + 2.0f + spacingY;
        const float listRowH   = listThumbH + spacingY;

        if (isListView)
        {
            ImGuiListClipper clipper;
            clipper.Begin((int)entries.size(), listRowH);
            while (clipper.Step())
            {
                for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
                {
                    DirectoryNode* node = entries[row];
                    ImGui::PushID(node);
                    DrawItem(node, /*isGrid=*/false);
                    ImGui::PopID();
                }
            }
        }
        else
        {
            if (ImGui::BeginTable("##ProjectGrid", columnCount,
                ImGuiTableFlags_NoBordersInBody | ImGuiTableFlags_SizingStretchSame))
            {
                const int rowCount = (int)((entries.size() + columnCount - 1) / (size_t)columnCount);
                ImGuiListClipper clipper;
                clipper.Begin(rowCount, gridRowH);
                while (clipper.Step())
                {
                    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
                    {
                        ImGui::TableNextRow();
                        for (int col = 0; col < columnCount; ++col)
                        {
                            const int idx = row * columnCount + col;
                            if (idx >= (int)entries.size()) break;
                            ImGui::TableNextColumn();
                            DirectoryNode* node = entries[idx];
                            ImGui::PushID(node);
                            DrawItem(node, /*isGrid=*/true);
                            ImGui::PopID();
                        }
                    }
                }
                ImGui::EndTable();
            }
        }
    }

    namespace
    {
        // Word-wraps `text` to `wrapWidth` and renders up to `maxLines` lines. Overflow on the last drawn
        // line is replaced with "<chunk>..." sized to fit the wrap width, mirroring Unreal's browser cap.
        void DrawTruncatedTextWrapped(const std::string& text, float wrapWidth, int maxLines)
        {
            if (text.empty() || maxLines <= 0 || wrapWidth <= 0.0f) return;
            ImFont* font = ImGui::GetFont();
            const char* p   = text.c_str();
            const char* end = p + text.size();
            int drawn = 0;
            while (p < end && drawn < maxLines)
            {
                const char* nextWrap = font->CalcWordWrapPositionA(1.0f, p, end, wrapWidth);
                if (nextWrap == p) nextWrap = p + 1;
                const bool needsTruncate = (drawn == maxLines - 1) && (nextWrap < end);
                if (!needsTruncate) {
                    ImGui::TextUnformatted(p, nextWrap);
                } else {
                    std::string line(p, nextWrap);
                    std::string display = line + "...";
                    while (ImGui::CalcTextSize(display.c_str()).x > wrapWidth && !line.empty()) {
                        line.pop_back();
                        display = line + "...";
                    }
                    ImGui::TextUnformatted(display.c_str());
                }
                p = nextWrap;
                while (p < end && (*p == ' ' || *p == '\n')) ++p;
                ++drawn;
            }
        }

        // Centers an FA glyph at `pos` within a `size` x `size` square. Caller
        // pushes the appropriate font + color before calling.
        void DrawIconCentered(const char* glyph, ImVec2 pos, float size)
        {
            const ImVec2 g = ImGui::CalcTextSize(glyph);
            ImGui::SetCursorScreenPos(ImVec2(pos.x + (size - g.x) * 0.5f,
                                             pos.y + (size - g.y) * 0.5f));
            ImGui::TextUnformatted(glyph);
        }
    }

    void ProjectPanel::DrawItem(DirectoryNode* node, bool isGrid)
    {
        const bool isDirectory = (node->Type == AssetType::None);
        const bool isSelected  = (m_SelectedPath == node->Path);
        const bool isRenaming  = (m_RenamingNode == node);
        const char* icon       = GetIcon(node->Type, isDirectory);

        const ImTextureID thumb = isDirectory
            ? (ImTextureID)0
            : UI::ThumbnailCache::Get(node->Handle, node->Type);

        const float lineH    = ImGui::GetTextLineHeight();
        // List mode picks a small thumbnail close to a single line.
        const float listThumbH = std::max(20.0f, lineH + 4.0f);

        const float cellW = isGrid ? m_ThumbnailSize : 0.0f;            // 0 -> stretch column
        const float cellH = isGrid ? (m_ThumbnailSize + lineH * (float)k_MaxNameLines + 2.0f)
                                    : listThumbH;

        const ImVec2 startPos    = ImGui::GetCursorPos();
        const ImVec2 startScreen = ImGui::GetCursorScreenPos();

        // Selectable owns click + selection visual + drag-drop + context-menu binding for the whole cell.
        // AllowOverlap keeps the image drawn on top hoverable for tooltips.
        if (!isRenaming) {
            ImGuiSelectableFlags flags = ImGuiSelectableFlags_AllowDoubleClick
                                       | ImGuiSelectableFlags_AllowOverlap;
            // Hidden label = the file name, so tools (control channel ui.items) can address a cell by name.
            if (ImGui::Selectable(("##" + node->Name).c_str(), isSelected, flags, ImVec2(cellW, cellH))) {
                HandleClick(node, ImGui::IsMouseDoubleClicked(0));
            }
            HandleDragDrop(node);
            if (ImGui::BeginPopupContextItem()) {
                HandleContextMenu(node);
                ImGui::EndPopup();
            }
        }

        // draw visual content on top of the Selectable
        ImGui::SetCursorPos(startPos);

        if (isGrid) {
            // ---- Thumbnail / icon area (top, square of m_ThumbnailSize) ----
            if (thumb != 0) {
                ImVec2 dims = UI::ThumbnailCache::GetThumbnailSize(node->Handle);
                float ar = (dims.y > 0.0f) ? (dims.x / dims.y) : 1.0f;
                ImVec2 disp = (ar >= 1.0f)
                    ? ImVec2(m_ThumbnailSize, m_ThumbnailSize / ar)
                    : ImVec2(m_ThumbnailSize * ar, m_ThumbnailSize);
                ImVec2 imgPos = ImVec2(startScreen.x + (m_ThumbnailSize - disp.x) * 0.5f,
                                       startScreen.y + (m_ThumbnailSize - disp.y) * 0.5f);
                ImGui::SetCursorScreenPos(imgPos);
                ImGui::Image(thumb, disp, { 0, 0 }, { 1, 1 });
            } else {
                // invariant: 64-px bakes in grid mode so glyphs stay crisp at
                // large thumbnails; bilinear minify handles the downscale.
                const bool emptyDir = isDirectory && node->SubDirectories.empty() && node->Files.empty();
                const bool fillDir  = isDirectory && !emptyDir;   // non-empty folder -> Fill weight
                const char* glyph   = isDirectory ? (fillDir ? ICON_FOLDER_FILL : ICON_FOLDER) : icon;
                ImFont* large = fillDir ? Editor::GetIconFillLarge() : Editor::GetIconRegularLarge();
                if (large) {
                    ImGui::PushFont(large);
                    ImGui::SetWindowFontScale((m_ThumbnailSize * 0.5f) / 64.0f);
                } else {
                    ImGui::PushFont(fillDir ? Editor::GetIconFill() : Editor::GetIconRegular());
                }
                if (!isDirectory) {
                    const Vec4 c = FileSystem::GetTypeInfo().at(node->Type).color;
                    ImGui::PushStyleColor(ImGuiCol_Text, { c.r, c.g, c.b, c.a });
                }
                DrawIconCentered(glyph, startScreen, m_ThumbnailSize);
                if (!isDirectory) ImGui::PopStyleColor();
                if (large) ImGui::SetWindowFontScale(1.0f);
                ImGui::PopFont();
            }

            // ---- Name area (3-line truncated) ----
            ImGui::SetCursorScreenPos(ImVec2(startScreen.x, startScreen.y + m_ThumbnailSize + 2.0f));
            if (isRenaming) {
                ImGui::SetNextItemWidth(m_ThumbnailSize);
                HandleRenaming();
            } else {
                DrawTruncatedTextWrapped(node->Name, m_ThumbnailSize, k_MaxNameLines);
            }
        }
        else {  // list view
            // ---- Thumbnail / colored icon (left, square of listThumbH) ----
            const float pad = 4.0f;
            ImVec2 imgPos = ImVec2(startScreen.x + pad, startScreen.y);
            if (thumb != 0) {
                ImVec2 dims = UI::ThumbnailCache::GetThumbnailSize(node->Handle);
                float ar = (dims.y > 0.0f) ? (dims.x / dims.y) : 1.0f;
                ImVec2 disp = (ar >= 1.0f)
                    ? ImVec2(listThumbH, listThumbH / ar)
                    : ImVec2(listThumbH * ar, listThumbH);
                ImVec2 centered = ImVec2(imgPos.x + (listThumbH - disp.x) * 0.5f,
                                         imgPos.y + (listThumbH - disp.y) * 0.5f);
                ImGui::SetCursorScreenPos(centered);
                ImGui::Image(thumb, disp, { 0, 0 }, { 1, 1 });
            } else {
                const bool fillDir = isDirectory && !(node->SubDirectories.empty() && node->Files.empty());
                const char* glyph  = isDirectory ? (fillDir ? ICON_FOLDER_FILL : ICON_FOLDER) : icon;
                ImGui::PushFont(fillDir ? Editor::GetIconFill() : Editor::GetIconRegular());
                if (!isDirectory) {
                    const Vec4 c = FileSystem::GetTypeInfo().at(node->Type).color;
                    ImGui::PushStyleColor(ImGuiCol_Text, { c.r, c.g, c.b, c.a });
                }
                DrawIconCentered(glyph, imgPos, listThumbH);
                if (!isDirectory) ImGui::PopStyleColor();
                ImGui::PopFont();
            }

            // ---- Name (right of thumbnail, vertically centered) ----
            ImGui::SetCursorScreenPos(ImVec2(startScreen.x + pad + listThumbH + 6.0f,
                                             startScreen.y + (listThumbH - lineH) * 0.5f));
            if (isRenaming) {
                HandleRenaming();
            } else {
                ImGui::TextUnformatted(node->Name.c_str());
                if (m_IsSearching) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("(%s)", node->Path.parent_path().string().c_str());
                }
            }
        }

        // pin cursor to cell bottom so the next column/row starts cleanly
        ImGui::SetCursorPos(ImVec2(startPos.x, startPos.y + cellH));
    }

    const char* ProjectPanel::GetIcon(AssetType type, bool isDirectory) const
    {
        if (isDirectory) return ICON_FOLDER;

        static const std::unordered_map<AssetType, const char*> icons = {
            { AssetType::Model,           ICON_CUBE                  },
            { AssetType::Texture,         ICON_IMAGE                 },
            { AssetType::Material,        ICON_MATERIAL    },
            { AssetType::PhysicsMaterial, ICON_PHYSICS_MATERIAL          },
            { AssetType::Shader,          ICON_SHADER             },
            { AssetType::Font,            ICON_FONT                  },
            { AssetType::Scene,           ICON_FILM                  },
            { AssetType::None,            ICON_FILE_UNKNOWN  }
        };
        return icons.count(type) ? icons.at(type) : ICON_FILE;
    }

    void ProjectPanel::HandleDragDrop(DirectoryNode* node)
    {
        if (node->Type == AssetType::None) return; // folders aren't draggable

        if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
            ImGui::SetDragDropPayload("ASSET_UUID", &node->Handle, sizeof(UUID));
            ImGui::Text("%s", node->Name.c_str());
            ImGui::EndDragDropSource();
        }
    }

    void ProjectPanel::HandleClick(DirectoryNode* node, bool doubleClick)
    {
        m_SelectedPath = node->Path;

        if (doubleClick) {
            if (node->Type == AssetType::None) {
                m_CurrentDirNode = node;
            }
            else if (node->Type == AssetType::Scene) {
                Editor::OpenScene(node->Path);
            }
        }
        else {
            if (node->Type != AssetType::None) {
                EditorSelection::SelectResource(node->Handle);
            }
        }
    }

    void ProjectPanel::HandleContextMenu(DirectoryNode* node)
    {
        if (ImGui::MenuItem("Rename")) {
            m_RenamingNode = node;
            strncpy_s(m_RenameBuffer, node->Name.c_str(), sizeof(m_RenameBuffer));
        }
        if (ImGui::MenuItem("Delete")) {
            m_PendingDelete     = PendingFileOp{ node->Path, node->Type, node->Handle, {} };
            m_OpenDeleteConfirm = true;
        }
    }

    void ProjectPanel::HandleRenaming()
    {
        if (!m_RenamingNode) return;

        ImGui::SetKeyboardFocusHere();
        if (ImGui::InputText("##Rename", m_RenameBuffer, sizeof(m_RenameBuffer), ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)) {
            m_PendingRename = PendingFileOp{ m_RenamingNode->Path, m_RenamingNode->Type, m_RenamingNode->Handle,
                                             m_RenameBuffer };
            m_RenamingNode = nullptr;
        }
        
        if (!ImGui::IsItemActive() && (ImGui::IsMouseClicked(0) || ImGui::IsMouseClicked(1))) {
            m_RenamingNode = nullptr;
        }
    }

    void ProjectPanel::CreateNewFolder()
    {
        fs::path path = m_CurrentDirNode->Path / "New Folder";
        int i = 1;
        while (fs::exists(path)) {
            path = m_CurrentDirNode->Path / ("New Folder " + std::to_string(i++));
        }
        fs::create_directory(path);
        Refresh();

        // Drop straight into inline rename on the new folder (Unity-style).
        if (DirectoryNode* node = FindNodeByPath(m_RootNode.get(), path)) {
            m_RenamingNode = node;
            strncpy_s(m_RenameBuffer, node->Name.c_str(), sizeof(m_RenameBuffer));
        }
    }

    void ProjectPanel::CreateNewMaterial()
    {
        fs::path path = m_CurrentDirNode->Path / "New Material.mat";
        int counter = 1;
        while (fs::exists(path)) {
            path = m_CurrentDirNode->Path / ("New Material " + std::to_string(counter++) + ".mat");
        }

        nlohmann::json materialData;
        materialData["shader"] = "";
        materialData["render_mode"] = 0;
        materialData["alpha_cutoff"] = 0.5f;
        materialData["blend_src"] = static_cast<int>(Material::BlendFactor::SrcAlpha);
        materialData["blend_dst"] = static_cast<int>(Material::BlendFactor::OneMinusSrcAlpha);
        materialData["alpha_from_diffuse"] = 0;
        materialData["textures"] = nlohmann::json::array();

        std::ofstream file(path);
        file << materialData.dump(4);
        file.close();

        UUID uuid = MetaFile::Create(path, AssetType::Material);
        AssetDatabase::RegisterAsset(path, uuid, AssetType::Material);

        Refresh();
    }

    void ProjectPanel::CreateNewPhysicsMaterial()
    {
        fs::path path = m_CurrentDirNode->Path / "New Physics Material.physmat";
        int counter = 1;
        while (fs::exists(path)) {
            path = m_CurrentDirNode->Path
                / ("New Physics Material " + std::to_string(counter++) + ".physmat");
        }

        nlohmann::json data;
        data["friction"]    = 0.5;
        data["restitution"] = 0.0;
        data["density"]     = 1000.0;

        std::ofstream file(path);
        file << data.dump(4);
        file.close();

        UUID uuid = MetaFile::Create(path, AssetType::PhysicsMaterial);
        AssetDatabase::RegisterAsset(path, uuid, AssetType::PhysicsMaterial);

        Refresh();
    }

    void ProjectPanel::ProcessPendingFileOps()
    {
        if (m_PendingRename)
        {
            const PendingFileOp op = *m_PendingRename;
            m_PendingRename.reset();
            RenameItem(op);
        }

        if (m_OpenDeleteConfirm) { ImGui::OpenPopup("Delete Asset"); m_OpenDeleteConfirm = false; }
        if (ImGui::BeginPopupModal("Delete Asset", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            if (m_PendingDelete)
            {
                ImGui::Text("Move '%s'%s to the Recycle Bin?", m_PendingDelete->path.filename().string().c_str(),
                            m_PendingDelete->type == AssetType::None ? " and everything in it" : "");
                if (ImGui::Button("Delete"))
                {
                    const PendingFileOp op = *m_PendingDelete;
                    m_PendingDelete.reset();
                    DeleteItem(op);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
            }
            if (ImGui::Button("Cancel")) { m_PendingDelete.reset(); ImGui::CloseCurrentPopup(); }
            ImGui::EndPopup();
        }
    }

    // Moves `path` to the OS recycle bin, so a delete from the panel can be recovered.
    static bool RecyclePath(const fs::path& path)
    {
#ifdef _WIN32
        std::wstring from = path.wstring();
        from.push_back(L'\0');   // SHFileOperation takes a double-null-terminated list
        SHFILEOPSTRUCTW op{};
        op.wFunc  = FO_DELETE;
        op.pFrom  = from.c_str();
        // WANTNUKEWARNING: if the bin cannot take it (too large, network drive) ask before deleting for good.
        op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING | FOF_SILENT | FOF_NOERRORUI;
        return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
#else
        std::error_code ec;
        fs::remove_all(path, ec);
        return !ec;
#endif
    }

    void ProjectPanel::DeleteItem(const PendingFileOp& op)
    {
        bool ok = RecyclePath(op.path);
        if (ok && op.type != AssetType::None)
        {
            const fs::path meta = op.path.string() + ".meta";
            std::error_code ec;
            if (fs::exists(meta, ec)) ok = RecyclePath(meta);
            AssetDatabase::UnregisterAsset(op.handle);
        }
        if (!ok) LH_LOG(Editor, error, "Delete failed for '{}' (file in use?)", op.path.string());
        Refresh();
    }

    void ProjectPanel::RenameItem(const PendingFileOp& op)
    {
        fs::path newPath = op.path.parent_path() / op.newName;
        if (op.type != AssetType::None) newPath += op.path.extension();

        std::error_code ec;
        fs::rename(op.path, newPath, ec);
        if (ec) { LH_LOG(Editor, error, "Rename failed: {}", ec.message()); return; }

        if (op.type != AssetType::None)
        {
            fs::rename(op.path.string() + ".meta", newPath.string() + ".meta", ec);
            if (ec) LH_LOG(Editor, error, "Rename of '{}.meta' failed: {}", op.path.string(), ec.message());
            AssetDatabase::UnregisterAsset(op.handle);
            AssetDatabase::RegisterAsset(newPath, op.handle, op.type);
        }
        Refresh();
    }
}
