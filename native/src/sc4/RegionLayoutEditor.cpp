#include "sc4/RegionLayoutEditor.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>

#include "gz/Buffer.h"
#include "gz/cIGZString.h"
#include "rz/cRZPoint.h"

namespace sc4 {

cSC4RegionLayoutEditor::cSC4RegionLayoutEditor(int widthCells, int heightCells, int defaultSizeLog2) {
    widthCells_ = std::clamp(widthCells, kRegionMinCells, kRegionMaxCells);
    heightCells_ = std::clamp(heightCells, kRegionMinCells, kRegionMaxCells);
    ApplyUniformFill(defaultSizeLog2);
}

void cSC4RegionLayoutEditor::ColorForSizeLog2(int sizeLog2, std::uint8_t& r, std::uint8_t& g, std::uint8_t& b) {
    switch (std::clamp(sizeLog2, kCityMinSizeLog2, kCityMaxSizeLog2)) {
        case 0: r = 0xff; g = 0x00; b = 0x00; break;  // Red:    1x1 (64x64)
        case 1: r = 0x00; g = 0xff; b = 0x00; break;  // Green:  2x2 (128x128)
        case 2: r = 0x00; g = 0x00; b = 0xff; break;  // Blue:   4x4 (256x256)
        case 3: r = 0xff; g = 0xff; b = 0x00; break;  // Yellow: 8x8 (512x512)
        case 4: r = 0x00; g = 0xff; b = 0xff; break;  // Cyan:   16x16 (1024x1024)
        default: r = 0x00; g = 0x00; b = 0xff; break;
    }
}

bool cSC4RegionLayoutEditor::DecodeConfigColor(std::uint8_t r, std::uint8_t g, std::uint8_t b, int& sizeLog2) {
    const std::uint32_t mask = (r == 0xff ? 1u : 0u) | (g == 0xff ? 2u : 0u) | (b == 0xff ? 4u : 0u);
    switch (mask) {
        case 1u: sizeLog2 = 0; return true;  // Red
        case 2u: sizeLog2 = 1; return true;  // Green
        case 4u: sizeLog2 = 2; return true;  // Blue
        case 3u: sizeLog2 = 3; return true;  // Yellow
        case 6u: sizeLog2 = 4; return true;  // Cyan
        default: return false;
    }
}

const char* cSC4RegionLayoutEditor::SizeTierLabel(int sizeLog2) {
    switch (sizeLog2) {
        case 0: return "1x1 Small (64x64)";
        case 1: return "2x2 Medium (128x128)";
        case 2: return "4x4 Large (256x256)";
        case 3: return "8x8 XL (512x512)";
        case 4: return "16x16 XXL (1024x1024)";
        default: return "Unknown";
    }
}

const char* cSC4RegionLayoutEditor::SizeTierShortLabel(int sizeLog2) {
    switch (sizeLog2) {
        case 0: return "1x1";
        case 1: return "2x2";
        case 2: return "4x4";
        case 3: return "8x8";
        case 4: return "16x16";
        default: return "?";
    }
}

void cSC4RegionLayoutEditor::SortTiles() {
    std::sort(tiles_.begin(), tiles_.end(), [](const RegionLayoutTile& a, const RegionLayoutTile& b) {
        if (a.z != b.z) return a.z < b.z;
        return a.x < b.x;
    });
}

void cSC4RegionLayoutEditor::RebuildCellIndex() {
    SortTiles();
    cellToTile_.assign(static_cast<std::size_t>(widthCells_ * heightCells_), -1);
    for (std::size_t idx = 0; idx < tiles_.size(); ++idx) {
        const RegionLayoutTile& tile = tiles_[idx];
        const int edge = tile.EdgeCells();
        for (int dz = 0; dz < edge; ++dz) {
            const int cz = tile.z + dz;
            if (cz < 0 || cz >= heightCells_) continue;
            for (int dx = 0; dx < edge; ++dx) {
                const int cx = tile.x + dx;
                if (cx < 0 || cx >= widthCells_) continue;
                cellToTile_[static_cast<std::size_t>(cz * widthCells_ + cx)] = static_cast<int>(idx);
            }
        }
    }
}

int cSC4RegionLayoutEditor::TileIndexAtCell(int cellX, int cellZ) const {
    if (cellX < 0 || cellX >= widthCells_ || cellZ < 0 || cellZ >= heightCells_) return -1;
    const std::size_t i = static_cast<std::size_t>(cellZ * widthCells_ + cellX);
    if (i >= cellToTile_.size()) return -1;
    return cellToTile_[i];
}

const RegionLayoutTile* cSC4RegionLayoutEditor::TileAtCell(int cellX, int cellZ) const {
    const int idx = TileIndexAtCell(cellX, cellZ);
    return (idx >= 0 && idx < static_cast<int>(tiles_.size())) ? &tiles_[static_cast<std::size_t>(idx)] : nullptr;
}

bool cSC4RegionLayoutEditor::SetTileLockedAtCell(int cellX, int cellZ, bool locked) {
    const int idx = TileIndexAtCell(cellX, cellZ);
    if (idx < 0 || idx >= static_cast<int>(tiles_.size())) return false;
    tiles_[static_cast<std::size_t>(idx)].locked = locked;
    return true;
}

void cSC4RegionLayoutEditor::ClearAllLocks() {
    for (RegionLayoutTile& tile : tiles_) tile.locked = false;
}

void cSC4RegionLayoutEditor::FillAllUncovered(int preferredSizeLog2) {
    const int maxLog2 = std::clamp(preferredSizeLog2, kCityMinSizeLog2, kCityMaxSizeLog2);
    std::vector<bool> occupied(static_cast<std::size_t>(widthCells_ * heightCells_), false);
    for (const RegionLayoutTile& tile : tiles_) {
        const int edge = tile.EdgeCells();
        for (int dz = 0; dz < edge; ++dz) {
            for (int dx = 0; dx < edge; ++dx) {
                const int cx = tile.x + dx;
                const int cz = tile.z + dz;
                if (cx >= 0 && cx < widthCells_ && cz >= 0 && cz < heightCells_) {
                    occupied[static_cast<std::size_t>(cz * widthCells_ + cx)] = true;
                }
            }
        }
    }

    auto canPlace = [&](int x, int z, int edge) -> bool {
        if (x + edge > widthCells_ || z + edge > heightCells_) return false;
        for (int dz = 0; dz < edge; ++dz) {
            for (int dx = 0; dx < edge; ++dx) {
                if (occupied[static_cast<std::size_t>((z + dz) * widthCells_ + (x + dx))]) return false;
            }
        }
        return true;
    };

    auto markPlaced = [&](int x, int z, int sizeLog2) {
        const int edge = 1 << sizeLog2;
        for (int dz = 0; dz < edge; ++dz) {
            for (int dx = 0; dx < edge; ++dx) {
                occupied[static_cast<std::size_t>((z + dz) * widthCells_ + (x + dx))] = true;
            }
        }
        RegionLayoutTile t;
        t.x = x;
        t.z = z;
        t.sizeLog2 = sizeLog2;
        t.locked = false;
        tiles_.push_back(t);
    };

    for (int z = 0; z < heightCells_; ++z) {
        for (int x = 0; x < widthCells_; ++x) {
            if (occupied[static_cast<std::size_t>(z * widthCells_ + x)]) continue;
            for (int sz = maxLog2; sz >= 0; --sz) {
                const int edge = 1 << sz;
                if (canPlace(x, z, edge)) {
                    markPlaced(x, z, sz);
                    break;
                }
            }
        }
    }
    RebuildCellIndex();
}

bool cSC4RegionLayoutEditor::Resize(int newWidthCells, int newHeightCells, int fillSizeLog2) {
    const int targetW = std::clamp(newWidthCells, kRegionMinCells, kRegionMaxCells);
    const int targetH = std::clamp(newHeightCells, kRegionMinCells, kRegionMaxCells);
    for (const RegionLayoutTile& tile : tiles_) {
        if (!tile.locked) continue;
        const int edge = tile.EdgeCells();
        if (tile.x + edge > targetW || tile.z + edge > targetH) {
            return false;  // Cannot clip a locked established city
        }
    }

    std::vector<RegionLayoutTile> kept;
    kept.reserve(tiles_.size());
    for (const RegionLayoutTile& tile : tiles_) {
        const int edge = tile.EdgeCells();
        if (tile.x + edge <= targetW && tile.z + edge <= targetH) {
            kept.push_back(tile);
        }
    }

    widthCells_ = targetW;
    heightCells_ = targetH;
    tiles_ = std::move(kept);
    FillAllUncovered(fillSizeLog2);
    return true;
}

bool cSC4RegionLayoutEditor::PaintTile(int cellX, int cellZ, int sizeLog2, bool snapToGrid) {
    sizeLog2 = std::clamp(sizeLog2, kCityMinSizeLog2, kCityMaxSizeLog2);
    while (sizeLog2 > 0 && ((1 << sizeLog2) > widthCells_ || (1 << sizeLog2) > heightCells_)) {
        --sizeLog2;
    }
    const int edge = 1 << sizeLog2;
    if (snapToGrid) {
        cellX = (cellX / edge) * edge;
        cellZ = (cellZ / edge) * edge;
    }
    cellX = std::clamp(cellX, 0, widthCells_ - edge);
    cellZ = std::clamp(cellZ, 0, heightCells_ - edge);

    const int sx0 = cellX;
    const int sz0 = cellZ;
    const int sx1 = cellX + edge;
    const int sz1 = cellZ + edge;

    // Check for locked tiles or an already identical tile
    for (const RegionLayoutTile& tile : tiles_) {
        const int tx0 = tile.x;
        const int tz0 = tile.z;
        const int tx1 = tx0 + tile.EdgeCells();
        const int tz1 = tz0 + tile.EdgeCells();
        const bool overlaps = !(tx1 <= sx0 || tx0 >= sx1 || tz1 <= sz0 || tz0 >= sz1);
        if (!overlaps) continue;
        if (tile.locked) return false;
        if (tx0 == sx0 && tz0 == sz0 && tile.sizeLog2 == sizeLog2) return true;
    }

    std::vector<RegionLayoutTile> updated;
    updated.reserve(tiles_.size() + 12);

    // Recursive quadtree decomposition for any existing tile partially overlapped by the stamp
    std::function<void(int, int, int)> subdivideAgainstStamp = [&](int tx, int tz, int tLog2) {
        const int tEdge = 1 << tLog2;
        const int tx1 = tx + tEdge;
        const int tz1 = tz + tEdge;
        // Completely outside stamp -> keep intact
        if (tx1 <= sx0 || tx >= sx1 || tz1 <= sz0 || tz >= sz1) {
            RegionLayoutTile sub;
            sub.x = tx;
            sub.z = tz;
            sub.sizeLog2 = tLog2;
            sub.locked = false;
            updated.push_back(sub);
            return;
        }
        // Completely inside stamp -> absorbed by the stamped tile
        if (tx >= sx0 && tx1 <= sx1 && tz >= sz0 && tz1 <= sz1) {
            return;
        }
        // Partially overlapped -> split into 4 quadrants
        if (tLog2 > 0) {
            const int half = 1 << (tLog2 - 1);
            subdivideAgainstStamp(tx, tz, tLog2 - 1);
            subdivideAgainstStamp(tx + half, tz, tLog2 - 1);
            subdivideAgainstStamp(tx, tz + half, tLog2 - 1);
            subdivideAgainstStamp(tx + half, tz + half, tLog2 - 1);
        }
    };

    for (const RegionLayoutTile& tile : tiles_) {
        subdivideAgainstStamp(tile.x, tile.z, tile.sizeLog2);
    }

    RegionLayoutTile stamped;
    stamped.x = sx0;
    stamped.z = sz0;
    stamped.sizeLog2 = sizeLog2;
    stamped.locked = false;
    updated.push_back(stamped);

    tiles_ = std::move(updated);
    RebuildCellIndex();
    return true;
}

bool cSC4RegionLayoutEditor::SplitTileAt(int cellX, int cellZ) {
    const int idx = TileIndexAtCell(cellX, cellZ);
    if (idx < 0 || idx >= static_cast<int>(tiles_.size())) return false;
    const RegionLayoutTile target = tiles_[static_cast<std::size_t>(idx)];
    if (target.locked || target.sizeLog2 <= kCityMinSizeLog2) return false;

    const int subLog2 = target.sizeLog2 - 1;
    const int half = 1 << subLog2;
    tiles_.erase(tiles_.begin() + idx);

    for (int dz = 0; dz < 2; ++dz) {
        for (int dx = 0; dx < 2; ++dx) {
            RegionLayoutTile sub;
            sub.x = target.x + dx * half;
            sub.z = target.z + dz * half;
            sub.sizeLog2 = subLog2;
            sub.locked = false;
            tiles_.push_back(sub);
        }
    }
    RebuildCellIndex();
    return true;
}

bool cSC4RegionLayoutEditor::MergeTilesAt(int cellX, int cellZ) {
    const int idx = TileIndexAtCell(cellX, cellZ);
    if (idx < 0 || idx >= static_cast<int>(tiles_.size())) return false;
    const RegionLayoutTile anchor = tiles_[static_cast<std::size_t>(idx)];
    if (anchor.locked || anchor.sizeLog2 >= kCityMaxSizeLog2) return false;

    const int k = anchor.sizeLog2;
    const int e = 1 << k;
    const int mergedEdge = e * 2;
    if (mergedEdge > widthCells_ || mergedEdge > heightCells_) return false;

    auto tryMergeOrigin = [&](int ox, int oz) -> bool {
        if (ox < 0 || oz < 0 || ox + mergedEdge > widthCells_ || oz + mergedEdge > heightCells_) return false;
        int foundIndices[4] = {-1, -1, -1, -1};
        const int coords[4][2] = {{ox, oz}, {ox + e, oz}, {ox, oz + e}, {ox + e, oz + e}};
        for (int q = 0; q < 4; ++q) {
            const int ti = TileIndexAtCell(coords[q][0], coords[q][1]);
            if (ti < 0) return false;
            const RegionLayoutTile& cand = tiles_[static_cast<std::size_t>(ti)];
            if (cand.locked || cand.sizeLog2 != k || cand.x != coords[q][0] || cand.z != coords[q][1]) {
                return false;
            }
            foundIndices[q] = ti;
        }
        std::vector<RegionLayoutTile> next;
        next.reserve(tiles_.size() - 3);
        for (std::size_t i = 0; i < tiles_.size(); ++i) {
            const int ii = static_cast<int>(i);
            if (ii == foundIndices[0] || ii == foundIndices[1] || ii == foundIndices[2] || ii == foundIndices[3]) {
                continue;
            }
            next.push_back(tiles_[i]);
        }
        RegionLayoutTile merged;
        merged.x = ox;
        merged.z = oz;
        merged.sizeLog2 = k + 1;
        merged.locked = false;
        next.push_back(merged);
        tiles_ = std::move(next);
        RebuildCellIndex();
        return true;
    };

    // Prefer natural 2*e grid alignment first, then try all 4 candidate 2x2 groupings containing anchor
    const int alignedX = (anchor.x / mergedEdge) * mergedEdge;
    const int alignedZ = (anchor.z / mergedEdge) * mergedEdge;
    if (tryMergeOrigin(alignedX, alignedZ)) return true;

    const int offsets[4][2] = {{0, 0}, {-e, 0}, {0, -e}, {-e, -e}};
    for (const auto& off : offsets) {
        if (tryMergeOrigin(anchor.x + off[0], anchor.z + off[1])) return true;
    }
    return false;
}

void cSC4RegionLayoutEditor::ApplyUniformFill(int sizeLog2) {
    std::vector<RegionLayoutTile> lockedOnly;
    for (const RegionLayoutTile& tile : tiles_) {
        if (tile.locked) lockedOnly.push_back(tile);
    }
    tiles_ = std::move(lockedOnly);
    FillAllUncovered(sizeLog2);
}

void cSC4RegionLayoutEditor::ApplyPreset(eRegionLayoutPreset preset) {
    switch (preset) {
        case eRegionLayoutPreset::kAllSmall:
            ApplyUniformFill(0);
            return;
        case eRegionLayoutPreset::kAllMedium:
            ApplyUniformFill(1);
            return;
        case eRegionLayoutPreset::kAllLarge:
            ApplyUniformFill(2);
            return;
        case eRegionLayoutPreset::kAllXL:
            ApplyUniformFill(3);
            return;
        case eRegionLayoutPreset::kAllXXL:
            ApplyUniformFill(4);
            return;
        case eRegionLayoutPreset::kMixedMetro: {
            // Start with Medium (2x2) base, place Large (4x4) ring, and XL (8x8) or Large (4x4) downtown core
            ApplyUniformFill(1);
            const int minDim = std::min(widthCells_, heightCells_);
            if (minDim >= 16) {
                const int ringX0 = (widthCells_ / 4) & ~3;
                const int ringZ0 = (heightCells_ / 4) & ~3;
                const int ringX1 = widthCells_ - ringX0;
                const int ringZ1 = heightCells_ - ringZ0;
                for (int z = ringZ0; z + 4 <= ringZ1; z += 4) {
                    for (int x = ringX0; x + 4 <= ringX1; x += 4) {
                        PaintTile(x, z, 2, false);
                    }
                }
                const int coreSize = (minDim >= 32) ? 8 : 4;
                const int coreLog2 = (minDim >= 32) ? 3 : 2;
                const int cx = ((widthCells_ - coreSize) / 2) & ~1;
                const int cz = ((heightCells_ - coreSize) / 2) & ~1;
                PaintTile(cx, cz, coreLog2, false);
            } else if (minDim >= 8) {
                const int cx = ((widthCells_ - 4) / 2) & ~1;
                const int cz = ((heightCells_ - 4) / 2) & ~1;
                PaintTile(cx, cz, 2, false);
            }
            // Subdivide outer corners into 1x1 towns
            SplitTileAt(0, 0);
            SplitTileAt(widthCells_ - 1, 0);
            SplitTileAt(0, heightCells_ - 1);
            SplitTileAt(widthCells_ - 1, heightCells_ - 1);
            return;
        }
        case eRegionLayoutPreset::kCheckerboard: {
            const int primaryLog2 = (std::min(widthCells_, heightCells_) >= 24) ? 3 : 2;
            const int primaryEdge = 1 << primaryLog2;
            ApplyUniformFill(primaryLog2 - 1);
            for (int z = 0; z + primaryEdge <= heightCells_; z += primaryEdge) {
                for (int x = 0; x + primaryEdge <= widthCells_; x += primaryEdge) {
                    const int bx = x / primaryEdge;
                    const int bz = z / primaryEdge;
                    if (((bx + bz) & 1) == 0) {
                        PaintTile(x, z, primaryLog2, false);
                    }
                }
            }
            return;
        }
        case eRegionLayoutPreset::kSmartTerrain:
            // Fallback to MixedMetro if called without a heightfield buffer
            ApplyPreset(eRegionLayoutPreset::kMixedMetro);
            return;
    }
}

void cSC4RegionLayoutEditor::ApplySmartTerrainFill(const std::uint8_t* heights, int heightMapW, int heightMapH,
                                                   std::uint8_t seaLevel) {
    if (!heights || heightMapW <= 1 || heightMapH <= 1) {
        ApplyPreset(eRegionLayoutPreset::kMixedMetro);
        return;
    }

    // Start from Large (4x4) or XL (8x8) base depending on region dimensions
    const int baseLog2 = (std::min(widthCells_, heightCells_) >= 32) ? 3 : 2;
    ApplyUniformFill(baseLog2);

    // Evaluate each region cell's land fraction and relief variance
    auto sampleRegionCell = [&](int cellX, int cellZ, float& landFraction, float& reliefRange) {
        const int x0 = (cellX * (heightMapW - 1)) / widthCells_;
        const int x1 = std::max(x0 + 1, ((cellX + 1) * (heightMapW - 1)) / widthCells_);
        const int z0 = (cellZ * (heightMapH - 1)) / heightCells_;
        const int z1 = std::max(z0 + 1, ((cellZ + 1) * (heightMapH - 1)) / heightCells_);
        int landCount = 0;
        int totalCount = 0;
        int minH = 255;
        int maxH = 0;
        const int stepX = std::max(1, (x1 - x0) / 8);
        const int stepZ = std::max(1, (z1 - z0) / 8);
        for (int pz = z0; pz < z1; pz += stepZ) {
            for (int px = x0; px < x1; px += stepX) {
                const int h = heights[pz * heightMapW + px];
                if (h >= static_cast<int>(seaLevel)) ++landCount;
                minH = std::min(minH, h);
                maxH = std::max(maxH, h);
                ++totalCount;
            }
        }
        landFraction = totalCount > 0 ? static_cast<float>(landCount) / static_cast<float>(totalCount) : 0.5f;
        reliefRange = static_cast<float>(maxH - minH);
    };

    // Walk tiles: split pure deep water or extreme alpine peaks into smaller tiles, keep coastal/habitable plains large
    for (int pass = 0; pass < 2; ++pass) {
        const std::vector<RegionLayoutTile> snapshot = tiles_;
        for (const RegionLayoutTile& tile : snapshot) {
            if (tile.locked || tile.sizeLog2 <= 1) continue;
            const int edge = tile.EdgeCells();
            float avgLand = 0.0f;
            float maxRelief = 0.0f;
            int count = 0;
            for (int dz = 0; dz < edge; ++dz) {
                for (int dx = 0; dx < edge; ++dx) {
                    float lf = 0.0f, rf = 0.0f;
                    sampleRegionCell(tile.x + dx, tile.z + dz, lf, rf);
                    avgLand += lf;
                    maxRelief = std::max(maxRelief, rf);
                    ++count;
                }
            }
            if (count > 0) avgLand /= static_cast<float>(count);
            // Split if 100% open ocean or very rugged mountain transition
            if (avgLand < 0.08f || maxRelief > 95.0f) {
                SplitTileAt(tile.x, tile.z);
            }
        }
    }
}

bool cSC4RegionLayoutEditor::ValidateCoverage() const {
    if (widthCells_ < kRegionMinCells || heightCells_ < kRegionMinCells) return false;
    std::vector<int> counts(static_cast<std::size_t>(widthCells_ * heightCells_), 0);
    for (const RegionLayoutTile& tile : tiles_) {
        if (tile.sizeLog2 < kCityMinSizeLog2 || tile.sizeLog2 > kCityMaxSizeLog2) return false;
        const int edge = tile.EdgeCells();
        if (tile.x < 0 || tile.z < 0 || tile.x + edge > widthCells_ || tile.z + edge > heightCells_) return false;
        for (int dz = 0; dz < edge; ++dz) {
            for (int dx = 0; dx < edge; ++dx) {
                counts[static_cast<std::size_t>((tile.z + dz) * widthCells_ + (tile.x + dx))] += 1;
            }
        }
    }
    for (int c : counts) {
        if (c != 1) return false;
    }
    return true;
}

RegionLayoutStats cSC4RegionLayoutEditor::ComputeStats() const {
    RegionLayoutStats stats;
    stats.totalCities = static_cast<int>(tiles_.size());
    stats.widthKm = static_cast<float>(widthCells_) * 1.024f;
    stats.heightKm = static_cast<float>(heightCells_) * 1.024f;
    stats.areaSqKm = stats.widthKm * stats.heightKm;

    static constexpr float kEstSecondsPerTier[5] = {0.08f, 0.14f, 0.25f, 0.65f, 1.80f};
    for (const RegionLayoutTile& tile : tiles_) {
        const int s = std::clamp(tile.sizeLog2, 0, 4);
        stats.countBySize[s] += 1;
        if (tile.locked) {
            stats.lockedCities += 1;
        } else {
            stats.estimatedGenSeconds += kEstSecondsPerTier[s];
        }
    }
    return stats;
}

bool cSC4RegionLayoutEditor::LoadFromBuffer(cIGZBuffer* buffer) {
    if (!buffer) return false;
    const cRZRect* area = buffer->GetBufferArea();
    if (!area) return false;
    const int w = area->right - area->left;
    const int h = area->bottom - area->top;
    if (w < kRegionMinCells || h < kRegionMinCells || w > kRegionMaxCells || h > kRegionMaxCells) return false;

    widthCells_ = w;
    heightCells_ = h;
    tiles_.clear();

    std::vector<bool> occupied(static_cast<std::size_t>(w * h), false);
    for (int row = 0; row < h; ++row) {
        for (int col = 0; col < w; ++col) {
            const std::size_t idx = static_cast<std::size_t>(row * w + col);
            if (occupied[idx]) continue;
            std::uint8_t r = 0, g = 0, b = 0;
            buffer->ConvertNativeValueToRGB(
                buffer->GetPixel(static_cast<std::uint32_t>(col), static_cast<std::uint32_t>(row)),
                r, g, b);
            int sizeLog2 = 0;
            if (!DecodeConfigColor(r, g, b, sizeLog2)) continue;
            const int edge = 1 << sizeLog2;
            if (col + edge > w || row + edge > h) continue;
            bool validBlock = true;
            for (int dz = 0; dz < edge && validBlock; ++dz) {
                for (int dx = 0; dx < edge; ++dx) {
                    if (occupied[static_cast<std::size_t>((row + dz) * w + (col + dx))]) {
                        validBlock = false;
                        break;
                    }
                    if (sizeLog2 >= 3) {
                        std::uint8_t pr = 0, pg = 0, pb = 0;
                        buffer->ConvertNativeValueToRGB(
                            buffer->GetPixel(static_cast<std::uint32_t>(col + dx),
                                             static_cast<std::uint32_t>(row + dz)),
                            pr, pg, pb);
                        int cellLog2 = -1;
                        if (!DecodeConfigColor(pr, pg, pb, cellLog2) || cellLog2 != sizeLog2) {
                            validBlock = false;
                            break;
                        }
                    }
                }
            }
            if (!validBlock) continue;
            for (int dz = 0; dz < edge; ++dz) {
                for (int dx = 0; dx < edge; ++dx) {
                    occupied[static_cast<std::size_t>((row + dz) * w + (col + dx))] = true;
                }
            }
            RegionLayoutTile tile;
            tile.x = col;
            tile.z = row;
            tile.sizeLog2 = sizeLog2;
            tile.locked = false;
            tiles_.push_back(tile);
        }
    }
    FillAllUncovered(0);
    return ValidateCoverage();
}

bool cSC4RegionLayoutEditor::WriteToBuffer(cIGZBuffer* buffer) const {
    if (!buffer) return false;
    const cRZRect* area = buffer->GetBufferArea();
    if (!area || (area->right - area->left) < widthCells_ || (area->bottom - area->top) < heightCells_) {
        return false;
    }
    for (const RegionLayoutTile& tile : tiles_) {
        std::uint8_t r = 0, g = 0, b = 0;
        ColorForSizeLog2(tile.sizeLog2, r, g, b);
        const std::uint32_t native = buffer->ConvertRGBValueToNative(r, g, b);
        const int edge = tile.EdgeCells();
        for (int dz = 0; dz < edge; ++dz) {
            for (int dx = 0; dx < edge; ++dx) {
                buffer->SetPixel(static_cast<std::uint32_t>(tile.x + dx),
                                 static_cast<std::uint32_t>(tile.z + dz),
                                 native);
            }
        }
    }
    return true;
}

std::vector<std::uint8_t> cSC4RegionLayoutEditor::EncodeBmpBytes() const {
    const int w = widthCells_;
    const int h = heightCells_;
    const std::size_t rowBytes = (static_cast<std::size_t>(w) * 3u + 3u) & ~std::size_t(3u);
    const std::size_t pixelBytes = rowBytes * static_cast<std::size_t>(h);
    const std::size_t totalBytes = 54u + pixelBytes;

    std::vector<std::uint8_t> bmp(totalBytes, 0);
    auto put16 = [&](std::size_t offset, std::uint16_t val) {
        bmp[offset] = static_cast<std::uint8_t>(val & 0xffu);
        bmp[offset + 1] = static_cast<std::uint8_t>((val >> 8) & 0xffu);
    };
    auto put32 = [&](std::size_t offset, std::uint32_t val) {
        bmp[offset] = static_cast<std::uint8_t>(val & 0xffu);
        bmp[offset + 1] = static_cast<std::uint8_t>((val >> 8) & 0xffu);
        bmp[offset + 2] = static_cast<std::uint8_t>((val >> 16) & 0xffu);
        bmp[offset + 3] = static_cast<std::uint8_t>((val >> 24) & 0xffu);
    };

    // BITMAPFILEHEADER (14 bytes)
    bmp[0] = 'B';
    bmp[1] = 'M';
    put32(2, static_cast<std::uint32_t>(totalBytes));
    put32(10, 54u);

    // BITMAPINFOHEADER (40 bytes)
    put32(14, 40u);
    put32(18, static_cast<std::uint32_t>(w));
    put32(22, static_cast<std::uint32_t>(h));  // positive = bottom-up rows
    put16(26, 1u);                             // planes
    put16(28, 24u);                            // 24-bit BGR
    put32(30, 0u);                             // BI_RGB uncompressed
    put32(34, static_cast<std::uint32_t>(pixelBytes));

    for (const RegionLayoutTile& tile : tiles_) {
        std::uint8_t r = 0, g = 0, b = 0;
        ColorForSizeLog2(tile.sizeLog2, r, g, b);
        const int edge = tile.EdgeCells();
        for (int dz = 0; dz < edge; ++dz) {
            const int z = tile.z + dz;
            if (z < 0 || z >= h) continue;
            const std::size_t bmpRow = static_cast<std::size_t>(h - 1 - z);
            std::uint8_t* rowPtr = bmp.data() + 54u + bmpRow * rowBytes;
            for (int dx = 0; dx < edge; ++dx) {
                const int x = tile.x + dx;
                if (x < 0 || x >= w) continue;
                std::uint8_t* px = rowPtr + static_cast<std::size_t>(x) * 3u;
                px[0] = b;
                px[1] = g;
                px[2] = r;
            }
        }
    }
    return bmp;
}

bool cSC4RegionLayoutEditor::LoadFromBmpBytes(const std::uint8_t* data, std::size_t size) {
    if (!data || size < 54 || data[0] != 'B' || data[1] != 'M') return false;
    auto u16 = [&](std::size_t o) -> std::uint16_t {
        return static_cast<std::uint16_t>(data[o] | (static_cast<std::uint16_t>(data[o + 1]) << 8));
    };
    auto u32 = [&](std::size_t o) -> std::uint32_t {
        return static_cast<std::uint32_t>(data[o]) |
               (static_cast<std::uint32_t>(data[o + 1]) << 8) |
               (static_cast<std::uint32_t>(data[o + 2]) << 16) |
               (static_cast<std::uint32_t>(data[o + 3]) << 24);
    };
    const std::uint32_t offset = u32(10);
    const int w = static_cast<int>(u32(18));
    const int rawH = static_cast<int>(static_cast<std::int32_t>(u32(22)));
    const int h = rawH < 0 ? -rawH : rawH;
    const std::uint16_t bpp = u16(28);
    const std::uint32_t compression = u32(30);
    if ((bpp != 24 && bpp != 32) || compression != 0) return false;
    if (w < kRegionMinCells || h < kRegionMinCells || w > kRegionMaxCells || h > kRegionMaxCells) return false;
    const std::size_t bytesPerPx = bpp / 8u;
    const std::size_t rowBytes = (static_cast<std::size_t>(w) * bytesPerPx + 3u) & ~std::size_t(3u);
    if (offset + rowBytes * static_cast<std::size_t>(h) > size) return false;

    cGZBuffer temp;
    if (!temp.Init(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), cGZBufferColorType{8, 32})) {
        return false;
    }
    for (int z = 0; z < h; ++z) {
        const std::size_t srcRow = static_cast<std::size_t>(rawH < 0 ? z : (h - 1 - z));
        const std::uint8_t* rowPtr = data + offset + srcRow * rowBytes;
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* px = rowPtr + static_cast<std::size_t>(x) * bytesPerPx;
            const std::uint8_t b = px[0];
            const std::uint8_t g = px[1];
            const std::uint8_t r = px[2];
            temp.SetPixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z),
                          temp.ConvertRGBValueToNative(r, g, b));
        }
    }
    return LoadFromBuffer(&temp);
}

bool cSC4RegionLayoutEditor::LoadFromBmpFile(const cIGZString& path) {
    if (!path.ToChar() || path.Strlen() == 0) return false;
    std::ifstream in(path.ToChar(), std::ios::binary);
    if (!in) return false;
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                                          std::istreambuf_iterator<char>());
    return LoadFromBmpBytes(bytes.data(), bytes.size());
}

bool cSC4RegionLayoutEditor::SaveToBmpFile(const cIGZString& path) const {
    if (!path.ToChar() || path.Strlen() == 0) return false;
    const std::vector<std::uint8_t> bytes = EncodeBmpBytes();
    std::ofstream out(path.ToChar(), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

}  // namespace sc4
