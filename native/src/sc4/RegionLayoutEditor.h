// RegionLayoutEditor — in-game region city-tile layout model and config.bmp serializer for Phase 3 Region Builder.
// Manages an arbitrary W x H region grid (4..64+ cells per axis, 1 cell = 64x64 city cells = 1.024 km),
// supporting all 5 city size tiers:
//   - size 0 (1x1,  64x64   Small)  -> Red    (255,   0,   0)
//   - size 1 (2x2,  128x128 Medium) -> Green  (  0, 255,   0)
//   - size 2 (4x4,  256x256 Large)  -> Blue   (  0,   0, 255)
//   - size 3 (8x8,  512x512 XL)     -> Yellow (255, 255,   0)
//   - size 4 (16x16,1024x1024 XXL)  -> Cyan   (  0, 255, 255)
// Guarantees 100% gap-free, non-overlapping coverage across stamp, split, merge, resize, and preset operations,
// and respects locked tiles when editing an already-established region.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

class cIGZBuffer;
class cIGZString;

namespace sc4 {

constexpr int kRegionMinCells = 4;
constexpr int kRegionMaxCells = 64;
constexpr int kCityMinSizeLog2 = 0;   // 1x1 (64x64)
constexpr int kCityMaxSizeLog2 = 4;   // 16x16 (1024x1024)

enum class eRegionLayoutPreset : int {
    kAllSmall = 0,       // All 1x1 (64x64)
    kAllMedium = 1,      // All 2x2 (128x128)
    kAllLarge = 2,       // All 4x4 (256x256)
    kAllXL = 3,          // All 8x8 (512x512)
    kAllXXL = 4,         // All 16x16 (1024x1024)
    kMixedMetro = 5,     // Central XL/Large core with Medium/Small outer ring
    kCheckerboard = 6,   // Alternating Large / Medium / Small pattern
    kSmartTerrain = 7,   // Terrain-aware auto-tiling (Large/XL on habitable plains/coasts, Small/Medium on peaks/deep water)
};

struct RegionLayoutTile {
    int x = 0;
    int z = 0;
    int sizeLog2 = 2;    // 0..4 -> edge = 1 << sizeLog2
    bool locked = false; // True when an established .sc4 city save occupies this tile

    int EdgeCells() const { return 1 << (sizeLog2 & 0x1f); }
    int CityCells() const { return 64 << (sizeLog2 & 0x1f); }
};

struct RegionLayoutStats {
    int totalCities = 0;
    int countBySize[5] = {0, 0, 0, 0, 0};
    int lockedCities = 0;
    float widthKm = 0.0f;
    float heightKm = 0.0f;
    float areaSqKm = 0.0f;
    float estimatedGenSeconds = 0.0f;
};

class cSC4RegionLayoutEditor {
public:
    cSC4RegionLayoutEditor(int widthCells = 16, int heightCells = 16, int defaultSizeLog2 = 2);

    int WidthCells() const { return widthCells_; }
    int HeightCells() const { return heightCells_; }
    const std::vector<RegionLayoutTile>& Tiles() const { return tiles_; }

    // Finds the tile covering cell (cellX, cellZ), or nullptr if out of bounds.
    const RegionLayoutTile* TileAtCell(int cellX, int cellZ) const;
    int TileIndexAtCell(int cellX, int cellZ) const;

    // Locks or unlocks the tile whose origin is (x, z) or that covers (cellX, cellZ).
    bool SetTileLockedAtCell(int cellX, int cellZ, bool locked);
    void ClearAllLocks();

    // Resizes the region grid (clamped to [kRegionMinCells, kRegionMaxCells]).
    // Preserves any existing tiles (and all locked tiles) that fit inside the new bounds,
    // and fills any uncovered cells with fillSizeLog2 (subdividing where needed).
    // Returns false if a locked tile lies outside [0..newWidth) x [0..newHeight).
    bool Resize(int newWidthCells, int newHeightCells, int fillSizeLog2 = 2);

    // Stamps a tile of `sizeLog2` (0..4) with top-left at (cellX, cellZ).
    // If snapToGrid is true, aligns (cellX, cellZ) to a multiple of the stamp's edge size when possible.
    // Any partially-overlapped existing unlocked tiles are automatically subdivided into smaller
    // power-of-two tiles so no gaps are left behind. Refuses if any target cell is locked.
    bool PaintTile(int cellX, int cellZ, int sizeLog2, bool snapToGrid = false);

    // Splits the tile covering (cellX, cellZ) of size 2^k (k >= 1) into four 2^(k-1) sub-tiles.
    bool SplitTileAt(int cellX, int cellZ);

    // Merges a 2x2 block of identical-size unlocked tiles (size 2^k, k < 4) containing (cellX, cellZ)
    // into a single 2^(k+1) tile.
    bool MergeTilesAt(int cellX, int cellZ);

    // Fills all unlocked cells using a uniform tile size or layout preset.
    void ApplyUniformFill(int sizeLog2);
    void ApplyPreset(eRegionLayoutPreset preset);

    // Terrain-aware smart auto-tiling: places Large/XL tiles over flat/coastal buildable areas
    // and Small/Medium tiles over open ocean or steep alpine peaks.
    // `heights` has dimensions `heightMapW x heightMapH` (typically (W*64+1) x (H*64+1)).
    void ApplySmartTerrainFill(const std::uint8_t* heights, int heightMapW, int heightMapH, std::uint8_t seaLevel);

    // Verifies 100% non-overlapping coverage of widthCells_ x heightCells_.
    bool ValidateCoverage() const;

    // Computes summary statistics for UI display.
    RegionLayoutStats ComputeStats() const;

    // Color encoding helpers matching cSC4Region::ParseCityLocations.
    static void ColorForSizeLog2(int sizeLog2, std::uint8_t& r, std::uint8_t& g, std::uint8_t& b);
    static bool DecodeConfigColor(std::uint8_t r, std::uint8_t g, std::uint8_t b, int& sizeLog2);
    static const char* SizeTierLabel(int sizeLog2);
    static const char* SizeTierShortLabel(int sizeLog2);

    // Populates the layout from an in-memory cIGZBuffer or a 24/32-bit config.bmp file.
    bool LoadFromBuffer(cIGZBuffer* buffer);
    bool LoadFromBmpBytes(const std::uint8_t* data, std::size_t size);
    bool LoadFromBmpFile(const cIGZString& path);

    // Writes the layout to a cIGZBuffer or serializes a standard uncompressed 24-bit BGR config.bmp file.
    bool WriteToBuffer(cIGZBuffer* buffer) const;
    std::vector<std::uint8_t> EncodeBmpBytes() const;
    bool SaveToBmpFile(const cIGZString& path) const;

private:
    void RebuildCellIndex();
    void FillUncoveredRegion(int x0, int z0, int w, int h, int maxSizeLog2, std::vector<bool>& occupied);
    void FillAllUncovered(int preferredSizeLog2);
    void SortTiles();

    int widthCells_ = 16;
    int heightCells_ = 16;
    std::vector<RegionLayoutTile> tiles_;
    std::vector<int> cellToTile_;   // heightCells_ * widthCells_ -> index in tiles_ (-1 if none)
};

}  // namespace sc4
