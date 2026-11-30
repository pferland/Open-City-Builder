// WinRegionBuilder — the Phase 3 In-Game Region Builder modal dialog and interactive 2D layout/terrain canvas.
// Supports both creating a brand-new region (4x4..64x64 cells, custom city tile layout, procedural terrain or
// resampled heightmap import, instant layout-only or chunked per-frame city terraforming) and editing the
// current region's layout/unestablished tiles while protecting locked established cities.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "gz/Buffer.h"
#include "gz/Win.h"
#include "gz/WinBtn.h"
#include "gz/WinSlider.h"
#include "gz/WinText.h"
#include "gz/WinTextEdit.h"
#include "sc4/RegionDialogs.h"
#include "sc4/RegionGenerator.h"
#include "sc4/RegionLayoutEditor.h"

namespace sc4 {

constexpr std::uint32_t kRegionBuilderWindowId = 0xea967100;
constexpr std::uint32_t kRegionBuilderCanvasId = 0xea967101;

// Control IDs inside cSC4WinRegionBuilder
enum eRegionBuilderControlId : std::uint32_t {
    kRBCtlNameEdit          = 0xea967110,
    kRBCtlSizePresetPrev    = 0xea967111,
    kRBCtlSizePresetNext    = 0xea967112,
    kRBCtlWidthMinus        = 0xea967113,
    kRBCtlWidthPlus         = 0xea967114,
    kRBCtlHeightMinus       = 0xea967115,
    kRBCtlHeightPlus        = 0xea967116,

    // Brush size radio buttons (0..4 -> 1x1..16x16)
    kRBCtlBrushSmall        = 0xea967120,
    kRBCtlBrushMedium       = 0xea967121,
    kRBCtlBrushLarge        = 0xea967122,
    kRBCtlBrushXL           = 0xea967123,
    kRBCtlBrushXXL          = 0xea967124,

    // Grid interaction tools
    kRBCtlToolPaint         = 0xea967130,
    kRBCtlToolSplit         = 0xea967131,
    kRBCtlToolMerge         = 0xea967132,
    kRBCtlToggleSnap        = 0xea967133,

    // Auto-fill layout preset buttons
    kRBCtlPresetAllMedium   = 0xea967140,
    kRBCtlPresetAllLarge    = 0xea967141,
    kRBCtlPresetAllXL       = 0xea967142,
    kRBCtlPresetAllXXL      = 0xea967143,
    kRBCtlPresetMixedMetro  = 0xea967144,
    kRBCtlPresetSmartCoast  = 0xea967145,

    // Terrain mode buttons
    kRBCtlModeFlatPlains    = 0xea967150,
    kRBCtlModeFlatWater     = 0xea967151,
    kRBCtlModeProcedural    = 0xea967152,
    kRBCtlModeImport        = 0xea967153,

    // Procedural archetype & seed controls
    kRBCtlArchetypePrev     = 0xea967160,
    kRBCtlArchetypeNext     = 0xea967161,
    kRBCtlSeedEdit          = 0xea967162,
    kRBCtlSeedRandomize     = 0xea967163,
    kRBCtlBrowseHeightmap   = 0xea967164,

    // Terrain sliders
    kRBCtlSliderSeaLevel    = 0xea967170,
    kRBCtlSliderRelief      = 0xea967171,
    kRBCtlSliderRoughness   = 0xea967172,
    kRBCtlSliderRivers      = 0xea967173,
    kRBCtlSliderErosion     = 0xea967174,

    // Canvas view controls
    kRBCtlViewModeCycle     = 0xea967180,
    kRBCtlViewToggleGrid    = 0xea967181,
    kRBCtlViewZoomOut       = 0xea967182,
    kRBCtlViewZoomIn        = 0xea967183,
    kRBCtlViewZoomFit       = 0xea967184,

