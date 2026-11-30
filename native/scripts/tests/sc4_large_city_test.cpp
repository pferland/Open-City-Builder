// Phase 2 integration & regression tests for XL (512x512, 8x8) and XXL (1024x1024, 16x16) cities:
// - cSC4City geometry classification and DBSegment save/load at 512x512 and 1024x1024
// - cSC4Lot and cSC4LotBaseTextureOccupant 16-bit coords at (450, 450) and (900, 900) + conditional v8/v9 & v2/v3
// - cSC4Occupant (v4/v6) and dynamic cSC4OccupantManager grid (256x256 and 384x384 world cells) round-trip
// - cSC4PathFinder, cSC4CompressedRouteReader, and cSC4WaterPathFinder above cell 255
// - cSC4TrafficSimulator dynamic switch/connection tables, edge densities, potholes, tunnels, and v41/v42 serialization
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

#include "gz/cIGZInitShutdown.h"
#include "rz/PortMemoryStreams.h"
#include "rz/cRZMessage2Standard.h"
#include "rz/cRZRandom.h"
#include "rz/cRZString.h"
#include "sc4/AutoRecord.h"
#include "sc4/CompressedRouteReader.h"
#include "sc4/DBSegment.h"
#include "sc4/Lot.h"
#include "sc4/LotBaseTextureOccupant.h"
#include "sc4/Occupant.h"
#include "sc4/OccupantManager.h"
#include "sc4/PathFinder.h"
#include "sc4/TrafficSimulator.h"
#include "sc4/WaterPathFinder.h"
#include "sc4/cSC4City.h"
#include "sc4/cSC4SimGrid.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

using namespace sc4;

namespace {

// ---- occupant ---------------------------------------------------------------------------------------------

class TestBoxOccupant final : public cSC4Occupant {
public:
    TestBoxOccupant() = default;
    TestBoxOccupant(float x0, float z0, float x1, float z1, std::uint32_t t = 0x77770001u)
        : x0_(x0), z0_(z0), x1_(x1), z1_(z1) {
        type_ = t;
    }
    void GetBoundingBox(float* lo, float* hi) override {
        lo[0] = x0_; lo[1] = 0.0f; lo[2] = z0_;
        hi[0] = x1_; hi[1] = 10.0f; hi[2] = z1_;
    }
    void MoveBy(float dx, float dz) { x0_ += dx; x1_ += dx; z0_ += dz; z1_ += dz; }
    bool Write(cIGZOStream& stream) const override {
        if (!cSC4Occupant::Write(stream)) return false;
        stream.SetFloat32(x0_); stream.SetFloat32(z0_);
        stream.SetFloat32(x1_); stream.SetFloat32(z1_);
        return !stream.GetError();
    }
    bool Read(cIGZIStream& stream) override {
        if (!cSC4Occupant::Read(stream)) return false;
        stream.GetFloat32(x0_); stream.GetFloat32(z0_);
        stream.GetFloat32(x1_); stream.GetFloat32(z1_);
        return !stream.GetError();
    }
    std::uint32_t GetGZCLSID() const override { return 0x77770002u; }
    float x0_ = 0.0f, z0_ = 0.0f, x1_ = 0.0f, z1_ = 0.0f;
};

// ---- city stub & host -------------------------------------------------------------------------------------

class CityComponentStub final : public cIGZSerializable, public cIGZInitShutdown {
public:
    explicit CityComponentStub(std::uint32_t clsid) : clsid_(clsid) {}
    bool QueryInterface(std::uint32_t iid, void** out) override {
        if (iid == kGZIID_cIGZInitShutdown) *out = static_cast<cIGZInitShutdown*>(this);
        else *out = static_cast<cIGZSerializable*>(this);
        AddRef();
        return true;
    }
    std::uint32_t AddRef() override { return ++refs_; }
    std::uint32_t Release() override {
        if (--refs_ == 0) {
            delete this;
            return 0;
        }
        return refs_;
    }
    bool Write(cIGZOStream& s) const override { return s.SetUint32(clsid_); }
    bool Read(cIGZIStream& s) override { std::uint32_t v = 0; return s.GetUint32(v); }
    std::uint32_t GetGZCLSID() const override { return clsid_; }
    bool Init() override { return true; }
    bool Shutdown() override { return true; }
private:
    std::uint32_t clsid_;
    std::uint32_t refs_ = 0;
};

class LargeCityHost final : public ICityHost, public ISerializableFactory {
public:
    std::uint32_t CreateCitySerialNumber() override { return 0x450900u; }
    void GetCurrentLanguageAndCountry(int& l, int& c) override { l = 1; c = 1; }
    cIGZUnknown* CreateComponent(std::uint32_t classId, std::uint32_t) override {
        auto* s = new CityComponentStub(classId);
        s->AddRef();
        return static_cast<cIGZSerializable*>(s);
    }
    void PostMessage(cIGZMessage2*) override {}
    void SendMessage(cIGZMessage2*) override {}
    std::uint32_t GetSimulatorDate() override { return 0x1000u; }
    void OnComponentCreated(CityComponent, cIGZUnknown*, float, float) override {}
    void LoadDefaultCityName(cIGZString& n) override { n.AssignFromCString("MegaCity"); }
    void SaveCheatCodeState(std::vector<char>& out) override { out.clear(); }
    void LoadCheatCodeState(const void*, std::uint32_t) override {}
    cIGZSerializable* CreateSerializable(std::uint32_t classId) override {
        if (classId == 0x77770002u) {
            auto* occ = new TestBoxOccupant();
            occ->AddRef();
            return occ;
        }
        auto* s = new CityComponentStub(classId);
        s->AddRef();
        return s;
    }
};

// ---- pathfinder & water pathfinder hosts -------------------------------------------------------------------

struct LargePathHost final : IPathFinderHost {
    int width = 1024, depth = 1024;
    struct Edge { int x = 0, z = 0; std::uint16_t conn = 0; };
    std::vector<Edge> roads;
    std::pair<int, int> destCell{900, 900};

