# Open City Builder — Larger Regions, Larger Cities & Region Builder Plan

> **Branch**: `Large-Region-and-City`  
> **Scope**: Remove vanilla SimCity 4's hardcoded region-size and city-tile caps, establish safe `uint16_t` save-compatible city scaling (`512×512`, `1024×1024`, and beyond), design an interactive in-game **Region Builder**, and outline optional future expansions.

---

## 1. Core Design Decisions

### 1.1 How Users Should Define Region Size
Users should **not** be forced to choose between only rigid vanilla regions or manually editing pixel bitmaps. Open City Builder should support a **hybrid 3-level model**:

1. **Quick Presets** (zero friction):
   - *Standard* (`16 × 16` region cells / `16.4 × 16.4 km`)
   - *Large* (`24 × 24` region cells / `24.6 × 24.6 km`)
   - *Huge* (`32 × 32` region cells / `32.8 × 32.8 km`)
   - *Mega* (`48 × 48` region cells / `49.2 × 49.2 km`)
2. **Custom `Width × Height` Dimensions** (measured in region cells, where `1 region cell = 64 × 64 city cells = 1,024 m × 1,024 m ≈ 1 km²`):
   - Supports rectangular/asymmetric regions (e.g., `40 × 20` coastal strip, `64 × 64` mega basin).
   - Paired with a **soft advisory warning** (rather than a hard block) above large thresholds (e.g., `> 48 × 48` region cells or `1024 × 1024` tiles) displaying estimated RAM, save footprint, and terrain generation time.
3. **In-Game Region Builder** (full customization):
   - Replaces the minimal vanilla flow (`cSC4NewRegionDialog`, which only accepts region name and `Plains`/`Water` before extracting a random built-in `config.bmp`) with an interactive **Region Builder** for defining dimensions, painting city tile sizes, and sculpting or importing terrain directly in-game.

### 1.2 Target City Tile Tiers
All tiers preserve SimCity 4's exact `16 m × 16 m` cell metric so buildings, props, roads, automata, and terrain slope thresholds remain physically consistent:

| `size` Code | Region Footprint | City Cells | Physical Size | Area vs. Vanilla Large | Target Tier |
|---|---|---|---|---|---|
| `0` (Small) | `1 × 1` | `64 × 64` | `1.02 × 1.02 km` | `0.0625×` | Vanilla compatible |
| `1` (Medium) | `2 × 2` | `128 × 128` | `2.05 × 2.05 km` | `0.25×` | Vanilla compatible |
| `2` (Large) | `4 × 4` | `256 × 256` | `4.10 × 4.10 km` | `1×` | Vanilla compatible |
| **`3` (XL)** | **`8 × 8`** | **`512 × 512`** | **`8.19 × 8.19 km`** | **`4×`** | **Primary Extended Tier** |
| **`4` (XXL / Mega)** | **`16 × 16`** | **`1024 × 1024`** | **`16.38 × 16.38 km`** | **`16×`** | **Experimental Extended Tier** |

*Practical note*: `512 × 512` (`262,144` cells, ~9.5 MB terrain vertices) hits the best balance of dramatic city scale and real-time CPU simulation/rendering throughput. `1024 × 1024` (`1,048,576` cells) shares the exact same coordinate-widening fixes, but carries 16× simulation and pathfinding cost unless paired with dirty-region or tract optimizations.

### 1.3 Save & Format Compatibility Policy
- **100% backward-compatible reads**: Every deserializer keeps reading existing vanilla `.sc4` records (`v <= vanillaMax`), `config.bmp`, and `region.ini` files untouched.
- **Conditional versioned writes**:
  - Cities with `cellCountX_ <= 256 && cellCountZ_ <= 256` can continue writing standard vanilla record versions so existing regions remain portable.
  - Extended cities (`> 256` cells) bump per-record stream versions cleanly to store `uint16_t` coordinates instead of wrapping modulo `256`.
- **Extended `config.bmp` + optional `region.ini` metadata**:
  - Preserve standard `config.bmp` colors for `1×1`, `2×2`, `4×4` (`Red`, `Green`, `Blue`), and extend `ParseCityLocations` with `Yellow (255,255,0) = 8×8` (`size=3`) and `Cyan (0,255,255) = 16×16` (`size=4`).
  - Optionally persist `[Region Layout]` keys in `region.ini` (`FormatVersion`, `Width`, `Height`, `Seed`, `GeneratorParams`) so regions remember builder parameters without breaking vanilla directory loading.
  - Full `config.bmp` color specification, block-validation rules, and heightfield `.bmp` requirements are documented in [native/docs/REGION_BITMAPS.md](native/docs/REGION_BITMAPS.md).

