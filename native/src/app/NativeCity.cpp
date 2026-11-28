#include "sc4/SC4Utilities.h"
#include <filesystem>
// Loading a city file in the native application (see NativeCity.h). The factory and city host are the ones the city probe
// (src/tools/city_probe.cpp) proved against the retail files.
#include "app/NativeMiniMap.h"
#include "app/NativeSimHosts.h"
#include "app/NativeCitySystems.h"
#include "app/NativeRuntimeWire.h"
#include "app/NativeCity.h"
#include "app/NativeLotConstruction.h"
#include "app/NativeProps.h"
#include "app/NativeRegionTerrainGen.h"
#include "app/NativeCityView.h"
#include "app/NativeBoot.h"
#include "app/NativeFlora.h"
#include "app/NativeLotSerial.h"
#include "app/NativeUi.h"
#include "app/NativeBuildingDevelopment.h"
#include "app/NativeGrowthDevelopers.h"
#include "app/NativeZoneDeveloperHost.h"

#include <cstdio>
#include <cstdlib>
#include <set>

#include "gz/GZCOM.h"
#include "sc4/App.h"
#include "sc4/Exemplar.h"
#include "sc4/ServiceLocator.h"
#include "sc4/AutoHelpers.h"
#include "sc4/FloraOccupant.h"
#include "sc4/FloraSimulator.h"
#include "sc4/OccupantManager.h"
#include "sc4/cSTETerrain.h"
#include "sc4/DBSegment.h"
#include "sc4/ISC4City.h"
#include "sc4/SaveGame.h"
#include "sc4/NeighborsSimulator.h"
#include "app/NativeDemolition.h"
#include <list>
#include "sc4/cSC4City.h"
#include "sc4/cSC4ZoneManager.h"
#include "sc4/ZoneDeveloper.h"
#include "sc4/BuildingOccupant.h"
#include "sc4/Lot.h"
#include "sc4/Nation.h"
#include "sc4/Region.h"
#include "sc4/Simulator.h"
#include "rz/cRZFile.h"
#include "rz/cRZMessage2Standard.h"

cIGZSerializable* CreateCityProbeSerializable(std::uint32_t classId);   // city_probe_creators.cpp
cIGZSerializable* CreateCityProbeSerializable2(std::uint32_t classId);
cIGZSerializable* CreateCityProbeSerializable3(std::uint32_t classId);
cIGZSerializable* CreateCityProbeSerializable4(std::uint32_t classId);
cIGZSerializable* CreateCityProbeSerializable5(std::uint32_t classId);
cIGZSerializable* CreateCityProbeSerializable6(std::uint32_t classId);
cIGZSerializable* CreateCityProbeSerializable7(std::uint32_t classId);
cIGZSerializable* CreateCityProbeSerializable8(std::uint32_t classId);
void InstallCityProbeBindings();                                          // city_probe_bindings.cpp

