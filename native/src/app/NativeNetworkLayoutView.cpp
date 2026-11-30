// cSC4NetworkLayoutCustomView (class id 0x4b8ea424; Mac i386 0x004c8264..0x004c9bd2) and the two view objects it puts on the
// renderer: cSC4NetworkLayoutView (0x004c83d0..0x004c880c), the cells of the city coloured by the transport network over them
// (the zone or the lot below where there is none), and a cSC4PathView with the ferry routes as textured ribbons. The custom view
// belongs to the data view exemplar {0x6534284a, 0x690f693f, 0x4a0b68f3} ("Regional transport map"), the layer the region view
// thumbnail is photographed with when a city is saved (SC4WriteCityRegionViewThumbnail pushes view 0xf3).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <vector>

#include "app/NativeCity.h"
#include "app/NativeCityView.h"
#include "app/NativeZoneDeveloperHost.h"
#include "gz/GZCOM.h"
#include "gz/GZCOMDirector.h"
#include "gz/cGZPersistResourceManager.h"
#include "sc4/CompressedRouteReader.h"
#include "sc4/DrawContext.h"
#include "sc4/Exemplar.h"
#include "sc4/Lot.h"
#include "sc4/NetworkOccupant.h"
#include "sc4/NetworkTool.h"
#include "sc4/OccupantManager.h"
#include "sc4/PackedRenderState.h"
#include "sc4/Render3D.h"
#include "sc4/RenderProperties.h"
#include "sc4/SCPropertyHelp.h"
#include "sc4/ServiceLocator.h"
#include "sc4/TrafficSimulator.h"
#include "sc4/UndergroundCustomView.h"
#include "sc4/ViewInputControlQuery.h"
#include "sc4/cSC4City.h"
#include "sc4/cSC4ZoneManager.h"
#include "sc4/cSTETerrain.h"