    int CityWidthInCells() override { return width; }
    int CityDepthInCells() override { return depth; }
    float TripScaleForDisplay() override { return 1.0f; }
    std::uint32_t TripCapacityLimit() override { return 0; }
    std::uint32_t UsedTripCapacity(sc4::cISCPropertyHolder*, std::uint32_t) override { return 0; }
    bool NeighborConnectionCost(int, int, float& c) override { c = 0.0f; return true; }

    std::uint16_t Connections(int t, int x, int z) override {
        if (t != 1) return 0;
        for (const auto& e : roads)
            if (e.x == x && e.z == z) return e.conn;
        return 0;
    }
    bool CellNetwork(int n, int x, int z, float& inverse, std::uint8_t& type, float& extra) override {
        if (n != 1) return false;
        for (const auto& e : roads) {
            if (e.x == x && e.z == z) {
                inverse = 0.001f; type = 0; extra = 0.0f;
                return true;
            }
        }
        return false;
    }
    std::uint8_t Wormhole(int x, int z) override {
        return (x == 452 && z == 450) ? 4 : 0;   // ferry departure warp from (452, 450) -> (899, 900)
    }
    void FerryHops(int x, int z, int, std::vector<FerryHop>& out) override {
        out.clear();
        if (x == 452 && z == 450) {
            out.push_back(FerryHop{899, 900, 0, 0, 1.0f, false});
        }
    }
    std::uint8_t DestinationByte(int x, int z) override {
        return (x == destCell.first && z == destCell.second) ? 1 : 0;
    }
    std::uint32_t FreeDestinations(int k) override { return k == 0 ? 1 : 0; }
    bool LotAtCell(int x, int z, SC4RectInt32& rect, sc4::cISCPropertyHolder*& holder) override {
        static cSCPropertyHolder dummy;
        if (x == destCell.first && z == destCell.second) {
            rect = {destCell.first, destCell.second, destCell.first, destCell.second};
            holder = &dummy;
            return true;
        }
        holder = nullptr;
        return false;
    }
    std::uint32_t MaxTripCapacity(sc4::cISCPropertyHolder*, std::uint32_t) override { return 10; }
    float InverseMaxSpeed(int t, int) override { return t == 1 ? 0.5f : 3.4028235e38f; }
    bool AffectedByTraffic(int) override { return false; }
};

struct LargeSimGridCity final : ISimGridCity {
    LargeSimGridCity() = default;
    LargeSimGridCity(int x, int z) : cellsX(x), cellsZ(z) {}
    int cellsX = 1024, cellsZ = 1024;
    std::int32_t CitySizeXInCells() const override { return cellsX; }
    std::int32_t CitySizeZInCells() const override { return cellsZ; }
    float CellSizeXMeters() const override { return 16.0f; }
    float CellSizeZMeters() const override { return 16.0f; }
};

struct LargeWaterHost final : IWaterPathFinderHost {
    int width = 1024, depth = 1024;
    void CityCellCount(int& x, int& z) override { x = width; z = depth; }
    bool IsNavigable(int x, int z) override { return x >= 895 && x <= 902 && z >= 898 && z <= 902; }
    float WaterDepthForCell(int, int) override { return 20.0f; }
    std::uint16_t BodyOfWater(int x, int z) override { return IsNavigable(x, z) ? 1 : 0; }
    bool CellHasWater(int x, int z) override { return IsNavigable(x, z); }
    bool OccupantCells(void*, int&, int&, int&, int&) override { return false; }
    void AddNotification(cIGZMessageTarget2*, std::uint32_t) override {}
    void RemoveNotification(cIGZMessageTarget2*, std::uint32_t) override {}
};

// ---- traffic simulator stub host --------------------------------------------------------------------------

struct LargeTrafficHost final : ITrafficHost {
    int cellsX = 1024, cellsZ = 1024;
    void CityCellCount(int& x, int& z) override { x = cellsX; z = cellsZ; }
    void PostMessage(std::uint32_t) override {}
    void PostPotholeMessage(int, int, bool) override {}
    void SetRoadBudgetExpense(int, int) override {}
    void SetMassTransitBudgetExpense(int, int) override {}
    float MassTransitFundingFraction() override { return 1.0f; }
    float CityCellSize() override { return 16.0f; }
    bool IsRightHandTraffic() override { return true; }
    short DemandGridValue(std::uint32_t, int, int) override { return 0; }
    void ActiveOrdinanceStrategyAdjustments(std::vector<std::vector<std::int32_t>>& out) override { out.clear(); }
    ITrafficLot* LotAt(int, int, int) override { return nullptr; }
    void* NeighborFindConnection(int, int, int) override { return nullptr; }
    void* NeighborFindConnectionOnOtherSide(void*) override { return nullptr; }
    void NeighborGetAllConnections(std::vector<void*>& out) override { out.clear(); }
    void NeighborGetConnectedCities(std::vector<void*>& out) override { out.clear(); }
    sc4::cISCPropertyHolder* NeighborConnectionProperties(void*) override { return nullptr; }
    void NeighborConnectionCell(void*, int& x, int& z) override { x = z = 0; }
    void* NeighborConnectionCity(void*) override { return nullptr; }
    bool NeighborCityEstablished(void*) override { return false; }
    void NeighborCityRegionCell(void*, int& x, int& z) override { x = z = 0; }
    int NeighborCityExtrapolatedPopulation(void*, std::uint32_t) override { return 0; }
    int RegionDemandTotal(std::uint32_t) override { return 0; }
    SC4RectInt32 TrafficSourceStartRect(void*) override { return SC4RectInt32{}; }
};

}  // namespace