namespace native {
void SetTerrainHostCity(cISC4City* city);   // NativeTerrainHost.cpp
void ForgetTerrainHostCity(cISC4City* city);
cIGZSerializable* NativeCreateAircraftSerializable(std::uint32_t classId);   // NativeAircraft.cpp
cIGZSerializable* NativeCreateWatercraftSerializable(std::uint32_t classId);   // NativeWatercraft.cpp
static cISC4City* g_hostCity = nullptr;
static std::set<std::uint32_t>* g_missingClasses = nullptr;   // the factory's list of classes it could not make
static sc4::ISerializableFactory* g_serFactory = nullptr;      // the city the host creates (OnCityInitialized binds its services)
namespace {

// The city's host services. The game implements this with the framework, the message server and GZCOM; the probe only
// needs the serial number and the language, and everything optional stays a no-op so the load path itself runs.
sc4::cSTETerrain* CityTerrainComponent() {
    sc4::cSC4City* city = HostCity();
    cIGZUnknown* object = city ? city->GetComponent(sc4::CityComponent::Terrain) : nullptr;
    void* raw = nullptr;
    if (!object || !object->QueryInterface(0xab953253, &raw) || !raw) return nullptr;
    auto* terrain = static_cast<sc4::cSTETerrain*>(static_cast<cIGZSerializable*>(raw));
    static_cast<cIGZSerializable*>(raw)->Release();   // the city keeps it
    return terrain;
}

// cSC4City::SaveObliterated's flora part: the flora simulator's slot 24 (flora.md 10.3).
void SaveObliteratedFlora(cIGZPersistDBSegment* segment) {
    if (sc4::cSC4FloraSimulator* flora = CityFloraSimulator(); flora && segment) flora->SaveObliterated(segment);
}

struct CityHost final : sc4::ICityHost {
    std::uint32_t CreateCitySerialNumber() override { return sc4::SC4CreateCitySerialNumber(); }
    void GetCurrentLanguageAndCountry(int& language, int& country) override { language = 0; country = 0; }
    // A component the city file did not carry: the class's GZCOM creator, asked for the interface the city keeps it as
    // (cSC4City::CreateCityComponents -> GZCOM()->CreateInstance(classId, iid)).
    cIGZUnknown* CreateComponent(std::uint32_t classId, std::uint32_t iid) override;
    // the region view thumbnails are copied from the city's previous file (cSC4City::WriteRegionViewThumbnail)
    cIGZPersistDBSegment* OpenSaveGame(const cIGZString& path) override { return sc4::SC4OpenSaveGame(path, false, true); }
    void CloseSaveGame(cIGZPersistDBSegment* segment) override { sc4::SC4CloseSaveGame(segment); }
    bool WriteRegionViewThumbnail(cIGZPersistDBSegment& segment) override {
        sc4::cSTETerrain* terrain = CityTerrainComponent();
        sc4::cSC4City* city = HostCity();
        if (!terrain || !city) return false;
        const int cellsX = city->CellCountX();
        const int cellsZ = city->CellCountZ();
        if (cellsX <= 0 || cellsZ <= 0) return false;
        const std::uint32_t vertsX = static_cast<std::uint32_t>(cellsX) + 1u;
        const std::uint32_t vertsZ = static_cast<std::uint32_t>(cellsZ) + 1u;
        std::vector<float> altitudes(static_cast<std::size_t>(vertsX) * vertsZ);
        for (std::uint32_t z = 0; z < vertsZ; ++z) {
            for (std::uint32_t x = 0; x < vertsX; ++x) {
                altitudes[static_cast<std::size_t>(z) * vertsX + x] =
                    terrain->GetAltitudeAtVertex(static_cast<std::int32_t>(x), static_cast<std::int32_t>(z));
            }
        }
        std::vector<native::RegionNetworkCell> netCells;
        for (int cz = 0; cz < cellsZ; ++cz) {
            for (int cx = 0; cx < cellsX; ++cx) {
                const std::uint32_t mask = native::NativeNetworkTypesAt(cx, cz);
                if (mask != 0) {
                    netCells.push_back({static_cast<std::uint16_t>(cx), static_cast<std::uint16_t>(cz), mask});
                }
            }
        }

        // Collect zoned cells and developed lots
        std::vector<native::RegionLotInfo> lots;
        cIGZUnknown* zmUnknown = city->GetComponent(sc4::CityComponent::ZoneManager);
        void* zmRaw = nullptr;
        if (zmUnknown && zmUnknown->QueryInterface(0xe4fda3d4, &zmRaw) && zmRaw) {
            auto* ser = static_cast<cIGZSerializable*>(zmRaw);
            if (ser->GetGZCLSID() == sc4::kZoneManagerClassId) {
                auto* zm = static_cast<sc4::cSC4ZoneManager*>(ser);
                for (int cz = 0; cz < cellsZ; ++cz) {
                    for (int cx = 0; cx < cellsX; ++cx) {
                        const int zt = zm->GetZoneType(cx, cz);
                        if (zt != 0) {
                            lots.push_back({
                                cx, cz, cx + 1, cz + 1,
                                static_cast<std::uint8_t>(zt), 0, 0
                            });
                        }
                    }
                }
            }
            ser->Release();
        }

        cIGZUnknown* zdUnknown = city->GetComponent(sc4::CityComponent::ZoneDeveloper);
        void* zdRaw = nullptr;
        if (zdUnknown && zdUnknown->QueryInterface(0xe4fda3d4, &zdRaw) && zdRaw) {
            auto* ser = static_cast<cIGZSerializable*>(zdRaw);
            if (ser->GetGZCLSID() == sc4::cSC4ZoneDeveloper::kZoneDeveloperClassId) {
                auto* zd = static_cast<sc4::cSC4ZoneDeveloper*>(ser);
                for (const sc4::cSC4Lot* lot : zd->Lots()) {
                    if (!lot) continue;
                    int lx = 0, lz = 0;
                    std::uint8_t sx = 0, sz = 0;
                    lot->GetLocation(lx, lz);
                    lot->GetSize(sx, sz);
                    lots.push_back({
                        lx, lz, lx + static_cast<int>(sx), lz + static_cast<int>(sz),
                        lot->GetZoneType(), lot->GetState(), lot->GetOccupantWealth()
                    });
                }
            }
            ser->Release();
        }

        // Collect placed buildings
        std::vector<native::RegionBuildingInfo> buildings;
        cIGZUnknown* omUnknown = city->GetComponent(sc4::CityComponent::OccupantManager);
        void* omRaw = nullptr;
        if (omUnknown && omUnknown->QueryInterface(sc4::kGZIID_cISC4OccupantManager, &omRaw) && omRaw) {
            auto* om = static_cast<sc4::cISC4OccupantManager*>(omRaw);
            const float lo[3] = {-1e6f, -1e6f, -1e6f};
            const float hi[3] = {1e6f, 1e6f, 1e6f};
            sc4::OccupantList list;
            om->GetOccupantsByBBox(list, lo, hi, sc4::kOccupantTypeBuilding, 0xffffffffu);
            for (sc4::cISC4Occupant* o : list) {
                if (!o) continue;
                void* bRaw = nullptr;
                if (!o->QueryInterface(sc4::kGZIID_cISC4BuildingOccupant, &bRaw) || !bRaw) continue;
                auto* b = static_cast<sc4::cISC4BuildingOccupant*>(bRaw);
                float minXyz[3] = {}, maxXyz[3] = {};
                o->GetBoundingBox(minXyz, maxXyz);
                const auto& profile = b->GetBuildingProfile();

                // Find corresponding lot zone type
                std::uint8_t lotZone = 0;
                for (const auto& lot : lots) {
                    if (minXyz[0] >= lot.minX * 16.0f - 8.0f && minXyz[0] <= lot.maxX * 16.0f + 8.0f &&
                        minXyz[2] >= lot.minZ * 16.0f - 8.0f && minXyz[2] <= lot.maxZ * 16.0f + 8.0f) {
                        lotZone = lot.zoneType;
                        break;
                    }
                }

                buildings.push_back({
                    minXyz[0], minXyz[1], minXyz[2],
                    maxXyz[0], maxXyz[1], maxXyz[2],
                    profile.purpose, profile.wealth, lotZone
                });
                b->Release();
            }
            om->ReleaseOccupantList(list);
            om->Release();
        }

        // Also check any buildings on lots (in case any were not yet indexed in OccupantManager)
        if (zdUnknown && zdUnknown->QueryInterface(0xe4fda3d4, &zdRaw) && zdRaw) {
            auto* ser = static_cast<cIGZSerializable*>(zdRaw);
            if (ser->GetGZCLSID() == sc4::cSC4ZoneDeveloper::kZoneDeveloperClassId) {
                auto* zd = static_cast<sc4::cSC4ZoneDeveloper*>(ser);
                for (const sc4::cSC4Lot* lot : zd->Lots()) {
                    if (!lot) continue;
                    cIGZUnknown* bUnknown = lot->GetBuilding();
                    if (!bUnknown) continue;
                    void* bRaw = nullptr;
                    if (bUnknown->QueryInterface(sc4::kGZIID_cISC4BuildingOccupant, &bRaw) && bRaw) {
                        auto* b = static_cast<sc4::cISC4BuildingOccupant*>(bRaw);
                        if (sc4::cISC4Occupant* occ = b->AsOccupant()) {
                            float minXyz[3] = {}, maxXyz[3] = {};
                            occ->GetBoundingBox(minXyz, maxXyz);
                            bool found = false;
                            for (auto& eb : buildings) {
                                if (std::abs(eb.minX - minXyz[0]) < 1.0f && std::abs(eb.minZ - minXyz[2]) < 1.0f) {
                                    if (eb.zoneType == 0) eb.zoneType = lot->GetZoneType();
                                    found = true;
                                    break;
                                }
                            }
                            if (!found) {
                                const auto& profile = b->GetBuildingProfile();
                                buildings.push_back({
                                    minXyz[0], minXyz[1], minXyz[2],
                                    maxXyz[0], maxXyz[1], maxXyz[2],
                                    profile.purpose, profile.wealth, lot->GetZoneType()
                                });
                            }
                        }
                        b->Release();
                    }
                }
            }
            ser->Release();
        }

        // Ensure lots like airports (11) or seaports (12) have visible buildings if none were indexed
        for (const auto& lot : lots) {
            bool hasBuilding = false;
            for (const auto& b : buildings) {
                if (b.minX >= lot.minX * 16.0f - 8.0f && b.maxX <= lot.maxX * 16.0f + 8.0f &&
                    b.minZ >= lot.minZ * 16.0f - 8.0f && b.maxZ <= lot.maxZ * 16.0f + 8.0f) {
                    hasBuilding = true;
                    break;
                }
            }
            if (!hasBuilding) {
                const float lx0 = static_cast<float>(lot.minX) * 16.0f;
                const float lz0 = static_cast<float>(lot.minZ) * 16.0f;
                const int cx = std::clamp(lot.minX, 0, static_cast<int>(vertsX - 1));
                const int cz = std::clamp(lot.minZ, 0, static_cast<int>(vertsZ - 1));
                const float groundY = std::max(terrain->GetSeaLevel(), altitudes[cz * vertsX + cx]);

                if (lot.zoneType == 12) { // Seaport warehouse
                    buildings.push_back({
                        lx0 + 6.0f, groundY, lz0 + 6.0f,
                        lx0 + 26.0f, groundY + 8.0f, lz0 + 20.0f,
                        0, 2, 12
                    });
                }
            }
        }

        // Collect trees / flora
        std::vector<native::RegionFloraInfo> flora;
        if (omUnknown && omUnknown->QueryInterface(sc4::kGZIID_cISC4OccupantManager, &omRaw) && omRaw) {
            auto* om = static_cast<sc4::cISC4OccupantManager*>(omRaw);
            const float lo[3] = {-1e6f, -1e6f, -1e6f};
            const float hi[3] = {1e6f, 1e6f, 1e6f};
            sc4::OccupantList list;
            om->GetOccupantsByBBox(list, lo, hi, sc4::kOccupantTypeFlora, 0xffffffffu);
            for (sc4::cISC4Occupant* o : list) {
                if (!o) continue;
                float pos[3] = {};
                o->GetPosition(pos);
                flora.push_back({pos[0], pos[1], pos[2]});
            }
            om->ReleaseOccupantList(list);
            om->Release();
        }

        const cGZPersistResourceKey colorKey{0x8a2482b9, 0x4a2482bb, 0};
        const cGZPersistResourceKey maskKey{0x8a2482b9, 0x4a2482bb, 2};

        // Always render fresh satellite thumbnail with buildings, lots, networks, flora
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint8_t> colorBgra, maskBgra, colorPng, maskPng;
        bool okColor = false, okMask = false;
        if (native::RenderRegionCityThumbnail(altitudes.data(), vertsX, vertsZ, terrain->GetSeaLevel(), w, h, colorBgra, maskBgra, false, &netCells, &buildings, &lots, &flora)) {
            if (native::EncodeBgraToPng(w, h, colorBgra, colorPng) && native::EncodeBgraToPng(w, h, maskBgra, maskPng)) {
                okColor = segment.WriteRecord(colorKey, colorPng.data(), static_cast<std::uint32_t>(colorPng.size()));
                okMask = segment.WriteRecord(maskKey, maskPng.data(), static_cast<std::uint32_t>(maskPng.size()));
            }
        }

        // Always render and write the transportation map thumbnails (instances 4 and 6) with network cells & lots
        std::uint32_t wT = 0, hT = 0;
        std::vector<std::uint8_t> colorTransBgra, maskTransBgra, colorTransPng, maskTransPng;
        if (native::RenderRegionCityThumbnail(altitudes.data(), vertsX, vertsZ, terrain->GetSeaLevel(), wT, hT, colorTransBgra, maskTransBgra, true, &netCells, nullptr, &lots, nullptr)) {
            if (native::EncodeBgraToPng(wT, hT, colorTransBgra, colorTransPng) && native::EncodeBgraToPng(wT, hT, maskTransBgra, maskTransPng)) {
                const cGZPersistResourceKey transColorKey{0x8a2482b9, 0x4a2482bb, 4};
                const cGZPersistResourceKey transMaskKey{0x8a2482b9, 0x4a2482bb, 6};
                segment.WriteRecord(transColorKey, colorTransPng.data(), static_cast<std::uint32_t>(colorTransPng.size()));
                segment.WriteRecord(transMaskKey, maskTransPng.data(), static_cast<std::uint32_t>(maskTransPng.size()));
            }
        }
        return okColor && okMask;
    }
    void PumpMessageServer2() override { if (cSC4App* app = BootApplication()) app->RunMessageServer2Pump(100, 500, 5000); }
    // cSC4City::SaveObliterated: the terrain (cSTETerrain::SaveObliterated) and then the flora simulator's slot 24 (flora.md
    // 10.3, save 0x006B2760)
    void SaveObliterated(cIGZPersistDBSegment* segment) override {
        if (sc4::cSTETerrain* terrain = CityTerrainComponent()) terrain->SaveObliterated(segment);
        SaveObliteratedFlora(segment);
    }
    bool FileExists(const cIGZString& path) override { return cRZFile::FileExists(path); }
    void PostMessage(cIGZMessage2* message) override { if (SL::spMS2) SL::spMS2->MessagePost(message, false); }   // SL::spMS2 slot 0x20
    void SendMessage(cIGZMessage2* message) override { if (SL::spMS2) SL::spMS2->MessageSend(message); }          // slot 0x18
    // slot 0x18 / 0x20 of each component (NativeCityComponents.cpp)
    void InitComponent(sc4::CityComponent component, cIGZUnknown* object) override { RunCityComponentLifecycle(component, object, true); }
    void ShutdownComponent(sc4::CityComponent component, cIGZUnknown* object) override { RunCityComponentLifecycle(component, object, false); }
    // A destroyed city is no longer the host's (a load that failed releases its half-read city; later teardown asks HostCity()).
    // cSC4City::CreateCityComponents (i386 0x0048a8.., after the occupant manager's CreateInstance): a newly made occupant
    // manager learns the city's size (vslot 0x14 SetCitySize(sizeX, sizeZ)); a loaded one read its own. Without it its cell
    // queries cover no cells (the model maker finds no occupants in a city built from nothing).
    void OnComponentCreated(sc4::CityComponent component, cIGZUnknown* object, float sizeX, float sizeZ) override {
        if (component != sc4::CityComponent::OccupantManager || !object) return;
        void* raw = nullptr;
        if (!object->QueryInterface(sc4::kGZIID_cISC4OccupantManager, &raw) || !raw) return;
        auto* manager = static_cast<sc4::cISC4OccupantManager*>(raw);
        manager->SetCitySize(sizeX, sizeZ);
        manager->Release();
    }
    // cSC4City::Shutdown begins with SL::OnCityShutdown (i386 0x0048a4ac: the city's services leave the locator) and the
    // destructor ends with SL::OnCityDestroy (SL::spCity goes).
    void OnCityShuttingDown() override { SL::OnCityShutdown(); }
    void OnCityDestroyed(cISC4City* city) override {
        SL::OnCityDestroy(city);
        if (g_hostCity == city) g_hostCity = nullptr;
        ForgetTerrainHostCity(city);
    }
    // cSC4City::Init has created and initialised the components: the locator's OnCityCreate / OnCityInit.
    void OnCityInitialized() override {
        BindCityServices(g_hostCity);
        ReportCityWiring();
    }
    // SetEstablished: the simulator's SetCityEstablished (vslot 0x108) switches the agents of an established city on.
    void OnEstablishedChanged(bool established) override {
        sc4::cSC4City* city = HostCity();
        cIGZUnknown* object = city ? city->GetComponent(sc4::CityComponent::Simulator) : nullptr;
        void* raw = nullptr;
        if (!object || !object->QueryInterface(0xe4fda3d4, &raw) || !raw) return;
        auto* serializable = static_cast<cIGZSerializable*>(raw);
        if (serializable->GetGZCLSID() == sc4::kGZCLSID_cSC4Simulator) static_cast<sc4::cSC4Simulator*>(serializable)->SetCityEstablished(established);
        serializable->Release();
    }
};

// Every serialized object of a city file is created from its class id, as the game's serializer does through GZCOM
// (cSC4COMSerializer::OnGetGZSerializable -> GZCOM()->CreateInstance(classId, cIGZSerializable)). The probe goes
// through the generated GZCOM creator table (gz/GZCOM.h); classes whose creator is not linked or not recovered come
// back null and are listed, so the output names the next class LoadCity needs.
struct Factory final : sc4::ISerializableFactory {
    cIGZSerializable* CreateSerializable(std::uint32_t classId) override {
        if (classId == 0x8990c372) {                        // cSC4City: the probe's own host
            auto* city = new sc4::cSC4City(&host);
            city->AddRef();
            g_hostCity = city;
            SetTerrainHostCity(city);
            return city;
        }
        // Classes the decompilation kept as plain C++ (no cIGZUnknown base) have a GZCOM creator that returns a raw
        // object, which is not a COM pointer; the probe's wrapper takes priority for those.
        if (cIGZSerializable* wrapped = CreateCityProbeSerializable(classId)) return wrapped;
        if (cIGZSerializable* aircraft = NativeCreateAircraftSerializable(classId)) return aircraft;   // the helicopter, airplane and aircraft classes
        if (cIGZSerializable* boats = NativeCreateWatercraftSerializable(classId)) return boats;      // the watercraft manager and the boat
        for (auto create : {CreateCityProbeSerializable2, CreateCityProbeSerializable3, CreateCityProbeSerializable4, CreateCityProbeSerializable5, CreateCityProbeSerializable6, CreateCityProbeSerializable7, CreateCityProbeSerializable8})
            if (cIGZSerializable* wrapped = create(classId)) return wrapped;
        const gzcom::ClassFactoryInfo* info = gzcom::FindClassFactory(classId);
        void* object = info && info->create ? info->create() : nullptr;
        cIGZSerializable* serializable = nullptr;
        if (object) {
            auto* unknown = static_cast<cIGZUnknown*>(object);   // the creators hand out the primary (cIGZUnknown) pointer
            unknown->AddRef();
            if (!unknown->QueryInterface(sc4::kGZIID_cIGZSerializable, reinterpret_cast<void**>(&serializable))) serializable = nullptr;
            unknown->Release();
        }
        if (!serializable && missing.insert(classId).second)
            std::printf("  class %08x %s: %s\n", classId, info ? info->className : "(not in the GZCOM table)",
                        !info ? "unknown id" : object ? "no cIGZSerializable" : "creator returns null");
        return serializable;
    }
    CityHost host;
    std::set<std::uint32_t> missing;
};

cIGZUnknown* CityHost::CreateComponent(std::uint32_t classId, std::uint32_t iid) {
    // The serialization factory knows every class the city can hold, including the wrappers for the classes that are plain C++.
    if (classId == 0 || !g_serFactory) return nullptr;
    cIGZSerializable* serializable = g_serFactory->CreateSerializable(classId);
    cIGZUnknown* result = nullptr;
    if (serializable) {
        void* raw = nullptr;
        if (serializable->QueryInterface(iid, &raw) && raw) {
            result = static_cast<cIGZUnknown*>(raw);   // one reference
        } else {
            // The classes the decompilation kept as plain C++ answer only their serializable view; the loaded components of the city are
            // held the same way (every user asks the component for iid 0xe4fda3d4 and checks the class id).
            serializable->AddRef();
            result = static_cast<cIGZUnknown*>(static_cast<cIGZSerializable*>(serializable));
        }
        serializable->Release();
    }
    if (!result) {   // not a serializable class: the raw GZCOM creator, which hands out the primary cIGZUnknown pointer
        const gzcom::ClassFactoryInfo* info = gzcom::FindClassFactory(classId);
        void* object = info && info->create ? info->create() : nullptr;
        if (object) {
            auto* unknown = static_cast<cIGZUnknown*>(object);
            unknown->AddRef();
            void* raw = nullptr;
            if (unknown->QueryInterface(iid, &raw) && raw) result = static_cast<cIGZUnknown*>(raw);
            unknown->Release();
        }
    }
    // A component the serialization factory could not wrap (its class answers only its own interface, as the original's do) but the raw
    // creator made is not missing.
    if (result && g_missingClasses) g_missingClasses->erase(classId);
    std::printf("city: create component class %08x iid %08x: %s\n", classId, iid, result ? "ok" : "no creator");
    return result;
}

}  // namespace

namespace {
CityScreenCallbacks g_screens;
}

void SetCityScreenCallbacks(CityScreenCallbacks callbacks) { g_screens = std::move(callbacks); }

// Exemplars (type 0x6534284a) and cohorts: the resource manager needs the recovered factories to build them from the packages.
// The game registers them at start-up; the region screen's dialogs read tuning exemplars before any city exists. Once only.
void RegisterExemplarFactories() {
    static bool registered = false;
    if (registered || !SL::spRM) return;
    registered = true;
    static sc4::cSCResExemplarFactory exemplarFactory;
    static sc4::cSCResExemplarCohortFactory cohortFactory;
    exemplarFactory.AddRef();
    cohortFactory.AddRef();
    SL::spRM->RegisterObjectFactory(0x453429b3, sc4::kResourceTypeExemplar, &exemplarFactory);
    SL::spRM->RegisterObjectFactory(0x053429c8, sc4::kResourceTypeCohort, &cohortFactory);
}

namespace {
// cSC4City::Init subscribes the city to the save-started message 0x26c63343 (with its name/size/established commands); its
// DoMessage then writes the region view thumbnails into the new file (segment = void1, the final path = void3, data4 = the
// alternate flag). The port's city is no message target, so this one stands in for that case.
constexpr std::uint32_t kMessageSaveStarted = 0x26c63343;
class CitySaveTarget final : public cIGZMessageTarget2 {
public:
    bool QueryInterface(std::uint32_t iid, void** out) override {
        if (iid != sc4::kGZIID_cIGZMessageTarget2 && iid != 1) return false;
        *out = static_cast<cIGZMessageTarget2*>(this);
        return true;
    }
    std::uint32_t AddRef() override { return 1; }
    std::uint32_t Release() override { return 1; }
    bool DoMessage(cIGZMessage2* message) override {
        if (!message || message->GetType() != kMessageSaveStarted) return true;
        auto* standard = static_cast<cIGZMessage2Standard*>(message);
        auto* segment = static_cast<cIGZPersistDBSegment*>(standard->GetVoid1());
        auto* path = static_cast<cIGZString*>(standard->GetVoid3());
        if (std::getenv("SC4_DEBUG")) {
            std::printf("save: thumbnails for %s (city %p)\n", path ? path->ToChar() : "?", static_cast<void*>(HostCity()));
            PrintOccupantCensus(HostCity(), "save: occupants");
        }
        if (sc4::cSC4City* city = HostCity(); city && segment && path) city->WriteRegionViewThumbnail(*segment, *path, standard->GetData4() != 0);
        return true;
    }
} g_citySave;
}  // namespace

namespace {
static CityHost g_cityHost;
static Factory g_factory;
}  // namespace

void EnsureCityHooksInstalled(cSC4App& app) {
    static bool installed = false;
    if (installed) return;
    installed = true;
    sc4::SetSerializableFactory(&g_factory);
    g_serFactory = &g_factory;
    g_missingClasses = &g_factory.missing;
    auto& hooks = app.CityHooks();
    hooks.createCity = []() -> cISC4City* { auto* city = new sc4::cSC4City(&g_cityHost); city->AddRef(); g_hostCity = city; SetTerrainHostCity(city); return city; };
    hooks.createCitySegment = []() -> cIGZPersistDBSegment* {
        auto* segment = new sc4::cSC4DBSegment();
        segment->AddRef();
        return segment->AsIGZPersistDBSegment();
    };
    hooks.readLoadSaveVersion = [](cIGZPersistDBSegment* segment) { return sc4::SC4ReadAppLoadSaveVersion(segment); };
    hooks.writeLoadSaveVersion = [](cIGZPersistDBSegment* segment) { return sc4::SC4WriteAppLoadSaveVersion(segment); };
    hooks.writeRegionalCity = [](cIGZPersistDBSegment* segment, cISC4RegionalCity* city) { return sc4::SC4WriteRegionalCity(segment, city); };
    // SaveCity's last step (i386 SaveCity: SL::spNeighborsSim vslot 0x50 GetAdjacentCities(list, true), then each city's
    // SC4WriteRegionalCity(path, city)): the neighbors' records, with the connection changes queued for them, go into their files.
    hooks.connectedCities = [](std::vector<cISC4RegionalCity*>& out) {
        out.clear();
        sc4::cSC4NeighborsSimulator* neighbors = native::CityNeighborsSimulator();
        if (!neighbors) return;
        std::list<cRZAutoRefCount<cISC4RegionalCity>> cities;
        neighbors->GetAdjacentCities(cities, true);
        for (auto& city : cities) if (city.get()) out.push_back(city.get());   // the region keeps them alive
    };
    hooks.writeRegionalCityFile = [](const cRZString& path, cISC4RegionalCity* city) {
        const bool ok = sc4::SC4WriteRegionalCity(path, city);
        if (std::getenv("SC4_DEBUG")) std::printf("save: neighbor record %s %s\n", path.ToChar(), ok ? "written" : "FAILED");
        return ok;
    };
    hooks.readRegionalCity = [](cIGZPersistDBSegment* segment, cRZAutoRefCount<cISC4RegionalCity>& out) { return sc4::SC4ReadRegionalCity(segment, out); };
    // SC4CreateSavePathForCity (0x1001e98a4 -> 0x1001e9aa9): "City - <name>.sc4", sanitised, resolved in the current region's
    // directory (natively the directory the open city was read from), " (n)" appended while another city's file holds the name.
    hooks.createSavePathForCity = [](const cRZString& cityName, std::uint32_t, cRZString& out) {
        out = cRZString("");
        cRZString current;
        if (g_hostCity) g_hostCity->GetCitySaveFilePath(current);
        std::string currentPath = current.ToChar();
        std::size_t slash = currentPath.rfind('/');
        std::string directory;
        if (slash != std::string::npos) {
            directory = currentPath.substr(0, slash + 1);
        } else if (cSC4App* bootApp = BootApplication()) {
            if (cISC4Region* region = bootApp->GetNation() ? bootApp->GetNation()->GetActiveRegion() : nullptr) {
                if (cIGZString* dirName = region->GetDirectoryName(); dirName && dirName->Strlen() != 0) {
                    directory = std::string(cSC4Nation::msRegionDirectory.ToChar()) + dirName->ToChar();
                    if (!directory.empty() && directory.back() != '/') directory.push_back('/');
                }
            }
        }
        if (directory.empty()) { out = current; return; }
        // The city's own file already carries its name ("City - <name>.sc4" or "City - <name> (n).sc4"): it is kept.
        // Only a renamed city moves to a new file.
        if (slash != std::string::npos) {
            cRZString ownName;
            sc4::SC4SanitizeFileName(cRZString((std::string("City - ") + cityName.ToChar()).c_str()), ownName);
            const std::string stem = ownName.ToChar(), file = currentPath.substr(slash + 1);
            if (file.size() > stem.size() + 4 && file.compare(0, stem.size(), stem) == 0 && file.compare(file.size() - 4, 4, ".sc4") == 0) {
                const std::string rest = file.substr(stem.size(), file.size() - 4 - stem.size());
                const bool numbered = rest.size() > 3 && rest.compare(0, 2, " (") == 0 && rest.back() == ')' &&
                                      rest.find_first_not_of("0123456789", 2) == rest.size() - 1;
                if (rest.empty() || numbered) { out = current; return; }
            }
        }
        for (unsigned copy = 1;; ++copy) {
            std::string name = std::string("City - ") + cityName.ToChar();
            if (copy > 1) name += " (" + std::to_string(copy) + ")";
            name += ".sc4";
            cRZString sanitized;
            sc4::SC4SanitizeFileName(cRZString(name.c_str()), sanitized);
            const std::string candidate = directory + sanitized.ToChar();
            if (candidate == currentPath || !std::filesystem::exists(candidate)) { out = cRZString(candidate.c_str()); return; }
        }
    };
    hooks.notify = [](const std::string& title, const std::string& text) { std::printf("notify: %s - %s\n", title.c_str(), text.c_str()); };
    hooks.loadText = [](std::uint32_t group, std::uint32_t instance) {
        cRZString text;
        return LoadLocalizedString(group, instance, text) ? std::string(text.ToChar()) : std::string();
    };
    hooks.busy = [](bool) {};
    hooks.flushGraphics = [] {};
    hooks.destroyCurrentScreen = [] { if (g_screens.destroyCurrentScreen) g_screens.destroyCurrentScreen(); };
    hooks.createCityScreen = [] { if (g_screens.createCityScreen) g_screens.createCityScreen(); };
    hooks.createRegionScreen = [] { if (g_screens.createRegionScreen) g_screens.createRegionScreen(); };
    static bool subscribed = false;
    if (std::getenv("SC4_DEBUG")) std::printf("save: message server %p\n", static_cast<void*>(SL::spMS2));
    if (!subscribed && SL::spMS2) subscribed = SL::spMS2->AddNotification(&g_citySave, kMessageSaveStarted);
    RegisterExemplarFactories();
    InstallStubHosts();
    InstallAdvisorHosts();              // the advisor system, advisors, advices and the scripts' advice API
    InstallCityProbeBindings();
    InstallNativeSimHosts();            // land value (more simulators move off the probe bindings here)
    InstallLotConstructionHosts();      // the lot developer's terrain host and construction services
    InstallPropHosts();                 // the prop catalogue and the props' occupant manager
    InstallBuildingDevelopmentHost();   // the real hosts replace the generated stubs before the components Init
    InstallGrowthDeveloperHost();
    InstallTractDeveloperHost();
    InstallDemandSimulatorHost();
    InstallLotConfigurationHosts();
    InstallMiniMapHost();               // the corner minimap's terrain, zones, networks and camera
}

bool NewCityFile(cSC4App& app, cRZAutoRefCount<cISC4RegionalCity>* holder, bool headless) {
    EnsureCityHooksInstalled(app);
    ForgetLotSerializables();
    struct ScreenGuard {
        sc4::AppCityHooks& hooks;
        bool active;
        std::function<void()> savedDestroy, savedCreateCity, savedCreateRegion;
        ScreenGuard(sc4::AppCityHooks& h, bool on)
            : hooks(h), active(on), savedDestroy(h.destroyCurrentScreen), savedCreateCity(h.createCityScreen), savedCreateRegion(h.createRegionScreen) {
            if (active) {
                hooks.destroyCurrentScreen = nullptr;
                hooks.createCityScreen = nullptr;
                hooks.createRegionScreen = nullptr;
            }
        }
        ~ScreenGuard() {
            if (active) {
                hooks.destroyCurrentScreen = std::move(savedDestroy);
                hooks.createCityScreen = std::move(savedCreateCity);
                hooks.createRegionScreen = std::move(savedCreateRegion);
            }
        }
    } guard(app.CityHooks(), headless);
    const bool created = app.RequestNewCity(holder);
    if (created && !headless) WeatherPostCityInit();
    std::printf("city: new city %s\n", created ? "created" : "FAILED");
    return created;
}

bool LoadCityFile(cSC4App& app, const std::string& path, cRZAutoRefCount<cISC4RegionalCity>* holder) {
    EnsureCityHooksInstalled(app);
    ForgetLotSerializables();
    const bool loaded = app.LoadCity(cRZString(path.c_str()), holder);
    // the weather simulator's catch-up ran on the city's "init done" message (0x26d31ec1) during the load: report it
    if (loaded) WeatherPostCityInit();
    // SC4_ROUNDTRIP=1 (dev switch, sandboxed tests only): the first city opened is saved over its own file at once and the
    // saved file is opened again, so one headless run shows whether every class reads back what it wrote.
    static bool roundTripDone = false;
    if (loaded && !roundTripDone && std::getenv("SC4_ROUNDTRIP")) {
        roundTripDone = true;
        const bool saved = app.SaveCity(false);
        cRZString savedPath;
        if (sc4::cSC4City* city = HostCity()) city->GetCitySaveFilePath(savedPath);
        std::printf("roundtrip: save %s -> %s\n", saved ? "ok" : "FAILED", savedPath.ToChar());
        std::fflush(stdout);
        if (saved) {
            // The region step between two cities: the old city closes and its queued messages (the occupant removals of the
            // teardown) drain before the next city subscribes, as the region screen's frames drain them in play.
            app.CloseCity();
            if (SL::spMS2)
                for (int i = 0; i < 16 && SL::spMS2->GetMessageQueueSize() != 0; ++i) SL::spMS2->OnTick(0);
            const bool reloaded = LoadCityFile(app, savedPath.ToChar(), holder);
            std::printf("roundtrip: reload %s\n", reloaded ? "ok" : "FAILED");
            return reloaded;
        }
    }
    std::printf("city: %s %s (%zu classes missing)\n", path.c_str(), loaded ? "loaded" : "FAILED", g_factory.missing.size());
    return loaded;
}

// The city being loaded or played (the one cSC4City::Init runs on, before the application publishes it).
sc4::cSC4City* HostCity() { return dynamic_cast<sc4::cSC4City*>(g_hostCity); }

// A new object of a city class (the serializer's factory: GZCOM creators plus the wrappers of the plain classes); one reference.
cIGZSerializable* NativeCreateSerializable(std::uint32_t classId) { return g_serFactory && classId ? g_serFactory->CreateSerializable(classId) : nullptr; }

}  // namespace native
