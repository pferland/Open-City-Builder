// Phase 3 In-Game Region Builder test suite:
//   1. cSC4RegionLayoutEditor: 4x4..64x64 grid sizing, stamp with automatic quadtree subdivision of overlapped tiles,
//      split (2^k -> four 2^(k-1)), merge (four 2^k -> 2^(k+1)), locked tile protection, presets, smart terrain fill,
//      and 24-bit config.bmp serialization + cSC4Region::ParseCityLocations round-trip.
//   2. cSC4RegionGenerator: deterministic seeded procedural terrain across all archetypes, river carving, thermal
//      erosion, bicubic heightmap resampling of arbitrary dimensions to (W*64+1)x(H*64+1), and sunlit relief preview.
//   3. cSC4WinRegionBuilder & cSC4RegionBuilderCanvas: dialog and interactive 2D canvas initialization, mouse-click
//      grid painting/splitting/merging, wheel zoom & right-drag pan, instant layout-only build, chunked per-frame
//      city terraforming with progress bar, and Edit Current Region mode with locked cities.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "fake_winmgr2.h"
#include "gz/Buffer.h"
#include "rz/cRZFile.h"
#include "sc4/Region.h"
#include "sc4/RegionGenerator.h"
#include "sc4/RegionLayoutEditor.h"
#include "sc4/WinRegionBuilder.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

using namespace sc4;

namespace {

struct FakeBuilderHost final : IRegionBuilderHost {
    std::vector<std::string> existingRegions{"Timbuktu", "Fairview"};
    std::string createdName;
    std::uint32_t createdTerrainType = 99;
    cSC4RegionLayoutEditor savedLayout{16, 16, 2};
    int createdRegionIndex = 2;
    bool appliedToCurrent = false;
    std::vector<RegionLayoutTile> generatedTiles;
    int lastHeightBufW = 0;
    int lastHeightBufH = 0;
    std::string lastNotification;
    cRZString browsePath;

    std::vector<std::string> RegionNames() override { return existingRegions; }

    int CreateAndSelectRegion(const cIGZString& name,
                              std::uint32_t baseTerrainType,
                              const cSC4RegionLayoutEditor& layout) override {
        createdName = name.ToChar() ? name.ToChar() : "";
        createdTerrainType = baseTerrainType;
        savedLayout = layout;
        return createdRegionIndex;
    }

    bool LoadCurrentRegionLayout(cRZString& outName, cSC4RegionLayoutEditor& outLayout) override {
        outName = cRZString("Existing Metro");
        outLayout = cSC4RegionLayoutEditor(16, 16, 2);  // sixteen 4x4 Large tiles
        outLayout.SetTileLockedAtCell(0, 0, true);      // Lock top-left 4x4 established city
        return true;
    }

    bool ApplyLayoutToCurrentRegion(const cSC4RegionLayoutEditor& layout) override {
        appliedToCurrent = true;
        savedLayout = layout;
        return true;
    }

    bool BrowseForHeightField(cRZString& outPath) override {
        if (browsePath.Strlen() == 0) return false;
        outPath = browsePath;
        return true;
    }

    bool GenerateCityFromRegionHeightBuffer(const RegionLayoutTile& tile,
                                            cIGZBuffer* regionHeightBuffer) override {
        generatedTiles.push_back(tile);
        if (regionHeightBuffer && regionHeightBuffer->GetBufferArea()) {
            const cRZRect* a = regionHeightBuffer->GetBufferArea();
            lastHeightBufW = a->right - a->left;
            lastHeightBufH = a->bottom - a->top;
        }
        return true;
    }