    // Dialog action buttons
    kRBCtlBuildRegion       = 0x8a5b9959,  // Standard OK ID
    kRBCtlCancel            = 0xca5b9966,  // Standard Cancel ID
};

enum class eRegionBuilderTool : int {
    kPaintTile = 0,
    kSplitTile = 1,
    kMergeTiles = 2,
};

enum class eRegionCanvasViewMode : int {
    kTerrainWithOverlay = 0,  // Sunlit terrain relief + translucent city color tint + borders
    kSolidConfigColors = 1,   // Classic solid config.bmp colors (R/G/B/Y/C) + borders
    kTerrainReliefOnly = 2,   // Pure sunlit terrain relief + subtle grid lines
};

// Host interface connecting cSC4WinRegionBuilder to the Nation, active Region, file browser, and city generator.
class IRegionBuilderHost {
public:
    virtual ~IRegionBuilderHost() = default;

    // Existing region names (for conflict checking in Create New Region mode).
    virtual std::vector<std::string> RegionNames() = 0;

    // Creates a brand-new region directory, writes `layout` to `<regionDir>/config.bmp`, sets baseTerrainType (0=plains, 1=water),
    // initializes the region's city locations, and selects it as the active region. Returns the new region index, or -1 on error.
    virtual int CreateAndSelectRegion(const cIGZString& name,
                                      std::uint32_t baseTerrainType,
                                      const cSC4RegionLayoutEditor& layout) = 0;

    // In Edit Current Region mode: populates `outName` and `outLayout` from the active region (marking occupied cities locked).
    virtual bool LoadCurrentRegionLayout(cRZString& outName, cSC4RegionLayoutEditor& outLayout) = 0;

    // In Edit Current Region mode: writes updated `layout` to the active region's `config.bmp` and reloads city locations.
    virtual bool ApplyLayoutToCurrentRegion(const cSC4RegionLayoutEditor& layout) = 0;

    // Opens the heightfield file chooser dialog (`RunLoadHeightFieldDialog`).
    virtual bool BrowseForHeightField(cRZString& outPath) = 0;

    // Generates a single city tile at `(tile.x, tile.z)` of size `tile.CityCells()` from the full region height buffer
    // (`(widthCells * 64 + 1) x (heightCells * 64 + 1)` 8-bit `cIGZBuffer`).
    virtual bool GenerateCityFromRegionHeightBuffer(const RegionLayoutTile& tile,
                                                    cIGZBuffer* regionHeightBuffer) = 0;

    // Shows a notification/error message box.
    virtual void ShowNotification(const cIGZString& message, const cIGZString& title) = 0;
};

class cSC4WinRegionBuilder;

// Interactive 2D preview and grid-painting canvas widget.
class cSC4RegionBuilderCanvas final : public cGZWin {
public:
    cSC4RegionBuilderCanvas(cIGZWinMgr* mgr, cSC4WinRegionBuilder* owner);
    ~cSC4RegionBuilderCanvas() override;

    bool Init() override;
    bool Shutdown() override;
    void SetArea(int l, int t, int r, int b) override;
    bool GZPaint() override;

    bool GZOnMouseDownL(int x, int y, std::uint32_t modifiers) override;
    bool GZOnMouseUpL(int x, int y, std::uint32_t modifiers) override;
    bool GZOnMouseDownR(int x, int y, std::uint32_t modifiers) override;
    bool GZOnMouseUpR(int x, int y, std::uint32_t modifiers) override;
    bool GZOnMouseMove(int x, int y, std::uint32_t modifiers) override;
    bool GZOnMouseExit(cIGZWin* next) override;
    bool GZOnMouseWheel(int x, int y, std::uint32_t modifiers, int wheelDelta) override;

    void SetViewMode(eRegionCanvasViewMode mode) { viewMode_ = mode; dirtyRender_ = true; InvalidateSelfAndParents(); }
    eRegionCanvasViewMode ViewMode() const { return viewMode_; }
    void SetShowGrid(bool show) { showGrid_ = show; dirtyRender_ = true; InvalidateSelfAndParents(); }
    bool ShowGrid() const { return showGrid_; }