---

## 2. Current Engine Bottlenecks (Codebase Audit)

### 2.1 Region & Region View Bottlenecks
1. **Hardcoded `32`-cell clamp on regional terrain**: `cSC4WinRegionScreen::InitApplicationServices` (`native/src/sc4/WinRegionScreen.cpp`) clamps `(right - left) + 1` and `(bottom - top) + 1` to `0x20` (`32`) before creating `terrainMap_ = new cSC4RegionalTerrainMap(...)`. Any region wider or taller than 32 region cells gets clipped terrain bounds.
2. **Low-4-bit spatial hash collisions**: `cSC4Region::RegionalCellHashFunction` (`native/src/sc4/Region.h`) hashes `((cell.x & 0xf) << 4) | (cell.z & 0xf)`, causing bucket collisions beyond `16 × 16` region cells.
3. **`config.bmp` 3-color limit**: `cSC4Region::ParseCityLocations` (`native/src/sc4/Region.cpp`) computes `size = (r == 0xff ? 1 : 0) | (g == 0xff ? 2 : 0) | (b == 0xff ? 4 : 0)` and rejects non-powers-of-two, restricting tiles to `1×1`, `2×2`, and `4×4`.
4. **Hardcoded size `0..2` lookups & bit-shift UB**:
   - `kRegionScreenCityCellCounts[3]` (`native/src/sc4/WinRegionScreen.h`) and `LaunchCity` check `size < 3`.
   - `cSC4WinRegionScreen::SetCitySnapshotsToDefault` checks `size >= 0 && size < 3` and falls back to `nullptr` for `size >= 3`.
   - `cSC4WinRegionScreen::MakeWholeRegion` computes `side = 0x100 >> (2 - (city.size & 0x1f))`, which invokes negative/undefined shift behavior for `city.size >= 3`.
5. **Eager full-region canvas allocation**: `TiledCanvas` (`native/src/app/NativeRegionScreen.cpp`) maintains `256 × 256` RGBA buffers across the full region canvas pixel dimensions. At `64 × 64` region cells or larger, eager full-surface retention wastes hundreds of megabytes of RAM on off-screen tiles.
6. **City thumbnail snapshot tables**: `kSnapshotPixelWidths[3]` (`{128, 256, 512}`) and `kSnapshotPixelBottomHeights[3]` (`{32, 64, 128}`) in `native/src/sc4/RegionViewThumbnail.cpp` only cover `size 0..2`, and `cSC4City::GetCitySizeType()` (`native/src/sc4/cSC4City.h`) maps anything != `0x40`/`0x80` to `kSizeLarge`.

### 2.2 City-Size Bottlenecks (`> 256 × 256` Cells)
1. **`cSC4Lot` coordinate overflow**: `rect_[4]`, `cellX_`, and `cellZ_` in `native/src/sc4/Lot.h` and `Lot.cpp` are `std::uint8_t`, computed and serialized via `SetUint8`/`GetUint8` (version `8`). Coordinates `>= 256` silently wrap modulo `256`. *(Note: legacy `version < 6` read `Sint32` for `rect_` / `cellX_` / `cellZ_`.)*
2. **`LotBaseTextureSpecification` overflow**: `cellX` and `cellZ` in `native/src/sc4/LotBaseTextureOccupant.h` and `LotBaseTextureOccupant.cpp` are `std::uint8_t`, serialized via `SetUint8`/`GetUint8`.
3. **`cSC4OccupantManager` 768-cell grid clamp & `uint8_t` `bbox_`**:
   - `kWorldCells = 192` at `kWorldCellSize = 64.0f` (`native/src/sc4/OccupantManager.h` / `OccupantManager.cpp`) caps spatial indexing at `192 × 64 m = 12,288 m = 768 city cells`.
   - `cSC4Occupant::bbox_[4]` (`native/src/sc4/Occupant.h` / `Occupant.cpp`) uses `std::uint8_t` world cells, overflowing above `255 × 64 m = 16,320 m = 1,020 city cells`.