namespace native {
sc4::IQueryPathView* NativeCreatePathView();          // app/NativePathView.cpp
bool NativeAddPathView(sc4::IQueryPathView* view);
bool NativeRemovePathView(sc4::IQueryPathView* view);

namespace {
using namespace sc4;

constexpr std::uint32_t kGZCLSID_cSC4NetworkLayoutCustomView = 0x4b8ea424;
constexpr std::uint32_t kNetworkOccupantType = 0xc772bf98;            // the occupant type of every network piece
constexpr std::uint32_t kLayoutNetworkMask = 0x1f4f;                  // the surface transport networks (no pipe, power line, subway)
constexpr std::uint32_t kNetworkFlagNoLayout = 0x100000;              // a piece without edges that is not drawn
constexpr cGZPersistResourceKey kLayoutColorExemplar{0x6534284a, 0x690f693f, 0x0b9ec13d};
constexpr std::uint32_t kLayoutColorProperty = 0xab9ec143;
constexpr std::uint32_t kFerryRouteTexture = 0xabe9eb36;

// (anonymous namespace)::kDefaultColors (i386 0x0084fec0): the 14 colours (0xAARRGGBB) before the exemplar's; 0..8 the networks
// in sMapIndexToNetworkType order, 9 airport, 10 seaport, 11 / 12 plopped buildings of groups 0x1006 / 0x1300, 13 other zones.
constexpr std::uint32_t kDefaultColors[14] = {0x40c8c8c8, 0xff232323, 0xff969696, 0xff969696, 0xff969696, 0xff780094, 0xff780094,
                                              0xffaf1e1e, 0xffaf1e1e, 0xff30305f, 0xff30305f, 0xff507d50, 0xff30305f, 0x1affffc8};
// RebuildMap()::sMapIndexToNetworkType (0x0084ffc0): street, rail, one-way road, road, avenue, monorail, light rail, ground
// highway, elevated highway.
constexpr std::uint32_t kMapIndexToNetworkType[9] = {3, 1, 10, 0, 6, 9, 8, 12, 2};
// RebuildMap()::kShouldWidenForColorType (0x0084ffe4): the colour codes that spread to the neighboring cells (avenue, ground and
// elevated highway).
constexpr std::uint8_t kShouldWidenForColorType[28] = {0, 0, 0, 0, 0, 1, 0, 0, 1, 1};
// RebuildMap()::sProp (0x0084ff80, the pass along x) and sProp (0x0084ff40, along z): {from cell, from side, to cell, to side}
// with cell 0 the current one and 1 the previous one along the pass.
constexpr std::uint8_t kSpreadAlongX[14][4] = {{0, 0, 1, 0}, {0, 0, 1, 1}, {0, 0, 1, 2}, {0, 0, 1, 3}, {0, 1, 0, 0}, {0, 1, 1, 1}, {0, 1, 1, 2},
                                               {0, 3, 0, 0}, {0, 3, 1, 2}, {0, 3, 1, 3}, {0, 2, 0, 1}, {0, 2, 0, 3}, {0, 2, 0, 0}, {0, 2, 1, 2}};
constexpr std::uint8_t kSpreadAlongZ[14][4] = {{0, 1, 1, 0}, {0, 1, 1, 1}, {0, 1, 1, 2}, {0, 1, 1, 3}, {0, 0, 0, 1}, {0, 0, 1, 0}, {0, 0, 1, 3},
                                               {0, 2, 0, 1}, {0, 2, 1, 2}, {0, 2, 1, 3}, {0, 3, 0, 0}, {0, 3, 0, 2}, {0, 3, 0, 1}, {0, 3, 1, 3}};
// RebuildMap()::sIndices (0x0084ff10): each side's triangle of the cell quad (corners 0 (x, z), 1 (x+1, z), 2 (x+1, z+1), 3 (x, z+1),
// 4 the centre).
constexpr std::uint16_t kSideTriangles[4][3] = {{3, 4, 0}, {0, 4, 1}, {1, 4, 2}, {2, 4, 3}};

struct LayoutVertex {   // sVF_V3F_C4UB (vertex format 1)
    float x = 0, y = 0, z = 0;
    std::uint32_t color = 0;
};
static_assert(sizeof(LayoutVertex) == 16);

// 0xAARRGGBB to the vertex's byte order (R, G, B, A in memory).
std::uint32_t VertexColor(std::uint32_t c) {
    return ((c & 0xffffffu) >> 16) | (((c << 8) & 0xff0000u) >> 8) | (((c << 8) & 0xff00u) << 8) | (c & 0xff000000u);
}

template <class T> T* CityAs(CityComponent component) {
    cSC4City* city = HostCity();
    return city ? dynamic_cast<T*>(city->GetComponent(component)) : nullptr;
}
cSTETerrain* Terrain() {
    cSC4City* city = HostCity();
    cIGZUnknown* object = city ? city->GetComponent(CityComponent::Terrain) : nullptr;
    void* raw = nullptr;
    if (!object || !object->QueryInterface(0xab953253, &raw) || !raw) return nullptr;
    auto* terrain = static_cast<cSTETerrain*>(static_cast<cIGZSerializable*>(raw));
    static_cast<cIGZSerializable*>(raw)->Release();
    return terrain;
}
cISC4OccupantManager* Occupants() {
    cSC4City* city = HostCity();
    cIGZUnknown* object = city ? city->GetComponent(CityComponent::OccupantManager) : nullptr;
    void* raw = nullptr;
    if (!object || !object->QueryInterface(kGZIID_cISC4OccupantManager, &raw) || !raw) return nullptr;
    auto* manager = static_cast<cISC4OccupantManager*>(raw);
    manager->Release();   // the city keeps it
    return manager;
}
cSC4TrafficSimulator* TrafficSim() {
    cSC4City* city = HostCity();
    cIGZUnknown* object = city ? city->GetComponent(CityComponent::TrafficSimulator) : nullptr;
    void* raw = nullptr;
    if (!object || !object->QueryInterface(0xe4fda3d4, &raw) || !raw) return nullptr;
    auto* serializable = static_cast<cIGZSerializable*>(raw);
    auto* out = serializable->GetGZCLSID() == kGZCLSID_cSC4TrafficSimulator ? static_cast<cSC4TrafficSimulator*>(serializable) : nullptr;
    serializable->Release();
    return out;
}
bool Debug() { static const bool on = std::getenv("SC4_DEBUG") != nullptr; return on; }

// cSC4NetworkORFilter (i386 0x0022eba2 / IsOccupantIncluded): a network piece carrying any of the flags. (sc4/OccupantFilters4.cpp,
// its recovered body, is not in the game's link: it repeats the water filter of ComplexViewOccupantFilter.cpp.)
class NetworkORFilter final : public cSC4OccupantFilter {
public:
    explicit NetworkORFilter(std::uint32_t mask) : mask_(mask) {}
    bool IsOccupantIncluded(cISC4Occupant* occupant) override {
        if (occupant->GetType() != kNetworkOccupantType) return false;
        auto* network = dynamic_cast<cSC4NetworkOccupant*>(occupant);
        return network && (network->GetNetworkFlag() & mask_) != 0;
    }

private:
    std::uint32_t mask_ = 0;
};

// (anonymous namespace)::GetAboveWaterAltitude (i386 0x00807d20): the vertex's altitude plus the water over it.
float GetAboveWaterAltitude(const cSTETerrain& terrain, int x, int z) {
    const float depth = terrain.GetWaterDepthAtVertex(x, z);
    return terrain.GetAltitudeAtVertex(x, z) + (depth + std::abs(depth)) * 0.5f;
}
// (anonymous namespace)::CellToPosition (i386 0x004c833a): the cell's corner at the higher of the water level and the ground.
cS3DVector3 CellToPosition(const cSTETerrain& terrain, int x, int z) {
    cS3DVector3 p{static_cast<float>(x << 4), 0.0f, static_cast<float>(z << 4)};
    const float water = terrain.GetLerpedWaterLevel(p.x, p.z);
    const float ground = terrain.GetAltitude(p.x, p.z);
    p.y = water > ground ? water : ground;
    return p;
}

// ---- cSC4NetworkLayoutView --------------------------------------------------------------------------------------------
class NetworkLayoutView final : public cISC4ViewObject3D {
public:
    NetworkLayoutView() { std::memcpy(colors_, kDefaultColors, sizeof colors_); }   // i386 0x004c87a8
    bool QueryInterface(std::uint32_t, void**) override { return false; }
    std::uint32_t AddRef() override { return ++refs_; }
    std::uint32_t Release() override {
        if (--refs_ != 0) return refs_;
        delete this;
        return 0;
    }

