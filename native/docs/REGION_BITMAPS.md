# Region Bitmap (`config.bmp` & Heightfield) Specification and Changes

> **Scope**: Documents the `.bmp` files used by SimCity 4 / Open City Builder regions, the color-to-city-size mapping in `config.bmp`, what Phase 1 already implements, and the remaining changes needed for Phase 2 and Phase 3.

---

## 1. Overview of Region `.bmp` Files

A region directory (`<GameData>/Regions/<RegionName>/`) uses two distinct bitmap formats:

1. **`config.bmp` (City Grid Layout)**
   - **1 pixel = 1 region cell** = `64 × 64` city cells = `1,024 m × 1,024 m` (`~1 km²`).
   - Parsed by `cSC4Region::ParseCityLocations` (`native/src/sc4/Region.cpp`).
   - Region dimensions in region cells equal `(width × height)` of `config.bmp` (no longer capped at `32 × 32` in `cSC4WinRegionScreen::InitApplicationServices`).
   - Fallback when `config.bmp` is missing: loads stock resource `{0x856ddbac, 0x6a1eed2c, 0x2a1f0276}`.

2. **Region Heightfield `.bmp` (Whole-Region Terrain Import, `Ctrl+Alt+Shift+R` / `MakeWholeRegion`)**
   - Loaded as an **8-bit grayscale** bitmap by `cGZGimexFactory::LoadFromFile(path, &buffer, 2)` (`native/src/app/NativeRegionScreen.cpp`).
   - Required exact dimensions: **`(regionCellsX * 64 + 1) × (regionCellsZ * 64 + 1)`** pixels (`+1` for shared boundary vertices).
   - Each city tile reads a `side × side` sub-square starting at `(city.x * 64, city.z * 64)` where `side = 64 << (city.size & 0x1f)`.

---

## 2. `config.bmp` City Color Table

`cSC4Region::ParseCityLocations` inspects whether each RGB channel equals `0xff` (`255`) using the bitmask:

```cpp
mask = (r == 0xff ? 1u : 0u) | (g == 0xff ? 2u : 0u) | (b == 0xff ? 4u : 0u);
```

### Supported & Reserved Colors

| City Tier | `size` (`log2`) | Region Footprint (Pixels) | City Cells | Physical Size | `mask` | Color Name | Canonical RGB / Hex | Status |
|---|---|---|---|---|---|---|---|---|
| **Small** | `0` | `1 × 1` | `64 × 64` | `1.02 × 1.02 km` | `1` (`R`) | **Red** | `RGB(255, 0, 0)` / `#FF0000` | Vanilla + Phase 1 |
| **Medium** | `1` | `2 × 2` | `128 × 128` | `2.05 × 2.05 km` | `2` (`G`) | **Green** | `RGB(0, 255, 0)` / `#00FF00` | Vanilla + Phase 1 |
| **Large** | `2` | `4 × 4` | `256 × 256` | `4.10 × 4.10 km` | `4` (`B`) | **Blue** | `RGB(0, 0, 255)` / `#0000FF` | Vanilla + Phase 1 |
| **XL** | `3` | `8 × 8` | `512 × 512` | `8.19 × 8.19 km` | `3` (`R+G`) | **Yellow** | `RGB(255, 255, 0)` / `#FFFF00` | **Phase 1 parsed** *(needs Phase 2 to play city)* |
| **XXL** | `4` | `16 × 16` | `1024 × 1024` | `16.38 × 16.38 km` | `6` (`G+B`) | **Cyan** | `RGB(0, 255, 255)` / `#00FFFF` | **Phase 1 parsed** *(needs Phase 2 to play city)* |
| *Reserved* | `5` *(future)* | `32 × 32` | `2048 × 2048` | `32.77 × 32.77 km` | `5` (`R+B`) | **Magenta** | `RGB(255, 0, 255)` / `#FF00FF` | Ignored today; reserved for future `32×32` or custom marker |
| **Empty / Void** | — | `1 × 1` | — | — | `0` or `7` | **Black / White / Other** | `RGB(0,0,0)` / `RGB(255,255,255)` / `<255` channels | Leaves cells unallocated (no city slot) |

### Validation & Parsing Rules
- **Top-left scanning (`row`-major)**: Scans top-to-bottom, left-to-right, skipping already `occupied` pixels.
- **Channel tolerance quirk (vanilla compatible)**: Channels only test `== 255` (`0xff`). For example, `RGB(255, 40, 40)` has `mask = 1` (Red `1×1`), whereas `RGB(254, 0, 0)` has `mask = 0` (ignored). Save `config.bmp` uncompressed (24-bit RGB BMP, no lossy compression or anti-aliased brushes).
- **Solid block verification for Extended Tiers (`size >= 8`)**:
  - Vanilla only checked the top-left pixel for `1×1`, `2×2`, `4×4` (`edge <= 4`). Because vanilla users sometimes left single yellow/cyan stray pixels or non-primary borders in custom bitmaps, Phase 1 requires **all `N × N` pixels** (`8×8` Yellow or `16×16` Cyan) to have the same matching `mask` and be unoccupied before emitting a `size = 3` or `size = 4` city location.
