#include "sc4/RegionGenerator.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

#include "gz/Buffer.h"
#include "gz/GimexFactory.h"
#include "gz/cIGZString.h"
#include "rz/cRZPoint.h"
#include "rz/cRZString.h"
#include "sc4/SLBuffer.h"

namespace sc4 {

namespace {

constexpr float kPi = 3.14159265358979323846f;

inline std::uint32_t Hash2D(int ix, int iy, std::uint32_t seed) {
    std::uint32_t h = seed ^ (static_cast<std::uint32_t>(ix) * 0x27d4eb2du) ^
                      (static_cast<std::uint32_t>(iy) * 0x165667b1u);
    h ^= h >> 15;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
}

inline float SmoothStep(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

inline float QuinticStep(float t) {
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

inline float Lerp(float a, float b, float t) {
    return a + (b - a) * t;
}

inline float CubicHermite(float p0, float p1, float p2, float p3, float t) {
    const float a = -0.5f * p0 + 1.5f * p1 - 1.5f * p2 + 0.5f * p3;
    const float b = p0 - 2.5f * p1 + 2.0f * p2 - 0.5f * p3;
    const float c = -0.5f * p0 + 0.5f * p2;
    const float d = p1;
    return ((a * t + b) * t + c) * t + d;
}

bool TryDecodeBmpGrayscale(const std::vector<std::uint8_t>& bytes,
                           std::vector<std::uint8_t>& outHeights,
                           int& outW, int& outH) {
    if (bytes.size() < 54 || bytes[0] != 'B' || bytes[1] != 'M') return false;
    auto u16 = [&](std::size_t o) -> std::uint16_t {
        return static_cast<std::uint16_t>(bytes[o] | (static_cast<std::uint16_t>(bytes[o + 1]) << 8));
    };
    auto u32 = [&](std::size_t o) -> std::uint32_t {
        return static_cast<std::uint32_t>(bytes[o]) |
               (static_cast<std::uint32_t>(bytes[o + 1]) << 8) |
               (static_cast<std::uint32_t>(bytes[o + 2]) << 16) |
               (static_cast<std::uint32_t>(bytes[o + 3]) << 24);
    };
    const std::uint32_t dataOffset = u32(10);
    const std::uint32_t dibSize = u32(14);
    const int w = static_cast<int>(u32(18));
    const int rawH = static_cast<int>(static_cast<std::int32_t>(u32(22)));
    const int h = rawH < 0 ? -rawH : rawH;
    const std::uint16_t bpp = u16(28);
    const std::uint32_t compression = u32(30);
    if (compression != 0 || w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
    if (bpp != 8 && bpp != 24 && bpp != 32) return false;

    const std::size_t bytesPerPx = bpp / 8u;
    const std::size_t rowBytes = (static_cast<std::size_t>(w) * bytesPerPx + 3u) & ~std::size_t(3u);
    if (dataOffset + rowBytes * static_cast<std::size_t>(h) > bytes.size()) return false;

    // Optional 8-bit palette at offset 14 + dibSize
    std::uint8_t paletteLuma[256];
    for (int i = 0; i < 256; ++i) paletteLuma[i] = static_cast<std::uint8_t>(i);
    if (bpp == 8 && 14u + dibSize + 1024u <= dataOffset && 14u + dibSize + 1024u <= bytes.size()) {
        const std::uint8_t* pal = bytes.data() + 14u + dibSize;
        for (int i = 0; i < 256; ++i) {
            const int b = pal[i * 4 + 0];
            const int g = pal[i * 4 + 1];
            const int r = pal[i * 4 + 2];
            paletteLuma[i] = static_cast<std::uint8_t>((r * 77 + g * 150 + b * 29) >> 8);
        }
    }

    outW = w;
    outH = h;
    outHeights.resize(static_cast<std::size_t>(w * h));
    for (int z = 0; z < h; ++z) {
        const std::size_t srcRow = static_cast<std::size_t>(rawH < 0 ? z : (h - 1 - z));
        const std::uint8_t* rowPtr = bytes.data() + dataOffset + srcRow * rowBytes;
        std::uint8_t* dstRow = outHeights.data() + static_cast<std::size_t>(z * w);
        if (bpp == 8) {
            for (int x = 0; x < w; ++x) dstRow[x] = paletteLuma[rowPtr[x]];
        } else {
            for (int x = 0; x < w; ++x) {
                const std::uint8_t* px = rowPtr + static_cast<std::size_t>(x) * bytesPerPx;
                const int b = px[0];
                const int g = px[1];
                const int r = px[2];
                dstRow[x] = static_cast<std::uint8_t>((r * 77 + g * 150 + b * 29) >> 8);
            }
        }
    }
    return true;
}

}  // namespace

const char* cSC4RegionGenerator::ArchetypeLabel(eRegionTerrainArchetype archetype) {
    switch (archetype) {
        case eRegionTerrainArchetype::kCoastalBay:      return "Coastal Bay & Fjord";
        case eRegionTerrainArchetype::kRiverValley:     return "Meandering River Valley";
        case eRegionTerrainArchetype::kArchipelago:     return "Volcanic Archipelago";
        case eRegionTerrainArchetype::kAlpineBasin:     return "Alpine Mountain Basin";
        case eRegionTerrainArchetype::kHighlandPlateau: return "Highland Mesa & Canyons";
        case eRegionTerrainArchetype::kGreatPlains:     return "Rolling Great Plains";
        case eRegionTerrainArchetype::kFlatLand:        return "Flat Buildable Plains";
        case eRegionTerrainArchetype::kFlatOcean:       return "Open Ocean";
        default:                                        return "Custom Terrain";
    }
}

const char* cSC4RegionGenerator::ModeLabel(eRegionTerrainMode mode) {
    switch (mode) {
        case eRegionTerrainMode::kFlatPlains:      return "Flat Plains (Instant)";
        case eRegionTerrainMode::kFlatWater:       return "Flat Water (Instant)";
        case eRegionTerrainMode::kProcedural:      return "Procedural Generator";
        case eRegionTerrainMode::kImportHeightmap: return "Import Heightmap";
        default:                                   return "Unknown";
    }
}

float cSC4RegionGenerator::ValueNoise2D(float x, float y, std::uint32_t seed) {
    const int ix = static_cast<int>(std::floor(x));
    const int iy = static_cast<int>(std::floor(y));
    const float fx = QuinticStep(x - static_cast<float>(ix));
    const float fy = QuinticStep(y - static_cast<float>(iy));

    auto sample = [seed](int gx, int gy) -> float {
        return static_cast<float>(Hash2D(gx, gy, seed) & 0x00ffffffu) * (2.0f / 16777215.0f) - 1.0f;
    };

    const float v00 = sample(ix, iy);
    const float v10 = sample(ix + 1, iy);
    const float v01 = sample(ix, iy + 1);
    const float v11 = sample(ix + 1, iy + 1);
    return Lerp(Lerp(v00, v10, fx), Lerp(v01, v11, fx), fy);
}

float cSC4RegionGenerator::Fbm2D(float x, float y, std::uint32_t seed, int octaves, float persistence, float lacunarity) {
    float sum = 0.0f;
    float amp = 1.0f;
    float freq = 1.0f;
    float norm = 0.0f;
    for (int i = 0; i < octaves; ++i) {
        sum += ValueNoise2D(x * freq, y * freq, seed + static_cast<std::uint32_t>(i) * 1013u) * amp;
        norm += amp;
        amp *= persistence;
        freq *= lacunarity;
    }
    return norm > 0.0f ? (sum / norm) : 0.0f;
}

float cSC4RegionGenerator::RidgedFbm2D(float x, float y, std::uint32_t seed, int octaves, float persistence, float lacunarity) {
    float sum = 0.0f;
    float amp = 1.0f;
    float freq = 1.0f;
    float weight = 1.0f;
    float norm = 0.0f;
    for (int i = 0; i < octaves; ++i) {
        float signal = 1.0f - std::fabs(ValueNoise2D(x * freq, y * freq, seed + static_cast<std::uint32_t>(i) * 2749u));
        signal *= signal;
        signal *= weight;
        weight = std::clamp(signal * 1.6f, 0.0f, 1.0f);
        sum += signal * amp;
        norm += amp;
        amp *= persistence;
        freq *= lacunarity;
    }
    return norm > 0.0f ? (sum / norm) : 0.0f;
}

void cSC4RegionGenerator::ApplyThermalAndHydraulicErosion(std::vector<float>& field, int w, int h, float strength) {
    if (strength <= 0.01f || w < 3 || h < 3) return;
    const int passes = (w <= 300) ? 2 : 3;
    const float talus = 0.004f / std::max(0.25f, strength);
    const float blend = std::clamp(strength * 0.35f, 0.05f, 0.40f);
    std::vector<float> temp = field;

    for (int pass = 0; pass < passes; ++pass) {
        for (int z = 1; z < h - 1; ++z) {
            const int row = z * w;
            for (int x = 1; x < w - 1; ++x) {
                const float c = field[static_cast<std::size_t>(row + x)];
                const float n = field[static_cast<std::size_t>(row - w + x)];
                const float s = field[static_cast<std::size_t>(row + w + x)];
                const float e = field[static_cast<std::size_t>(row + x + 1)];
                const float mw = field[static_cast<std::size_t>(row + x - 1)];
                const float avg4 = 0.25f * (n + s + e + mw);
                const float minNeighbor = std::min({n, s, e, mw});
                float next = c;
                if (c - minNeighbor > talus) {
                    next -= (c - minNeighbor - talus) * blend;
                }
                // Valley sediment smoothing
                next = Lerp(next, avg4, blend * 0.45f);
                temp[static_cast<std::size_t>(row + x)] = next;
            }
        }
        field.swap(temp);
    }
}

void cSC4RegionGenerator::ResampleBicubic(const std::uint8_t* src, int srcW, int srcH,
                                          std::uint8_t* dst, int dstW, int dstH) {
    if (!src || !dst || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) return;
    if (srcW == dstW && srcH == dstH) {
        std::memcpy(dst, src, static_cast<std::size_t>(dstW * dstH));
        return;
    }

    auto sampleClamped = [&](int x, int z) -> float {
        const int cx = std::clamp(x, 0, srcW - 1);
        const int cz = std::clamp(z, 0, srcH - 1);
        return static_cast<float>(src[cz * srcW + cx]);
    };

    const float scaleX = (dstW > 1 && srcW > 1) ? static_cast<float>(srcW - 1) / static_cast<float>(dstW - 1) : 0.0f;
    const float scaleZ = (dstH > 1 && srcH > 1) ? static_cast<float>(srcH - 1) / static_cast<float>(dstH - 1) : 0.0f;

    for (int dz = 0; dz < dstH; ++dz) {
        const float sz = static_cast<float>(dz) * scaleZ;
        const int iz = static_cast<int>(std::floor(sz));
        const float fz = sz - static_cast<float>(iz);

        for (int dx = 0; dx < dstW; ++dx) {
            const float sx = static_cast<float>(dx) * scaleX;
            const int ix = static_cast<int>(std::floor(sx));
            const float fx = sx - static_cast<float>(ix);

            float col[4];
            for (int m = -1; m <= 2; ++m) {
                col[m + 1] = CubicHermite(
                    sampleClamped(ix - 1, iz + m),
                    sampleClamped(ix + 0, iz + m),
                    sampleClamped(ix + 1, iz + m),
                    sampleClamped(ix + 2, iz + m),
                    fx);
            }
            const float val = CubicHermite(col[0], col[1], col[2], col[3], fz);
            dst[dz * dstW + dx] = static_cast<std::uint8_t>(std::clamp(std::lround(val), 0l, 255l));
        }
    }
}

void cSC4RegionGenerator::GenerateHeightField(int targetW, int targetH, const RegionTerrainParams& params,
                                              std::vector<std::uint8_t>& outHeights,
                                              const std::vector<std::uint8_t>* importedSource,
                                              int importedW, int importedH) {
    if (targetW <= 0 || targetH <= 0) return;
    outHeights.resize(static_cast<std::size_t>(targetW * targetH));

    const std::uint8_t sea = params.seaLevel;
    const std::uint8_t flatLandVal = static_cast<std::uint8_t>(std::clamp(static_cast<int>(sea) + 12, 1, 254));
    const std::uint8_t flatOceanVal = static_cast<std::uint8_t>(std::clamp(static_cast<int>(sea) - 36, 0, 254));

    if (params.mode == eRegionTerrainMode::kFlatPlains ||
        (params.mode == eRegionTerrainMode::kProcedural && params.archetype == eRegionTerrainArchetype::kFlatLand)) {
        std::fill(outHeights.begin(), outHeights.end(), flatLandVal);
        return;
    }
    if (params.mode == eRegionTerrainMode::kFlatWater ||
        (params.mode == eRegionTerrainMode::kProcedural && params.archetype == eRegionTerrainArchetype::kFlatOcean)) {
        std::fill(outHeights.begin(), outHeights.end(), flatOceanVal);
        return;
    }
    if (params.mode == eRegionTerrainMode::kImportHeightmap && importedSource &&
        !importedSource->empty() && importedW > 0 && importedH > 0) {
        ResampleBicubic(importedSource->data(), importedW, importedH, outHeights.data(), targetW, targetH);
        return;
    }

    const std::uint32_t seed = params.seed != 0 ? params.seed : 1u;
    const float persistence = 0.38f + std::clamp(params.roughness, 0.0f, 1.0f) * 0.24f;
    const float relief = std::clamp(params.elevationScale, 0.05f, 1.0f);
    const float riverStr = std::clamp(params.riverStrength, 0.0f, 1.0f);
    const float seaNorm = static_cast<float>(sea) / 255.0f;

    // Random orientation angle from seed so coastal direction varies with seed
    const float angle = static_cast<float>(Hash2D(17, 31, seed) & 0xffffu) * (2.0f * kPi / 65536.0f);
    const float cosA = std::cos(angle);
    const float sinA = std::sin(angle);

    std::vector<float> field(static_cast<std::size_t>(targetW * targetH), seaNorm);
    const float invW = targetW > 1 ? 1.0f / static_cast<float>(targetW - 1) : 1.0f;
    const float invH = targetH > 1 ? 1.0f / static_cast<float>(targetH - 1) : 1.0f;

    for (int z = 0; z < targetH; ++z) {
        const float v = static_cast<float>(z) * invH;
        const float cy = (v - 0.5f) * 2.0f;

        for (int x = 0; x < targetW; ++x) {
            const float u = static_cast<float>(x) * invW;
            const float cx = (u - 0.5f) * 2.0f;

            // Rotated region coordinates in [-1, 1]
            const float rx = cx * cosA - cy * sinA;
            const float ry = cx * sinA + cy * cosA;

            // Domain warp for organic coastlines and mountain chains
            const float warpX = Fbm2D(u * 2.8f + 1.7f, v * 2.8f + 3.1f, seed + 101u, 3, 0.5f, 2.0f) * 0.22f;
            const float warpY = Fbm2D(u * 2.8f + 8.3f, v * 2.8f + 5.9f, seed + 211u, 3, 0.5f, 2.0f) * 0.22f;
            const float wx = u + warpX;
            const float wy = v + warpY;

            const float baseFbm = Fbm2D(wx * 3.5f, wy * 3.5f, seed + 307u, 6, persistence, 2.05f);   // [-1, 1]
            const float hills = (baseFbm * 0.5f + 0.5f);                                              // [0, 1]
            const float ridges = RidgedFbm2D(wx * 3.2f, wy * 3.2f, seed + 509u, 5, persistence, 2.1f); // [0, 1]

            float hNorm = seaNorm + 0.05f;

            switch (params.archetype) {
                case eRegionTerrainArchetype::kCoastalBay: {
                    // Coastal ramp from ocean on one side to inland plains and mountain backdrop
                    // Carved by a deep natural harbor bay near the center
                    const float bayDist = std::hypot(rx + 0.15f + warpX * 0.9f, ry * 1.15f + warpY * 0.9f);
                    const float bayMask = SmoothStep((bayDist - 0.38f) / 0.45f);
                    const float coastRamp = SmoothStep((rx + 0.55f + warpX * 1.2f) / 1.25f) * bayMask;
                    const float inlandMtn = SmoothStep((rx - 0.10f + warpX) / 0.85f);
                    const float landElev = coastRamp * (0.04f + hills * 0.16f) +
                                           inlandMtn * ridges * 0.52f * relief;
                    const float oceanDepth = (1.0f - coastRamp) * (0.14f + (1.0f - hills) * 0.10f);
                    hNorm = seaNorm - oceanDepth + landElev;
                    break;
                }
                case eRegionTerrainArchetype::kRiverValley: {
                    // Broad valley floor flanked by rolling plains and distant mountain ridges
                    const float meander = Fbm2D(ry * 1.8f, 0.5f, seed + 701u, 3, 0.5f, 2.0f) * 0.35f;
                    const float distFromRiver = std::fabs(rx - meander);
                    const float valleyWall = SmoothStep((distFromRiver - 0.08f) / 0.65f);
                    hNorm = seaNorm + 0.025f + hills * 0.09f * relief +
                            valleyWall * (0.08f + ridges * 0.48f) * relief;
                    // Primary river channel always carves down into the valley center
                    const float mainChannel = 1.0f - SmoothStep(distFromRiver / (0.055f + riverStr * 0.06f));
                    hNorm -= mainChannel * (0.09f + riverStr * 0.10f);
                    break;
                }
                case eRegionTerrainArchetype::kArchipelago: {
                    // Radial + multi-center island clusters surrounded by ocean channels
                    const float radial = std::hypot(cx * 0.95f, cy * 0.95f);
                    const float islandField = Fbm2D(wx * 2.6f, wy * 2.6f, seed + 809u, 5, persistence, 2.0f);
                    const float falloff = 1.0f - SmoothStep((radial - 0.25f) / 0.85f);
                    const float mask = islandField * 0.62f + falloff * 0.48f - 0.14f;
                    if (mask > 0.0f) {
                        hNorm = seaNorm + mask * (0.20f + ridges * 0.55f * relief);
                    } else {
                        hNorm = seaNorm + mask * 0.35f;
                    }
                    break;
                }
                case eRegionTerrainArchetype::kAlpineBasin: {
                    // High dramatic mountain ranges surrounding a buildable central valley & alpine lake
                    const float radial = std::hypot(cx + warpX * 0.8f, cy + warpY * 0.8f);
                    const float rim = SmoothStep((radial - 0.22f) / 0.62f);
                    hNorm = seaNorm + 0.03f + hills * 0.08f +
                            rim * (0.14f + ridges * 0.60f) * relief;
                    // Small alpine lake in the lowest pocket of the basin
                    const float lakeMask = 1.0f - SmoothStep(radial / 0.22f);
                    hNorm -= lakeMask * (0.06f + (1.0f - hills) * 0.08f);
                    break;
                }
                case eRegionTerrainArchetype::kHighlandPlateau: {
                    // Terraced plateaus and mesas with canyon cuts
                    const float raw = hills * 0.65f + ridges * 0.35f;
                    const float steps = 4.0f;
                    const float terraced = (std::floor(raw * steps) + SmoothStep(std::fmod(raw * steps, 1.0f))) / steps;
                    hNorm = seaNorm + 0.04f + terraced * 0.56f * relief;
                    break;
                }
                case eRegionTerrainArchetype::kGreatPlains:
                default: {
                    // Buildable rolling terrain with occasional low bluffs and lakes
                    hNorm = seaNorm + 0.03f + (hills * 0.14f + ridges * 0.08f) * relief;
                    break;
                }
            }

            // Secondary river / drainage network carving when riverStrength > 0
            if (riverStr > 0.02f && hNorm > seaNorm - 0.04f) {
                const float riverWave = std::fabs(ValueNoise2D(wx * 2.1f + 4.2f, wy * 2.1f - 1.9f, seed + 997u));
                const float riverWidth = 0.025f + riverStr * 0.045f;
                if (riverWave < riverWidth) {
                    const float t = 1.0f - (riverWave / riverWidth);
                    const float carve = QuinticStep(t) * (0.07f + riverStr * 0.11f);
                    // Carve down to just below sea level so rivers fill with water
                    const float targetFloor = seaNorm - 0.045f - riverStr * 0.035f;
                    hNorm = std::max(targetFloor, hNorm - carve);
                }
            }

            field[static_cast<std::size_t>(z * targetW + x)] = std::clamp(hNorm, 0.02f, 0.98f);
        }
    }

    if (params.erosionStrength > 0.01f) {
        ApplyThermalAndHydraulicErosion(field, targetW, targetH, params.erosionStrength);
    }

    for (std::size_t i = 0; i < field.size(); ++i) {
        const int byteVal = static_cast<int>(std::lround(field[i] * 255.0f));
        outHeights[i] = static_cast<std::uint8_t>(std::clamp(byteVal, 0, 255));
    }
}

cGZBuffer* cSC4RegionGenerator::CreateFullRegionHeightBuffer(int widthCells, int heightCells,
                                                             const RegionTerrainParams& params,
                                                             const std::vector<std::uint8_t>* importedSource,
                                                             int importedW, int importedH) {
    const int targetW = widthCells * 64 + 1;
    const int targetH = heightCells * 64 + 1;
    if (targetW <= 1 || targetH <= 1) return nullptr;

    std::vector<std::uint8_t> heights;
    if (params.mode == eRegionTerrainMode::kProcedural && (targetW > 769 || targetH > 769)) {
        // Synthesize at <= 769px per axis and bicubic-upsample so huge 32x32..64x64 regions build in <150ms.
        const int synthW = std::min(targetW, 769);
        const int synthH = std::min(targetH, 769);
        std::vector<std::uint8_t> synthHeights;
        GenerateHeightField(synthW, synthH, params, synthHeights, importedSource, importedW, importedH);
        heights.resize(static_cast<std::size_t>(targetW * targetH));
        ResampleBicubic(synthHeights.data(), synthW, synthH, heights.data(), targetW, targetH);
    } else {
        GenerateHeightField(targetW, targetH, params, heights, importedSource, importedW, importedH);
    }

    auto* buffer = new cGZBuffer();
    buffer->AddRef();
    if (!buffer->Init(static_cast<std::uint32_t>(targetW), static_cast<std::uint32_t>(targetH),
                      cGZBufferColorType{2, 8})) {
        buffer->Release();
        return nullptr;
    }

    if (buffer->Lock(static_cast<cIGZBuffer::eLockFlags>(0x8080))) {
        for (int z = 0; z < targetH; ++z) {
            const std::uint8_t* row = heights.data() + static_cast<std::size_t>(z * targetW);
            for (int x = 0; x < targetW; ++x) {
                buffer->SetPixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z), row[x]);
            }
        }
        buffer->Unlock(static_cast<cIGZBuffer::eLockFlags>(0x8080));
    }
    return buffer;
}

bool cSC4RegionGenerator::ExtractHeightsFromBuffer(cIGZBuffer* buffer, std::vector<std::uint8_t>& outHeights,
                                                   int& outW, int& outH) {
    if (!buffer) return false;
    const cRZRect* area = buffer->GetBufferArea();
    if (!area) return false;
    const int w = area->right - area->left;
    const int h = area->bottom - area->top;
    if (w <= 0 || h <= 0) return false;

    outW = w;
    outH = h;
    outHeights.resize(static_cast<std::size_t>(w * h));
    const std::uint32_t bpp = buffer->GetBitsPerPixel();

    buffer->Lock(static_cast<cIGZBuffer::eLockFlags>(0x800));
    for (int z = 0; z < h; ++z) {
        std::uint8_t* dst = outHeights.data() + static_cast<std::size_t>(z * w);
        for (int x = 0; x < w; ++x) {
            const std::uint32_t px = buffer->GetPixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z));
            if (bpp <= 8) {
                dst[x] = static_cast<std::uint8_t>(px & 0xffu);
            } else {
                std::uint8_t r = 0, g = 0, b = 0;
                buffer->ConvertNativeValueToRGB(px, r, g, b);
                dst[x] = static_cast<std::uint8_t>((static_cast<int>(r) * 77 +
                                                    static_cast<int>(g) * 150 +
                                                    static_cast<int>(b) * 29) >> 8);
            }
        }
    }
    buffer->Unlock(static_cast<cIGZBuffer::eLockFlags>(0x800));
    return true;
}