    // Init (i386 0x004c83d0): the render state (colour, depth write and test, no culling; blended unless kPreferOpaque, bool 0x21)
    // and the colours of the exemplar (up to 14).
    bool Init() {
        if (initialized_) return true;
        if (CityRenderer()) {
            auto* properties = dynamic_cast<cSC4RenderProperties*>(SL::spRenderProperties);
            const bool blend = !(properties && properties->NumBoolProperties() > 0x21 && properties->BoolValue(0x21));
            state_.PackRenderState(true, true, true, false, blend, 0, true, 3, 4, 5, -1, -1.0f, 1, -1);
        }
        void* raw = nullptr;
        if (SL::spRM && SL::spRM->GetResource(kLayoutColorExemplar, 0xa52160f5, &raw, 0, nullptr) && raw) {
            auto* exemplar = static_cast<cISCResExemplar*>(raw);
            std::vector<std::uint32_t> colors;
            if (cSCPropertyHelp::GetPropertyValue(exemplar->AsISCPropertyHolder(), kLayoutColorProperty, colors))
                std::memcpy(colors_, colors.data(), std::min<std::size_t>(14, colors.size()) * sizeof(std::uint32_t));
            exemplar->Release();
        }
        initialized_ = true;
        return true;
    }
    void Shutdown() { if (initialized_) initialized_ = false; }   // the custom view's ShutdownCustomView (inlined)