4. **Traffic / Automata / Ferry `uint8_t` coordinates**:
   - `cSC4TrafficAutomaton::RouteData::x/z` (`native/src/sc4/TrafficAutomaton.cpp`) written/read via `SetUint8`/`GetUint8`.
   - `TrafficSimulator::Switch::accessX/Z`, `Light::phaseX/Z`, `TunnelInfo::otherX/Z`, and `FerryTerminal::{departureX/Z, arrivalX/Z, waterX/Z, lotX/Z}` (`native/src/sc4/TrafficSimulator.cpp`, `TrafficFerries.cpp`) use `uint8_t` (whereas `FerryTerminalLink` already uses `Sint16`).
5. **Terrain Border Skirt Out-of-Bounds**:
   - `cSTETerrainView3D::Shared::cityEdgeLayerHeights[2][0x101]` (`native/src/sc4/cSTETerrainView3D.h` & `cSTETerrainView3D.cpp`) has fixed size `257` (`256 + 1` vertices). `UpdateBorderHeight` indexes `cityEdgeLayerHeights[layer][index]` up to `vertexCountX`/`vertexCountZ`, causing an **out-of-bounds read/corruption** on any city `> 256` cells.
6. **Terrain Texture Randomization Grid**:
   - `cSTETerrain::DetermineTextureFamilyMembersForGridCells` (`native/src/sc4/cSTETerrain.cpp`) computes `rows = 0x101 / gridSize`, assuming a max edge of `257` vertices.
7. **Corner MiniMap (`cSC4WinMiniMap`)**:
   - `dirtyBlocks_[16]` (`native/src/sc4/WinMiniMap.h`) holds 16 `uint32_t` bitmasks (1 bit per `16 × 16`-cell block), capping block rows at `16` (`256` Z cells) and columns at `32` (`512` X cells).
   - `zoomShift` resampling table only has 5 entries (`-2..+2`: `Upsample16`..`Downsample16`), so a `1024 × 1024` city drawn into a `128 × 128` minimap (`zoomShift = -3`) is skipped.
8. **3D Renderer QuadGrid & Camera Depth**:
   - `cSC43DRender::CreateQuadGrid()` (`native/src/sc4/Render3D.cpp`) fixes world extent to `mapScaleFactor_ * 8192.0f` instead of deriving from `(citySizeX_, citySizeZ_)`.
   - `cSC4CameraControl` (`native/src/sc4/CameraControl.cpp`) already computes `a = max(citySizeX_, 4096.0f)` and `b = max(citySizeZ_, 4096.0f)`, so its ortho diagonal scales, but `SetDepthSize(65536.0f)` and `kViewportClearZ = -32500.0f` must be verified against `1024 × 1024` diagonal depth.

---

## 3. Detailed Implementation Plan (All Phases)

### Phase 1: Unbounded Regions & Region View Scaling
*Deliverable: Arbitrary region dimensions (tested up to `64 × 64` region cells) with smooth, low-memory region view scrolling and extended `config.bmp` decoding.*

1. **Remove Region Bounds Clamp & Upgrade Hashing**:
   - Update `cSC4WinRegionScreen::InitApplicationServices` (`native/src/sc4/WinRegionScreen.cpp`) to pass full `(right - left) + 1` and `(bottom - top) + 1` to `cSC4RegionalTerrainMap` without clamping to `0x20`.
   - Replace `cSC4Region::RegionalCellHashFunction` (`native/src/sc4/Region.h`) with a full-range 64-bit spatial hash (`splitmix` / prime-XOR of `x` and `z`).
2. **Extend `config.bmp` Tile Sizes & Region Screen Tables**:
   - Extend `cSC4Region::ParseCityLocations` (`native/src/sc4/Region.cpp`) color decode:
     - `Red (255,0,0)` → `1×1` (`size=0`, `64²`)
     - `Green (0,255,0)` → `2×2` (`size=1`, `128²`)
     - `Blue (0,0,255)` → `4×4` (`size=2`, `256²`)
     - `Yellow (255,255,0)` → `8×8` (`size=3`, `512²`)
     - `Cyan (0,255,255)` → `16×16` (`size=4`, `1024²`)
   - Generalize size calculations everywhere instead of fixed `[3]` arrays:
     - Edge in region cells: `1 << city.size`
     - Area in region cells (`LaunchCity`): `1 << (2 * city.size)`
     - Heightfield pixel side (`MakeWholeRegion`): `64 << (city.size & 0x1f)`
   - Generate procedural default isometric diamond snapshots & alpha/selection masks for `size >= 3` in `SetCitySnapshotsToDefault` (`native/src/sc4/WinRegionScreen.cpp`) by scaling/tiling the base `256`-cell default bitmap & border mask.