bool cSC4RegionGenerator::LoadHeightFieldFile(const cIGZString& path, std::vector<std::uint8_t>& outHeights,
                                              int& outW, int& outH) {
    if (!path.ToChar() || path.Strlen() == 0) return false;

    // 1. Direct BMP / RAW check from file bytes (works in both standalone tests and runtime)
    {
        std::ifstream in(path.ToChar(), std::ios::binary);
        if (in) {
            const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                                                  std::istreambuf_iterator<char>());
            if (TryDecodeBmpGrayscale(bytes, outHeights, outW, outH)) {
                return true;
            }
            // Check if it is a square 8-bit or 16-bit RAW heightmap (when not PNG/BMP/GIF/JPEG)
            const bool isKnownContainer =
                (bytes.size() >= 4 && bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G') ||
                (bytes.size() >= 2 && bytes[0] == 'B' && bytes[1] == 'M') ||
                (bytes.size() >= 3 && bytes[0] == 0xff && bytes[1] == 0xd8);
            if (!isKnownContainer && bytes.size() >= 64) {
                const int sq8 = static_cast<int>(std::lround(std::sqrt(static_cast<double>(bytes.size()))));
                if (sq8 > 0 && static_cast<std::size_t>(sq8 * sq8) == bytes.size()) {
                    outW = sq8;
                    outH = sq8;
                    outHeights = bytes;
                    return true;
                }
                const int sq16 = static_cast<int>(std::lround(std::sqrt(static_cast<double>(bytes.size() / 2u))));
                if (sq16 > 0 && static_cast<std::size_t>(sq16 * sq16 * 2) == bytes.size()) {
                    outW = sq16;
                    outH = sq16;
                    outHeights.resize(static_cast<std::size_t>(sq16 * sq16));
                    for (std::size_t i = 0; i < outHeights.size(); ++i) {
                        // Little-endian 16-bit -> high byte
                        outHeights[i] = bytes[i * 2 + 1];
                    }
                    return true;
                }
            }
        }
    }

    // 2. Try cSLBuffer (loads PNG/BMP via ISLBufferHost in game runtime)
    {
        cSLBuffer slBuf(cRZString(path), 8, false);
        if (slBuf.GetBuffer() && ExtractHeightsFromBuffer(slBuf.GetBuffer(), outHeights, outW, outH)) {
            return true;
        }
    }

    // 3. Try cGZGimexFactory (loads 8-bit indexed/grayscale images via GIMEX)
    {
        auto* factory = new cGZGimexFactory();
        factory->AddRef();
        cIGZBuffer* gimexBuf = nullptr;
        const bool ok = factory->LoadFromFile(path, &gimexBuf, 2) && gimexBuf &&
                        ExtractHeightsFromBuffer(gimexBuf, outHeights, outW, outH);
        if (gimexBuf) gimexBuf->Release();
        factory->Release();
        if (ok) return true;
    }

    return false;
}