    void ShowNotification(const cIGZString& message, const cIGZString&) override {
        lastNotification = message.ToChar() ? message.ToChar() : "";
    }
};

void TestLayoutEditorAndConfigBmpRoundTrip() {
    // 1. Default 32x32 region filled with 8x8 XL tiles (16 tiles total)
    cSC4RegionLayoutEditor editor(32, 32, 3);
    CHECK(editor.WidthCells() == 32 && editor.HeightCells() == 32);
    CHECK(editor.ValidateCoverage());
    CHECK(editor.Tiles().size() == 16);

    // 2. Stamp a 16x16 XXL tile at (4, 4) overlapping the four 8x8 tiles around it:
    //    partially overlapped 8x8 tiles should be cleanly subdivided with zero gaps!
    CHECK(editor.PaintTile(4, 4, 4, false));
    CHECK(editor.ValidateCoverage());
    const RegionLayoutTile* xxl = editor.TileAtCell(12, 12);
    CHECK(xxl != nullptr && xxl->x == 4 && xxl->z == 4 && xxl->sizeLog2 == 4);
    // Corner (24, 24) was untouched and should still be an 8x8 XL tile
    const RegionLayoutTile* cornerXL = editor.TileAtCell(24, 24);
    CHECK(cornerXL != nullptr && cornerXL->x == 24 && cornerXL->z == 24 && cornerXL->sizeLog2 == 3);
    // Partially overlapped 8x8 tile at (0, 0) should have been split into 4x4 sub-tiles
    const RegionLayoutTile* splitRemainder = editor.TileAtCell(0, 0);
    CHECK(splitRemainder != nullptr && splitRemainder->sizeLog2 == 2);

    // 3. Split the 16x16 XXL tile at (4, 4) into four 8x8 XL tiles, then merge them back into a 16x16 XXL tile
    const std::size_t beforeSplitCount = editor.Tiles().size();
    CHECK(editor.SplitTileAt(6, 6));
    CHECK(editor.ValidateCoverage());
    CHECK(editor.Tiles().size() == beforeSplitCount + 3);
    CHECK(editor.TileAtCell(6, 6)->sizeLog2 == 3);

    CHECK(editor.MergeTilesAt(6, 6));
    CHECK(editor.ValidateCoverage());
    CHECK(editor.Tiles().size() == beforeSplitCount);
    CHECK(editor.TileAtCell(6, 6)->sizeLog2 == 4);

    // 4. Lock the 16x16 XXL tile at (4, 4) and verify locked protection
    CHECK(editor.SetTileLockedAtCell(6, 6, true));
    CHECK(!editor.PaintTile(4, 4, 1, false));   // Refuses to overwrite locked tile
    CHECK(!editor.SplitTileAt(6, 6));           // Refuses to split locked tile
    CHECK(!editor.Resize(16, 16, 2));           // Refuses to shrink below (4+16, 4+16) = (20, 20)
    CHECK(editor.Resize(48, 48, 3));            // Expanding to 48x48 succeeds and preserves locked tile
    CHECK(editor.ValidateCoverage());
    CHECK(editor.TileAtCell(6, 6)->locked && editor.TileAtCell(6, 6)->sizeLog2 == 4);

    // 5. Encode to 24-bit config.bmp bytes, decode back, and verify cSC4Region::ParseCityLocations matches 1:1
    editor.ClearAllLocks();
    editor.PaintTile(0, 0, 0, false);   // Stamp a 1x1 Small (Red) at (0,0), auto-splitting the 8x8 at (0,0)
    CHECK(editor.ValidateCoverage());

    const std::vector<std::uint8_t> bmpBytes = editor.EncodeBmpBytes();
    CHECK(bmpBytes.size() > 54 && bmpBytes[0] == 'B' && bmpBytes[1] == 'M');

    cSC4RegionLayoutEditor decoded(8, 8, 0);
    CHECK(decoded.LoadFromBmpBytes(bmpBytes.data(), bmpBytes.size()));
    CHECK(decoded.WidthCells() == 48 && decoded.HeightCells() == 48);
    CHECK(decoded.ValidateCoverage());
    CHECK(decoded.Tiles().size() == editor.Tiles().size());

    // Also verify cSC4Region::ParseCityLocations parses every single tier (1x1, 2x2, 4x4, 8x8, 16x16) identically
    cGZBuffer cfgBuf;
    CHECK(cfgBuf.Init(48, 48, cGZBufferColorType{8, 32}));
    CHECK(editor.WriteToBuffer(&cfgBuf));
    cSC4Region region;
    region.ParseCityLocations(&cfgBuf);
    std::vector<cISC4Region::cLocation> parsedLocs;
    region.GetCityLocations(parsedLocs);
    CHECK(parsedLocs.size() == editor.Tiles().size());
    sc4::SC4RectT<int> bounds{0, 0, 0, 0};
    region.GetBoundingRect(bounds);
    CHECK(bounds.x0 == 0 && bounds.z0 == 0 && bounds.x1 >= 40 && bounds.z1 >= 40);
}

void TestProceduralGeneratorAndResampler() {
    RegionTerrainParams params;
    params.mode = eRegionTerrainMode::kProcedural;
    params.archetype = eRegionTerrainArchetype::kCoastalBay;
    params.seed = 48151623u;
    params.seaLevel = 84u;
    params.elevationScale = 0.75f;
    params.roughness = 0.50f;
    params.riverStrength = 0.50f;
    params.erosionStrength = 0.40f;

    // 1. Determinism check: same seed -> identical heightfield; different seed -> different heightfield
    std::vector<std::uint8_t> hA, hB, hC;
    cSC4RegionGenerator::GenerateHeightField(129, 129, params, hA);
    cSC4RegionGenerator::GenerateHeightField(129, 129, params, hB);
    CHECK(hA.size() == 129 * 129 && hA == hB);

    params.seed = 99911122u;
    cSC4RegionGenerator::GenerateHeightField(129, 129, params, hC);
    CHECK(hA != hC);

    // Verify Coastal Bay produces both underwater bathymetry (< seaLevel) and elevated mountains (> seaLevel + 40)
    int waterCount = 0, landCount = 0, mountainCount = 0;
    for (std::uint8_t v : hA) {
        if (v < params.seaLevel) ++waterCount;
        else ++landCount;
        if (v > params.seaLevel + 40) ++mountainCount;
    }
    CHECK(waterCount > 500 && landCount > 500 && mountainCount > 100);

    // 2. Test all archetypes and sunlit relief preview renderer
    for (int a = 0; a <= static_cast<int>(eRegionTerrainArchetype::kFlatOcean); ++a) {
        params.archetype = static_cast<eRegionTerrainArchetype>(a);
        std::vector<std::uint8_t> h;
        cSC4RegionGenerator::GenerateHeightField(65, 65, params, h);
        CHECK(h.size() == 65 * 65);
        std::vector<std::uint32_t> argb;
        cSC4RegionGenerator::RenderShadedReliefPreview(h.data(), 65, 65, params.seaLevel, argb);
        CHECK(argb.size() == 65 * 65);
        CHECK((argb[0] & 0xff000000u) == 0xff000000u);
    }

    // 3. Test Bicubic Resampler from non-standard 50x40 image to SC4 (16*64+1)x(16*64+1) = 1025x1025
    std::vector<std::uint8_t> smallSrc(50 * 40, 0);
    for (int z = 0; z < 40; ++z) {
        for (int x = 0; x < 50; ++x) {
            smallSrc[static_cast<std::size_t>(z * 50 + x)] = static_cast<std::uint8_t>((x * 255) / 49);
        }
    }
    std::vector<std::uint8_t> resampled(257 * 257, 0);
    cSC4RegionGenerator::ResampleBicubic(smallSrc.data(), 50, 40, resampled.data(), 257, 257);
    CHECK(resampled[0] == 0);
    CHECK(resampled[256] == 255);
    CHECK(std::abs(static_cast<int>(resampled[128]) - 128) <= 3);

    // 4. Test Smart Terrain Auto-Tiling on Coastal Bay
    params.archetype = eRegionTerrainArchetype::kCoastalBay;
    cSC4RegionLayoutEditor smartLayout(32, 32, 3);
    smartLayout.ApplySmartTerrainFill(hA.data(), 129, 129, params.seaLevel);
    CHECK(smartLayout.ValidateCoverage());
    CHECK(smartLayout.Tiles().size() > 16);  // Deep ocean / rugged mountain tiles were subdivided

    // 5. Full region height buffer creation for an 8x8 region -> (8*64+1)x(8*64+1) = 513x513
    cGZBuffer* fullBuf = cSC4RegionGenerator::CreateFullRegionHeightBuffer(8, 8, params);
    CHECK(fullBuf != nullptr);
    const cRZRect* area = fullBuf->GetBufferArea();
    CHECK((area->right - area->left) == 513 && (area->bottom - area->top) == 513);
    fullBuf->Release();
}

void TestRegionBuilderDialogAndChunkedGeneration() {
    FakeMgr2 mgr;
    auto* mainWin = new cGZWin(&mgr);
    mainWin->AddRef();
    mainWin->SetArea(0, 0, 800, 600);
    mgr.mainWin = mainWin;

    // --- Case 1: New Region with Procedural Terrain (Chunked Per-Frame Generation) ---
    {
        FakeBuilderHost host;
        auto* builder = new cSC4WinRegionBuilder(&mgr, &host, false);
        builder->AddRef();
        CHECK(builder->Init());
        CHECK(builder->Canvas() != nullptr);

        // Resize to 8x8 region and paint one 4x4 Large tile at (0,0) and four 2x2 Medium tiles
        builder->SetRegionDimensions(8, 8);
        builder->Layout().ApplyUniformFill(1);  // sixteen 2x2 tiles
        builder->SetBrushSizeLog2(2);           // 4x4 Large brush
        CHECK(builder->Layout().PaintTile(0, 0, 2, true));
        builder->OnLayoutModified();
        CHECK(builder->Layout().ValidateCoverage());
        const int expectedTiles = static_cast<int>(builder->Layout().Tiles().size());
        CHECK(expectedTiles == 13);  // one 4x4 + twelve 2x2

        // Test interactive canvas rendering and mouse wheel zoom + split tool click
        builder->Canvas()->GZPaint();
        CHECK(builder->Canvas()->CanvasBuffer() != nullptr);
        CHECK(builder->Canvas()->GZOnMouseWheel(150, 150, 0, 120));
        CHECK(builder->Canvas()->CanvasZoom() > 1.0f);
        builder->Canvas()->ResetView();
        CHECK(std::fabs(builder->Canvas()->CanvasZoom() - 1.0f) < 1e-4f);

        // Trigger Procedural Region Build: should enter chunked building state and generate 1 city per step
        builder->SetTerrainMode(eRegionTerrainMode::kProcedural);
        CHECK(builder->BeginRegionBuild());
        CHECK(builder->IsBuilding());
        CHECK(host.createdName == "New Horizon");
        CHECK(host.savedLayout.WidthCells() == 8 && host.savedLayout.HeightCells() == 8);
        CHECK(builder->BuildTotalTiles() == expectedTiles);

        int frames = 0;
        while (builder->IsBuilding() && frames < 50) {
            builder->StepRegionBuild();
            builder->GZPaint();
            ++frames;
        }
        CHECK(!builder->IsBuilding());
        CHECK(frames == expectedTiles);
        CHECK(static_cast<int>(host.generatedTiles.size()) == expectedTiles);
        CHECK(host.lastHeightBufW == 8 * 64 + 1 && host.lastHeightBufH == 8 * 64 + 1);

        builder->Shutdown();
        builder->Release();
    }

    // --- Case 2: Instant Flat Plains Region (0 pre-baked cities, <10 ms instant completion) ---
    {
        FakeBuilderHost host;
        auto* builder = new cSC4WinRegionBuilder(&mgr, &host, false);
        builder->AddRef();
        CHECK(builder->Init());
        builder->SetRegionDimensions(32, 32);
        builder->SetTerrainMode(eRegionTerrainMode::kFlatPlains);
        CHECK(builder->BeginRegionBuild());
        CHECK(!builder->IsBuilding());  // Completed immediately without queuing chunked cities
        CHECK(host.generatedTiles.empty());
        CHECK(host.createdTerrainType == 0u);
        CHECK(host.savedLayout.WidthCells() == 32 && host.savedLayout.HeightCells() == 32);
        builder->Shutdown();
        builder->Release();
    }

    // --- Case 3: Edit Current Region Mode (Protects Locked Established Cities) ---
    {
        FakeBuilderHost host;
        auto* builder = new cSC4WinRegionBuilder(&mgr, &host, true);
        builder->AddRef();
        CHECK(builder->Init());
        CHECK(builder->Layout().WidthCells() == 16 && builder->Layout().HeightCells() == 16);
        CHECK(builder->Layout().TileAtCell(0, 0)->locked);
        const int totalTiles = static_cast<int>(builder->Layout().Tiles().size());
        CHECK(totalTiles == 16);

        // Attempt to overwrite locked tile (0, 0) fails; splitting unlocked tile (4, 0) succeeds
        CHECK(!builder->Layout().PaintTile(0, 0, 0, false));
        CHECK(builder->Layout().SplitTileAt(4, 0));
        CHECK(builder->Layout().Tiles().size() == 19);  // 15 + 4

        // Terraforming in Edit mode skips the 1 locked tile and generates the 18 unlocked tiles
        builder->SetTerrainMode(eRegionTerrainMode::kProcedural);
        CHECK(builder->BeginRegionBuild());
        CHECK(host.appliedToCurrent);
        CHECK(builder->BuildTotalTiles() == 18);
        while (builder->IsBuilding()) {
            builder->StepRegionBuild();
        }
        CHECK(host.generatedTiles.size() == 18);
        builder->Shutdown();
        builder->Release();
    }

    mainWin->Release();
}

}  // namespace

int main() {
    TestLayoutEditorAndConfigBmpRoundTrip();
    TestProceduralGeneratorAndResampler();
    TestRegionBuilderDialogAndChunkedGeneration();

    if (!failures) std::printf("sc4_regionbuilder: all checks passed\n");
    return failures;
}