    void SetCanvasZoom(float zoom, int anchorScreenX = -1, int anchorScreenY = -1);
    float CanvasZoom() const { return zoom_; }
    void ResetView();

    int HoverCellX() const { return hoverCellX_; }
    int HoverCellZ() const { return hoverCellZ_; }

    void MarkDirty() { dirtyRender_ = true; InvalidateSelfAndParents(); }
    void RenderToInternalBuffer();
    cGZBuffer* CanvasBuffer() const { return canvasBuffer_; }

    // Maps canvas-local pixel (px, py) to region cell coordinates (cellX, cellZ); returns false if outside the map rect.
    bool ScreenToCell(int px, int py, int& cellX, int& cellZ) const;

private:
    void ComputeMapViewport(float& mapLeft, float& mapTop, float& mapWidth, float& mapHeight) const;
    void ClampPan();
    void ApplyToolAtCell(int cellX, int cellZ, std::uint32_t modifiers, bool isDrag);

    cSC4WinRegionBuilder* owner_ = nullptr;
    cGZBuffer* canvasBuffer_ = nullptr;
    bool dirtyRender_ = true;

    eRegionCanvasViewMode viewMode_ = eRegionCanvasViewMode::kTerrainWithOverlay;
    bool showGrid_ = true;
    float zoom_ = 1.0f;
    float panX_ = 0.0f;  // Normalized pan offset in [0..1] map coordinates
    float panY_ = 0.0f;

    bool paintingDrag_ = false;
    bool panningDrag_ = false;
    int panStartMouseX_ = 0;
    int panStartMouseY_ = 0;
    float panStartX_ = 0.0f;
    float panStartY_ = 0.0f;
    int lastPaintedCellX_ = -1;
    int lastPaintedCellZ_ = -1;

    int hoverCellX_ = -1;
    int hoverCellZ_ = -1;
};

// The main Region Builder modal dialog window.
class cSC4WinRegionBuilder final : public cGZWin {
public:
    cSC4WinRegionBuilder(cIGZWinMgr* mgr, IRegionBuilderHost* host, bool editCurrentRegion = false);
    ~cSC4WinRegionBuilder() override;

    bool Init() override;
    bool Shutdown() override;
    bool DoMessage(cGZMessage& message) override;
    bool GZPaint() override;
    bool GZOnKeyDown(std::uint32_t key, std::uint32_t modifiers) override;

    // Accessors used by canvas and unit tests
    cSC4RegionLayoutEditor& Layout() { return layout_; }
    const cSC4RegionLayoutEditor& Layout() const { return layout_; }
    RegionTerrainParams& TerrainParams() { return terrainParams_; }
    const RegionTerrainParams& TerrainParams() const { return terrainParams_; }
    cSC4RegionBuilderCanvas* Canvas() const { return canvas_; }

    int BrushSizeLog2() const { return brushSizeLog2_; }
    void SetBrushSizeLog2(int sizeLog2);

    eRegionBuilderTool ActiveTool() const { return activeTool_; }
    void SetActiveTool(eRegionBuilderTool tool);

    bool SnapBrush() const { return snapBrush_; }
    void SetSnapBrush(bool snap);

    void SetTerrainMode(eRegionTerrainMode mode);
    void SetArchetype(eRegionTerrainArchetype archetype);
    void SetRegionDimensions(int widthCells, int heightCells);
    void RandomizeSeed();
    bool LoadHeightFieldFromPath(const cIGZString& path);

    // Recomputes the 256x256 terrain relief preview and updates all summary labels.
    void RegenerateTerrainPreview();
    void OnLayoutModified();
    void OnCanvasCursorMoved(int cellX, int cellZ);

    const std::vector<std::uint8_t>& PreviewHeights() const { return previewHeights_; }
    const std::vector<std::uint32_t>& PreviewReliefArgb() const { return previewReliefArgb_; }
    int PreviewWidth() const { return previewW_; }
    int PreviewHeight() const { return previewH_; }
    std::uint8_t SamplePreviewElevationAtCell(int cellX, int cellZ) const;