3. **Viewport-Culled LRU Cache for Region `TiledCanvas`**:
   - Modify `TiledCanvas` (`native/src/app/NativeRegionScreen.cpp`) so `256 × 256` tiles outside the active viewport (plus a 1-tile prefetch margin) are lazily allocated on visibility and evicted via an LRU cap (e.g., max `64–128` active screen tiles ≈ `16–32 MB`), keeping RAM bounded for arbitrarily large regions.
   - Verify cloud shadows, backdrop tiling (`RZDrawBltTiled`), signpost labels, and edge-scroll limits (`ComputeBaseLimits`, `NativeRegionExtras.cpp`) across asymmetric and oversized regions.

**Phase 1 Exit Criteria**:
- Load & pan a `32 × 32` (`32.8 × 32.8 km`) and `48 × 48` (`49.2 × 49.2 km`) test region cleanly at 60 FPS with flat memory usage and no terrain-map clipping.
- Existing vanilla region unit tests and original SC4 regions load identically.

---

### Phase 2: Larger City Tiles (`512 × 512` & `1024 × 1024`)
*Deliverable: Fully playable, saveable, and renderable `512 × 512` (`8×8` region cells) cities, plus experimental `1024 × 1024` (`16×16`) support.*

1. **City Geometry & Classification**:
   - Extend `cSC4City::GetCitySizeType()` (`native/src/sc4/cSC4City.h`) or add `GetCitySizeCode()` returning `0..4` (`64 / 128 / 256 / 512 / 1024`) cleanly via `cellCountX_`, updating all callers (`NativeRegionThumbnail.cpp`, `NativeView3DWinHost.cpp`, `RegionViewThumbnail.cpp`).
2. **Coordinate Widening (`uint8_t` → `uint16_t`) + Versioned Serialization**:
   - `cSC4Lot` (`Lot.h` / `Lot.cpp`): Change `rect_[4]`, `cellX_`, `cellZ_` to `std::uint16_t`. Read v8 (`uint8_t`) cleanly; add v9 (`uint16_t`) for cities with `> 256` cells (or unified read/write switch).
   - `cSC4LotBaseTextureOccupant` (`LotBaseTextureOccupant.h` / `.cpp`): Change `LotBaseTextureSpecification::cellX` / `cellZ` to `std::uint16_t`; keep reading v1 (`uint8_t`), add v2 (`uint16_t`).
   - `cSC4TrafficAutomaton` (`TrafficAutomaton.cpp`): Widen `RouteData::x/z` to `std::uint16_t`; keep reading v2, add v3 (`uint16_t`).
   - `cSC4TrafficSimulator` & `TrafficFerries`: Widen `TunnelInfo::otherX/Z`, `Switch::accessX/Z`, `Light::phaseX/Z`, and `FerryTerminal::{departureX/Z, arrivalX/Z, waterX/Z, lotX/Z}` to `std::uint16_t` with a bumped simulator stream version while preserving legacy reads.
   - Audit `ZoneDeveloper`, `NetworkManager`, `LandfillZone`, `PortDeveloper`, and `BuildingDevelopmentSimulator` to confirm no remaining cell coordinate casts truncate to `uint8_t`.
3. **Dynamic `cSC4OccupantManager` Grid**:
   - Compute `worldCellsX_ = std::max(kWorldCells, static_cast<int>(std::ceil(sizeX_ / kWorldCellSize)))` and `worldCellsZ_` dynamically in `cSC4OccupantManager::SetCitySize` (`native/src/sc4/OccupantManager.cpp`), replacing the fixed `ClampCell` `192` ceiling.
   - Add 16-bit `bbox16_[4]` storage + versioned `cSC4Occupant` serialization so cities exceeding `1024` cells (`> 255` 64m world cells) never overflow `bbox_`.