void cSC4RegionGenerator::RenderShadedReliefPreview(const std::uint8_t* heights, int w, int h,
                                                    std::uint8_t seaLevel,
                                                    std::vector<std::uint32_t>& outArgb) {
    if (!heights || w <= 0 || h <= 0) return;
    outArgb.resize(static_cast<std::size_t>(w * h));

    const int sea = static_cast<int>(seaLevel);

    for (int z = 0; z < h; ++z) {
        const int zPrev = std::max(0, z - 1);
        const int zNext = std::min(h - 1, z + 1);
        for (int x = 0; x < w; ++x) {
            const int xPrev = std::max(0, x - 1);
            const int xNext = std::min(w - 1, x + 1);

            const int elev = heights[z * w + x];
            const int hL = heights[z * w + xPrev];
            const int hR = heights[z * w + xNext];
            const int hU = heights[zPrev * w + x];
            const int hD = heights[zNext * w + x];

            // Directional hillshade from NW (-1, -1, 1)
            const float dx = static_cast<float>(hR - hL) * 0.14f;
            const float dz = static_cast<float>(hD - hU) * 0.14f;
            const float shade = std::clamp(1.0f + (-dx - dz) * 0.35f, 0.52f, 1.38f);

            float r = 0.0f, g = 0.0f, b = 0.0f;
            if (elev < sea) {
                // Bathymetric ocean gradient (deep navy -> shelf teal)
                const float depthT = sea > 0 ? std::clamp(static_cast<float>(elev) / static_cast<float>(sea), 0.0f, 1.0f) : 0.0f;
                const float curve = depthT * depthT;
                r = Lerp(16.0f, 54.0f, curve);
                g = Lerp(42.0f, 122.0f, curve);
                b = Lerp(92.0f, 172.0f, curve);
                const float waterShade = Lerp(1.0f, shade, 0.25f);
                r *= waterShade;
                g *= waterShade;
                b *= waterShade;
            } else {
                const float span = std::max(1.0f, 255.0f - static_cast<float>(sea));
                const float landT = std::clamp(static_cast<float>(elev - sea) / span, 0.0f, 1.0f);
                if (landT < 0.035f) {
                    // Coastal sand / shoreline contour
                    const float t = landT / 0.035f;
                    r = Lerp(198.0f, 118.0f, t);
                    g = Lerp(188.0f, 158.0f, t);
                    b = Lerp(138.0f, 92.0f, t);
                } else if (landT < 0.35f) {
                    // Lowland fertile green -> upland olive
                    const float t = (landT - 0.035f) / 0.315f;
                    r = Lerp(84.0f, 118.0f, t);
                    g = Lerp(146.0f, 142.0f, t);
                    b = Lerp(74.0f, 76.0f, t);
                } else if (landT < 0.72f) {
                    // Foothills olive -> rocky brown/gray
                    const float t = (landT - 0.35f) / 0.37f;
                    r = Lerp(118.0f, 148.0f, t);
                    g = Lerp(142.0f, 128.0f, t);
                    b = Lerp(76.0f, 108.0f, t);
                } else {
                    // Alpine rock -> snow peaks
                    const float t = (landT - 0.72f) / 0.28f;
                    r = Lerp(148.0f, 238.0f, t);
                    g = Lerp(128.0f, 240.0f, t);
                    b = Lerp(108.0f, 245.0f, t);
                }
                r *= shade;
                g *= shade;
                b *= shade;
            }

            const std::uint32_t ir = static_cast<std::uint32_t>(std::clamp(static_cast<int>(r), 0, 255));
            const std::uint32_t ig = static_cast<std::uint32_t>(std::clamp(static_cast<int>(g), 0, 255));
            const std::uint32_t ib = static_cast<std::uint32_t>(std::clamp(static_cast<int>(b), 0, 255));
            outArgb[static_cast<std::size_t>(z * w + x)] = 0xff000000u | (ir << 16) | (ig << 8) | ib;
        }
    }
}

}  // namespace sc4