int main() {
    // 1. cSC4City geometry & classification + DBSegment save/load for 512x512 (XL) and 1024x1024 (XXL).
    {
        LargeCityHost host;
        {
            cSC4City c64(&host), c128(&host), c256(&host), c512(&host), c1024(&host);
            CHECK(c64.SetSize(64 * 16.0f, 64 * 16.0f) && c64.GetCitySizeType() == cSC4City::kSizeSmall && c64.GetCitySizeCode() == 0);
            CHECK(c128.SetSize(128 * 16.0f, 128 * 16.0f) && c128.GetCitySizeType() == cSC4City::kSizeMedium && c128.GetCitySizeCode() == 1);
            CHECK(c256.SetSize(256 * 16.0f, 256 * 16.0f) && c256.GetCitySizeType() == cSC4City::kSizeLarge && c256.GetCitySizeCode() == 2);
            CHECK(c512.SetSize(512 * 16.0f, 512 * 16.0f) && c512.GetCitySizeType() == cSC4City::kSizeXL && c512.GetCitySizeCode() == 3);
            CHECK(c1024.SetSize(1024 * 16.0f, 1024 * 16.0f) && c1024.GetCitySizeType() == cSC4City::kSizeXXL && c1024.GetCitySizeCode() == 4);
        }

        SetSerializableFactory(&host);
        for (const std::uint32_t cells : {512u, 1024u}) {
            const float meters = static_cast<float>(cells) * 16.0f;
            const std::string path = "/tmp/sc4_large_city_" + std::to_string(cells) + "_" +
                                     std::to_string(getpid()) + ".sc4";
            const cGZPersistResourceKey key{0xca63e2a3, 0x100u + cells, 0x200u};

            auto* city = new cSC4City(&host);
            city->AddRef();
            CHECK(city->SetSize(meters, meters));
            CHECK(city->CellCountX() == static_cast<int>(cells) && city->CellCountZ() == static_cast<int>(cells));
            CHECK(city->SizeX() == meters && city->SizeZ() == meters);
            CHECK(city->GetCitySizeType() == (cells == 512 ? cSC4City::kSizeXL : cSC4City::kSizeXXL));
            CHECK(city->Init());

            auto* seg = new cSC4DBSegment();
            seg->AddRef();
            seg->Init();
            cRZString p(path.c_str());
            seg->SetPath(p);
            CHECK(seg->Open(false, true));
            cISC4DBSegmentOStream* os = nullptr;
            CHECK(seg->OpenOStream(key, &os, true));
            CHECK(city->Write(*os));
            CHECK(seg->CloseOStream(os));
            os->Release();
            CHECK(seg->Close());
            seg->Release();
            city->Shutdown();
            city->Release();

            auto* readSeg = new cSC4DBSegment();
            readSeg->AddRef();
            readSeg->Init();
            readSeg->SetPath(p);
            CHECK(readSeg->Open(true, false));
            CHECK(readSeg->LoadClassObjects(0x48));
            cISC4DBSegmentIStream* is = nullptr;
            CHECK(readSeg->OpenIStream(key, &is));
            auto* loaded = new cSC4City(&host);
            loaded->AddRef();
            CHECK(loaded->Read(*is));
            CHECK(loaded->CellCountX() == static_cast<int>(cells) && loaded->CellCountZ() == static_cast<int>(cells));
            CHECK(loaded->SizeX() == meters && loaded->SizeZ() == meters);
            CHECK(loaded->GetCitySizeType() == (cells == 512 ? cSC4City::kSizeXL : cSC4City::kSizeXXL));
            readSeg->CloseIStream(is);
            is->Release();
            readSeg->Close();
            readSeg->Release();
            loaded->Release();
            unlink(path.c_str());
        }
        SetSerializableFactory(nullptr);
    }

    // 2. cSC4Lot and cSC4LotBaseTextureOccupant at (450, 450) and (900, 900) + vanilla v8/v2 compat.
    {
        SetLotHost(nullptr);
        cSC4Lot smallLot(10, 20, 2, 2, 0);
        PortMemoryOStream smallOut;
        CHECK(smallLot.Write(smallOut));
        CHECK(smallOut.bytes().size() >= 2 && smallOut.bytes()[0] == 8 && smallOut.bytes()[1] == 0);

        for (int coord : {450, 900}) {
            cSC4Lot bigLot(coord, coord, 3, 2, 0);
            int lx = 0, lz = 0;
            bigLot.GetLocation(lx, lz);
            CHECK(lx == coord + 2 && lz == coord);
            CHECK(bigLot.RectByte(0) == coord && bigLot.RectByte(1) == coord);
            CHECK(bigLot.RectByte(2) == coord + 2 && bigLot.RectByte(3) == coord + 1);
            PortMemoryOStream out;
            CHECK(bigLot.Write(out));
            CHECK(out.bytes().size() >= 2 && out.bytes()[0] == 9 && out.bytes()[1] == 0);
            PortMemoryIStream in(out.bytes().data(), out.bytes().size());
            cSC4Lot back;
            CHECK(back.Read(in));
            int bx = 0, bz = 0;
            back.GetLocation(bx, bz);
            CHECK(bx == coord + 2 && bz == coord);
            CHECK(back.RectByte(0) == coord && back.RectByte(3) == coord + 1);
        }

        // cSC4LotBaseTextureOccupant: v2 for <=255, v3 for (450,450) and (900,900)
        auto* smallTex = new cSC4LotBaseTextureOccupant();
        smallTex->AddRef();
        LotBaseTextureSpecification sSpec{};
        sSpec.textureId = 0x11110001u;
        sSpec.cellX = 10; sSpec.cellZ = 20; sSpec.alpha = 0xff;
        smallTex->SetTextureSpecification(&sSpec, 1, nullptr);
        PortMemoryOStream texSmallOut;
        CHECK(smallTex->Write(texSmallOut));
        CHECK(texSmallOut.bytes()[0] == 2 && texSmallOut.bytes()[1] == 0);
        smallTex->Release();

        for (std::uint16_t coord : {std::uint16_t{450}, std::uint16_t{900}}) {
            auto* wideTex = new cSC4LotBaseTextureOccupant();
            wideTex->AddRef();
            LotBaseTextureSpecification wSpec{};
            wSpec.textureId = 0x22220000u + coord;
            wSpec.cellX = coord; wSpec.cellZ = static_cast<std::uint16_t>(coord + 1); wSpec.alpha = 0xff;
            wideTex->SetTextureSpecification(&wSpec, 1, nullptr);
            PortMemoryOStream out;
            CHECK(wideTex->Write(out));
            CHECK(out.bytes()[0] == 3 && out.bytes()[1] == 0);
            PortMemoryIStream in(out.bytes().data(), out.bytes().size());
            auto* back = new cSC4LotBaseTextureOccupant();
            back->AddRef();
            CHECK(back->Read(in));
            std::vector<SC4PointInt> coveredCells;
            CHECK(back->GetCellCoverage(coveredCells, nullptr) == 1);
            CHECK(coveredCells[0].x == coord && coveredCells[0].z == coord + 1);
            wideTex->Release();
            back->Release();
        }
    }

    // 3. cSC4Occupant (v4/v6) and cSC4OccupantManager dynamic grid at 512x512 and 1024x1024.
    {
        LargeCityHost occHost;
        SetSerializableFactory(&occHost);

        // 512x512 (8192m -> world cells = 256)
        {
            auto* mgr512 = new cSC4OccupantManager();
            mgr512->AddRef();
            CHECK(mgr512->SetCitySize(8192.0f, 8192.0f));
            int wx = 0, wz = 0;
            mgr512->GetWorldCellCount(wx, wz);
            CHECK(wx == 256 && wz == 256);
            CHECK(mgr512->Init());
            auto* occ = new TestBoxOccupant(450 * 16.0f + 1.0f, 450 * 16.0f + 1.0f,
                                            450 * 16.0f + 15.0f, 450 * 16.0f + 15.0f);
            occ->AddRef();
            CHECK(mgr512->InsertOccupant(occ, 0));
            std::uint16_t b16[4]{};
            CHECK(occ->GetOccupantManagerBBox16(b16));
            CHECK(b16[0] == (450 / 4) + 0x40 && b16[1] == (450 / 4) + 0x40);
            int loCell[2] = {450, 450}, hiCell[2] = {450, 450};
            cISC4Occupant* found = nullptr;
            CHECK(mgr512->GetFirstOccupantByStandardCityCells(found, loCell, hiCell, 0x77770001u));
            CHECK(found == occ);
            if (found) found->Release();
            mgr512->Shutdown();
            mgr512->Release();
            occ->Release();
        }

        // 1024x1024 (16384m -> world cells = 384), coords (450,450) moved to (900,900) and serialized.
        {
            auto* mgr1024 = new cSC4OccupantManager();
            mgr1024->AddRef();
            CHECK(mgr1024->SetCitySize(16384.0f, 16384.0f));
            int wx = 0, wz = 0;
            mgr1024->GetWorldCellCount(wx, wz);
            CHECK(wx == 384 && wz == 384);
            CHECK(mgr1024->Init());

            auto* smallOcc = new TestBoxOccupant(10 * 16.0f + 1.0f, 10 * 16.0f + 1.0f,
                                                 10 * 16.0f + 15.0f, 10 * 16.0f + 15.0f, 0x77770003u);
            smallOcc->AddRef();
            CHECK(mgr1024->InsertOccupant(smallOcc, 0));
            PortMemoryOStream smallOccOut;
            CHECK(smallOcc->Write(smallOccOut));
            CHECK(smallOccOut.bytes().size() >= 2 && smallOccOut.bytes()[0] == 4 && smallOccOut.bytes()[1] == 0);

            auto* occ = new TestBoxOccupant(450 * 16.0f + 1.0f, 450 * 16.0f + 1.0f,
                                            450 * 16.0f + 15.0f, 450 * 16.0f + 15.0f);
            occ->AddRef();
            CHECK(mgr1024->InsertOccupant(occ, 0));
            occ->MoveBy((900 - 450) * 16.0f, (900 - 450) * 16.0f);
            CHECK(mgr1024->MoveOccupant(occ, false));
            std::uint16_t b16[4]{};
            CHECK(occ->GetOccupantManagerBBox16(b16));
            CHECK(b16[0] == (900 / 4) + 0x40 && b16[1] == (900 / 4) + 0x40);   // 289 (> 255)
            PortMemoryOStream wideOccOut;
            CHECK(occ->Write(wideOccOut));
            CHECK(wideOccOut.bytes().size() >= 2 && wideOccOut.bytes()[0] == 6 && wideOccOut.bytes()[1] == 0);

            const std::string mgrPath = "/tmp/sc4_large_mgr_" + std::to_string(getpid()) + ".sc4";
            const cGZPersistResourceKey mgrKey{0x77770010u, 1u, 1u};
            {
                auto* seg = new cSC4DBSegment();
                seg->AddRef();
                seg->Init();
                cRZString p(mgrPath.c_str());
                seg->SetPath(p);
                CHECK(seg->Open(false, true));
                cISC4DBSegmentOStream* os = nullptr;
                CHECK(seg->OpenOStream(mgrKey, &os, true));
                CHECK(mgr1024->Write(*os));
                CHECK(seg->CloseOStream(os));
                os->Release();
                CHECK(seg->Close());
                seg->Release();
            }

            auto* mgrLoaded = new cSC4OccupantManager();
            mgrLoaded->AddRef();
            {
                auto* seg = new cSC4DBSegment();
                seg->AddRef();
                seg->Init();
                cRZString p(mgrPath.c_str());
                seg->SetPath(p);
                CHECK(seg->Open(true, false));
                CHECK(seg->LoadClassObjects(0x48));
                cISC4DBSegmentIStream* is = nullptr;
                CHECK(seg->OpenIStream(mgrKey, &is));
                CHECK(mgrLoaded->Read(*is));
                seg->CloseIStream(is);
                is->Release();
                seg->Close();
                seg->Release();
            }
            unlink(mgrPath.c_str());
            mgrLoaded->GetWorldCellCount(wx, wz);
            CHECK(wx == 384 && wz == 384);
            CHECK(mgrLoaded->Init());
            int c900[2] = {900, 900};
            cISC4Occupant* loadedOcc = nullptr;
            CHECK(mgrLoaded->GetFirstOccupantByStandardCityCells(loadedOcc, c900, c900, 0x77770001u));
            CHECK(loadedOcc != nullptr);
            if (loadedOcc) {
                std::uint16_t lb[4]{};
                CHECK(loadedOcc->GetOccupantManagerBBox16(lb) && lb[0] == 289 && lb[1] == 289);
                loadedOcc->Release();
            }

            mgr1024->Shutdown();
            mgr1024->Release();
            mgrLoaded->Shutdown();
            mgrLoaded->Release();
            smallOcc->Release();
            occ->Release();
        }
        SetSerializableFactory(nullptr);
    }

    // 4. cSC4PathFinder + cSC4CompressedRouteReader + cSC4WaterPathFinder at (450, 450) and (900, 900).
    {
        // Vanilla 32-bit key compatibility + wide 64-bit key round-trip
        const std::uint64_t kSmall = MakeTripKey(200, 210, 2, 1, 0, false, false);
        CHECK((kSmall >> 32) == 0);
        std::uint8_t tt = 0; std::int16_t px = 0, pz = 0;
        ParseTripLocation(kSmall, tt, px, pz);
        CHECK(tt == 1 && px == 200 && pz == 210);

        const std::uint64_t k450 = MakeTripKey(450, 450, 2, 1, 0, false, false);
        ParseTripLocation(k450, tt, px, pz);
        CHECK(tt == 1 && px == 450 && pz == 450);

        const std::uint64_t k900Out = MakeTripKey(900, 900, 2, 1, 0, false, true);
        ParseTripLocation(k900Out, tt, px, pz);
        CHECK(tt == 1 && px == 901 && pz == 900);

        // Compressed route with steps around (450, 450) and ferry jump to (899, 900) -> (900, 900), ending at lot (901, 900)
        LargePathHost phost;
        phost.destCell = {901, 900};
        phost.roads = {
            {450, 450, 0x4444},   // can go east (bit 2 of every entry nibble)
            {451, 450, 0x4444},
            {452, 450, 0x4444},   // ferry departure cell
            {899, 900, 0x4444},
            {900, 900, 0x4444},
        };
        auto* pf = new cSC4PathFinder(&phost);
        pf->AddRef();
        pf->Init();
        pf->SetCityCells(1024, 1024);
        pf->SetTripDestinationFilter(0);
        pf->ClearAllDestinationFlags();
        pf->SetDestinationFlag(1);
        pf->SetTravelTypeFlag(1u << 1, true);
        pf->SetMaxTripLength(100.0f);
        pf->SetStartRect(SC4RectInt32{449, 450, 449, 450});
        std::deque<RouteData> route;
        pf->SetRouteInfo(&route);
        CHECK(pf->FindPath() == 1);
        int endX = 0, endZ = 0;
        pf->GetEndCell(endX, endZ);
        CHECK(endX == 901 && endZ == 900);
        CHECK(!route.empty() && route.front().x == 450 && route.back().x == 900 && route.back().z == 900);

        std::vector<std::uint8_t> compressed;
        std::uint32_t types = 0;
        pf->GetCompressedRoute(compressed, types);
        CHECK(!compressed.empty() && (compressed[0] & 0x80) != 0);

        cSC4CompressedRouteReader reader;
        reader.SetData(&compressed);
        std::vector<CompressedRouteCell> decoded;
        CompressedRouteCell step{};
        while (reader.GetNext(step)) decoded.push_back(step);
        CHECK(!decoded.empty() && decoded.front().x == 450 && decoded.front().z == 450);
        CHECK(!decoded.empty() && decoded.back().x == 900 && decoded.back().z == 900);
        pf->Shutdown();
        pf->Release();

        // WaterPathFinder across 895,900 -> 900,900
        LargeSimGridCity sgCity;
        SetSimGridCity(&sgCity);
        LargeWaterHost whost;
        auto* wpf = new cSC4WaterPathFinder(&whost);
        wpf->AddRef();
        CHECK(wpf->Init());
        cRZMessage2Standard initMsg;
        initMsg.SetType(kWaterPathMsgPostCityInit);
        wpf->DoMessage(&initMsg);
        std::int32_t cellCount = 0;
        std::vector<std::uint8_t> wRoute;
        CHECK(wpf->FindPath(895, 900, 900, 900, cellCount, &wRoute, nullptr));
        CHECK(cellCount == 6 && !wRoute.empty() && (wRoute[0] & 0x80) != 0);
        reader.SetData(&wRoute);
        decoded.clear();
        while (reader.GetNext(step)) decoded.push_back(step);
        CHECK(decoded.size() == 6 && decoded.front().x == 895 && decoded.front().z == 900);
        CHECK(decoded.size() == 6 && decoded.back().x == 900 && decoded.back().z == 900);
        wpf->Shutdown();
        wpf->Release();
    }

    // 5. cSC4TrafficSimulator at 512x512 and 1024x1024 + v41 vs v42 serialization.
    {
        LargeSimGridCity sgCity64{64, 64};
        SetSimGridCity(&sgCity64);
        LargeTrafficHost thost;
        thost.cellsX = thost.cellsZ = 64;
        cRZRandom randGen(12345);
        cSC4TrafficSimulator smallSim(&thost, &randGen);
        smallSim.InitGrid(64, 64);
        PortMemoryOStream smallOut;
        CHECK(smallSim.Write(smallOut));
        CHECK(smallOut.bytes().size() >= 2 && smallOut.bytes()[0] == 41 && smallOut.bytes()[1] == 0);

        LargeSimGridCity sgCity1024{1024, 1024};
        SetSimGridCity(&sgCity1024);
        thost.cellsX = thost.cellsZ = 1024;
        cSC4TrafficSimulator sim(&thost, &randGen);
        sim.InitGrid(1024, 1024);
        CHECK(cSC4TrafficSimulator::EdgeDensityKey(450, 450, 1, false) !=
              cSC4TrafficSimulator::EdgeDensityKey(450 & 0xff, 450 & 0xff, 1, false));
        sim.EdgeDensityEntry(900, 900, 2, true).density = 42;
        CHECK(sim.GetTrafficEdgeDensity(900, 900, 2, true).density == 42);
        sim.SetSwitchIdAt(900, 900, 77);
        CHECK(sim.SwitchIdAt(900, 900) == 77);
        sim.DamagedRoadCells().Insert(PackTrafficCellKey(900, 900));
        CHECK(sim.IsRoadDamaged(900, 900));
        sim.DamagedRailCells().Insert(PackTrafficCellKey(450, 450));
        sim.MutableTunables().railAccidentChance = 1.0f;
        CHECK(sim.CheckRailAccident(450, 450));

        PortMemoryOStream bigOut;
        CHECK(sim.Write(bigOut));
        CHECK(bigOut.bytes().size() >= 2 && bigOut.bytes()[0] == 42 && bigOut.bytes()[1] == 0);

        cSC4TrafficSimulator loaded(&thost, &randGen);
        loaded.InitGrid(1024, 1024);
        PortMemoryIStream bigIn(bigOut.bytes().data(), bigOut.bytes().size());
        CHECK(loaded.Read(bigIn));
        SetSimGridCity(nullptr);
    }

    if (failures == 0) std::printf("sc4_large_city: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