4. **Terrain, Skirts & 3D Renderer Scaling**:
   - Change `cSTETerrainView3D::Shared::cityEdgeLayerHeights` (`cSTETerrainView3D.h` / `.cpp`) from `float[2][0x101]` to `std::vector<float>[2]` resized to `std::max(vertexCountX, vertexCountZ)` (wrapping/tiling the 257-px strata strip safely along longer borders).
   - Update `cSTETerrain::DetermineTextureFamilyMembersForGridCells` (`cSTETerrain.cpp`) to size rows/columns from `std::max(vertsX_, vertsZ_)` instead of `0x101`.
   - Update `cSC43DRender::CreateQuadGrid()` (`native/src/sc4/Render3D.cpp`) to compute grid span from `std::max(citySizeX_, citySizeZ_)` (transformed to screen/container space) rather than fixed `mapScaleFactor_ * 8192.0f`.
   - Check `cSC4CameraControl` (`near_`, `far_`) and `cSC43DRender` (`SetDepthSize`) precision across `512 × 512` and `1024 × 1024` tiles to prevent z-fighting or far-plane terrain clipping.
5. **Corner MiniMap (`cSC4WinMiniMap`)**:
   - Replace `dirtyBlocks_[16]` (`native/src/sc4/WinMiniMap.h`) with a dynamic 2D dirty-block bitset sized to `(ceil(cityCellsX_ / 16), ceil(cityCellsZ_ / 16))`.
   - Add `Downsample32` and `Downsample64` resampling paths so `zoomShift <= -3` (`1024 × 1024` city on `128px` / `64px` minimap) renders cleanly instead of bailing out.
6. **Region View City Thumbnails & Mixed-Size Neighbor Connections**:
   - Extend `SC4WriteCityRegionViewThumbnail` (`native/src/sc4/RegionViewThumbnail.cpp`) for `size >= 3` by scaling `camera->SetCustomMagnification(0.25f * (4.0f / edge))` (capturing a `512 × N`-scaled crisp overview that fits inside the active viewport/FBO without overflowing viewport dimensions), and scaling `RegionScreen` screen-space placement/zoom cleanly.
   - Validate `cSC4RegionalCity::CreateSymmetricConnections` (`native/src/sc4/RegionalCity.cpp`) and `cSTETerrain::ComputeMaxHeightsForEdgeVertices` (`native/src/sc4/cSTETerrain.cpp`) across **mixed-size neighbors** (e.g., an `8×8` XL tile bordering four `2×2` Medium tiles or two `4×4` Large tiles).

**Phase 2 Exit Criteria**:
- Automated test creates a `512 × 512` city, places terrain edits, roads, zoned lots, base textures, and ferry terminals at coordinates `(450, 450)` (and `(900, 900)` in `1024 × 1024`), saves, reloads, and asserts exact positions, textures, and occupant queries survive.
- Multi-size neighbor test reconciles terrain edges and creates symmetric road/rail connections between an XL (`8×8`) tile and adjacent Large (`4×4`) / Medium (`2×2`) tiles.
- Full vanilla regression suite (`sc4_city_test`, `sc4_lot_test`, `sc4_region_test`, `sc4_winminimap_test`, `sc4_zonemanager_test`) passes with zero regressions.

---

### Phase 3: The In-Game **Region Builder**
*Deliverable: A complete, cohesive Region Builder UI allowing players to size regions, paint custom city grids, sculpt procedural terrain or import heightmaps, and generate all cities seamlessly.*

