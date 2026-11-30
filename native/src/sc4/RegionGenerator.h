// RegionGenerator — deterministic procedural terrain generator, universal heightmap importer/resampler,
// and sunlit relief preview renderer for the Phase 3 In-Game Region Builder.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

class cGZBuffer;
class cIGZBuffer;
class cIGZString;

namespace sc4 {

class cSC4RegionLayoutEditor;

enum class eRegionTerrainMode : int {
    kFlatPlains = 0,       // Instant layout-only (or flat land at base height above sea level)
    kFlatWater = 1,        // Instant layout-only (all water below sea level)
    kProcedural = 2,       // Seeded multi-octave FBM + domain warp + archetype shaping + rivers/erosion
    kImportHeightmap = 3,  // External .bmp/.png/.raw heightmap auto-resampled to (W*64+1)x(H*64+1)
};

enum class eRegionTerrainArchetype : int {
    kCoastalBay = 0,       // Natural harbor / fjord coast with bay and inland mountains
    kRiverValley = 1,      // Broad meandering river valley with flanking hills
    kArchipelago = 2,      // Island chain with bays, straits, and volcanic peaks
    kAlpineBasin = 3,      // High rugged mountain range enclosing an upland valley
    kHighlandPlateau = 4,  // Elevated mesas, stepped plateaus, and river canyons
    kGreatPlains = 5,      // Rolling prairies with gentle streams
    kFlatLand = 6,         // Flat buildable plains
    kFlatOcean = 7,        // Open ocean water
};

struct RegionTerrainParams {
    eRegionTerrainMode mode = eRegionTerrainMode::kProcedural;
    eRegionTerrainArchetype archetype = eRegionTerrainArchetype::kCoastalBay;
    std::uint32_t seed = 847291u;
    std::uint8_t seaLevel = 84u;     // SC4 default sea level (~250m corresponds to byte ~83..84)
    float elevationScale = 0.70f;    // 0.0 .. 1.0 vertical relief amplitude
    float roughness = 0.50f;         // 0.0 .. 1.0 detail octave persistence
    float riverStrength = 0.45f;     // 0.0 .. 1.0 river channel carving depth & tributaries
    float erosionStrength = 0.40f;   // 0.0 .. 1.0 ridge sharpening & valley smoothing
    std::string importPath;          // File path when mode == kImportHeightmap
};

class cSC4RegionGenerator {
public:
    static const char* ArchetypeLabel(eRegionTerrainArchetype archetype);
    static const char* ModeLabel(eRegionTerrainMode mode);

    // Generates a W x H 8-bit elevation grid for normalized region coordinates [0..1] x [0..1].
    // Can be called at preview resolution (e.g. 256x256 in <4 ms) or full region resolution
    // ((widthCells * 64 + 1) x (heightCells * 64 + 1)).
    static void GenerateHeightField(int targetW, int targetH, const RegionTerrainParams& params,
                                    std::vector<std::uint8_t>& outHeights,
                                    const std::vector<std::uint8_t>* importedSource = nullptr,
                                    int importedW = 0, int importedH = 0);

    // Allocates and populates an 8-bit cGZBuffer (colorType {2, 8}) of (widthCells * 64 + 1) x (heightCells * 64 + 1).
    // Caller owns 1 reference on the returned buffer.
    static cGZBuffer* CreateFullRegionHeightBuffer(int widthCells, int heightCells,
                                                   const RegionTerrainParams& params,
                                                   const std::vector<std::uint8_t>* importedSource = nullptr,
                                                   int importedW = 0, int importedH = 0);

    // Bicubic (Catmull-Rom) resampler from any source (srcW x srcH) 8-bit height array to (dstW x dstH).
    static void ResampleBicubic(const std::uint8_t* src, int srcW, int srcH,
                                std::uint8_t* dst, int dstW, int dstH);

    // Extracts an 8-bit grayscale height array from any cIGZBuffer (8-bit indexed/gray or 24/32-bit RGB luminance).
    static bool ExtractHeightsFromBuffer(cIGZBuffer* buffer, std::vector<std::uint8_t>& outHeights,
                                         int& outW, int& outH);

    // Loads an 8-bit/16-bit/24-bit/32-bit BMP, PNG, or RAW grayscale heightmap file from disk.
    static bool LoadHeightFieldFile(const cIGZString& path, std::vector<std::uint8_t>& outHeights,
                                    int& outW, int& outH);

    // Renders a sunlit hillshaded relief + bathymetric color ramp + shoreline contour into an RGB/ARGB pixel array.
    // Each output pixel is 0xffRRGGBB.
    static void RenderShadedReliefPreview(const std::uint8_t* heights, int w, int h,
                                          std::uint8_t seaLevel,
                                          std::vector<std::uint32_t>& outArgb);

private:
    static float ValueNoise2D(float x, float y, std::uint32_t seed);
    static float Fbm2D(float x, float y, std::uint32_t seed, int octaves, float persistence, float lacunarity);
    static float RidgedFbm2D(float x, float y, std::uint32_t seed, int octaves, float persistence, float lacunarity);
    static void ApplyThermalAndHydraulicErosion(std::vector<float>& field, int w, int h, float strength);
};

}  // namespace sc4