    // RebuildMap (i386 0x004c880c).
    void RebuildMap();

    // Update (i386 0x004c859a): depth offset 4, the identity model transform, the triangles in batches of 0x180 vertices.
    void DrawViewObject(SC4DrawContext& context) override {
        const int depthOffset = context.GetDepthOffset();
        context.SetDepthOffset(4);
        context.ResetModelViewTransform();
        const cS3DTransform identity;
        context.SetModelTransform(identity);
        context.ResetTransparency();
        context.SetRenderState(state_);
        std::size_t left = vertices_.size();
        const LayoutVertex* next = vertices_.data();
        while (left != 0) {
            const std::uint32_t count = static_cast<std::uint32_t>(std::min<std::size_t>(left, 0x180));
            context.SetVertexBuffer(1, count, next);
            context.DrawPrims(0, 0, static_cast<int>(count));
            next += count;
            left -= count;
        }
        context.SetDepthOffset(depthOffset);
    }
    std::size_t VertexCount() const { return vertices_.size(); }

private:
    std::uint32_t refs_ = 0;
    std::vector<LayoutVertex> vertices_;   // +0xc
    bool initialized_ = false;             // +0x18
    cSC4PackedRenderState state_;          // +0x1c
    std::uint32_t colors_[14] = {};        // +0x24
};

void NetworkLayoutView::RebuildMap() {
    cISC4OccupantManager* occupants = Occupants();
    cSC4City* city = HostCity();
    cSTETerrain* terrain = Terrain();
    if (!occupants || !city || !terrain) return;
    auto* filter = new NetworkORFilter(kLayoutNetworkMask);
    filter->AddRef();
    OccupantList pieces;
    occupants->GetOccupantsByStandardCityCells(pieces, nullptr, nullptr, kNetworkOccupantType, 0xffffffffu);   // vslot 0xa0
    const std::uint32_t cellsX = static_cast<std::uint32_t>(city->CellCountX());
    const std::uint32_t cellsZ = static_cast<std::uint32_t>(city->CellCountZ());
    // Four sides per cell: color code (bits 0..7) | source x (bits 8..19) | source z (bits 20..31).
    std::vector<std::uint32_t> sides(static_cast<std::size_t>(cellsX) * cellsZ * 4u, 0);
    auto cellSides = [&](std::uint32_t x, std::uint32_t z) {
        return &sides[(static_cast<std::size_t>(x) * cellsZ + z) * 4u];
    };
    for (cISC4Occupant* occupant : pieces) {
        auto* network = dynamic_cast<cSC4NetworkOccupant*>(occupant);   // QueryInterface 0xa821ef94
        if (network) network->AddRef();
        occupant->Release();
        if (!network) continue;
        if (network->HasAnyNetworkFlag(kLayoutNetworkMask)) {
            std::uint32_t x = 0, z = 0;
            network->GetOccupiedCell(x, z);
            if (x < cellsX && z < cellsZ) {
                std::uint32_t* slot = cellSides(x, z);
                std::uint32_t types = network->GetNetworkFlag() & kLayoutNetworkMask;
                if (types == 9) {   // a road and street piece with at most one side of each is drawn as a street
                    auto oneSide = [](std::uint32_t edges) {
                        const std::uint32_t used = ((edges & 0x07070707u) + 0x07070707u) & 0x08080808u;
                        return (used - 1 & used) == 0;
                    };
                    types = oneSide(network->GetEdgeTypesFlag(0)) && oneSide(network->GetEdgeTypesFlag(3)) ? 8 : 9;
                }
                for (std::uint32_t i = 0; i < 9; ++i) {
                    const std::uint32_t networkType = kMapIndexToNetworkType[i];
                    if ((kFlagForNetworkType[networkType] & types) == 0) continue;
                    const std::uint32_t code = (i + 1u) | ((x & 0xfffu) << 8) | ((z & 0xfffu) << 20);
                    const std::uint32_t edges = network->GetEdgeTypesFlag(static_cast<std::uint8_t>(networkType));
                    if (edges == 0) {
                        if (network->HasNetworkFlag(kNetworkFlagNoLayout)) continue;
                    } else if ((edges & 0x04040404u) == 0) {
                        const std::uint32_t bare = ~(edges * 2) & edges;
                        const std::uint32_t high = bare & 0x02000200u;
                        if (high != 0x02000200u) {
                            const std::uint32_t low = bare & 0x00020002u;
                            if (low != 0x00020002u && (high == 0 || (edges & 0x00ff00ffu) != 0) && (low == 0 || (edges & 0xff00ff00u) != 0)) {
                                if (edges & 0xffu) slot[0] = code;
                                if (edges & 0xff00u) slot[1] = code;
                                if (edges & 0xff0000u) slot[2] = code;
                                if (edges & 0xff000000u) slot[3] = code;
                                continue;
                            }
                        }
                    }
                    slot[0] = slot[1] = slot[2] = slot[3] = code;
                }
            }
        }
        network->Release();
    }
    // The wide networks spread onto the neighbouring cells' sides, first along x, then along z (a missing neighbour is a scratch
    // block of zeros).
    std::uint32_t scratchX[4] = {}, scratchZ[4] = {};
    auto spread = [&](std::uint32_t* current, std::uint32_t* previous, const std::uint8_t (&table)[14][4]) {
        std::uint32_t* cells[2] = {current, previous};
        for (const auto& entry : table) {
            const std::uint32_t value = cells[entry[0]][entry[1]];
            std::uint32_t& target = cells[entry[2]][entry[3]];
            if (static_cast<std::uint8_t>(target) < static_cast<std::uint8_t>(value) && kShouldWidenForColorType[value & 0xff]) target = value;
        }
    };
    for (std::uint32_t x = 0; x < cellsX; ++x)
        for (std::uint32_t z = 0; z < cellsZ; ++z) spread(cellSides(x, z), x == 0 ? scratchX : cellSides(x - 1, z), kSpreadAlongX);
    for (std::uint32_t x = 0; x < cellsX; ++x)
        for (std::uint32_t z = 0; z < cellsZ; ++z) spread(cellSides(x, z), z == 0 ? scratchZ : cellSides(x, z - 1), kSpreadAlongZ);

    auto* zones = CityAs<cSC4ZoneManager>(CityComponent::ZoneManager);
    vertices_.clear();
    std::size_t networkCells = 0, zoneCells = 0;
    for (std::uint32_t x = 0; x < cellsX; ++x) {
        for (std::uint32_t z = 0; z < cellsZ; ++z) {
            const std::uint32_t* slot = cellSides(x, z);
            LayoutVertex corner[5];   // RebuildMap()::C.513: zeros
            const float x0 = static_cast<float>(x << 4), z0 = static_cast<float>(z << 4);
            corner[0] = {x0, GetAboveWaterAltitude(*terrain, int(x), int(z)), z0, 0};
            corner[1] = {x0 + 16.0f, GetAboveWaterAltitude(*terrain, int(x) + 1, int(z)), z0, 0};
            corner[2] = {x0 + 16.0f, GetAboveWaterAltitude(*terrain, int(x) + 1, int(z) + 1), z0 + 16.0f, 0};
            corner[3] = {x0, GetAboveWaterAltitude(*terrain, int(x), int(z) + 1), z0 + 16.0f, 0};
            if (slot[0] == 0 && slot[1] == 0 && slot[2] == 0 && slot[3] == 0) {
                // No network: the zone's colour (the airport, the seaport, the plopped buildings and every other zone).
                const int zone = zones ? zones->GetZoneType(int(x), int(z)) : 0;
                std::uint32_t color = 0;
                auto lotGroup = [&](std::uint32_t group, bool& hasBuilding) {
                    cSC4Lot* lot = NativeLotAtCell(int(x), int(z), false);   // spLotManager vslot 0x14 (x, z, 0)
                    cIGZUnknown* building = lot ? lot->GetBuilding() : nullptr;
                    void* view = nullptr;
                    hasBuilding = false;
                    if (!building || !building->QueryInterface(kGZIID_cISC4Occupant, &view) || !view) return false;
                    hasBuilding = true;
                    auto* occupant = static_cast<cISC4Occupant*>(view);
                    const bool in = occupant->IsOccupantGroup(group);
                    occupant->Release();
                    return in;
                };
                if (zone == 0xb) {
                    color = colors_[9];
                } else if (zone < 0xc) {
                    if (zone == 0) continue;
                    color = colors_[13];
                } else if (zone == 0xc) {
                    bool hasBuilding = false;
                    if (!lotGroup(0x1509, hasBuilding) && hasBuilding) continue;
                    color = colors_[10];
                } else if (zone == 0xf) {
                    bool hasBuilding = false;
                    if (lotGroup(0x1006, hasBuilding)) color = colors_[11];
                    else if (hasBuilding && lotGroup(0x1300, hasBuilding)) color = colors_[12];
                    else color = colors_[13];
                } else {
                    color = colors_[13];
                }
                if (color == 0) continue;
                const std::uint32_t c = VertexColor(color);
                for (int i = 0; i < 4; ++i) corner[i].color = c;
                for (int i : {0, 2, 1, 0, 3, 2}) vertices_.push_back(corner[i]);
                ++zoneCells;
                continue;
            }
            // A network: the cell centre at the mean of the diagonal its triangles share, then one triangle per side in the
            // colour of the network there, raised to the network piece's altitude.
            const float centerY = terrain->IsTriangulationFlipped(x, z) ? corner[1].y + corner[3].y : corner[0].y + corner[2].y;
            corner[4] = {x0 + 8.0f, centerY * 0.5f, z0 + 8.0f, 0};
            for (int side = 0; side < 4; ++side) {
                const std::uint32_t code = slot[side];
                if ((code & 0xff) == 0) continue;
                cISC4Occupant* found = nullptr;
                if (!occupants->GetFirstOccupantByStandardCityCell(found, int((code >> 8) & 0xfffu), int((code >> 20) & 0xfffu), filter) || !found) continue;
                auto* piece = dynamic_cast<cSC4NetworkOccupant*>(found);
                if (piece) {
                    for (int k = 0; k < 3; ++k) {
                        LayoutVertex& source = corner[kSideTriangles[side][k]];
                        source.color = VertexColor(colors_[(code & 0xff) - 1]);
                        vertices_.push_back(source);
                        LayoutVertex& added = vertices_.back();
                        const float altitude = piece->GetAltitude(added.x, added.z);
                        if (added.y < altitude) added.y = altitude;
                    }
                }
                found->Release();
            }
            ++networkCells;
        }
    }
    filter->Release();
    if (Debug())
        std::printf("network layout: %u x %u cells, %zu network pieces, %zu network cells, %zu zone cells, %zu vertices\n", cellsX, cellsZ,
                    pieces.size(), networkCells, zoneCells, vertices_.size());
}

// ---- cSC4NetworkLayoutCustomView --------------------------------------------------------------------------------------
class NetworkLayoutCustomView final : public cISC4CustomView {
public:
    ~NetworkLayoutCustomView() {   // i386 0x004c8264: the two view objects' references
        if (paths_) paths_->Release();
        if (layout_) layout_->Release();
    }
    bool QueryInterface(std::uint32_t iid, void** out) override {   // i386 0x004c82fc
        if (iid != 1 && iid != kGZIID_cISC4CustomView) return false;
        *out = static_cast<cISC4CustomView*>(this);
        AddRef();
        return true;
    }
    std::uint32_t AddRef() override { return ++refs_; }
    std::uint32_t Release() override {
        if (refs_ > 1) return --refs_;
        delete this;
        return 0;
    }