```
┌─────────────────────────────────────────────────────────────────────────┐
│ REGION BUILDER                                                          │
├─────────────────────────────┬───────────────────────────────────────────┤
│ 1. Region Setup             │ Live 2D Preview Canvas                    │
│  • Name: [ Cascadia Mega ]  │  ┌─────────────────────────────────────┐  │
│  • Preset: [ Huge 32×32  ▼] │  │ Shaded Terrain + Bathymetry         │  │
│  • Size: [ 32 ] × [ 32 ] km │  │  + Sea Level Contour                │  │
│  • Fill: [ All XL (512²) ▼] │  │  + Overlay City Grid (R/G/B/Y/C)    │  │
│                             │  │  [ Click/Drag to Paint Tiles ]      │  │
│ 2. Grid Painter             │  └─────────────────────────────────────┘  │
│  • Brush: (1×1)(2×2)(4×4)   │  Cursor: Tile (16, 8) • 8×8 XL (512×512)  │
│           (8×8)(16×16)      │                                           │
│  • Tools: [Paint] [Split 4] │  Summary:                                 │
│    [Merge 4] [Auto-Fill]    │   32×32 km (1,024 km²) • 16 XL cities     │
│                             │   Est. Terrain Gen: ~4s • Base RAM: Low   │
│ 3. Terrain & Water          │                                           │
│  • Mode: [Procedural ▼]     │                                           │
│  • Archetype: [Fjord Coast] │                                           │
│  • Seed: [ 847291 ] [Rand]  │                                           │
│  • Sea Level:    [===|----] │                                           │
│  • Elevation:    [=====|--] │                                           │
│  • Rivers:       [===|----] │                                           │
│  • Erosion:      [====|---] │  [ Cancel ]   [ Save & Generate Region ]  │
└─────────────────────────────┴───────────────────────────────────────────┘
```

#### Core Components
1. **`RegionLayoutEditor` Model (`native/src/sc4/RegionLayoutEditor.h/.cpp`)**:
   - Holds `widthCells`, `heightCells`, occupancy matrix, and clean city list `{x, z, size}`.
   - Operations:
     - **Paint / Stamp** tile at `(x, z)` (auto-evicts/splits collided neighbors cleanly or previews affected cells).
     - **Split** any `2^k × 2^k` (`k >= 1`) tile into four `2^(k-1) × 2^(k-1)` sub-tiles.
     - **Merge** a valid `2 × 2` square of equal-sized tiles into one `2^(k+1) × 2^(k+1)` tile.
     - **Auto-Fill Gaps** with user-selected preference (`Prefer Largest Fit`, `Uniform Medium/Large`, `Coastal Small / Inland Large`).
     - **Edit Existing Region Layout** mode: locks tiles that already have established `.sc4` saves while permitting resizing/splitting/merging unused tiles or expanding empty borders!
   - Exports directly to `config.bmp` + `region.ini` via `cGZGimexFactory` / `cRZIniFile`.
2. **Procedural Terrain Engine (`native/src/sc4/RegionGenerator.h/.cpp`)**:
   - Deterministic seeded heightfield synthesis generating an exact `(widthCells * 64 + 1) × (heightCells * 64 + 1)` elevation array:
     - **Multi-octave Simplex / FBM noise** with domain warping for organic mountain chains and coastal inlets.
     - **Archetypes**: *Archipelago*, *River Valley*, *Coastal Bay*, *Alpine Basin*, *Highland Plateau*, *Great Plains*, *Flat Land / Ocean*.
     - **Hydrology**: Configurable river spline / drainage carving + lightweight particle or thermal erosion passes so mountains form realistic ridges and valleys.
     - **Heightmap Importer**: Loads 8-bit/16-bit PNG, BMP, or RAW grayscale maps and **automatically resamples** (Lanczos/bicubic) to `(widthCells * 64 + 1) × (heightCells * 64 + 1)` — removing vanilla SC4's rigid pixel-exact bitmap error.
     - **Fast CPU Shaded Preview**: Renders sunlit relief + bathymetric blue tint + sea-level shoreline + grid overlay into a `cGZBuffer` on slider changes (`< 16 ms` at preview resolution).
3. **Chunked / Async Region Instantiation Pipeline**:
   - Instead of freezing the UI thread inside `cSC4WinRegionScreen::MakeWholeRegion`, step through cities incrementally (one or more tiles per frame tick with a progress modal: `"Creating City 7 / 24 — North Harbor (512×512)..."`).
   - Ensures adjacent tiles share **identical boundary vertices** cleanly from `(widthCells * 64 + 1) × (heightCells * 64 + 1)` height slices so city seams align seamlessly without needing post-hoc edge reconciliation.
   - Renders initial region-view thumbnails (or fast shaded relief snapshots directly from the heightmap during batch build so creating 64 cities completes in seconds instead of running 64 full 3D offscreen renders!).
4. **Native UI Integration**:
   - Add **"Region Builder"** entry button alongside/inside the New Region flow (`cSC4WinRegionScreen` + `RegionDialogs`), keeping a lightweight **"Quick New Region"** tab/mode for players who just want an instant plains/water map.

---

