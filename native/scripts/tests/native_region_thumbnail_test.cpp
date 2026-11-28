#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "app/NativeRegionTerrainGen.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

using namespace native;

int main() {
    constexpr std::uint32_t cellsX = 64;
    constexpr std::uint32_t cellsZ = 64;
    constexpr std::uint32_t vertsX = cellsX + 1;
    constexpr std::uint32_t vertsZ = cellsZ + 1;
    const float seaLevel = 250.0f;

    // Flat terrain above sea level
    std::vector<float> altitudes(vertsX * vertsZ, 270.0f);

    // 1. Baseline: terrain only
    {
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint8_t> color, mask;
        CHECK(RenderRegionCityThumbnail(altitudes.data(), vertsX, vertsZ, seaLevel, w, h, color, mask, false));
        CHECK(w == 130);
        CHECK(h >= 85);
        CHECK(color.size() == static_cast<std::size_t>(w) * h * 4);
        CHECK(mask.size() == static_cast<std::size_t>(w) * h * 4);

        // Verify PNG encoding
        std::vector<std::uint8_t> png;
        CHECK(EncodeBgraToPng(w, h, color, png));
        CHECK(png.size() > 8);
        CHECK(png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G');
    }

    // 2. City built state: Lots, Buildings, Networks, Flora
    {
        std::vector<RegionNetworkCell> netCells;
        // Avenue and Highway network cells
        netCells.push_back({16, 16, 1u << 6}); // Avenue
        netCells.push_back({16, 17, 1u << 6});
        netCells.push_back({25, 25, 1u << 2}); // Highway (matching official SC4 light silver ribbon)
        netCells.push_back({25, 26, 1u << 2});

        // Lots
        std::vector<RegionLotInfo> lots;
        // Residential lot at (10, 10)
        lots.push_back({10, 10, 12, 12, 1, 2, 2});
        // Commercial lot at (20, 20)
        lots.push_back({20, 20, 23, 23, 4, 2, 2});
        // Airport lot at (35, 35) size 10x4
        lots.push_back({35, 35, 45, 39, 11, 2, 2});

        // Buildings
        std::vector<RegionBuildingInfo> buildings;
        // Residential house (purpose=1) at (10*16+2, 270, 10*16+2)
        buildings.push_back({
            162.0f, 270.0f, 162.0f,
            174.0f, 278.0f, 174.0f,
            1, 2, 1
        });
        // Commercial office tower (purpose=3, height=45m) at (20*16+2, 270, 20*16+2)
        buildings.push_back({
            322.0f, 270.0f, 322.0f,
            334.0f, 315.0f, 334.0f,
            3, 3, 4
        });
        // Airport terminal (purpose=0, zoneType=11)
        buildings.push_back({
            562.0f, 270.0f, 562.0f,
            578.0f, 285.0f, 574.0f,
            0, 2, 11
        });

        // Flora (trees)
        std::vector<RegionFloraInfo> flora;
        flora.push_back({200.0f, 270.0f, 200.0f});
        flora.push_back({204.0f, 270.0f, 202.0f});

        std::uint32_t w = 0, h = 0;
        std::vector<std::uint8_t> color, mask;
        CHECK(RenderRegionCityThumbnail(altitudes.data(), vertsX, vertsZ, seaLevel, w, h, color, mask, false,
                                        &netCells, &buildings, &lots, &flora));
        CHECK(w == 130);
        CHECK(h >= 85);

        // Count non-empty pixels and check for building roof, airport runway, and highway ribbon
        bool foundAirportRunway = false;
        bool foundBuildingRoof = false;
        bool foundTreeFoliage = false;
        bool foundHighwayRibbon = false;

        for (std::size_t i = 0; i < color.size(); i += 4) {
            const std::uint8_t b = color[i + 0];
            const std::uint8_t g = color[i + 1];
            const std::uint8_t r = color[i + 2];
            const std::uint8_t a = color[i + 3];
            if (a == 0) continue;

            // Airport runway is warm tan dirt/gravel matching official SC4 (r around 140, g around 124, b around 96)
            if (r >= 115 && r <= 165 && g >= 100 && g <= 145 && b >= 75 && b <= 120 && r > g && g > b) {
                foundAirportRunway = true;
            }
            // Residential terracotta roof, commercial cyan glass, or airport terminal slate
            if ((r >= 120 && r <= 180 && g <= 100 && b <= 80) || // terracotta red
                (b >= 100 && g >= 85 && r <= 95) ||               // cyan glass
                (r >= 140 && r <= 170 && g >= 145 && g <= 175 && b >= 150 && b <= 180)) { // slate/aluminum
                foundBuildingRoof = true;
            }
            // Highway ribbon matching official SC4 asphalt concrete (RGB around 130..155)
            if (r >= 130 && r <= 150 && g >= 135 && g <= 155 && b >= 135 && b <= 155) {
                foundHighwayRibbon = true;
            }
            // Tree foliage (distinctive green)
            if (g > r + 15 && g > b + 15 && g <= 90) {
                foundTreeFoliage = true;
            }
        }

        CHECK(foundAirportRunway);
        CHECK(foundBuildingRoof);
        CHECK(foundHighwayRibbon);
        CHECK(foundTreeFoliage);

        // Transportation mode thumbnail
        std::uint32_t wT = 0, hT = 0;
        std::vector<std::uint8_t> colorT, maskT;
        CHECK(RenderRegionCityThumbnail(altitudes.data(), vertsX, vertsZ, seaLevel, wT, hT, colorT, maskT, true,
                                        &netCells, nullptr, &lots, nullptr));
        CHECK(wT == 130);
        CHECK(hT >= 85);

        std::vector<std::uint8_t> pngT;
        CHECK(EncodeBgraToPng(wT, hT, colorT, pngT));
        CHECK(!pngT.empty());
    }

    if (failures == 0) {
        std::printf("PASS native_region_thumbnail_test: all checks passed\n");
    }
    return failures == 0 ? 0 : 1;
}