    // InitCustomView (i386 0x004c953a): the layout view (built once) and the ferry route path view, both on the renderer's list 5 at
    // priority 1000.
    bool InitCustomView() override {
        sc4::cSC43DRender* renderer = CityRenderer();
        if (!renderer) return true;
        if (!layout_) {
            layout_ = new NetworkLayoutView();
            layout_->AddRef();
            layout_->Init();
            layout_->RebuildMap();
            renderer->AddViewObject(layout_, 5, 1000);
        }
        if (!paths_) {
            cSTETerrain* terrain = Terrain();
            cSC4TrafficSimulator* traffic = TrafficSim();
            paths_ = NativeCreatePathView();   // new cSC4PathView + Init
            std::list<std::vector<std::uint8_t>> routes;
            if (traffic) traffic->GetAllFerryRoutes(routes);   // spTrafficSim vslot 0x78
            for (const std::vector<std::uint8_t>& route : routes) {
                paths_->SetThickness(18.0f);
                paths_->NewPath(0xffffffffu, 2.0f, 0);
                paths_->SetPathTexture(kFerryRouteTexture, 0.25f);
                cSC4CompressedRouteReader reader;
                reader.SetData(&route);
                std::vector<cS3DVector3> points, smoothed;
                CompressedRouteCell cell;
                while (reader.GetNext(cell))
                    if (terrain) points.push_back(CellToPosition(*terrain, cell.x, cell.z));
                if (points.empty()) continue;
                // Two passes: the ends kept, and between them the midpoint (t = 1/2) of the cubic over every second run of four points.
                for (int pass = 0; pass < 2; ++pass) {
                    const int count = static_cast<int>(points.size());
                    smoothed.clear();
                    smoothed.push_back(points.front());
                    for (int i = 3; i < count; i += 2) {
                        const cS3DVector3 &p0 = points[i - 3], &p1 = points[i - 2], &p2 = points[i - 1], &p3 = points[i];
                        auto mid = [](float a, float b, float c, float d) {
                            return ((b - a) * 3.0f + (((a + c) * 3.0f - b * 6.0f) + ((d - a) - (c - b) * 3.0f) * 0.5f) * 0.5f) * 0.5f + a;
                        };
                        smoothed.push_back(cS3DVector3{mid(p0.x, p1.x, p2.x, p3.x), mid(p0.y, p1.y, p2.y, p3.y), mid(p0.z, p1.z, p2.z, p3.z)});
                    }
                    smoothed.push_back(points.back());
                    points.swap(smoothed);
                }
                for (const cS3DVector3& p : points) {
                    const float xyz[3] = {p.x, p.y, p.z};
                    paths_->AddPathVertex(xyz);
                }
            }
            NativeAddPathView(paths_);
            if (Debug()) std::printf("network layout: %zu ferry routes, %zu layout vertices\n", routes.size(), layout_->VertexCount());
        }
        return true;
    }
    // ShutdownCustomView (i386 0x004c86b0): both off the renderer and released.
    bool ShutdownCustomView() override {
        if (paths_) {
            NativeRemovePathView(paths_);
            paths_->ShutdownView();
            paths_->Release();
            paths_ = nullptr;
        }
        if (layout_) {
            if (sc4::cSC43DRender* renderer = CityRenderer()) renderer->RemoveViewObject(layout_);
            layout_->Shutdown();
            layout_->Release();
            layout_ = nullptr;
        }
        return true;
    }
    void RefreshCustomView() override {}   // i386 0x004c8334

private:
    std::uint32_t refs_ = 0;                 // +4 cRZRefCount
    NetworkLayoutView* layout_ = nullptr;    // +0xc
    sc4::IQueryPathView* paths_ = nullptr;   // +0x10
};

}  // namespace

// GZCOM_CreatecSC4NetworkLayoutCustomView (i386 0x004c9b96): a new view, no reference yet.
cIGZUnknown* NewNetworkLayoutCustomView() { return static_cast<cISC4CustomView*>(new NetworkLayoutCustomView()); }

}  // namespace native

namespace gzcom {
void* GZCOM_CreatecSC4NetworkLayoutCustomView() { return static_cast<void*>(native::NewNetworkLayoutCustomView()); }
}  // namespace gzcom