### Phase 4: Performance, Memory & Polish
1. **Simulation Scaling for XL (`512²`) & Mega (`1024²`) Cities**:
   - Profile per-tick hotspots in `cSC4TrafficSimulator`, `cSC4AuraSimulator`, `cSC4PollutionSimulator`, `cSC4LandValueSimulator`, and `cSC4ZoneDeveloper`.
   - Evaluate dynamic tract sizing or staggered/dirty-quadrant simulation updates for `1024 × 1024` tiles so simulation speed controls (`Turtle / Rhino / Cheetah`) remain smooth.
   - Cache or skip redundant full-grid terrain lighting scans (`cSTETerrain::DoLighting` / `ComputeTextureSpansForRow`) to touched dirty rectangles.
2. **Region View Multi-Zoom / Overview Mode**:
   - Add mouse-wheel zoom in `cSC4WinRegionView` (`0.25×`–`1.5×`) plus a corner mini-overview when viewing huge `48×48+` km regions so navigating massive regions doesn't require tedious edge scrolling.
3. **End-to-End Verification Suite**:
   - Unit + integration benchmarks for `32×32` region canvas memory, `512×512` & `1024×1024` city tick latency, mixed-size edge connections, and Region Builder heightmap export/import roundtrips.

---

## 4. Optional Future Expansion Ideas

Once Phases 1–4 are solid, this architecture unlocks several high-value expansions:

1. **Non-Square / Rectangular City Tiles** (e.g. `2×4`, `4×8`, `3×6` region cells):
   - Notice `cSC4City` (`sizeX_`, `sizeZ_`, `cellCountX_`, `cellCountZ_`), `cSC4RegionalCity` (`sizeX_`, `sizeZ_`), and `cSTETerrain` already store `X` and `Z` independently in many places! Replacing `1 << size` square assumptions in `cSC4Region` (`location.widthCells`, `location.heightCells` stored in a `region_layout.json` / `[Region Layout]` block) enables custom oblong coastal cities, mountain corridors, or river deltas.
2. **Dynamic Coastal / River Tile Auto-Framing**:
   - In the Region Builder, add a **"Smart Auto-Tile"** pass that analyzes the generated terrain's buildable land vs. deep ocean pixels and automatically stamps `XL/Large` tiles over flat habitable plains/river mouths while placing `Small/Medium` tiles on narrow mountain passes or open water.
3. **2,048×2,048 (`32×32 km`) & Chunked Streaming Terrain**:
   - Lift `cSTETerrainView3D::allTriangleIndices` (`std::vector<std::uint16_t>`) to chunked `64×64`-cell terrain patches (each chunk keeping `< 65,535` local `uint16_t` indices) and stream chunk VBOs/textures + LODs on the GPU so even `2048×2048` mega-cities only upload visible terrain tiles.
4. **16-Bit Real-World DEM / GeoTIFF Import & Biome Templates**:
   - Support importing high-precision 16-bit PNG / GeoTIFF elevation data (e.g. real-world USGS/SRTM terrain of San Francisco, Tokyo, Manhattan) with customizable real-world scale (`1:1`, `1:2`, `1:4`), vertical exaggeration, sea-level offset, and pre-planted regional forests/flora along moisture/slope/altitude masks.
5. **Regional Transit & Infrastructure Blueprinting**:
   - Allow drawing pre-built regional highways, heavy rail corridors, bridges, and ferries **at the Region Builder / Region View level**, automatically stamping matching neighbor-connected stubs and bridges onto city borders when tiles are generated!
6. **Region View Heatmaps & Analytics Overlays**:
   - Extend `cSC4WinRegionView`'s `mapMode_` (currently Satellite / Transportation) with regional population density, jobs-to-housing ratio, commute flow arrows between tiles, and pollution/water/power trade visualization.
7. **Shareable Single-File Region Templates (`.ocbregion`)**:
   - Package `region.ini` + `config.bmp` + heightmap + seed/layout metadata into a lightweight shareable archive so players can exchange custom huge regions in kilobytes/megabytes without bundling multi-hundred-megabyte pre-rendered `.sc4` city files.
8. **Border-Sharing / Co-op Region Sync**:
   - Because each city tile is an independent `.sc4` database with regional cache metadata (`cSC4RegionalCity`), add optional watched-folder / git / cloud-relay sync per tile lock so multiple mayors can build adjacent cities inside the same oversized region asynchronously.