- **`log2` exponent fix**:
  - Vanilla stored `location.size = size >> 1`, which happened to map `1→0`, `2→1`, `4→2` but fails for `8` (`8 >> 1 = 4 != 3`) and `16` (`16 >> 1 = 8 != 4`). Extended `ParseCityLocations` stores exact `sizeLog2` (`0, 1, 2, 3, 4`).

---

## 3. Changes Needed Across Phases

### Completed in Phase 1
- **Extended `config.bmp` parser** (`native/src/sc4/Region.cpp`): Added Yellow (`8×8`, `size = 3`) and Cyan (`16×16`, `size = 4`) decoding with full `N×N` solid-block validation.
- **Unclipped Region Bounds & Hashing** (`native/src/sc4/WinRegionScreen.cpp`, `Region.h`): Removed the `0x20` (`32`-cell) terrain-map clamp and upgraded `RegionalCellHashFunction` to 64-bit so large `config.bmp` grids work without collisions.
- **Safe `MakeWholeRegion` Heightfield Slicing** (`native/src/sc4/WinRegionScreen.cpp`): Changed `0x100 >> (2 - size)` (UB when `size >= 3`) to `64 << (city.size & 0x1f)`, so `MakeWholeRegion` computes `512` px for Yellow and `1024` px for Cyan.
- **Scaled Default Tile Bitmaps** (`WinRegionScreen.cpp`, `NativeRegionScreen.cpp`): Added `ScaleDefaultSnapshot` (`2×` / `4×` bilinear upscale of the `4×4` default tile & mask) so `8×8` and `16×16` tiles appear properly in Region View before cities are played.

### Remaining Changes Needed in Phase 2 (Making Extended Bitmap Cities Playable)
Even though Phase 1 parses `8×8` Yellow and `16×16` Cyan tiles in `config.bmp` and slices them in `MakeWholeRegion`, opening or saving a `512×512` (`size = 3`) or `1024×1024` (`size = 4`) city still needs:
1. **City-side `uint16_t` coordinate & renderer fixes** (`Planning.md` Phase 2):
   - Widen `uint8_t` cell coordinates in `cSC4Lot`, `LotBaseTextureSpecification`, `cSC4TrafficAutomaton`, `TrafficFerries`, `TrafficSimulator`, and dynamically size `cSC4OccupantManager`, `cityEdgeLayerHeights`, `DetermineTextureFamilyMembersForGridCells`, `cSC4WinMiniMap`, and `cSC43DRender::CreateQuadGrid()`.
2. **Saved City Thumbnail Rendering (`RegionViewThumbnail.cpp`)**:
   - Currently `kSnapshotPixelWidths[3]` (`{128, 256, 512}`) and `kSnapshotPixelBottomHeights[3]` (`{32, 64, 128}`) only handle `size 0..2`. Extend snapshot capture for `size = 3, 4` (using `SetCustomMagnification(0.25f * (4.0f / edge))` or tiled offscreen capture) so saved XL/XXL cities write valid region-view PNGs instead of falling back to defaults.
3. **Import City Dialog Captions (`native/src/sc4/ImportCityDialog.cpp`)**:
   - `cSC4ImportCityDialog::GZOnAttach` currently maps `width_ == 1/2/4` to script caption IDs `0x2000/0x2001/0x2002` and leaves `0` for `width_ >= 8`. Add dynamic caption text (e.g. `"Large City (8x8 — 512x512)"` / `"Mega City (16x16 — 1024x1024)"`) when importing into `8×8` or `16×16` tiles.

### Remaining Changes Needed in Phase 3 (Region Builder & Heightfield UX)
1. **`config.bmp` Generator & Exporter (`RegionLayoutEditor`)**:
   - Write standard uncompressed 24-bit `config.bmp` files using exact `RGB(255,0,0)`, `RGB(0,255,0)`, `RGB(0,0,255)`, `RGB(255,255,0)`, `RGB(0,255,255)` (and `RGB(0,0,0)` for intentional empty gaps).
   - Provide live validation feedback in the Region Builder UI (e.g., preventing unaligned partial fills or showing when an established `.sc4` city save locks a tile's color/bounds).
2. **Heightfield `.bmp` / `.png` Importer Upgrades**:
   - Replace the vanilla exact-size failure (`width != cellsX * 64 + 1 || height != cellsZ * 64 + 1`) with an optional **auto-resample** dialog (preserving exact `1:1` mode when dimensions match, offering Lanczos/bicubic resize when importing arbitrary-resolution heightmaps).
   - Support **16-bit grayscale** PNG/RAW heightfields alongside vanilla 8-bit `.bmp` (`0..255`, where `seaLevel` tuning scales heights) to prevent stair-stepping artifacts across massive `32×32+` km basins.
3. **Optional Non-Square Tile Sidecar (`region.ini` / `region_layout.json`)**:
   - Standard `config.bmp` colors encode **square** `N × N` tiles cleanly (`1×1` through `16×16`). If future expansions add **rectangular tiles** (e.g., `4×8`), keep `config.bmp` for square tiles and store non-square rectangles in an explicit `[Region Layout]` / JSON sidecar so adjacent same-color rectangles never merge ambiguously.
