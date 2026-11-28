// Procedural region heightmap generator, 8-bit BMP writer, and SC4 isometric region thumbnail renderer.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace native {

struct RegionTerrainParams {
    std::uint32_t width = 0;            // (maxRegionCellX * 64) + 1
    std::uint32_t height = 0;           // (maxRegionCellZ * 64) + 1
    std::uint32_t baseTerrainType = 0;  // 0 = Plains (rolling terrain/hills/rivers), 1 = Water (islands/coastal)
    std::uint64_t seed = 0;
    float seaLevel = 250.0f;
    float scaleFactor = 3.0f;
};

// Generates an 8-bit grayscale region heightmap scaled for SimCity 4 (imageImportScaleFactor ~= 3.0, seaLevel = 250m -> ~83).
bool GenerateProceduralRegionHeightmap(const RegionTerrainParams& params, std::vector<std::uint8_t>& outGray);

// Writes an uncompressed 8-bit grayscale BMP file (directly readable by LoadGrayscaleHeightFile / cSLBuffer).
bool SaveGrayscaleBmp(const std::string& path, std::uint32_t width, std::uint32_t height,
                      const std::vector<std::uint8_t>& gray);

// Network cell descriptor for burning transportation networks into thumbnails.
struct RegionNetworkCell {
    std::uint16_t x = 0;
    std::uint16_t z = 0;
    std::uint32_t typeMask = 0; // bitmask of network types: 1 << type
};

// Building descriptor for regional isometric city rendering.
struct RegionBuildingInfo {
    float minX = 0.0f;
    float minY = 0.0f;
    float minZ = 0.0f;
    float maxX = 0.0f;
    float maxY = 0.0f;
    float maxZ = 0.0f;
    std::uint32_t purpose = 0;   // 1=Residential, 2=Commercial Services, 3=Commercial Office, 4=Agriculture, 5..8=Industrial, 0=Civic/Utility
    std::uint32_t wealth = 0;    // 1..3
    std::uint32_t zoneType = 0;  // kZoneAirport, kZoneSeaport, etc.
};

// Lot descriptor for burning ground surfaces (lawn, parking, gravel, runway, dock) into thumbnails.
struct RegionLotInfo {
    std::int32_t minX = 0;       // cell coordinates
    std::int32_t minZ = 0;
    std::int32_t maxX = 0;
    std::int32_t maxZ = 0;
    std::uint8_t zoneType = 0;   // kZoneResidentialLow..kZonePlopped
    std::uint8_t state = 0;
    std::uint8_t wealth = 0;
};

// Flora / tree descriptor.
struct RegionFloraInfo {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// Renders a city tile's SC4-isometric color thumbnail (BGRA) and mask (BGRA: B=alpha, G=label, R=perimeter grid)
// from a (vertsX x vertsZ) vertex altitude grid in meters.
// When transportationMode is true, renders the topographic transportation map palette (slate-blue water, olive-slate land).
// If networkCells is non-null, rasterizes transportation network lines and junctions onto the thumbnail.
// If buildings, lots, or flora are non-null, rasterizes 3D buildings, lot ground textures, and trees onto the thumbnail.
bool RenderRegionCityThumbnail(const float* altitudes, std::uint32_t vertsX, std::uint32_t vertsZ,
                               float seaLevel, std::uint32_t& outWidth, std::uint32_t& outHeight,
                               std::vector<std::uint8_t>& outColorBgra,
                               std::vector<std::uint8_t>& outMaskBgra,
                               bool transportationMode = false,
                               const std::vector<RegionNetworkCell>* networkCells = nullptr,
                               const std::vector<RegionBuildingInfo>* buildings = nullptr,
                               const std::vector<RegionLotInfo>* lots = nullptr,
                               const std::vector<RegionFloraInfo>* flora = nullptr);

// Encodes straight-alpha BGRA bytes as a PNG byte stream (matches SC4 save record {0x8a2482b9, 0x4a2482bb, 0/2}).
bool EncodeBgraToPng(std::uint32_t width, std::uint32_t height, const std::vector<std::uint8_t>& bgra,
                     std::vector<std::uint8_t>& outPng);

}  // namespace native