    bool IsBuilding() const { return building_; }
    int BuildCurrentTileIndex() const { return buildTileIndex_; }
    int BuildTotalTiles() const { return static_cast<int>(buildQueue_.size()); }
    const RegionLayoutTile* CurrentlyBuildingTile() const;
    int ResultRegionIndex() const { return resultRegionIndex_; }

    // Starts region creation (and starts chunked city generation if procedural/imported terrain is active).
    bool BeginRegionBuild();
    // Executes one chunked city-generation step; returns true while more steps remain.
    bool StepRegionBuild();
    void CancelRegionBuild();

private:
    void CreateChildControls();
    void SyncControlStates();
    void UpdateSummaryLabels();
    bool HandleButtonCommand(std::uint32_t controlId);
    bool HandleSliderChanged(std::uint32_t controlId);
    bool NameConflicts(const cIGZString& name) const;
    cRZString MakeUniqueRegionName(const char* baseName) const;

    IRegionBuilderHost* host_ = nullptr;
    bool editCurrentRegion_ = false;

    cRZString regionName_;
    cSC4RegionLayoutEditor layout_;
    RegionTerrainParams terrainParams_;

    int brushSizeLog2_ = 2;  // Default 4x4 Large
    eRegionBuilderTool activeTool_ = eRegionBuilderTool::kPaintTile;
    bool snapBrush_ = true;
    int sizePresetIndex_ = 2;  // 0: 8x8, 1: 16x16, 2: 24x24, 3: 32x32, 4: 48x48, 5: 64x64

    // Cached 256x256 terrain preview
    int previewW_ = 256;
    int previewH_ = 256;
    std::vector<std::uint8_t> previewHeights_;
    std::vector<std::uint32_t> previewReliefArgb_;

    // Imported heightmap source pixels (before resampling)
    std::vector<std::uint8_t> importedHeights_;
    int importedW_ = 0;
    int importedH_ = 0;

    // Chunked generation state
    bool syncingControls_ = false;
    bool building_ = false;
    int resultRegionIndex_ = -1;
    std::vector<RegionLayoutTile> buildQueue_;
    int buildTileIndex_ = 0;
    cGZBuffer* fullHeightBuffer_ = nullptr;

    // Child widgets
    cSC4RegionBuilderCanvas* canvas_ = nullptr;
    gz::cIGZWinTextEdit* nameEdit_ = nullptr;
    gz::cIGZWinTextEdit* seedEdit_ = nullptr;
    gz::cIGZWinText* titleLabel_ = nullptr;
    gz::cIGZWinText* sizeValueLabel_ = nullptr;
    gz::cIGZWinText* archetypeValueLabel_ = nullptr;
    gz::cIGZWinText* seaLevelValueLabel_ = nullptr;
    gz::cIGZWinText* reliefValueLabel_ = nullptr;
    gz::cIGZWinText* roughnessValueLabel_ = nullptr;
    gz::cIGZWinText* riversValueLabel_ = nullptr;
    gz::cIGZWinText* erosionValueLabel_ = nullptr;
    gz::cIGZWinText* cursorInfoLabel_ = nullptr;
    gz::cIGZWinText* summaryInfoLabel_ = nullptr;
    gz::cIGZWinText* progressInfoLabel_ = nullptr;

    gz::cIGZWinSlider* seaLevelSlider_ = nullptr;
    gz::cIGZWinSlider* reliefSlider_ = nullptr;
    gz::cIGZWinSlider* roughnessSlider_ = nullptr;
    gz::cIGZWinSlider* riversSlider_ = nullptr;
    gz::cIGZWinSlider* erosionSlider_ = nullptr;

    std::vector<cIGZWin*> ownedControls_;
};

// Launches the modal In-Game Region Builder dialog centered on the screen.
// Returns the created/edited region index (>= 0) on completion, or -1 if cancelled.
int SC4DisplayRegionBuilderDialog(cIGZWin* parent, IRegionBuilderHost* host, bool editCurrentRegion = false);

}  // namespace sc4
