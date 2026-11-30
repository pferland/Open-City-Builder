#include "sc4/LotDeveloper.h"

#include <algorithm>
#include <cfloat>
#include <cstdlib>
#include <cstdio>
#include <cmath>
#include <map>
#include <vector>

#include "gz/StreamOps.h"
#include "platform/Unwired.h"
#include "sc4/NetworkTool.h"
#include "sc4/NetworkOccupant.h"
#include "sc4/NetworkManager.h"
#include "rz/cRZRandom.h"
#include "sc4/DBSegment.h"
#include "sc4/BuildingOccupant.h"
#include "sc4/BusinessFeature.h"
#include "sc4/Lot.h"
#include "sc4/LotBaseTextureOccupant.h"
#include "sc4/LotConfiguration.h"
#include "sc4/OccupantFilters.h"
#include "sc4/OccupantManager.h"
#include "sc4/SCPropertyHelp.h"

namespace sc4 {

namespace {
constexpr std::uint32_t kMaxStreamedQueue = 1u << 20;
}  // namespace

// 0x10013eda8 — the class answers its own interface (0x4818e5d2) and cIGZUnknown at +0, the message
// target 2 (0x452294aa) at +8 and the serializable (0xe4fda3d4) at +0x10. The class id 0xa990bfe0 is
// not answered (as in the original).
bool cSC4LotDeveloper::QueryInterface(std::uint32_t iid, void** out) {
    if (iid == kGZIID_cIGZSerializable) *out = static_cast<cIGZSerializable*>(this);
    else if (iid == kGZIID_cIGZMessageTarget2) *out = static_cast<cIGZMessageTarget2*>(this);
    else if (iid == 1 || iid == kGZIID_cISC4LotDeveloper) *out = static_cast<cISC4LotDeveloper*>(this);
    else return false;
    AddRef();
    return true;
}

// 0x10013ee38: the last reference shuts the developer down (slot 4) before it is deleted (lot-developer.md §1.4).
std::uint32_t cSC4LotDeveloper::Release() {
    if (refCount_ < 2) {
        Shutdown();
        delete this;
        return 0;
    }
    return --refCount_;
}

// The deleting destructor destroys the night deque (each entry holds a reference).
cSC4LotDeveloper::~cSC4LotDeveloper() {
    for (cISC4BuildingOccupant* building : nightBuildings_) if (building) building->Release();
    if (nextLot_) nextLot_->Release();
    if (blockingFilter_) blockingFilter_->Release();
}

namespace {
const std::list<cSC4Lot*>* (*g_lotList)() = nullptr;
ILotDailyServices* g_daily = nullptr;
ILotDeveloperCityServices* g_city = nullptr;
ILotConstructionServices* g_construction = nullptr;
ILotBaseTextureServices* g_textureServices = nullptr;
constexpr std::uint32_t kOccupantTypeProp = 0xa823821e;
constexpr std::uint32_t kAnimationTickPriority = 0xc0;           // the every-frame bucket of the animation-tick manager
constexpr std::uint32_t kPropPropNightLight = 0x4a9f188b;        // a prop that turns on and off with its building's lights
constexpr std::uint32_t kMessageLotsRelit = 0xa6b79621;          // posted after an immediate whole-city light switch
// Init's subscriptions, in its order (Shutdown removes them in its own order below).
constexpr std::uint32_t kSubscriptions[] = {0x44778234, 0x99ef1142, 0x99ef1143, 0xe8bda2e7, 0xe99b3d4d,
                                             0x278e6003, 0x8a07ae00, 0x26d31ec4, 0x69247dc7};
constexpr std::uint32_t kUnsubscriptions[] = {0xe8bda2e7, 0xe99b3d4d, 0x99ef1143, 0x99ef1142, 0x44778234,
                                               0x278e6003, 0x8a07ae00, 0x26d31ec4, 0x69247dc7};
// The lot a lot message carries: the copy the lot posted, as its plain view (the message owns it).
const cSC4Lot* MessageLot(cIGZMessage2Standard* message) {
    cIGZUnknown* object = message->GetIGZUnknown();                                  // vslot 0x80
    void* plain = nullptr;
    if (!object || !object->QueryInterface(kGZIID_PlainObject, &plain) || !plain) return nullptr;   // QueryInterface(0xe818fced)
    return static_cast<const cSC4Lot*>(plain);
}
}  // namespace

void cSC4LotDeveloper::SetDailyServices(ILotDailyServices* services) { g_daily = services; }
void cSC4LotDeveloper::SetCityServices(ILotDeveloperCityServices* services) { g_city = services; }

// Mac i386 0x000f1c6c (lot-developer.md §1.3).
bool cSC4LotDeveloper::Init() {
    if (initialized_) return true;
    static const bool trace = std::getenv("SC4_SIMDEBUG") != nullptr;
    ILotDeveloperCityServices* city = g_city;
    if (!city) return false;
    ReadSimulatorTunableValues();
    // The services: the city first (its cell counts are read on every Init), then the lot, occupant and prop managers, the building
    // development, power, plumbing and flora simulators, the terrain and the traffic simulator. One missing fails Init with nothing
    // registered.
    if (const char* missing = city->MissingService()) {
        if (trace) std::fprintf(stderr, "lot developer: Init failed, no %s\n", missing);
        return false;
    }
    city->CityCellCounts(cellCountX_, cellCountZ_);                                   // city vslots 0x174 / 0x178
    if (!gates_) gates_ = city->GateServices();                                       // +0x18
    // The terrain's vertex row and extent (terrain vslots 0x1c / 0x20 cell counts times vslot 0x18 the cell width).
    if (host_) {
        streamVerticesPerRow_ = host_->VerticesPerRow();
        streamCityWidth_ = host_->CityWidthMetres();
        streamCityDepth_ = host_->CityDepthMetres();
    }
    if (!blockingFilter_) {                                                           // +0x58
        blockingFilter_ = new cSC4BlockingLotOccupantFilter();
        blockingFilter_->AddRef();
    }
    dailyState_ = 0;
    // The original also makes a ScanningIterator (+0xbc) over the city's 4x4 blocks, {0, 0, cells / 4 - 1}; nothing reads it, so
    // the port does not keep one.
    cIGZMessageTarget2* target = static_cast<cIGZMessageTarget2*>(this);
    if (!city->AddSimulatorAgent(target, 0, "cSC4LotDeveloper", 2)) return false;   // no simulator
    city->AddSimulatorAgent(target, 4, "cSC4LotDeveloper", 2);
    city->AddSimulatorAgent(target, 6, "cSC4LotDeveloper", 2);
    if (!messageServerHeld_) {
        if (!city->MessageServerPresent()) return false;
        messageServerHeld_ = true;
        for (std::uint32_t type : kSubscriptions) city->AddNotification(target, type);
    }
    city->AddTickable(target, kAnimationTickPriority);                                // SL::ATM() vslot 0x14
    InitBoundaryRules();
    // Flip the force-empty flag and set it back: the changed value walks every lot and refits its base texture.
    const bool force = forceEmptyLotBaseTextures_;
    forceEmptyLotBaseTextures_ = !force;
    SetForceEmptyLotBaseTextures(force);                                              // vslot 0xbc
    canCheckCommute_ = false;
    noZotUntilDay_ = 0;
    initialized_ = true;
    if (trace)
        std::fprintf(stderr, "lot developer: Init ok (cells %dx%d, %zu lots refit, %zu night buildings, tunables batch %u)\n", cellCountX_,
                     cellCountZ_, g_lotList && g_lotList() ? g_lotList()->size() : std::size_t(0), nightBuildings_.size(),
                     tunables_.nightBatch);
    return true;
}

// Mac i386 0x000f5034 (§1.4).
bool cSC4LotDeveloper::Shutdown() {
    if (!initialized_) return true;
    initialized_ = false;
    for (cISC4BuildingOccupant* building : nightBuildings_) if (building) building->Release();
    nightBuildings_.clear();
    nightCursor_ = 0;
    cIGZMessageTarget2* target = static_cast<cIGZMessageTarget2*>(this);
    if (g_city) {
        g_city->RemoveSimulatorAgent(target);                                         // the simulator (city vslot 200) vslot 0x54
        g_city->RemoveTickable(target, kAnimationTickPriority);                       // the animation-tick manager vslot 0x18
        if (messageServerHeld_)
            for (std::uint32_t type : kUnsubscriptions) g_city->RemoveNotification(target, type);
    }
    messageServerHeld_ = false;
    if (blockingFilter_) {
        blockingFilter_->Release();
        blockingFilter_ = nullptr;
    }
    boundaryRules_.clear();
    if (nextLot_) {                                                                   // the safe lot iterator (+0xb0)
        nextLot_->Release();
        nextLot_ = nullptr;
    }
    gates_ = nullptr;                                                                 // +0x18 released last
    return true;
}

// Mac i386 0x000f5d6a (§3.2).
bool cSC4LotDeveloper::DoMessage(cIGZMessage2* message) {
    if (!message) return true;
    auto* standard = static_cast<cIGZMessage2Standard*>(message);
    const std::uint32_t type = message->GetType();
    ++messageCounts_[type];
    switch (type) {
    case 0x86ad10ee:                                     // the animation tick (data2: the frame time in microseconds)
        if (nightMode_ == 0) return false;
        DoAnimationTick(static_cast<std::uint32_t>(standard->GetData2()) / 1000);
        return true;
    case 0x99ef1142:                                     // an occupant inserted: a building joins the night deque
    case 0x99ef1143: {                                   // ... removed: it leaves it
        const std::uint32_t occupantType = static_cast<std::uint32_t>(standard->GetData3());
        if (occupantType == kOccupantTypeBuilding) {
            auto* occupant = static_cast<cISC4Occupant*>(standard->GetVoid1());
            if (type == 0x99ef1142) DoOccupantInserted(occupant);
            else DoOccupantRemoved(occupant);
        } else if (occupantType == kOccupantTypeNetwork) {
            netChanged_ = unitChanged_ = true;            // a network piece marks both latches
        }
        return true;
    }
    case 0xe8bda2e7: {                                   // a lot's state changed (data1 old, data2 new)
        const auto oldState = static_cast<std::uint32_t>(standard->GetData1());
        const auto newState = static_cast<std::uint32_t>(standard->GetData2());
        if (newState - 3 >= 2 && !(oldState == 2 && newState == 3)) return true;
        if (const cSC4Lot* snapshot = MessageLot(standard)) DoLotStateChanged(*snapshot, oldState, newState);
        return true;
    }
    case 0xe99b3d4d: {                                   // a lot's condition changed: an occupied or abandoned lot re-picks its texture
        const cSC4Lot* snapshot = MessageLot(standard);
        if (!snapshot || !g_city) return true;
        int x = 0, z = 0;
        snapshot->GetLocation(x, z);                                                  // vslot 0x54
        cSC4Lot* lot = g_city->LotAt(x, z, true);                                     // lot manager vslot 0x14
        if (lot && static_cast<std::uint32_t>(lot->GetState()) - 3 < 2 && g_construction)   // vslot 0x84
            SetNormalLotBaseTexture(lot, g_construction->Configuration(lot->GetLotConfiguration()));   // vslot 0xb0 (lot, cfg, 1)
        return true;
    }
    case 0x8a07ae00: {                                   // the power of a cell rectangle changed (data1..4: x1, z1, x2, z2)
        const std::int32_t rect[4] = {static_cast<std::int32_t>(standard->GetData1()), static_cast<std::int32_t>(standard->GetData2()),
                                      static_cast<std::int32_t>(standard->GetData3()), static_cast<std::int32_t>(standard->GetData4())};
        DoPowerChanged(rect);
        return true;
    }
    case 0x44778234: {                                   // the 24-hour clock crossed the night boundary (data2: 0 night, 1 day begins)
        const std::uint64_t begins = standard->GetData2();
        if (begins > 1) return true;
        const int mode = begins == 0 ? 2 : 1;            // eNightChangeMode
        // A clock held at midnight (visual mode 2) or noon (1) switches every building at once; otherwise the buildings switch in
        // batches on the animation tick, in a shuffled order.
        if (!g_city || g_city->VisualTimeMode() != mode) {
            nightMode_ = static_cast<std::uint32_t>(mode);
            for (std::size_t i = 1; i < nightBuildings_.size(); ++i)                 // std::random_shuffle (libc rand)
                std::swap(nightBuildings_[i], nightBuildings_[static_cast<std::size_t>(std::rand()) % (i + 1)]);
            nightCursor_ = 0;
            return true;
        }
        SwitchNightChangeBuildings(mode);
        g_city->PostMessage(kMessageLotsRelit);
        return true;
    }
    case 0x66956814: return DoDailySimulation();         // the day agent
    case 0x26d31ec4:                                     // the city was established: no zots for a month
        noZotUntilDay_ = g_daily ? static_cast<std::uint32_t>(g_daily->SimDateNumber()) + 31 : 0;
        return true;
    case 0x69247dc7:                                     // the traffic maps changed: empty lots test the commute when there are jobs
        canCheckCommute_ = g_daily && g_daily->CityHasJobs();
        return true;
    default: return true;                                // 0x278e6003 (read, unused), the level 0 / 6 agents and the rest
    }
}

// Mac i386 0x000f2dd0 (§8.1): the building joins the back of the deque with one reference and takes the remembered lit state; the
// cursor keeps its index.
void cSC4LotDeveloper::DoOccupantInserted(cISC4Occupant* occupant) {
    void* raw = nullptr;
    if (!occupant || !occupant->QueryInterface(kGZIID_cISC4BuildingOccupant, &raw) || !raw) return;
    auto* building = static_cast<cISC4BuildingOccupant*>(raw);                         // the query's reference is the deque's
    nightBuildings_.push_back(building);
    building->SetLit(litFlag_);                                                        // vslot 0x44
}

// Mac i386 0x000f5ac8 (§8.1): the building's first entry leaves the deque; the cursor on it moves to the next one, a cursor after
// it keeps pointing at the same building.
void cSC4LotDeveloper::DoOccupantRemoved(cISC4Occupant* occupant) {
    void* raw = nullptr;
    if (!occupant || !occupant->QueryInterface(kGZIID_cISC4BuildingOccupant, &raw) || !raw) return;
    auto* building = static_cast<cISC4BuildingOccupant*>(raw);
    const auto found = std::find(nightBuildings_.begin(), nightBuildings_.end(), building);
    if (found != nightBuildings_.end()) {
        const auto index = static_cast<std::uint32_t>(found - nightBuildings_.begin());
        if (index < nightCursor_) --nightCursor_;
        nightBuildings_.erase(found);
        building->Release();                                                           // the deque's reference
    }
    building->Release();                                                               // the query's
}

// Mac i386 0x000f5726 (§8.3): every 200 ms of animation time the next batch of buildings switches; the end of the deque ends the run.
void cSC4LotDeveloper::DoAnimationTick(std::uint32_t milliseconds) {
    const std::uint32_t accumulated = tunables_.nightAccumulator + milliseconds;
    tunables_.nightAccumulator = accumulated;
    if (accumulated <= 200) return;
    tunables_.nightAccumulator = 0;
    const bool night = nightMode_ == 2;
    for (std::uint32_t i = 0; i != tunables_.nightBatch; ++i) {
        if (nightCursor_ >= nightBuildings_.size()) {
            nightMode_ = 0;
            return;
        }
        LightBuildingAndProps(nightBuildings_[nightCursor_++], night);
    }
}

// Mac i386 0x000f57f0: every building at once, from the front; the run (if any) ends.
void cSC4LotDeveloper::SwitchNightChangeBuildings(int mode) {
    for (nightCursor_ = 0; nightCursor_ < nightBuildings_.size(); ++nightCursor_)
        LightBuildingAndProps(nightBuildings_[nightCursor_], mode == 2);
    nightMode_ = 0;
    nightCursor_ = 0;
}

// Mac i386 0x000f1398 (§8.4): the building's lights, then every night-light prop on the lot at the building's centre cell (the lot's
// own rectangle, not the building's) is told to switch (the same message for day and night).
void cSC4LotDeveloper::LightBuildingAndProps(cISC4BuildingOccupant* building, bool night) {
    if (!building) return;
    building->SetLit(night);                                                           // vslot 0x44
    if (!g_city) return;
    SC4CellRect cells;
    building->AsOccupant()->GetBoundingCityCells(cells);                               // occupant vslot 0x2c
    cSC4Lot* lot = g_city->LotAt((cells.x0 + cells.x1) >> 1, (cells.z0 + cells.z1) >> 1, false);   // lot manager vslot 0x14
    cISC4OccupantManager* occupants = g_city->OccupantManager();
    if (!lot || !occupants) return;
    std::int32_t rect[4] = {};
    lot->GetBoundingRect(rect);                                                        // lot vslot 0x38
    const int a[2] = {rect[0], rect[1]}, b[2] = {rect[2], rect[3]};
    OccupantList props;
    if (occupants->GetOccupantsByStandardCityCells(props, a, b, kOccupantTypeProp, 0xffffffffu)) {   // vslot 0xa0
        for (cISC4Occupant* prop : props) {
            bool nightLight = false;
            cISCPropertyHolder* holder = prop ? prop->AsPropertyHolder() : nullptr;   // vslot 0x18
            if (holder && cSCPropertyHelp::GetPropertyValue(holder, kPropPropNightLight, nightLight) && nightLight)
                prop->PostOccupantMessage(kMessageBuildingLitChanged, 0);             // vslot 0x3c (0x09d8e0b6)
        }
    }
    occupants->ReleaseOccupantList(props);
}

// Mac i386 0x000f323e (§9): each lot of the rectangle takes its power at the building's centre (the lot's cell without a building),
// with the condition step and the power zot of TestPower but no counters.
void cSC4LotDeveloper::DoPowerChanged(const std::int32_t rect[4]) {
    if (!g_city || !g_daily) return;
    std::vector<cSC4Lot*> lots;
    g_city->LotsInCellRect(rect[0], rect[1], rect[2], rect[3], lots);                 // lot manager vslot 0x1c (..., true)
    for (cSC4Lot* lot : lots) lot->AddRef();                                           // the list holds references
    for (cSC4Lot* lot : lots) {
        ++powerChangedLots_;
        float lo[3] = {}, hi[3] = {};
        const bool hasBuilding = g_daily->BuildingBounds(*lot, lo, hi);                // lot vslot 0xc0, occupant vslot 0x28
        int x = 0, z = 0;
        if (hasBuilding) {
            float widthX = 16.0f, widthZ = 16.0f;
            g_daily->CellWidths(widthX, widthZ);                                       // city vslots 0x16c / 0x170
            x = static_cast<int>((lo[0] + hi[0]) / (widthX + widthX));
            z = static_cast<int>((lo[2] + hi[2]) / (widthZ + widthZ));
        } else {
            lot->GetLocation(x, z);                                                    // vslot 0x54
        }
        const bool powered = g_daily->CheatIgnorePower() || g_daily->IsPowered(x, z);  // BDS vslot 0xdc, power vslot 0x94
        if (powered != lot->GetHasPower()) {                                           // vslot 0x108
            lot->SetHasPower(powered);                                                 // vslot 0x10c
            if (!powered) {
                if (lot->GetCondition() == 0) lot->SetCondition(1);                    // vslots 0x8c / 0x90
            } else if (lot->GetCondition() == 1) {
                lot->SetCondition(0);
            }
        }
        const bool needs = !hasBuilding || lot->GetNeedsPower();                       // vslot 0x104
        if (!powered && needs) {
            if (hasBuilding || IsEmptyLotSuitableForZot(*lot, x, z)) AddBuildingZotProp(*lot, 0x0fd10000, 4);
        } else {
            RemoveBuildingZotProp(*lot, 4);
        }
    }
    for (cSC4Lot* lot : lots) lot->Release();
}

// Mac i386 0x000f0196: a changed flag walks every lot (the lot manager's safe iterator: the lots as they stand when it starts, each
// held while it is visited).
void cSC4LotDeveloper::SetForceEmptyLotBaseTextures(bool force) {
    if (forceEmptyLotBaseTextures_ == force) return;
    forceEmptyLotBaseTextures_ = force;
    const std::list<cSC4Lot*>* list = g_lotList ? g_lotList() : nullptr;
    if (!list) return;
    std::vector<cSC4Lot*> lots(list->begin(), list->end());
    for (cSC4Lot* lot : lots) lot->AddRef();
    for (cSC4Lot* lot : lots) {
        if (!forceEmptyLotBaseTextures_) {
            if (g_construction) SetNormalLotBaseTexture(lot, g_construction->Configuration(lot->GetLotConfiguration()));   // vslot 0xb0
        } else {
            SetEmptyLotBaseTexture(lot);                                               // vslot 0xac
        }
    }
    for (cSC4Lot* lot : lots) lot->Release();
}

// Mac i386 0x000ef524 (§17.7): the 47 rules keyed by ((s0 * 16 + s1) * 16 + s2) * 16 + s3; texture, rotation, flip. The lot
// developer's own table: four flipped entries per corner shape differ from the zone developer's.
void cSC4LotDeveloper::InitBoundaryRules() {
    struct Entry {
        int key;
        std::uint32_t texture;
        std::uint8_t rotation;
        bool flag;
    };
    static const Entry kRules[] = {
        {0x0000, 0x3000, 0, false},
        {0x1000, 0x2000, 0, false}, {0x0100, 0x2000, 1, false}, {0x0010, 0x2000, 2, false}, {0x0001, 0x2000, 3, false},
        {0x2000, 0x2600, 0, false}, {0x0200, 0x2600, 1, false}, {0x0020, 0x2600, 2, false}, {0x0002, 0x2600, 3, false},
        {0x1100, 0x2100, 1, false}, {0x0110, 0x2100, 2, false}, {0x0011, 0x2100, 3, false}, {0x1001, 0x2100, 0, false},
        {0x1200, 0x2400, 1, false}, {0x0120, 0x2400, 2, false}, {0x0012, 0x2400, 3, false}, {0x2001, 0x2400, 0, false},
        {0x2100, 0x2400, 0, true},  {0x0210, 0x2400, 1, true},  {0x0021, 0x2400, 2, true},  {0x1002, 0x2400, 3, true},
        {0x1010, 0x2500, 0, false}, {0x0101, 0x2500, 1, false},
        {0x1020, 0x2900, 2, false}, {0x0102, 0x2900, 3, false}, {0x2010, 0x2900, 0, false}, {0x0201, 0x2900, 1, false},
        {0x1110, 0x2200, 1, false}, {0x0111, 0x2200, 2, false}, {0x1011, 0x2200, 3, false}, {0x1101, 0x2200, 0, false},
        {0x1120, 0x2700, 2, false}, {0x0112, 0x2700, 3, false}, {0x2011, 0x2700, 0, false}, {0x1201, 0x2700, 1, false},
        {0x1210, 0x2800, 1, false}, {0x0121, 0x2800, 2, false}, {0x1012, 0x2800, 3, false}, {0x2101, 0x2800, 0, false},
        {0x2110, 0x2700, 0, true},  {0x0211, 0x2700, 1, true},  {0x1021, 0x2700, 2, true},  {0x1102, 0x2700, 3, true},
        {0x1112, 0x2300, 3, false}, {0x2111, 0x2300, 0, false}, {0x1211, 0x2300, 1, false}, {0x1121, 0x2300, 2, false},
    };
    for (const Entry& entry : kRules) boundaryRules_[entry.key] = BoundaryLotTextureRule{entry.texture, entry.rotation, entry.flag};
}

// Mac i386 0x000f1bee: an absent key takes rule 0. PORT GUARD: before Init (an empty map) the outputs are zero, where the original
// reads the map's uninitialised head node.
void cSC4LotDeveloper::GetBoundaryLotTexture(const int sides[4], std::uint32_t& texture, std::uint8_t& rotation, bool& flag) const {
    const int key = ((sides[0] * 16 + sides[1]) * 16 + sides[2]) * 16 + sides[3];
    auto it = boundaryRules_.find(key);
    if (it == boundaryRules_.end()) it = boundaryRules_.find(0);
    if (it == boundaryRules_.end()) {
        texture = 0;
        rotation = 0;
        flag = false;
        return;
    }
    texture = it->second.texture;
    rotation = it->second.rotation;
    flag = it->second.flag;
}

void cSC4LotDeveloper::SetLotListProvider(const std::list<cSC4Lot*>* (*provider)()) { g_lotList = provider; }

bool cSC4LotDeveloper::DoDailySimulation() {
    const std::list<cSC4Lot*>* lots = g_lotList ? g_lotList() : nullptr;
    if (!lots) return true;
    auto position = lots->end();
    if (dailyState_ == 0 || dailyState_ == 3) {
        if (lots->empty()) return true;
        position = lots->begin();
        visited_ = 0;
        if (static const bool trace = std::getenv("SC4_UNITDEBUG") != nullptr; trace) {   // the business units at each cycle start
            std::map<cISC4BusinessUnit*, int> claims;
            std::size_t designated = 0;
            for (const cSC4Lot* lot : *lots) {
                if (!lot->GetUnit()) continue;
                ++claims[lot->GetUnit()];
                if (lot->GetTravelDesignate()) ++designated;
            }
            std::size_t members = 0, mismatched = 0;
            for (const auto& [unit, n] : claims) {
                members += n;
                if (unit->GetMembers().size() != static_cast<std::size_t>(n)) ++mismatched;
            }
            std::fprintf(stderr, "units: %zu units (%zu with members not claiming them), %zu member lots, %zu with a designate, of %zu lots;"
                         " changed %d\n", claims.size(), mismatched, members, designated, lots->size(), int(unitChanged_));
        }
        netSnap_ = netChanged_;
        unitSnap_ = unitChanged_;
        netChanged_ = unitChanged_ = false;
        zotsAllowed_ = g_daily && static_cast<std::uint32_t>(g_daily->SimDateNumber()) > noZotUntilDay_;
        dailyState_ = 1;
    } else if (dailyState_ == 1) {
        // the safe iterator: carry on at the remembered lot (a lot deleted meanwhile restarts the cycle at the first lot)
        position = nextLot_ ? std::find(lots->begin(), lots->end(), nextLot_) : lots->end();
        if (nextLot_ && position == lots->end()) position = lots->begin();
    } else {
        return true;
    }
    if (nextLot_) { nextLot_->Release(); nextLot_ = nullptr; }
    if (lots->empty()) { dailyState_ = 3; return true; }
    const std::uint32_t perDay = std::uint32_t(lots->size()) / 28 + 1;
    while (visited_ < perDay) {
        if (position == lots->end()) { dailyState_ = 3; break; }
        cSC4Lot* lot = *position++;
        if (lot) UpdateLot(lot);
        ++visited_;
    }
    if (dailyState_ == 1 && position != lots->end()) {
        nextLot_ = *position;
        nextLot_->AddRef();
    }
    if (visited_ >= perDay) {
        visited_ = 0;
        return true;
    }
    return false;
}


// §4.2 (Mac i386 0x000f4116). The facing fix after the network refresh is dead in the original (its static byte is only ever
// cleared) and is not ported.
bool cSC4LotDeveloper::UpdateLot(cSC4Lot* lot) {
    static const bool trace = std::getenv("SC4_LOTDEBUG") != nullptr;
    if (!lot) return false;
    int x = 0, z = 0;
    lot->GetLocation(x, z);                                          // lot vslot 0x54
    if (netSnap_) lot->UpdateRoadAccess();                           // vslot 0x78
    bool changed = false;
    const std::uint32_t type = lot->GetBuildingType(false);          // vslot 0xb8
    if (type == 0) {
        if (zotsAllowed_) {
            // an empty lot standing a month tests its commute (results ignored: only the zots show)
            if (static_cast<std::uint32_t>(lot->GetDaysSinceLastStateChange()) > 30 && canCheckCommute_) {
                const int zone = lot->GetZoneType();
                BuildingProfile probe{};
                probe.purpose = zone >= 1 && zone <= 3 ? 1 : 3;
                if (zone >= 1 && zone <= 6) TestTravel(*lot, probe, x, z);
            }
            if (IsEmptyLotSuitableForZot(*lot, x, z)) TestPower(*lot, x, z);
        }
    } else {
        const BuildingProfile* found = gates_ ? gates_->ProfileOfBuilding(type) : nullptr;   // BDS vslot 0x9c
        const BuildingProfile none{};
        const BuildingProfile& profile = found ? *found : none;
        if (profile.purpose != 0) {
            // a grown building: all four tests run, the last failing one names the reason
            const int state = lot->GetState();                       // vslot 0x84
            int next = state;
            std::uint8_t reason = 0;
            if (!TestDesirability(*lot, x, z)) { next = 4; reason = 1; }
            if (TestPower(*lot, x, z) == 0) { next = 4; reason = 2; }
            if (!TestWater(*lot, x, z)) { next = 4; reason = 3; }
            if (!TestTravel(*lot, profile, x, z)) { next = 4; reason = 4; }
            changed = next != state;
            if (changed) {
                lot->SetState(static_cast<std::uint32_t>(next), 0, reason);   // vslot 0x88
                if (trace) std::fprintf(stderr, "lot pass: (%d,%d) building %08x state %d -> %d reason %u\n", x, z, type, state, next, reason);
            }
            lot->SetCondition(TestCondition(*lot));                  // vslot 0x90
        } else {
            // civic or plopped: only power and the condition it gives
            const bool powered = TestPower(*lot, x, z) == 2;
            const std::uint32_t condition = lot->GetCondition();     // vslot 0x8c
            if (condition == 1) {
                if (powered) {
                    lot->SetCondition(0);
                    TestTravel(*lot, profile, x, z);
                }
            } else if (condition == 0) {
                if (powered) TestTravel(*lot, profile, x, z);
                else lot->SetCondition(1);
            } else {
                if (condition - 5u < 2) lot->SetCondition(0);
                if (powered) TestTravel(*lot, profile, x, z);
            }
        }
    }
    // §4.2 step 5: the unit's first member refreshes the designates (after a network or unit change) and gathers the populations
    cISC4BusinessUnit* unit = lot->GetUnit();                        // vslot 0x64
    if (unit && !unit->GetMembers().empty() && unit->GetMembers().front() == lot && unitSnap_) UpdateTravelDesignates(unit);   // 0x88
    unit = lot->GetUnit();
    if (!unit) {
        lot->ResetTravelPopulation();                                // vslot 0xe4
        lot->AddTravelPopulation(*lot);                              // vslot 0xe8
        if (lot->IsInLivableState() && !lot->HasRoadAccess()) PickUnitToJoin(lot);   // vslots 0x94 / 0x70
    } else if (!unit->GetMembers().empty() && unit->GetMembers().front() == lot) {
        UpdateTravelPopulations(unit);                               // vslot 0x8c
    }
    return changed;
}

// 0x10014009a: version 1, the vertices per row, the city extent, the night-light deque (one serializable reference each), its
// cursor, its mode byte and the lit state new buildings take.
bool cSC4LotDeveloper::Write(cIGZOStream& stream) const {
    stream.SetUint16(1);
    stream.SetSint32(streamVerticesPerRow_);
    stream.SetFloat32(streamCityWidth_);
    stream.SetFloat32(streamCityDepth_);
    stream.SetUint32(static_cast<std::uint32_t>(nightBuildings_.size()));
    for (const cISC4BuildingOccupant* building : nightBuildings_) SC4WriteGZSerializable(stream, building);
    stream.SetUint32(nightCursor_);
    stream.SetUint8(static_cast<std::uint8_t>(nightMode_));
    stream << litFlag_;
    return !stream.GetError();
}

// 0x100140242
bool cSC4LotDeveloper::Read(cIGZIStream& stream) {
    std::uint16_t version = 0;
    stream.GetUint16(version);
    if (version != 1) return false;
    stream.GetSint32(streamVerticesPerRow_);
    stream.GetFloat32(streamCityWidth_);
    stream.GetFloat32(streamCityDepth_);
    std::uint32_t count = 0;
    stream.GetUint32(count);
    for (cISC4BuildingOccupant* building : nightBuildings_) if (building) building->Release();
    nightBuildings_.clear();
    if (count > kMaxStreamedQueue) return false;
    nightBuildings_.resize(count, nullptr);
    for (cISC4BuildingOccupant*& slot : nightBuildings_) {
        void* raw = nullptr;
        SC4ReadGZSerializable(stream, kGZIID_cISC4BuildingOccupant, &raw, false);   // one reference
        slot = static_cast<cISC4BuildingOccupant*>(raw);
    }
    stream.GetUint32(nightCursor_);
    std::uint8_t mode = 0;
    stream.GetUint8(mode);
    nightMode_ = mode;
    stream >> litFlag_;
    return !stream.GetError();
}

// Mac i386 0x000eef60: the exemplar {0x6534284a, 0xe7e2c2db, 0xe8da7677} through the city services.
void cSC4LotDeveloper::ReadSimulatorTunableValues() {
    if (!g_city) return;
    const cISCPropertyHolder* tunables = g_city->AcquireTunables();
    if (!tunables) return;
    ReadSimulatorTunableValues(tunables);
    g_city->ReleaseTunables(tunables);
}

void cSC4LotDeveloper::ReadSimulatorTunableValues(const cISCPropertyHolder* exemplar) {
    if (!exemplar) return;
    LotDeveloperTunables& t = tunables_;
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropConditionThreshold, t.conditionThreshold);
    t.ratioA = 0.2f;
    t.ratioB = 0.4f;
    t.ratioC = 0.6f;
    std::vector<float> ratios;
    if (exemplar->HasProperty(kLotDevPropConditionRatios) &&
        cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropConditionRatios, ratios) && ratios.size() >= 3) {
        t.ratioA = ratios[0];
        t.ratioB = ratios[1];
        t.ratioC = ratios[2];
    }
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropFlatTolerance, t.flatTolerance);
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropFloat12c, t.value12c);
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropU32_130, t.lotFoundationType);
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropU32_134, t.buildingFoundationType);
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropBool138, t.flag138);
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropBool139, t.flag139);
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropLevelTolerance, t.levelTolerance);
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropMaxLevelling, t.maxLevelling);
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropNightAccumulator, t.nightAccumulator);
    cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropNightBatch, t.nightBatch);
    std::vector<float> curve;
    if (exemplar->HasProperty(kLotDevPropCostCurve) &&
        cSCPropertyHelp::GetPropertyValue(exemplar, kLotDevPropCostCurve, curve))
        developmentCostCurve_.SetResponseCurveData(curve.data(), curve.size());
}

float cSC4LotDeveloper::GetTerrainAltitudeByVertex(int vx, int vz, bool includeWater) const {
    const int index = vx + vz * host_->VerticesPerRow();
    const float height = host_->VertexHeight(index);
    if (includeWater) {
        const float water = host_->VertexWaterHeight(index);
        if (height < water) return water;
    }
    return height;
}

// Every vertex of the cell rectangle: the vertex grid is one larger than the cell grid in both directions.
float cSC4LotDeveloper::GetLowestOrHighestAreaAltitude(const LotCellRect& area, bool lowest, bool includeWater) const {
    float best = lowest ? FLT_MAX : -FLT_MAX;
    for (int x = area.x0; x <= area.x1 + 1; ++x) {
        for (int z = area.z0; z <= area.z1 + 1; ++z) {
            const float h = GetTerrainAltitudeByVertex(x, z, includeWater);
            if (lowest ? h < best : best < h) best = h;
        }
    }
    return best;
}

// Metre rectangle: the interior vertices (16 m grid) first, then the four edges at 4 m steps ending exactly on
// the far edge. The rectangle is clamped to [0, cityExtent - 0.1].
float cSC4LotDeveloper::GetLowestOrHighestAreaAltitude(const LotMetreRect& area, bool lowest, bool includeWater) const {
    const float left = area.x0 >= 0.0f ? area.x0 : 0.0f;
    const float top = area.z0 >= 0.0f ? area.z0 : 0.0f;
    const float cityX = host_->CityWidthMetres(), cityZ = host_->CityDepthMetres();
    const float right = area.x1 < cityX ? area.x1 : cityX - 0.1f;
    const float bottom = area.z1 < cityZ ? area.z1 : cityZ - 0.1f;
    float best = lowest ? FLT_MAX : -FLT_MAX;
    auto take = [&](float h) {
        if (lowest ? h < best : best < h) best = h;
    };
    auto sample = [&](float x, float z) {
        float h = host_->HeightAt(x, z);
        if (includeWater) {
            const float water = host_->WaterHeightAt(x, z);
            if (water > h) h = water;
        }
        take(h);
    };
    const int vx0 = static_cast<int>((left + 16.0f) * 0.0625f), vx1 = static_cast<int>((right + 0.0f) * 0.0625f);
    const int vz0 = static_cast<int>((top + 16.0f) * 0.0625f), vz1 = static_cast<int>((bottom + 0.0f) * 0.0625f);
    for (int vx = vx0; vx <= vx1; ++vx)
        for (int vz = vz0; vz <= vz1; ++vz) take(GetTerrainAltitudeByVertex(vx, vz, includeWater));
    // walk one edge in 4 m steps; the step that would reach or pass the far end is replaced by the end itself
    auto walk = [&](float from, float to, auto&& emit) {
        float v = from;
        while (v < to) {
            emit(v);
            const float next = v + 4.0f;
            if (to <= next) {
                emit(to);
                break;
            }
            v = next;
        }
    };
    walk(left, right, [&](float x) { sample(x, top); });
    walk(top, bottom, [&](float z) { sample(right, z); });
    walk(left, right, [&](float x) { sample(x, bottom); });
    walk(top, bottom, [&](float z) { sample(left, z); });
    return best;
}

float cSC4LotDeveloper::GetAverageAreaAltitude(const LotCellRect& area, bool includeWater) const {
    float sum = 0.0f;
    int count = 0;
    for (int x = area.x0; x <= area.x1 + 1; ++x) {
        for (int z = area.z0; z <= area.z1 + 1; ++z) {
            sum += GetTerrainAltitudeByVertex(x, z, includeWater);
            ++count;
        }
    }
    return sum / static_cast<float>(count);   // 0 / 0 = NaN for an empty rectangle, as in the original
}

// Interior vertices only (x0+1..x1, z0+1..z1). A negative height means "average of the area".
int cSC4LotDeveloper::LevelAreaInternalVertices(const LotCellRect& area, float height, bool skipLevelled, bool force,
                                                void* lot) {
    float target = height;
    if (height < 0.0f) target = GetAverageAreaAltitude(area, true);
    int changed = 0;
    for (int x = area.x0 + 1; x <= area.x1; ++x) {
        for (int z = area.z0 + 1; z <= area.z1; ++z) {
            if (skipLevelled && host_->VertexIsLevelled(x, z)) continue;
            const float current = GetTerrainAltitudeByVertex(x, z, true);
            if (force || (current - target > tunables_.levelTolerance)) {
                host_->LevelVertices(target, true, true, x, z, x, z, lot, 5, 0);
                ++changed;
            }
        }
    }
    return changed;
}

int cSC4LotDeveloper::LevelBorderingVertices(const LotCellRect& area, float height, void* lot) {
    return host_->LevelVertices(height, true, true, area.x0, area.z0, area.x1 + 1, area.z1 + 1, lot, 5, 0);
}

bool cSC4LotDeveloper::AttemptAreaLevelling(const LotCellRect& area, float /*unusedHeight*/, bool includeWater,
                                            bool flag, float maxSlope, void* lot) {
    const float target = GetAverageAreaAltitude(area, includeWater);
    if (maxSlope == kLotMaxLevelling) maxSlope = tunables_.maxLevelling;
    if (maxSlope < 1000.0f && maxSlope < GetAreaSlope(area, includeWater)) return false;
    return host_->LevelVertices(target, true, flag, area.x0, area.z0, area.x1 + 1, area.z1 + 1, lot, 5, 0) != 0;
}

void cSC4LotDeveloper::GetOccupantCellCoverage(void* occupant, LotCellRect& out) const {
    float lo[3] = {}, hi[3] = {};
    host_->OccupantBounds(occupant, lo, hi);
    lo[0] += 0.05f;
    lo[2] += 0.05f;
    hi[0] -= 0.05f;
    hi[2] -= 0.05f;
    host_->CellOfPosition(lo[0], lo[2], out.x0, out.z0);
    host_->CellOfPosition(hi[0], hi[2], out.x1, out.z1);
}

bool cSC4LotDeveloper::IsAreaFlat(const LotCellRect& area, bool includeWater) const {
    const float reference = GetTerrainAltitudeByVertex(area.x0, area.z0, true);   // always with water, as written
    for (int x = area.x0; x <= area.x1 + 1; ++x) {
        for (int z = area.z0; z <= area.z1 + 1; ++z) {
            const float h = GetTerrainAltitudeByVertex(x, z, includeWater);
            if (std::fabs(h - reference) > tunables_.flatTolerance) return false;
        }
    }
    return true;
}

float cSC4LotDeveloper::GetAreaAltitudeRange(const LotCellRect& area, bool includeWater) const {
    float lo = FLT_MAX, hi = -FLT_MAX;
    for (int x = area.x0; x <= area.x1 + 1; ++x) {
        for (int z = area.z0; z <= area.z1 + 1; ++z) {
            const float h = GetTerrainAltitudeByVertex(x, z, includeWater);
            if (h < lo) lo = h;
            if (hi < h) hi = h;
        }
    }
    return hi - lo;
}

// "Slope" is the horizontal distance (in vertex units) between the lowest and the highest vertex found.
float cSC4LotDeveloper::GetAreaSlope(const LotCellRect& area, bool includeWater) const {
    float lo = FLT_MAX, hi = -FLT_MAX;
    float loPos[2] = {}, hiPos[2] = {};
    for (int x = area.x0; x <= area.x1 + 1; ++x) {
        for (int z = area.z0; z <= area.z1 + 1; ++z) {
            const float h = GetTerrainAltitudeByVertex(x, z, includeWater);
            if (h < lo) {
                loPos[0] = static_cast<float>(x);
                loPos[1] = static_cast<float>(z);
                lo = h;
            }
            if (hi < h) {
                hiPos[0] = static_cast<float>(x);
                hiPos[1] = static_cast<float>(z);
                hi = h;
            }
        }
    }
    const float dx = hiPos[0] - loPos[0], dz = hiPos[1] - loPos[1];
    return std::sqrt(dz * dz + dx * dx);
}

std::int64_t cSC4LotDeveloper::GetLotDevelopmentCost(const LotCellRect& area) const {
    const float slope = GetAreaSlope(area, true);
    const float perCell = developmentCostCurve_.GetOutputValue(slope * 0.0625f);
    return static_cast<std::int64_t>(static_cast<float>((area.z1 + 1) - area.z0) *
                                     static_cast<float>((area.x1 + 1) - area.x0) * perCell);
}

LotCellRect cSC4LotDeveloper::RectOfLot(const cSC4Lot& lot) {
    return {lot.RectByte(0), lot.RectByte(1), lot.RectByte(2), lot.RectByte(3)};
}
bool cSC4LotDeveloper::IsLotDeveloped(const cSC4Lot& lot) const { return IsAreaDeveloped(RectOfLot(lot)); }
bool cSC4LotDeveloper::IsLotFlat(const cSC4Lot& lot, bool includeWater) const { return IsAreaFlat(RectOfLot(lot), includeWater); }
float cSC4LotDeveloper::GetLotAltitudeRange(const cSC4Lot& lot, bool includeWater) const {
    return GetAreaAltitudeRange(RectOfLot(lot), includeWater);
}
float cSC4LotDeveloper::GetLotSlope(const cSC4Lot& lot, bool includeWater) const { return GetAreaSlope(RectOfLot(lot), includeWater); }
float cSC4LotDeveloper::GetOccupantSlope(void* occupant, bool includeWater) const {
    LotCellRect area;
    GetOccupantCellCoverage(occupant, area);
    return GetAreaSlope(area, includeWater);
}

std::uint32_t cSC4LotDeveloper::TestCondition(cSC4Lot& lot) const {
    static const std::int32_t kStepDown[4] = {1, 1, 2, 3};                   // 0x100a18ec0
    const int state = lot.GetState();
    std::uint32_t condition = lot.GetCondition();
    std::int32_t grade;
    if (state == 4) {
        if (condition == 0) condition = 1;
        if (static_cast<std::uint32_t>(lot.GetDaysSinceLastStateChange()) <= tunables_.conditionThreshold) return condition;
        if (3 < condition) return condition;
        grade = kStepDown[condition];
    } else {
        if (state != 3) return condition;
        const BuildingProfile* profile = gates_ ? gates_->ProfileOfBuilding(lot.GetBuildingType(false)) : nullptr;
        std::int32_t gap = static_cast<std::int32_t>(profile ? profile->wealth : 0) - static_cast<std::int32_t>(lot.GetOccupantWealth());
        const bool behind = gap < static_cast<std::int32_t>(condition - 1);
        if (behind || tunables_.conditionThreshold < static_cast<std::uint32_t>(lot.GetDaysSinceLastStateChange())) {
            const float occupancy = lot.GetOccupancy();
            if (occupancy < tunables_.ratioB || (behind && occupancy < tunables_.ratioC)) gap = gap + 1;
        }
        grade = 2;
        if (gap < 3) grade = gap;
        if (grade == 0) {
            std::int32_t counter = 0;
            if (!lot.Properties().HasProperty(kLotPropFailureCounter)) return 0;
            cSCPropertyHelp::GetPropertyValue(&lot.Properties(), kLotPropFailureCounter, counter);
            return counter != 0 ? 1u : 0u;
        }
        if (grade < 0) return condition;
    }
    return static_cast<std::uint32_t>(grade + 1);
}

void cSC4LotDeveloper::AbandonBuilding(cSC4Lot* lot, std::uint8_t vacateReason) {
    if (lot) lot->SetState(kLotStateAbandoned, 0, vacateReason);                     // lot vslot 0x88 (4, 0, reason)
}

void cSC4LotDeveloper::ReoccupyBuilding(cSC4Lot* lot, std::uint32_t developerType) {
    if (!lot) return;
    // The building's wealth (BDS vslot 0x9c -> profile +4) against the moving-in developer's (BDS vslot 0x7c).
    const BuildingProfile* profile = gates_ ? gates_->ProfileOfBuilding(lot->GetBuildingType(false)) : nullptr;   // lot vslot 0xb8
    const std::uint32_t wealth = gates_ ? gates_->WealthOfDeveloperType(developerType) : 0;
    const std::int32_t gap = static_cast<std::int32_t>(profile ? profile->wealth : 0) - static_cast<std::int32_t>(wealth);
    // The condition: 1 while the lot counts failed power tests, else 0; a building one or two wealth levels above its new
    // occupants starts at 2 or 3.
    std::uint32_t condition = 0;
    if (lot->Properties().HasProperty(kLotPropFailureCounter)) {                       // lot vslot 0xc -> holder vslot 0x14
        std::uint32_t counter = 0;
        cSCPropertyHelp::GetPropertyValue(&lot->Properties(), kLotPropFailureCounter, counter);
        if (counter != 0) condition = 1;
    }
    if (gap == 1) condition = 2;
    else if (gap == 2) condition = 3;
    lot->SetState(kLotStateLivable, wealth, 0);                                       // lot vslot 0x88 (3, wealth, 0)
    lot->SetCondition(condition);                                                     // lot vslot 0x90
    const std::uint16_t capacity = lot->GetAvailableCapacity(developerType, false);   // lot vslot 0xd0
    lot->SetPopulation(developerType, capacity);                                      // lot vslot 0xdc
}

}  // namespace sc4


// ==================================================================================================== lot base textures

namespace sc4 {
namespace {
constexpr std::uint32_t kLotBaseTextureOccupantType = 0x497f6d9d;
constexpr std::uint32_t kOccupantInsertedFlag = 1;                 // cISC4Occupant vslot 0x100 IsFlagSet(1)
constexpr std::uint32_t kMsgLotBaseTextureChanged = 0x99ef1145;    // occupant vslot 0x78 after a move
}  // namespace

void cSC4LotDeveloper::SetBaseTextureServices(ILotBaseTextureServices* services) { g_textureServices = services; }

// @ 0x100145e4c. The lot's texture occupant at its anchor cell (occupant manager vslot 0x100 by type 0x497f6d9d); with
// `create` a new one comes from GZCOM (or new), is initialised and set to usage 2. The caller gets one reference.
bool cSC4LotDeveloper::GetLotBaseTextureOccupant(cSC4Lot* lot, cISC4LotBaseTextureOccupant*& out, bool create) {
    out = nullptr;
    ILotBaseTextureServices* services = g_textureServices;
    cISC4OccupantManager* occupants = services ? services->OccupantManager() : nullptr;
    if (!lot || !occupants) return false;
    int x = 0, z = 0;
    lot->GetLocation(x, z);                                                   // lot vslot 0xa8
    cISC4Occupant* found = nullptr;
    if (occupants->GetFirstOccupantByStandardCityCell(found, x, z, kLotBaseTextureOccupantType) && found) {
        void* raw = nullptr;
        if (found->QueryInterface(kGZIID_cISC4LotBaseTextureOccupant, &raw) && raw) {
            out = static_cast<cISC4LotBaseTextureOccupant*>(raw);
            out->SetUsage(2);                                                 // vslot 0x28
        }
        found->Release();
    } else if (create) {
        out = services->CreateBaseTextureOccupant();
        if (out) {
            out->AsOccupant()->Init();                                        // vslot 0x18 -> occupant vslot 0x18
            out->SetUsage(2);
        }
    }
    return out != nullptr;
}

// @ 0x100146066. An empty zoned lot's base texture: one specification per cell, the zone's drag colour (RGB) with the zone
// display alpha and combine mode 3, and the edge texture the boundary rules pick from which sides of the cell face the lot's
// own cells (0), its front (2, the side it faces) or anything else (1). Zone types 0, 11, 12 and 15 carry no texture.
// Industrial and agricultural zones (7..9) whose lot is 1 x 1 cells (lot vslot 0xb0 GetSize, PC slot 22) take plain cells: no
// outline and no facing arrow (lot-developer.md 17.7, slot 43).
void cSC4LotDeveloper::SetEmptyLotBaseTexture(cSC4Lot* lot) {
    ILotBaseTextureServices* services = g_textureServices;
    if (!lot || !services) return;
    const std::uint32_t zoneType = lot->GetZoneType();                       // lot vslot 0xf8
    if (zoneType < 0x10 && ((0x9801u >> zoneType) & 1u) != 0) {
        RemoveLotBaseTexture(lot);
        return;
    }
    const std::uint32_t color = services->ZoneDragColor(static_cast<int>(zoneType));
    const std::uint8_t red = static_cast<std::uint8_t>(color >> 24), green = static_cast<std::uint8_t>(color >> 16);
    const std::uint8_t blue = static_cast<std::uint8_t>(color >> 8), alpha = services->ZoneDisplayAlpha();
    const int cellsX = services->CityCellsX(), cellsZ = services->CityCellsZ();
    std::int32_t rect[4] = {};
    lot->GetBoundingRect(rect);                                               // lot vslot 0x70: x0, z0, x1, z1
    std::uint8_t sizeX = 0, sizeZ = 0;
    lot->GetSize(sizeX, sizeZ);                                               // lot vslot 0xb0
    const bool edges = !(zoneType >= 7 && zoneType <= 9 && sizeX == 1 && sizeZ == 1);
    const std::uint8_t facing = lot->GetFacing();                             // lot vslot 0xb8
    std::vector<LotBaseTextureSpecification> specs;
    for (int x = rect[0]; x <= rect[2]; ++x) {
        for (int z = rect[1]; z <= rect[3]; ++z) {
            if (x >= cellsX || z >= cellsZ || x < 0 || z < 0) continue;      // (unsigned) +0x88 / +0x84
            int sides[4] = {1, 1, 1, 1};
            if (!edges) {
                sides[0] = sides[1] = sides[2] = sides[3] = 0;
            } else {
                auto neighbour = [&](int nx, int nz) { return services->LotAtCell(nx, nz); };
                cSC4Lot* north = (z >= 1 && z <= cellsZ) ? neighbour(x, z - 1) : nullptr;
                if (north == lot) sides[0] = 0;
                else if (facing == 0) sides[0] = 2;
                cSC4Lot* south = (z >= -1 && z < cellsZ - 1) ? neighbour(x, z + 1) : nullptr;
                if (south == lot) sides[2] = 0;
                else if (facing == 2) sides[2] = 2;
                cSC4Lot* west = (x <= cellsX && x >= 1) ? neighbour(x - 1, z) : nullptr;
                if (west == lot) sides[3] = 0;
                else if (facing == 3) sides[3] = 2;
                cSC4Lot* east = (x < cellsX - 1 && x >= -1) ? neighbour(x + 1, z) : nullptr;
                if (east == lot) sides[1] = 0;
                else if (facing == 1) sides[1] = 2;
            }
            LotBaseTextureSpecification spec;
            spec.cellX = static_cast<std::uint16_t>(x);
            spec.cellZ = static_cast<std::uint16_t>(z);
            bool flip = false;
            GetBoundaryLotTexture(sides, spec.textureId, spec.rotation, flip);         // this vslot 0x150
            spec.flip = flip ? 1 : 0;
            static const bool trace = std::getenv("SC4_LOTTEXDEBUG") != nullptr;   // each empty lot cell's base texture
            if (trace) std::fprintf(stderr, "lottex: cell %d,%d sides %d%d%d%d facing %d texture %#x rotation %d flip %d rgba %u,%u,%u,%u\n", x, z, sides[0], sides[1], sides[2], sides[3], facing, spec.textureId, spec.rotation, spec.flip, red, green, blue, alpha);
            spec.red = red;
            spec.green = green;
            spec.blue = blue;
            spec.alpha = alpha;
            spec.combineMode = 3;
            spec.frame = 0xff;
            specs.push_back(spec);
        }
    }
    cISC4LotBaseTextureOccupant* texture = nullptr;
    if (GetLotBaseTextureOccupant(lot, texture, true)) {                      // this vslot 0x148
        texture->SetTextureSpecification(specs.data(), static_cast<std::uint32_t>(specs.size()), nullptr);   // vslot 0x40
        cISC4Occupant* occupant = texture->AsOccupant();
        cISC4OccupantManager* occupants = services->OccupantManager();
        if (occupants) {
            if (!occupant->IsFlagSet(kOccupantInsertedFlag)) {
                occupants->InsertOccupant(occupant, 0);                       // vslot 0xa0
            } else {
                occupants->MoveOccupant(occupant, false);                     // vslot 0xc0
                occupant->PostOccupantMessage(kMsgLotBaseTextureChanged, 0);
            }
        }
        texture->Release();
    }
}

// @ 0x10014652e (with GetLotBaseTextures @ 0x100146b10 and RemoveAndReleaseOccupants @ 0x100146b72): every texture
// occupant over the lot's cells leaves the occupant manager, is shut down and released.
void cSC4LotDeveloper::RemoveLotBaseTexture(cSC4Lot* lot) {
    ILotBaseTextureServices* services = g_textureServices;
    cISC4OccupantManager* occupants = services ? services->OccupantManager() : nullptr;
    if (!lot || !occupants) return;
    std::int32_t rect[4] = {};
    lot->GetBoundingRect(rect);
    OccupantList list;
    if (!occupants->GetOccupantsByStandardCityCells(list, rect, rect + 2, kLotBaseTextureOccupantType, 0xffffffffu)) return;
    for (cISC4Occupant* occupant : list) {
        if (occupant->IsFlagSet(kOccupantInsertedFlag)) occupants->RemoveOccupant(occupant, false, 0);   // vslot 0xa8
        occupant->Shutdown();                                                 // vslot 0x20
        occupant->Release();
    }
}

// ------------------------------------------------------------------------------------------------ construction


void cSC4LotDeveloper::SetConstructionServices(ILotConstructionServices* services) { g_construction = services; }

bool cSC4LotDeveloper::NeedsAnchorBuilding(const std::int32_t rect[4], std::int32_t purpose) const {   // @ 0x000f39ae
    if (static_cast<std::uint32_t>(purpose - 6) >= 3) return false;
    std::vector<cSC4Lot*> lots;
    if (g_city) g_city->LotsInCellRect(rect[0], rect[1], rect[2], rect[3], lots);    // +0x24 vslot 0x1c (list, rect, false)
    for (cSC4Lot* lot : lots) {
        cIGZUnknown* building = lot ? lot->GetBuilding() : nullptr;                 // lot vslot 0xc0
        void* raw = nullptr;
        if (!building || !building->QueryInterface(kGZIID_cISC4Occupant, &raw) || !raw) continue;   // building vslot 0xc
        auto* occupant = static_cast<cISC4Occupant*>(raw);
        const bool anchor = occupant->IsOccupantGroup(0x3000);                      // occupant vslot 0x58
        occupant->Release();
        if (anchor) return true;
    }
    if (!g_construction) return true;
    std::vector<cSC4Lot*> around;
    for (const int edge : {1, 2, 4, 8}) g_construction->LotsSurroundingRect(rect, edge, around);   // +0x24 vslot 0x28
    for (cSC4Lot* neighbour : around) {
        const std::uint32_t type = neighbour->GetBuildingType(true);                // vslot 0xb8
        if (type == 0) continue;
        if (neighbour->GetState() < 2 && !neighbour->GetUnit()) continue;           // vslots 0x84 / 0x64
        if (g_construction->BuildingPurpose(type) == purpose) return false;         // +0x18 vslot 0x9c
    }
    return true;
}

// @ i386 0x000f3dbc. Only an industrial lot (purposes 5-8) outside a unit joins one. The candidates are the lots along its four
// edges with a building type of the same purpose that are under construction or later (or already in a unit): a farm (5) takes
// one with its building, the others one that reaches a road itself or through its designate. A random candidate's unit (a new
// one for a candidate without) takes the lot; a farm field sends its travel to the unit's first member, the others leave the
// designate to the next unit refresh.
void cSC4LotDeveloper::PickUnitToJoin(cSC4Lot* lot) {
    ILotHost* lots = LotHost();
    if (!lot || lot->GetUnit() || !g_construction || !lots) return;
    const std::uint32_t type = lot->GetBuildingType(true);                          // vslot 0xb8
    if (type == 0) return;
    const std::int32_t purpose = g_construction->BuildingPurpose(type);             // +0x18 vslot 0x9c
    if (static_cast<std::uint32_t>(purpose - 5) >= 4) return;
    std::vector<cSC4Lot*> neighbours;                                               // the four edges in turn, as +0x24 vslot 0x20 fills one list
    for (const int edge : {1, 2, 4, 8}) {
        std::vector<cSC4Lot*> found;
        lots->NeighborLots(*lot, edge, found);
        neighbours.insert(neighbours.end(), found.begin(), found.end());
    }
    std::vector<cSC4Lot*> candidates;
    for (cSC4Lot* neighbour : neighbours) {
        const std::uint32_t neighbourType = neighbour->GetBuildingType(true);
        if (neighbourType == 0 || (neighbour->GetState() <= 1 && !neighbour->GetUnit())) continue;   // vslots 0x84 / 0x64
        if (g_construction->BuildingPurpose(neighbourType) != purpose) continue;
        if (purpose == 5) {
            if (neighbour->GetBuilding()) candidates.push_back(neighbour);                           // vslot 0xc0
        } else {
            const cSC4Lot* designate = neighbour->GetTravelDesignate();                              // vslot 0xec
            if (neighbour->HasRoadAccess() || (designate && designate->HasRoadAccess())) candidates.push_back(neighbour);
        }
    }
    if (candidates.empty()) return;
    cSC4Lot* chosen = candidates[g_construction->RandomBelow(static_cast<std::uint32_t>(candidates.size()))];
    cISC4BusinessUnit* unit = chosen->GetUnit();
    if (!unit) {
        unit = new cSC4BusinessUnit();
        unit->Add(chosen);                                                          // the members hold the unit
    }
    unit->Add(lot);
    if (purpose == 5) lot->SetTravelDesignate(unit->GetMembers().front());          // vslot 0xf0
    else unitChanged_ = true;                                                       // +0x5e
}

// @ i386 0x0064ff94 (the zone developer calls it for a lot it removes).
void cSC4LotDeveloper::RemoveLotFromItsBusinessUnit(cSC4Lot* lot) {
    if (cISC4BusinessUnit* unit = lot ? lot->GetUnit() : nullptr) unit->Remove(lot);
    unitChanged_ = true;
}

// @ i386 0x000f4dec. The designate is the first member that reaches a road and has its building; each other member without a
// designate in the unit that reaches a road takes it. With no such member the unit dissolves: each member leaves and looks for
// a unit again, and the first that finds one brings all the old members into it (the unit comes back null when none does).
void cSC4LotDeveloper::UpdateTravelDesignates(cISC4BusinessUnit*& unit) {
    std::list<cSC4Lot*>& members = unit->GetMembers();
    cSC4Lot* designate = nullptr;
    for (cSC4Lot* member : members)
        if (member->HasRoadAccess() && member->GetBuilding()) { designate = member; break; }   // vslots 0x70 / 0xc0
    if (designate) {
        for (cSC4Lot* member : members) {
            if (cSC4Lot* current = member->GetTravelDesignate()) {                               // vslot 0xec
                if (std::find(members.begin(), members.end(), current) != members.end() && current->HasRoadAccess()) continue;
                member->SetTravelDesignate(nullptr);                                             // vslot 0xf0
            }
            if (member != designate) member->SetTravelDesignate(designate);
        }
        return;
    }
    std::vector<cSC4Lot*> former(members.begin(), members.end());                  // the original copies the list (one reference each)
    for (cSC4Lot* member : former) member->AddRef();
    cISC4BusinessUnit* found = nullptr;
    for (cSC4Lot* member : former) {
        unit->Remove(member);                                                       // the last removal frees the old unit
        PickUnitToJoin(member);
        found = member->GetUnit();
        if (!found) continue;
        for (cSC4Lot* other : former) {
            if (cISC4BusinessUnit* old = other->GetUnit()) old->Remove(other);
            found->Add(other);
        }
        break;
    }
    unit = found;
    for (cSC4Lot* member : former) member->Release();
}

// @ i386 0x000ee72e. Every member's travel populations go to its designate (to itself without one).
void cSC4LotDeveloper::UpdateTravelPopulations(cISC4BusinessUnit* unit) {
    std::list<cSC4Lot*>& members = unit->GetMembers();
    for (cSC4Lot* member : members) member->ResetTravelPopulation();               // vslot 0xe4
    for (cSC4Lot* member : members) {
        cSC4Lot* designate = member->GetTravelDesignate();                          // vslot 0xec
        (designate ? designate : member)->AddTravelPopulation(*member);             // vslot 0xe8
    }
}

// ------------------------------------------------------------------------------------------------ demolition

// Slot 38 (i386 0x000f12cc): the first building occupant on the lot's cells, not referenced for the caller.
cISC4Occupant* cSC4LotDeveloper::GetFirstBuilding(cSC4Lot* lot) {
    return lot && g_construction ? g_construction->FirstBuildingOnLot(lot) : nullptr;
}

// i386 0x000ec5f6: the lot takes `state`, then every building on it goes (its props, with `removeFoundation` its foundation
// (slot 60), then the occupant itself with `flags`); the zot the lot shows goes last (slot 11, RemoveBuildingZotProp(lot)).
bool cSC4LotDeveloper::ClearLotBuildings(cSC4Lot* lot, std::uint32_t state, bool removeFoundation, std::uint32_t flags) {
    if (!lot || !g_construction) return false;
    cISC4Occupant* building = GetFirstBuilding(lot);
    lot->SetState(state, 0, 0);                                                     // lot vslot 0x88
    for (int guard = 0; building && guard < 64; ++guard) {
        building->AddRef();
        g_construction->RemoveBuildingProps(building);                                // prop manager slot 38
        if (removeFoundation) RemoveBuildingFoundation(building);                     // vslot 0xf0
        g_construction->RemoveOccupant(building, flags);                              // occupant manager slot 21 (b, 1, flags)
        building->Release();
        building = GetFirstBuilding(lot);
    }
    RemoveBuildingZotProp(*lot, 0);                                                 // vslot 0x2c: whatever zot is shown
    return true;
}

// Slot 12 (i386 0x000f1b84): the flora of a lot with flag 1, the lot's props, its network connection nodes and its buildings
// (state 5, foundations too).
bool cSC4LotDeveloper::StartDemolishLot(cSC4Lot* lot) {
    if (!lot || !g_construction) return false;
    if (lot->GetFlags() & 1) g_construction->RemoveLotFlora(lot);                   // lot vslot 0x30
    g_construction->RemoveLotProps(lot);
    RemoveNetworkConnectionNodes(lot);
    return ClearLotBuildings(lot, 5, true, 0);
}

// i386 0x000f385c: the lot goes back to an empty lot of its zone: its retaining wall occupant and its foundation go, the
// neighboring foundations and retaining walls follow the change, then the lot is unlocked, emptied and given the empty base texture.
void cSC4LotDeveloper::ClearLot(cSC4Lot* lot) {
    int x = 0, z = 0;
    lot->GetLocation(x, z);                                                         // lot vslot 0x54
    if (g_construction) g_construction->AddRetainingWallOccupant(lot, false);       // cSC4LotRetainingWallOccupant 0x005E3070(lot, 0)
    RemoveLotFoundation(x, z);                                                      // vslot 0xd4
    UpdateSurroundingLotFoundations(lot);
    if (g_construction) g_construction->UpdateSurroundingRetainingWalls(lot);
    lot->SetVerticesAreLocked(false);                                               // lot vslot 0x114
    lot->SetState(1, 0, 0);                                                         // 0x88
    lot->SetBuildingType(0);                                                        // 0xbc
    lot->SetLotConfiguration(nullptr);                                              // 0x28
    SetEmptyLotBaseTexture(lot);                                                    // this vslot 0xac
}

// Slot 13 (i386 0x000f392c): an initialized lot becomes state 6, is cleared, and a lot with no zone left (0, 11, 12, 15:
// plopped, landfill, military, ...) is deleted from the lot manager.
void cSC4LotDeveloper::EndDemolishLot(cSC4Lot* lot) {
    if (!lot || !lot->IsInitialized()) return;                                      // lot vslot 0x18
    lot->SetState(6, 0, 0);
    ClearLot(lot);
    const std::uint32_t zone = lot->GetZoneType();                                  // lot vslot 0x7c
    if ((zone == 0 || zone == 15 || zone == 11 || zone == 12) && g_construction) g_construction->DeleteLot(lot);
}

// Slot 14 (lot-developer.md §7.2, Mac i386 0x000f189a): a destroyed lot keeps the building's charred floor (the burnt-building
// prop, made before the building goes), a scorch or rubble decal twice the floor's size under it (alpha 0.7), the rubble
// piles, then the floor goes onto the lot.
void cSC4LotDeveloper::ExplodeLot(cSC4Lot* lot, bool burnt) {
    if (!lot || lot->GetState() == 5 || lot->GetState() == 6) return;
    float boxMin[3] = {}, boxMax[3] = {}, position[3] = {};
    cISC4Occupant* building = GetFirstBuilding(lot);
    void* floor = nullptr;
    float extent = 0.0f;
    if (building) {
        building->GetBoundingBox(boxMin, boxMax);
        building->GetPosition(position);   // occupant slot 8, read here: the building leaves the city below
        if (g_construction) floor = g_construction->CreateBurntBuilding(building, extent);
    }
    const bool hadBuilding = building != nullptr;
    ClearLotBuildings(lot, 6, false, 4);
    if (g_construction) g_construction->RemoveLotProps(lot);
    if (hadBuilding && g_construction) {
        g_construction->AddLotDecal(lot, burnt ? 0x49c80ec7 : 0x2a2ef55d, extent * 2.0f, 0.7f, position);
        AddLotRubbleProps(lot, boxMin, boxMax, burnt);
        g_construction->AddBurntBuilding(lot, floor);
    }
    if (burnt) lot->SetCondition(6);
    lot->SetBuildingType(0);
}

// Corner piles on a box of at least 10 m a side (each corner with even odds; a box over 12 m draws the kind and turns the plain
// one to face inwards), then one pile per 128 square metres anywhere in the box.
void cSC4LotDeveloper::AddLotRubbleProps(cSC4Lot* lot, const float* boxMin, const float* boxMax, bool burnt) {
    if (!g_construction) return;
    static constexpr std::uint32_t kCornerRubbleBurnt[2] = {0x1c480000, 0x1c460000};
    static constexpr std::uint32_t kMiddleRubbleBurnt[2] = {0x1c470000, 0x1c490000};
    static constexpr std::uint32_t kRubble[6] = {0x1dcf0000, 0x1dd00000, 0x1dd10000, 0x1dd20000, 0x1dd30000, 0x1dd30000};
    static constexpr int kCornerX[4] = {1, 0, 0, 1}, kCornerZ[4] = {1, 1, 0, 0};
    const float dx = boxMax[0] - boxMin[0], dz = boxMax[2] - boxMin[2];
    const bool tooSmall = dx < 10.0f || dz < 10.0f;
    const bool roomy = dx > 12.0f && dz > 12.0f;
    const int count = static_cast<int>(static_cast<double>(dx * dz) * 0.0078125) + 4;
    for (int i = 0; i < count; ++i) {
        std::uint32_t type = 0, rotation = 0;
        float position[3] = {0.0f, boxMin[1], 0.0f};
        if (i < 4) {
            if (tooSmall || g_construction->RandomBelow(2) == 0) continue;
            std::uint32_t kind = 0;
            if (roomy) kind = g_construction->RandomBelow(burnt ? 2 : 6);
            rotation = kind == 0 ? static_cast<std::uint32_t>((i + 2) & 3) : static_cast<std::uint32_t>(i);
            type = burnt ? kCornerRubbleBurnt[kind] : kRubble[kind];
            position[0] = kCornerX[i] ? boxMax[0] : boxMin[0];
            position[2] = kCornerZ[i] ? boxMax[2] : boxMin[2];
        } else {
            rotation = g_construction->RandomBelow(4);
            type = burnt ? kMiddleRubbleBurnt[g_construction->RandomBelow(2)] : kRubble[g_construction->RandomBelow(6)];
            position[0] = static_cast<float>(g_construction->RandomGaussianRange(boxMin[0], boxMax[0]));
            position[2] = static_cast<float>(g_construction->RandomGaussianRange(boxMin[2], boxMax[2]));
        }
        if (type != 0) g_construction->AddRubbleProp(lot, type, rotation, position, boxMin, boxMax);
    }
}

std::uint32_t cSC4LotDeveloper::FirstBuildingTypeOf(const std::vector<std::uint32_t>& ids, const std::function<bool(std::uint32_t)>& isType,
                                                    const std::function<void(std::vector<std::uint32_t>&, std::uint32_t)>& familyMembers) {
    std::vector<std::uint32_t> set;   // insertion order, unique
    auto insert = [&set](std::uint32_t id) { if (std::find(set.begin(), set.end(), id) == set.end()) set.push_back(id); };
    for (std::uint32_t id : ids) {
        if (isType(id)) {
            insert(id);
        } else {
            std::vector<std::uint32_t> members;
            familyMembers(members, id);
            for (std::uint32_t member : members) insert(member);
        }
    }
    std::size_t best = set.size();
    for (std::size_t k = 0; k < set.size(); ++k)
        if (best == set.size() || set[k] % 193u <= set[best] % 193u) best = k;   // ties: the later insert heads the bucket
    return best < set.size() ? set[best] : 0;
}

// ConstructDefaultLot (i386 0x000f30f0; vslot 0x38): with no building type given, the type is FirstBuildingTypeOf the primary
// building object's ids; then StartConstruction. No ids, or none resolving, constructs with type 0.
bool cSC4LotDeveloper::ConstructDefaultLot(cSC4Lot* lot, cSC4LotConfiguration* configuration, std::uint32_t buildingType,
                                           bool construct) {
    if (configuration && buildingType == 0) {
        const cSC4LotConfigurationObject* object = configuration->GetPrimaryBuildingConfigurationObject();
        if (object && !object->extra.empty() && g_construction) {
            buildingType = FirstBuildingTypeOf(
                object->extra, [](std::uint32_t id) { return g_construction->BuildingTypeValid(id); },
                [](std::vector<std::uint32_t>& out, std::uint32_t family) { g_construction->BuildingTypesInFamily(out, family); });
        }
    }
    return StartConstruction(lot, configuration, buildingType, construct);
}

// @ i386 0x000f48d0 (x64 0x1001434f8). The lot takes the configuration and building, goes to state 2 (under construction) with
// condition 1 and locked vertices; the footprint is levelled (or given a foundation) when it is steeper than the tunable allows,
// the blocking flora is demolished and the building is placed through the building development simulator. With `construct` a
// construction occupant takes the lot through its stages, else the lot is built at once (state 3). Returns false when the
// building could not be placed. The lot's road zot (6) goes before anything is built.
bool cSC4LotDeveloper::StartConstruction(cSC4Lot* lot, cSC4LotConfiguration* configuration, std::uint32_t buildingType,
                                         bool construct) {
    if (!lot || !g_construction) return false;
    lot->AddRef();
    lot->SetLotConfiguration(g_construction->ConfigurationRef(configuration));     // lot vslot 0x28
    lot->SetBuildingType(buildingType);                                             // 0xbc
    lot->SetState(2, 0, 0);                                                         // 0x88
    lot->SetCondition(1);                                                           // 0x90
    PickUnitToJoin(lot);
    lot->SetFlags(lot->GetFlags() & ~7);                                            // 0x30 / 0x34
    lot->SetVerticesAreLocked(true);                                                // 0x114
    RemoveBuildingZotProp(*lot, 6);                                                 // i386 0x000f0684: the road zot goes
    bool result = true;
    if (buildingType != 0) {
        const std::int32_t purpose = g_construction->BuildingPurpose(buildingType);   // +0x18 vslot 0x9c
        const bool water = configuration && configuration->IsCompatibleWithWater();   // configuration vslot 0x38
        bool lotFoundation = false;
        if (!(water && configuration->GetMaximumSlopeBeforeFoundation() == 0.0f && AddLotFoundation(lot, configuration, false, true, true))) {
            if (purpose != 5 && tunables_.flag139) {                                // +0xe1
                const LotCellRect rect = RectOfLot(*lot);
                if (rect.x1 - rect.x0 > 1 && rect.z1 - rect.z0 > 1) LevelAreaInternalVertices(rect, -1.0f, water, false, lot);   // vslot 0x4c
            }
            const float slope = GetLotSlope(*lot, water);                           // vslot 0x78
            if (tunables_.value12c < slope) {                                       // +0xd4
                const float maximum = configuration ? configuration->GetMaximumSlopeBeforeFoundation() : 0.0f;   // configuration vslot 0x28
                if (maximum < slope) {
                    bool levelled = false;
                    if (purpose != 5 && tunables_.flag138) {                        // +0xe0
                        const LotCellRect rect = RectOfLot(*lot);
                        levelled = AttemptAreaLevelling(rect, maximum, true, water, tunables_.maxLevelling, lot) &&   // vslot 0x54, +0xe8
                                   GetLotSlope(*lot, water) <= maximum;
                    }
                    if (!levelled) lotFoundation = AddLotFoundation(lot, configuration, false, true, true);   // vslot 0xdc
                }
            }
        } else {
            lotFoundation = true;
        }
        ClearLotBlockingObjects(lot);
        float position[3] = {0.0f, 0.0f, 0.0f};
        std::int32_t rotation = 0;
        GetPositionForBuilding(lot, position, rotation);                            // vslot 0xa0
        cISC4BuildingOccupant* building = g_construction->AddNewBuildingOccupant(buildingType, position, rotation);   // +0x18 vslot 0x1c
        if (!building) {
            result = false;
        } else {
            if (!lotFoundation) {
                void* occupant = building->AsOccupant();                            // building vslot 0xc
                float buildingSlope = GetOccupantSlope(occupant, water);            // vslot 0x7c
                if (tunables_.value12c < buildingSlope) {
                    LotCellRect rect;
                    GetOccupantCellCoverage(occupant, rect);                        // vslot 0x58
                    if (AttemptAreaLevelling(rect, tunables_.value12c, true, water, tunables_.maxLevelling, lot))
                        buildingSlope = GetOccupantSlope(occupant, water);
                    if (tunables_.value12c < buildingSlope) AddBuildingFoundation(building, configuration);   // vslot 0xec
                }
            }
            if (construct) {
                g_construction->StartConstructionOccupant(lot);
                lot->Release();
                return true;
            }
        }
    } else if (construct) {
        lot->Release();
        return true;
    }
    if (!construct) lot->SetState(3, 0, 0);
    lot->Release();
    return result;
}

// i386 DoMessage 0xe8bda2e7 (x64 0x10014e...): the lot is looked up at the snapshot's location and must still have its size.
void cSC4LotDeveloper::DoLotStateChanged(const cSC4Lot& snapshot, std::uint32_t oldState, std::uint32_t newState) {
    const bool built = newState - 3 < 2;
    const bool finished = oldState == 2 && newState == 3;
    if (std::getenv("SC4_SIMDEBUG")) std::fprintf(stderr, "lot developer: lot state %u -> %u\n", oldState, newState);
    if ((!built && !finished) || !g_construction) return;
    int x = 0, z = 0;
    snapshot.GetLocation(x, z);                                                     // message lot vslot 0x54
    cSC4Lot* lot = g_construction->LotAt(x, z);
    if (!lot) return;
    cSC4LotConfiguration* configuration = g_construction->Configuration(lot->GetLotConfiguration());   // vslot 0x24
    if (!configuration) return;
    std::uint8_t sizeX = 0, sizeZ = 0, snapshotX = 0, snapshotZ = 0;
    lot->GetSize(sizeX, sizeZ);                                                     // vslot 0x58
    snapshot.GetSize(snapshotX, snapshotZ);
    if (sizeX != snapshotX || sizeZ != snapshotZ) return;
    if (built) SetNormalLotBaseTexture(lot, configuration);                         // vslot 0xb0 (lot, configuration, 1)
    if (built) AddNetworkConnectionNodes(lot, configuration);
    if (finished) {
        AddLotProps(lot, configuration);
        AddLotFlora(lot, configuration);
    }
}

// i386 0x000f14ee. Every network object (type 7) of the configuration becomes a connection node: its cell is the one under the
// object's position, its two edge masks turn with the lot (rotated left 8 bits per quarter turn), its ids are {network type,
// edges, edges, path override (optional)}. The new nodes are connected to the networks beside the lot, then the list goes.
void cSC4LotDeveloper::AddNetworkConnectionNodes(cSC4Lot* lot, cSC4LotConfiguration* configuration) {
    if (!lot || !configuration || !g_city) return;
    cISC4NetworkManager* networks = g_city->NetworkManager();
    if (!networks) return;
    const auto rotl = [](std::uint32_t v, unsigned s) { s &= 31; return s ? (v << s) | (v >> (32 - s)) : v; };
    ilist<cISC4Occupant*> nodes;
    for (const cSC4LotConfigurationObject& object : configuration->GetLotConfigurationObjectArray()) {   // vslot 0x5c
        if (object.type != 7) continue;
        float position[3] = {};
        std::int32_t rotation = 0;
        GetPositionForLotConfigurationObject(lot, configuration, &object, position, rotation);   // vslot 0x9c
        const SC4PointT<int> cell{static_cast<int>(std::floor(position[0] * 0.0625f)), static_cast<int>(std::floor(position[2] * 0.0625f))};
        if (object.extra.size() <= 2) continue;
        std::uint32_t edgesA = object.extra[1], edgesB = object.extra[2];
        if (rotation != 0) {
            edgesA = rotl(edgesA, static_cast<unsigned>(rotation) * 8u);
            edgesB = rotl(edgesB, static_cast<unsigned>(rotation) * 8u);
        }
        const std::uint32_t pathOverride = object.extra.size() < 4 ? 0u : object.extra[3];
        cISC4Occupant* node = nullptr;
        networks->CreateConnectionNode(node, static_cast<eNetworkType>(object.extra[0]), cell, edgesA, edgesB, pathOverride,
                                       static_cast<std::uint8_t>(rotation & 0xff));   // SL::NetworkManager vslot 0x50
        if (node) nodes.push_back(node);
    }
    networks->AutoconnectLotNodes(lot, nodes);                                        // vslot 0x54
    if (cISC4OccupantManager* occupants = g_city->OccupantManager()) occupants->ReleaseOccupantList(nodes);   // +0x28 vslot 0xc0
    else for (cISC4Occupant* node : nodes) node->Release();
}

// i386 0x000f1758. The network pieces on the lot's cells that are lot nodes (0x200000) go to the network manager to be destroyed.
void cSC4LotDeveloper::RemoveNetworkConnectionNodes(cSC4Lot* lot) {
    if (!lot || !g_city) return;
    cISC4OccupantManager* occupants = g_city->OccupantManager();
    cISC4NetworkManager* networks = g_city->NetworkManager();
    if (!occupants || !networks) return;
    std::int32_t rect[4] = {};
    lot->GetBoundingRect(rect);                                                       // lot vslot 0x38
    const int minimum[2] = {rect[0], rect[1]}, maximum[2] = {rect[2], rect[3]};
    OccupantList pieces;
    if (!occupants->GetOccupantsByStandardCityCells(pieces, minimum, maximum, 0xc772bf98u, 0xffffffffu)) return;   // vslot 0xa0
    for (auto it = pieces.begin(); it != pieces.end();) {
        auto* network = dynamic_cast<cSC4NetworkOccupant*>(*it);
        if (network && network->HasNetworkFlag(0x200000)) {
            ++it;
        } else {
            (*it)->Release();
            it = pieces.erase(it);
        }
    }
    networks->DestroyNetworkOccupants(pieces);                                        // SL::NetworkManager vslot 0x18
    occupants->ReleaseOccupantList(pieces);
}

// @ i386 0x000ef4c0. Every prop object (type 1) of the configuration that is not flagged (bit 0) becomes a prop.
void cSC4LotDeveloper::AddLotProps(cSC4Lot* lot, cSC4LotConfiguration* configuration) {
    if (!configuration) return;
    const std::vector<cSC4LotConfigurationObject>& objects = configuration->GetLotConfigurationObjectArray();   // vslot 0x5c
    for (std::uint32_t i = 0; i < objects.size(); ++i)
        if (objects[i].type == 1 && (objects[i].flags & 1) == 0) SelectAndCreateLotProp(lot, i);
}

// @ i386 0x000f2ffe. Every flora object (type 4) becomes a tree of a type PickFloraTypeForLot draws, tagged with the object's id.
void cSC4LotDeveloper::AddLotFlora(cSC4Lot* lot, cSC4LotConfiguration* configuration) {
    if (!lot || !configuration || !g_construction) return;
    for (const cSC4LotConfigurationObject& object : configuration->GetLotConfigurationObjectArray()) {   // vslot 0x5c
        if (object.type != 4) continue;
        float position[3] = {0.0f, 0.0f, 0.0f};
        std::int32_t rotation = 0;
        GetPositionForLotConfigurationObject(lot, configuration, &object, position, rotation);   // vslot 0x9c
        const std::uint32_t type = PickFloraTypeForLot(object.extra);
        if (type == 0) continue;
        if (cISC4Occupant* flora = g_construction->AddFlora(type, position)) flora->SetLotTag(object.id);   // occupant vslot 0x70
    }
}

// @ i386 0x000f2efa. One of the object's ids at random: a flora type as it is, else a family whose members are drawn from at random.
std::uint32_t cSC4LotDeveloper::PickFloraTypeForLot(const std::vector<std::uint32_t>& types) {
    if (types.empty() || !g_construction) return 0;
    const std::uint32_t id = types[g_construction->RandomBelow(static_cast<std::uint32_t>(types.size()))];
    if (g_construction->FloraTypeValid(id)) return id;
    std::vector<std::uint32_t> family;
    g_construction->FloraTypesInFamily(family, id);
    if (family.empty()) return 0;
    return family[g_construction->RandomBelow(static_cast<std::uint32_t>(family.size()))];
}

// @ i386 0x000ef38a. One of the object's prop types at random, placed where the object lands on the lot and tagged with the
// object's id; null when the object has no prop type or the prop could not be added.
cISC4Occupant* cSC4LotDeveloper::SelectAndCreateLotProp(cSC4Lot* lot, std::uint32_t objectIndex) {
    if (!lot || !g_construction) return nullptr;
    cSC4LotConfiguration* configuration = g_construction->Configuration(lot->GetLotConfiguration());   // lot vslot 0x24
    if (!configuration) return nullptr;
    const std::vector<cSC4LotConfigurationObject>& objects = configuration->GetLotConfigurationObjectArray();
    if (objectIndex >= objects.size()) return nullptr;
    const cSC4LotConfigurationObject& object = objects[objectIndex];
    float position[3] = {0.0f, 0.0f, 0.0f};
    std::int32_t rotation = 0;
    GetPositionForLotConfigurationObject(lot, configuration, &object, position, rotation);   // vslot 0x9c
    std::vector<std::uint32_t> types;
    g_construction->ObjectPropTypes(object, types);
    if (types.empty()) return nullptr;
    const std::uint32_t type = types[g_construction->RandomBelow(static_cast<std::uint32_t>(types.size()))];
    if (type == 0) return nullptr;
    cISC4Occupant* prop = g_construction->AddLotProp(type, position, rotation);
    if (prop) prop->SetLotTag(object.id);                                           // occupant vslot 0x70
    if (std::getenv("SC4_SIMDEBUG")) std::fprintf(stderr, "lot developer: prop %08x %s\n", type, prop ? "added" : "FAILED");
    return prop;
}

// @ i386 0x000ee79c (vslot 0x1f8, the prop developer's call): the prop of one configuration object with the type the caller chose,
// at the object's place on the lot, tagged with the object's id. The original does not check the object index.
cISC4Occupant* cSC4LotDeveloper::CreateLotProp(cSC4Lot* lot, std::uint32_t objectIndex, std::uint32_t propType) {
    if (!lot || !g_construction) return nullptr;
    cSC4LotConfiguration* configuration = g_construction->Configuration(lot->GetLotConfiguration());   // lot vslot 0x24
    if (!configuration) return nullptr;
    const std::vector<cSC4LotConfigurationObject>& objects = configuration->GetLotConfigurationObjectArray();
    if (objectIndex >= objects.size()) return nullptr;                              // (port guard: an index past the end)
    const cSC4LotConfigurationObject& object = objects[objectIndex];
    float position[3] = {0.0f, 0.0f, 0.0f};
    std::int32_t rotation = 0;
    GetPositionForLotConfigurationObject(lot, configuration, &object, position, rotation);   // vslot 0x9c
    if (propType == 0) return nullptr;
    cISC4Occupant* prop = g_construction->AddLotProp(propType, position, rotation);   // prop manager slot 25
    if (prop) prop->SetLotTag(object.id);                                           // occupant vslot 0x70
    return prop;
}

// @ i386 0x000f2172. One texture per base-texture object (type 2) of the configuration, at the cell the object lands on, turned
// with the lot, picked for the lot's wealth and condition; the lot's texture occupant takes them (inserted, or moved and
// announced when it is already in). With forced empty textures a lot outside zones 0, 11, 12 and 15 shows its zone instead.
void cSC4LotDeveloper::SetNormalLotBaseTexture(cSC4Lot* lot, cSC4LotConfiguration* configuration) {
    if (!lot || !configuration) return;
    if (forceEmptyLotBaseTextures_) {                                               // +0x5c
        const std::uint32_t zoneType = lot->GetZoneType();                          // lot vslot 0x7c
        if (zoneType > 0xf || ((1u << zoneType) & 0x9801u) == 0) {
            SetEmptyLotBaseTexture(lot);                                            // vslot 0xac
            return;
        }
    }
    ILotBaseTextureServices* services = g_textureServices;
    if (!services) return;
    std::vector<LotBaseTextureSpecification> specs;
    for (const cSC4LotConfigurationObject& object : configuration->GetLotConfigurationObjectArray()) {   // configuration vslot 0x5c
        if (object.type != 2) continue;
        float position[3] = {0.0f, 0.0f, 0.0f};
        std::int32_t rotation = 0;
        GetPositionForLotConfigurationObject(lot, configuration, &object, position, rotation);   // vslot 0x9c
        if (object.extra.empty()) continue;
        std::uint32_t texture = 0;
        if (object.extra.front() != 0) {
            texture = PickLotBaseTextureForLot(lot, object.extra);
            if (texture == 0) continue;
        }
        LotBaseTextureSpecification spec;
        spec.textureId = texture;
        spec.cellX = static_cast<std::uint16_t>(static_cast<int>(position[0] * 0.0625f));
        spec.cellZ = static_cast<std::uint16_t>(static_cast<int>(position[2] * 0.0625f));
        spec.rotation = static_cast<std::uint8_t>(rotation);
        spec.flip = object.mirrored;
        spec.red = spec.green = spec.blue = spec.alpha = 0xff;
        spec.combineMode = 0xff;
        spec.frame = 0xff;
        if (spec.cellX < static_cast<unsigned>(services->CityCellsX()) && spec.cellZ < static_cast<unsigned>(services->CityCellsZ()))   // +0x50 / +0x4c
            specs.push_back(spec);
    }
    if (std::getenv("SC4_SIMDEBUG")) {
        std::fprintf(stderr, "lot developer: base textures %08x:", configuration->GetID());
        for (const LotBaseTextureSpecification& spec : specs) std::fprintf(stderr, " %08x@%u,%u/r%u", spec.textureId, spec.cellX, spec.cellZ, spec.rotation);
        std::fprintf(stderr, "\n");
    }
    cISC4LotBaseTextureOccupant* texture = nullptr;
    if (specs.empty() || !GetLotBaseTextureOccupant(lot, texture, true)) return;   // vslot 0xa4
    texture->SetTextureSpecification(specs.data(), static_cast<std::uint32_t>(specs.size()), nullptr);   // vslot 0x20
    cISC4Occupant* occupant = texture->AsOccupant();
    if (cISC4OccupantManager* occupants = services->OccupantManager()) {
        if (!occupant->IsFlagSet(kOccupantInsertedFlag)) {
            occupants->InsertOccupant(occupant, 0);                                 // +0x28 vslot 0x50
        } else {
            occupants->MoveOccupant(occupant, false);                               // vslot 0x60
            occupant->PostOccupantMessage(kMsgLotBaseTextureChanged, 0);            // vslot 0x3c
        }
    }
    texture->Release();
}

// @ i386 0x000ef182. One of the object's textures at random, refined by the lot's wealth (bits 12..15: the occupant wealth, else the
// building's, else 1) and condition (bits 8..11: 0 below 2, 1 for 2..3, 2 for 4..6); the most refined instance that exists wins.
std::uint32_t cSC4LotDeveloper::PickLotBaseTextureForLot(cSC4Lot* lot, const std::vector<std::uint32_t>& textures) {
    if (textures.empty() || !g_construction) return 0;
    const std::uint32_t base = textures[g_construction->RandomBelow(static_cast<std::uint32_t>(textures.size()))];
    std::int32_t wealth = lot->GetOccupantWealth();                                 // lot vslot 0xa4
    const std::int32_t condition = lot->GetCondition();                             // lot vslot 0x8c
    std::uint32_t conditionBits = 0;
    if (condition >= 2 && condition < 4) conditionBits = 0x100;
    else if (condition >= 4 && condition <= 6) conditionBits = 0x200;
    std::uint32_t wealthBits;
    if (wealth == 0) {
        const std::uint32_t type = lot->GetBuildingType(false);                     // lot vslot 0xb8
        if (type == 0) {
            wealthBits = 0x1000;
        } else {
            wealthBits = g_construction->BuildingWealth(type) << 12;                // +0x18 vslot 0x9c -> profile +4
        }
    } else {
        wealthBits = static_cast<std::uint32_t>(wealth) << 12;
    }
    const std::uint32_t family = base & 0xffff0000u;
    std::uint32_t candidate = family | wealthBits | conditionBits;
    if (g_construction->LotTextureExists(candidate)) return candidate;
    candidate = family | wealthBits;
    if (g_construction->LotTextureExists(candidate)) return candidate;
    candidate = family | conditionBits;
    if (g_construction->LotTextureExists(candidate)) return candidate;
    return base;
}

// @ i386 0x000f2b1c. Only developed lots (state 2 and up). A lot at a fixed altitude (flag bits 0..1) has its foundation and
// retaining walls updated; any other lot, unless the reason is 5, takes its new slope: past the configuration's maximum slope it
// needs a foundation, and a slope past 0.25 moves its buildings, props and flora to the new ground. The base texture follows the
// ground either way and the lot keeps the new slope.
bool cSC4LotDeveloper::UpdateLotElements(cSC4Lot* lot, std::uint32_t reason) {
    if (!lot || lot->GetState() < 2) return true;                                  // lot vslot 0x84
    bool needsFoundation = false;
    if ((lot->GetFlags() & 3) == 0) {                                              // lot vslot 0x30
        cSC4LotConfiguration* configuration = (reason != 5 && g_construction) ? g_construction->Configuration(lot->GetLotConfiguration()) : nullptr;
        if (configuration) {
            const float slope = GetLotSlope(*lot, configuration->IsCompatibleWithWater());   // vslot 0x78 (configuration vslot 0x38)
            needsFoundation = configuration->GetMaximumSlopeBeforeFoundation() < slope;    // configuration vslot 0x28
            if (needsFoundation) AddLotFoundation(lot, configuration, configuration->HasObjectsOfType(7), false, true);   // vslot 0xdc
            if (0.25f < std::fabs(slope)) UpdateLotObjectAltitudes(lot);           // 0x00a70780 = 0.25f
        }
    } else {
        UpdateLotFoundation(lot);                                                  // vslot 0xf4
        UpdateLotRetainingWalls(lot);                                              // vslot 0xf8
    }
    UpdateLotBaseTextureOccupant(lot, needsFoundation);                            // vslot 0xb4
    lot->UpdateSlope();                                                            // lot vslot 0x50
    return true;
}

// @ i386 0x000f28ce. The lot's buildings (0x278128a0), props (0xa823821e) and flora (0x74758926) stand where their configuration
// object puts them on the new ground (an occupant that is no configuration object keeps x / z and takes the terrain under it); one
// that is off by more than 0.1 in height is moved there and the occupant manager is told. A moved building's foundation goes and,
// when the building's ground is steeper than the tunable allows, a foundation of the same type (of the configuration's type when
// it had none) is built under it (the PC build, 0x006C91F0; the Mac build only adds one to a building that has none).
void cSC4LotDeveloper::UpdateLotObjectAltitudes(cSC4Lot* lot) {
    if (!lot || !g_construction) return;
    cSC4LotConfiguration* configuration = g_construction->Configuration(lot->GetLotConfiguration());   // lot vslot 0x24
    std::vector<cIGZUnknown*> objects;
    lot->GetLotOccupants(objects);                                                 // lot vslot 0xc4 (borrowed)
    for (cIGZUnknown* object : objects) {
        auto* occupant = static_cast<cISC4Occupant*>(object);
        const std::uint32_t type = occupant->GetType();
        if (type != 0x278128a0u && type != 0xa823821eu && type != 0x74758926u) continue;
        float position[3] = {};
        occupant->GetPosition(position);
        float target[3] = {position[0], 0.0f, position[2]};
        const cSC4LotConfigurationObject* placed = configuration ? LotConfigurationObjectOf(lot, configuration, occupant) : nullptr;   // lot vslot 0x2c
        if (!placed) {
            target[1] = g_construction->TerrainAltitude(position[0], position[2]);
        } else {
            std::int32_t rotation = 0;
            GetPositionForLotConfigurationObject(lot, configuration, placed, target, rotation);   // vslot 0x9c
        }
        if (std::fabs(position[1] - target[1]) <= 0.1f) continue;                  // kMaxSedimentToDeposit, shared constant
        position[1] = target[1];
        occupant->SetPosition(position);                                           // occupant vslot 0x24
        g_construction->MoveOccupant(occupant, true);                              // +0x28 vslot 0x60
        if (type != 0x278128a0u) continue;
        std::uint32_t foundationType = 0;
        if (cISC4Occupant* foundation = GetFoundationByOccupant(occupant)) {       // vslot 0xc0
            foundationType = g_construction->FoundationTypeOf(foundation);          // foundation vslot 0x10
            RemoveBuildingFoundation(occupant);                                     // vslot 0xf0
        }
        if (!IsLotObjectFoundationRequired(occupant)) continue;
        void* raw = nullptr;
        if (!occupant->QueryInterface(kGZIID_cISC4BuildingOccupant, &raw) || !raw) continue;
        auto* building = static_cast<cISC4BuildingOccupant*>(raw);
        if (foundationType != 0) AddBuildingFoundation(building, foundationType);
        else AddBuildingFoundation(building, configuration);
        building->Release();
    }
}

// @ i386 0x000ecfd0: the lot's base texture (when it has one) takes the ground's new altitudes.
void cSC4LotDeveloper::UpdateLotBaseTextureOccupant(cSC4Lot* lot, bool force) {
    cISC4LotBaseTextureOccupant* texture = nullptr;
    if (!GetLotBaseTextureOccupant(lot, texture, false) || !texture) return;       // vslot 0xa4 (create false)
    texture->UpdateVertexAltitudes(true, force, nullptr);                          // vslot 0x24 (1, force, 0)
    texture->Release();
}

const cSC4LotConfigurationObject* cSC4LotDeveloper::LotConfigurationObjectOf(cSC4Lot* lot, cSC4LotConfiguration* configuration, cISC4Occupant* occupant) {
    if (!lot || !configuration || !occupant) return nullptr;
    float position[3] = {};
    occupant->GetPosition(position);                                               // occupant vslot 0x20
    for (const cSC4LotConfigurationObject& object : configuration->GetLotConfigurationObjectArray()) {
        float at[3] = {};
        std::int32_t rotation = 0;
        GetPositionForLotConfigurationObject(lot, configuration, &object, at, rotation);
        if (std::fabs(at[0] - position[0]) < 0.1f && std::fabs(at[2] - position[2]) < 0.1f) return &object;
    }
    return nullptr;
}

// ------------------------------------------------------------------------------------------------------------ foundations

// @ i386 0x000ef2d0: the lot configuration's foundation object names the foundation (one of its ids at random, else its value);
// without one the tunable default.
bool cSC4LotDeveloper::AddLotFoundation(cSC4Lot* lot, cSC4LotConfiguration* configuration, bool fixedAltitude, bool level, bool walls) {
    if (!lot || !configuration) return false;
    std::uint32_t type = tunables_.lotFoundationType;
    if (const cSC4LotConfigurationObject* object = configuration->GetPrimaryFoundationConfigurationObject()) {   // configuration vslot 0x68
        if (object->extra.empty()) type = object->value;
        else type = object->extra[g_construction ? g_construction->RandomBelow(static_cast<std::uint32_t>(object->extra.size())) : 0];
    }
    return type != 0 && AddLotFoundation(lot, type, fixedAltitude, level, walls);
}

// @ i386 0x000f363a. The foundation's top is the lot's own altitude (fixed) or the one PickLotFoundationAltitude takes from the
// front corners (or the water); its bottom the lowest ground under the lot and its foundation-held neighbours. With `level` the
// lot's inner vertices go half a metre under the top and its border to the top. The building development simulator places the
// foundation (usage 2) over the whole lot; the lot takes the altitude and becomes fixed (flags bits 0..1, bit 2 cleared). With
// `walls`, a top under the highest ground around gets retaining walls and the neighbouring foundations and walls follow.
bool cSC4LotDeveloper::AddLotFoundation(cSC4Lot* lot, std::uint32_t type, bool fixedAltitude, bool level, bool walls) {
    if (!lot || !g_construction) return false;
    float center[3] = {0.0f, 0.0f, 0.0f};
    lot->GetCenter(center);                                                         // lot vslot 0x3c
    const LotCellRect rect = RectOfLot(*lot);                                       // lot vslot 0x38
    const int facing = lot->GetFacing();                                            // lot vslot 0x5c
    const int width = rect.x1 - rect.x0, depth = rect.z1 - rect.z0;
    const float bottom = GetLotFoundationBottomAltitude(lot);
    const float highest = GetLowestOrHighestAreaAltitude(rect, false, true);        // vslot 0x40
    float altitude;
    if (fixedAltitude) {
        altitude = lot->GetAltitude();                                              // lot vslot 0x40
    } else {
        float corners[4];
        GetCornerAltitudes(rect, corners, true);
        altitude = PickLotFoundationAltitude(lot, corners);
    }
    center[1] = altitude;
    if (level) {
        if (width > 1 && depth > 1) LevelAreaInternalVertices(rect, altitude - 0.5f, true, true, lot);   // vslot 0x4c
        LevelBorderingVertices(rect, altitude, lot);                                 // vslot 0x50
    }
    const bool added = g_construction->AddNewFoundationOccupant(type, 2, center, static_cast<float>(width * 16 + 16),
                                                                static_cast<float>(depth * 16 + 16), facing, bottom);   // +0x18 vslot 0x5c
    lot->SetAltitude(altitude);                                                     // lot vslot 0x44
    lot->SetFlags(static_cast<std::uint8_t>((lot->GetFlags() & ~4u) | 3u));        // lot vslots 0x30 / 0x34
    if (walls && altitude < highest) {
        g_construction->AddRetainingWallOccupant(lot, true);
        UpdateSurroundingLotFoundations(lot);
        g_construction->UpdateSurroundingRetainingWalls(lot);
    }
    return added;
}

// @ i386 0x000ecdc2: the configuration's primary building object names the foundation, else the building's own property
// 0x88fcd877, else the tunable default.
bool cSC4LotDeveloper::AddBuildingFoundation(cISC4BuildingOccupant* building, cSC4LotConfiguration* configuration) {
    if (!building) return false;
    std::uint32_t type = tunables_.buildingFoundationType;
    const cSC4LotConfigurationObject* object = configuration ? configuration->GetPrimaryBuildingConfigurationObject() : nullptr;   // vslot 0x60
    if (!object || object->value == 0) {
        if (cISCPropertyHolder* holder = building->AsOccupant()->AsPropertyHolder()) cSCPropertyHelp::GetPropertyValue(holder, kLotConfigFoundation, type);
    } else {
        type = object->value;
    }
    return type != 0 && AddBuildingFoundation(building, type);                       // vslot 0xe8
}

// @ i386 0x000eccde: a foundation (usage 1) under the building's box, from its position down to the lowest ground (bottom -1: the
// building development simulator measures it).
bool cSC4LotDeveloper::AddBuildingFoundation(cISC4BuildingOccupant* building, std::uint32_t type) {
    if (!building || !g_construction) return false;
    cISC4Occupant* occupant = building->AsOccupant();
    float position[3] = {0.0f, 0.0f, 0.0f}, minimum[3] = {0.0f, 0.0f, 0.0f}, maximum[3] = {0.0f, 0.0f, 0.0f};
    occupant->GetPosition(position);                                                // occupant vslot 0x20
    occupant->GetBoundingBox(minimum, maximum);                                     // occupant vslot 0x28
    const int rotation = building->GetOrientation();                               // building vslot 0x38
    if (type == 0) {
        if (cISCPropertyHolder* holder = occupant->AsPropertyHolder()) cSCPropertyHelp::GetPropertyValue(holder, kLotConfigFoundation, type);
        if (type == 0) type = tunables_.buildingFoundationType;
    }
    return g_construction->AddNewFoundationOccupant(type, 1, position, maximum[0] - minimum[0], maximum[2] - minimum[2], rotation, -1.0f);
}

cISC4Occupant* cSC4LotDeveloper::GetLotFoundation(cSC4Lot* lot) {
    if (!lot || !g_construction) return nullptr;
    int x = 0, z = 0;
    lot->GetLocation(x, z);                                                         // lot vslot 0x54
    return g_construction->FoundationAt(2, x, z);                                   // vslot 0xc4 (usage 2)
}

bool cSC4LotDeveloper::RemoveLotFoundation(int x, int z) {
    if (!g_construction) return false;
    cISC4Occupant* foundation = g_construction->FoundationAt(2, x, z);
    if (foundation) {
        foundation->AddRef();
        g_construction->RemoveFoundation(foundation);
        foundation->Release();
    }
    if (cSC4Lot* lot = g_construction->LotAt(x, z)) lot->SetFlags(static_cast<std::uint8_t>(lot->GetFlags() & ~3u));
    return foundation != nullptr;
}

bool cSC4LotDeveloper::RemoveLotFoundation(cSC4Lot* lot) {
    if (!lot) return false;
    int x = 0, z = 0;
    lot->GetLocation(x, z);
    const bool removed = RemoveLotFoundation(x, z);                                 // vslot 0xd4
    lot->SetFlags(static_cast<std::uint8_t>(lot->GetFlags() & ~3u));
    return removed;
}

cISC4Occupant* cSC4LotDeveloper::GetFoundationByPosition(int usage, float x, float z) {
    return g_construction ? g_construction->FoundationAtPosition(usage, x, z) : nullptr;
}

// @ i386 0x000ec9c8: the foundation of the usage at the position goes; for a lot foundation (usage 2) the lot on that cell is
// no longer fixed (flags bits 0..1), whether or not a foundation was found.
bool cSC4LotDeveloper::RemoveFoundation(int usage, float x, float z) {
    if (!g_construction) return false;
    cISC4Occupant* foundation = GetFoundationByPosition(usage, x, z);              // vslot 0xc8
    if (foundation) {
        foundation->AddRef();
        g_construction->RemoveFoundation(foundation);                               // +0x28 vslot 0x54 (occupant, true, 0)
        foundation->Release();
    }
    if (usage == 2) {
        if (cSC4Lot* lot = g_construction->LotAt(static_cast<int>(x * 0.0625f), static_cast<int>(z * 0.0625f)))
            lot->SetFlags(static_cast<std::uint8_t>(lot->GetFlags() & ~3u));
    }
    return foundation != nullptr;
}

// @ i386 0x000ece44: the building foundation (usage 1) at the building's position goes.
bool cSC4LotDeveloper::RemoveBuildingFoundation(cISC4Occupant* building) {
    if (!building) return false;
    float position[3] = {0.0f, 0.0f, 0.0f};
    building->GetPosition(position);                                                // occupant vslot 0x20
    return RemoveFoundation(1, position[0], position[2]);                           // vslot 0xd0
}

// @ i386 0x000ec876: the foundation under an occupant, by its position: usage 1 for a building, 3 for a prop, 4 for anything else.
cISC4Occupant* cSC4LotDeveloper::GetFoundationByOccupant(cISC4Occupant* occupant) {
    if (!occupant) return nullptr;
    float position[3] = {0.0f, 0.0f, 0.0f};
    occupant->GetPosition(position);                                                // occupant vslot 0x20
    const std::uint32_t type = occupant->GetType();                                 // occupant vslot 0x1c
    const int usage = type == 0x278128a0u ? 1 : type == 0xa823821eu ? 3 : 4;
    return GetFoundationByPosition(usage, position[0], position[2]);                // vslot 0xc8
}

// @ i386 0x000ecca2: an object needs a foundation when the ground it covers (water included) is steeper than the flatness tunable.
bool cSC4LotDeveloper::IsLotObjectFoundationRequired(cISC4Occupant* occupant) {
    return tunables_.value12c < GetOccupantSlope(occupant, true);                   // vslot 0x7c, +0xd4
}

// @ i386 0x000ece8c: the lot's retaining walls follow its new altitude.
void cSC4LotDeveloper::UpdateLotRetainingWalls(cSC4Lot* lot) {
    if (lot && g_construction) g_construction->UpdateRetainingWalls(lot);
}

// @ i386 0x000ecbee: a fixed lot's foundation is rebuilt at its altitude (the same type), or made when it has none.
void cSC4LotDeveloper::UpdateLotFoundation(cSC4Lot* lot) {
    if (!lot || (lot->GetFlags() & 3u) == 0) return;
    cISC4Occupant* foundation = GetLotFoundation(lot);                              // vslot 0xcc
    if (!foundation) {
        cSC4LotConfiguration* configuration = g_construction ? g_construction->Configuration(lot->GetLotConfiguration()) : nullptr;
        AddLotFoundation(lot, configuration, true, false, false);                   // vslot 0xdc
        return;
    }
    const std::uint32_t type = g_construction->FoundationTypeOf(foundation);       // foundation vslot 0x10
    RemoveLotFoundation(lot);
    AddLotFoundation(lot, type, true, false, false);                                // vslot 0xd8
}

void cSC4LotDeveloper::UpdateSurroundingLotFoundations(cSC4Lot* lot) {
    if (!lot || !g_construction) return;
    std::vector<cSC4Lot*> around;
    g_construction->LotsAround(lot, around);
    for (cSC4Lot* other : around)
        if (other && (other->GetFlags() & 3u) != 0) UpdateLotFoundation(other);    // vslot 0xf4
}

// @ i386 0x000f34de: the lowest ground under the lot, or a lower fixed neighbour's altitude.
float cSC4LotDeveloper::GetLotFoundationBottomAltitude(cSC4Lot* lot) {
    float lowest = GetLowestOrHighestAreaAltitude(RectOfLot(*lot), true, true);    // vslot 0x40 (lowest, water)
    if (!g_construction) return lowest;
    std::vector<cSC4Lot*> around;
    g_construction->LotsAround(lot, around);
    for (cSC4Lot* other : around) {
        if (!other || (other->GetFlags() & 3u) == 0) continue;
        const float altitude = other->GetAltitude();
        if (altitude < lowest) lowest = altitude;
    }
    return lowest;
}

// A water lot stands half a metre over the water of its first wet cell; any other lot halfway between its two front corners.
float cSC4LotDeveloper::PickLotFoundationAltitude(cSC4Lot* lot, const float corners[4]) {
    cSC4LotConfiguration* configuration = g_construction ? g_construction->Configuration(lot->GetLotConfiguration()) : nullptr;   // lot vslot 0x24
    if (configuration && configuration->IsCompatibleWithWater()) {                 // configuration vslot 0x38
        const LotCellRect rect = RectOfLot(*lot);
        for (int x = rect.x0; x <= rect.x1; ++x) {
            for (int z = rect.z0; z <= rect.z1; ++z) {
                if (!g_construction->CellHasWater(x, z)) continue;                 // spTerrain vslot 0x88
                float wx = 0.0f, wz = 0.0f;
                g_construction->CellCenterToPosition(x, z, wx, wz);                // city vslot 0x184
                return g_construction->WaterLevelAt(wx, wz) + 0.5f;                // spTerrain vslot 0x7c
            }
        }
    }
    const int facing = lot->GetFacing();
    const float a = corners[facing & 3];
    const float b = corners[(facing + 1) & 3];
    return b <= a ? (a - b) * 0.5f + b : (b - a) * 0.5f + a;
}

// The terrain altitudes at the rectangle's four corner vertices: (x0, z0), (x1 + 1, z0), (x1 + 1, z1 + 1), (x0, z1 + 1).
void cSC4LotDeveloper::GetCornerAltitudes(const LotCellRect& rect, float out[4], bool includeWater) const {
    out[0] = GetTerrainAltitudeByVertex(rect.x0, rect.z0, includeWater);          // vslot 0x3c
    out[1] = GetTerrainAltitudeByVertex(rect.x1 + 1, rect.z0, includeWater);
    out[2] = GetTerrainAltitudeByVertex(rect.x1 + 1, rect.z1 + 1, includeWater);
    out[3] = GetTerrainAltitudeByVertex(rect.x0, rect.z1 + 1, includeWater);
}

// @ i386 0x000f044a. The flora on the lot (the blocking-lot filter, occupant type 0x74758926) inside the lot's cells, inset by half
// a metre, from the ground to 32 m above the lot's highest vertex, is demolished.
void cSC4LotDeveloper::ClearLotBlockingObjects(cSC4Lot* lot) {
    if (!lot || !g_construction) return;
    const LotCellRect rect = RectOfLot(*lot);                                       // lot vslot 0x38
    const float highest = GetLowestOrHighestAreaAltitude(rect, false, true);        // vslot 0x40
    const float minimum[3] = {static_cast<float>(rect.x0 << 4) + 0.5f, 0.0f, static_cast<float>(rect.z0 << 4) + 0.5f};
    const float maximum[3] = {static_cast<float>(rect.x1 * 16 + 16) - 0.5f, highest + 32.0f, static_cast<float>(rect.z1 * 16 + 16) - 0.5f};
    g_construction->DemolishBlockingOccupants(minimum, maximum, blockingFilter_);   // +0x58 (Init makes it)
}

// @ i386 0x000ec6de. The position of the lot configuration's primary building (configuration vslot 0x60).
void cSC4LotDeveloper::GetPositionForBuilding(cSC4Lot* lot, float position[3], std::int32_t& rotation) {
    if (!lot || !g_construction) return;
    cSC4LotConfiguration* configuration = g_construction->Configuration(lot->GetLotConfiguration());   // lot vslot 0x24
    if (!configuration) return;
    const cSC4LotConfigurationObject* object = configuration->GetPrimaryBuildingConfigurationObject();
    if (object) GetPositionForLotConfigurationObject(lot, configuration, object, position, rotation);   // vslot 0x9c
}

// @ i386 0x000eeb38. The object's lot-space position turned by the lot's facing into city metres (the lot's corners from the city,
// vslot 0x180); a base texture (type 2) is snapped to its cell centre first. The height is the lot's altitude when the lot is at a
// fixed altitude (flag bit 0), else the lot foundation's top when there is one, the terrain under the point for props, base
// textures and flora (types 1, 2, 4), or the highest point under the object's turned rectangle. The rotation is the object's
// orientation plus the facing, modulo 4.
void cSC4LotDeveloper::GetPositionForLotConfigurationObject(cSC4Lot* lot, cSC4LotConfiguration* configuration,
                                                            const cSC4LotConfigurationObject* object, float position[3],
                                                            std::int32_t& rotation) {
    if (!lot || !object || !g_construction) return;
    std::int32_t cells[4];
    lot->GetBoundingRect(cells);                                                    // lot vslot 0x38
    float minX, minZ, maxX, maxZ;
    g_construction->CellCornerToPosition(cells[0], cells[1], minX, minZ);
    g_construction->CellCornerToPosition(cells[2] + 1, cells[3] + 1, maxX, maxZ);
    const int facing = lot->GetFacing();                                            // lot vslot 0x5c
    float x = object->x;
    const float y = object->y;
    float z = object->z;
    if (object->type == 2) {
        x = (static_cast<float>(static_cast<int>(0.0625f * x)) + 0.5f) * 16.0f;
        z = (static_cast<float>(static_cast<int>(z * 0.0625f)) + 0.5f) * 16.0f;
    }
    // the object's rectangle (+0x10 maxX, +0x14 maxZ, +0x18 minX, +0x1c minZ) turned like the position
    LotMetreRect area;
    switch (facing) {
        case 0:
            position[0] = maxX - x;
            position[2] = maxZ - z;
            area = {maxX - object->maxX, maxZ - object->maxZ, maxX - object->minX, maxZ - object->minZ};
            break;
        case 1:
            position[0] = z + minX;
            position[2] = maxZ - x;
            area = {object->minZ + minX, maxZ - object->maxX, object->maxZ + minX, maxZ - object->minX};
            break;
        case 2:
            position[0] = x + minX;
            position[2] = z + minZ;
            area = {object->minX + minX, object->minZ + minZ, object->maxX + minX, object->maxZ + minZ};
            break;
        case 3:
            position[0] = maxX - z;
            position[2] = x + minZ;
            area = {maxX - object->maxZ, object->minX + minZ, maxX - object->minZ, object->maxX + minZ};
            break;
        default:
            position[0] = 0.0f;
            position[2] = 0.0f;
            area = {0.0f, 1.0f, 0.0f, 1.0f};
            break;
    }
    if ((lot->GetFlags() & 1) != 0) {                                               // lot vslot 0x30
        position[1] = lot->GetAltitude();                                           // lot vslot 0x40
    } else if (cISC4Occupant* foundation = GetLotFoundation(lot)) {                  // vslot 0xcc
        // i386 0x000eef24 path: an object on a lot with a foundation stands at the foundation occupant's height (its vslot 0x20).
        float at[3] = {};
        foundation->GetPosition(at);
        position[1] = at[1];
    } else {
        const bool water = configuration && configuration->IsCompatibleWithWater();
        if (object->type > 4 || ((1u << object->type) & 0x16u) == 0)
            position[1] = GetLowestOrHighestAreaAltitude(area, false, water);      // vslot 0x44
        else
            position[1] = g_construction->TerrainAltitude(position[0], position[2]);   // +0x3c vslot 0x30
    }
    position[1] += y;
    rotation = (static_cast<std::int32_t>(object->orientation) + facing) % 4;
    if (rotation < 0) rotation += 4;
    if (std::getenv("SC4_SIMDEBUG"))
        std::fprintf(stderr, "lot developer: object type %u at (%.1f,%.1f,%.1f) orientation %u, lot (%d,%d)-(%d,%d) facing %d -> (%.1f,%.1f,%.1f) rotation %d\n",
                     object->type, object->x, object->y, object->z, object->orientation, cells[0], cells[1], cells[2], cells[3], facing,
                     position[0], position[1], position[2], rotation);
}

}  // namespace sc4


// ==================================================================================================== the daily tests and zots

namespace sc4 {
namespace {
// A lot's failure counter (a uint32 property, created as 0 on first use).
std::uint32_t Counter(cSC4Lot& lot, std::uint32_t id) {
    std::uint32_t value = 0;
    if (!lot.Properties().HasProperty(id)) cSCPropertyHelp::SetPropertyValue(&lot.Properties(), id, value);
    else cSCPropertyHelp::GetPropertyValue(&lot.Properties(), id, value);
    return value;
}
void SetCounter(cSC4Lot& lot, std::uint32_t id, std::uint32_t value) { cSCPropertyHelp::SetPropertyValue(&lot.Properties(), id, value); }
}  // namespace

// §5.1: a livable lot whose developer finds the cell below the abandon threshold is tolerated for 3..9 visits in a row, the
// tolerance fixed per location by a generator seeded with it.
bool cSC4LotDeveloper::TestDesirability(cSC4Lot& lot, int x, int z) {
    const std::uint32_t count = Counter(lot, kLotPropDesirabilityCounter);
    if (lot.IsInLivableState() && g_daily && gates_) {                                  // lot vslot 0x94
        const BuildingProfile* profile = gates_->ProfileOfBuilding(lot.GetBuildingType(false));
        std::int32_t developerPurpose = 0;
        std::int16_t desirability = 0;
        if (profile && g_daily->DeveloperDesirability(profile->purpose, lot.GetOccupantWealth(), x, z, developerPurpose, desirability)) {
            if (developerPurpose == 5) return true;                                    // farms: the counter is left alone
            if (static_cast<float>(desirability) / 100.0f < tunables_.ratioA) {
                cRZRandom random(static_cast<std::uint32_t>(z + x * 0x10000));
                const std::int32_t tolerance = random.RandomSint32RangeUniform(0, 7);
                SetCounter(lot, kLotPropDesirabilityCounter, count + 1);
                return count + 1 <= static_cast<std::uint32_t>(tolerance + 2);
            }
        }
    }
    SetCounter(lot, kLotPropDesirabilityCounter, 0);
    return true;
}

// §5.2: tested at the building's centre cell (the lot's own cell without a building); two unpowered visits are tolerated.
int cSC4LotDeveloper::TestPower(cSC4Lot& lot, int x, int z) {
    const std::uint32_t count = Counter(lot, kLotPropFailureCounter);
    float lo[3] = {}, hi[3] = {};
    const bool hasBuilding = g_daily && g_daily->BuildingBounds(lot, lo, hi);           // lot vslot 0xc0
    const bool needs = !hasBuilding || lot.GetNeedsPower();                            // vslot 0x104
    bool powered = true;
    if (g_daily && !g_daily->CheatIgnorePower() && needs) {
        int cellX = x, cellZ = z;
        if (hasBuilding) {
            float widthX = 16.0f, widthZ = 16.0f;
            g_daily->CellWidths(widthX, widthZ);
            cellX = static_cast<int>((lo[0] + hi[0]) / (widthX + widthX));
            cellZ = static_cast<int>((lo[2] + hi[2]) / (widthZ + widthZ));
        }
        powered = g_daily->IsPowered(cellX, cellZ);
    }
    if (powered != lot.GetHasPower()) {                                                  // vslot 0x108
        lot.SetHasPower(powered);                                                        // vslot 0x10c
        if (powered) {
            if (lot.GetCondition() == 1) lot.SetCondition(0);
        } else if (lot.GetCondition() == 0) {
            lot.SetCondition(1);
        }
    }
    if (!powered) {
        SetCounter(lot, kLotPropFailureCounter, count + 1);
        AddBuildingZotProp(lot, 0x0fd10000, 4);
        return count + 1 < 3 ? 1 : 0;
    }
    SetCounter(lot, kLotPropFailureCounter, 0);
    if (hasBuilding) RemoveBuildingZotProp(lot, 4);
    return 2;
}

// §5.3: an occupied or abandoned lot needs water when it is civic or its growth stage is above its developer's water cap; tested at
// the lot's own cell.
bool cSC4LotDeveloper::TestWater(cSC4Lot& lot, int x, int z) {
    const std::uint32_t count = Counter(lot, kLotPropWaterCounter);
    bool needs = false;
    if (static_cast<std::uint32_t>(lot.GetState()) - 2u < 3) {
        const BuildingProfile* profile = gates_ ? gates_->ProfileOfBuilding(lot.GetBuildingType(false)) : nullptr;
        if (!profile || profile->purpose == 0) {
            needs = true;
        } else {
            std::uint8_t cap = 0, stage = 0;
            if (g_daily && g_daily->DeveloperWaterSupplyCap(profile->purpose, profile->wealth, cap) && g_daily->LotGrowthStage(lot, stage))
                needs = cap < stage;
        }
    }
    if (needs && g_daily && !g_daily->CheatIgnorePlumbing() && !g_daily->IsCellWatered(x, z)) {
        SetCounter(lot, kLotPropWaterCounter, count + 1);
        AddBuildingZotProp(lot, 0x1c430000, 5);
        return count + 1 < 3;
    }
    SetCounter(lot, kLotPropWaterCounter, 0);
    RemoveBuildingZotProp(lot, 5);
    return true;
}

// §5.4: road access (and, for residences, a job reachable and a trip length) for a lot under construction, occupied or abandoned.
// Road and commute share one counter: no road is tolerated twice; an occupied residence without a commute shows the zot from the
// third visit and fails on the seventh.
bool cSC4LotDeveloper::TestTravel(cSC4Lot& lot, const BuildingProfile& profile, int x, int z) {
    const int state = lot.GetState();
    bool keepCounter = false;
    if (static_cast<std::uint32_t>(state) - 3u < 2 || state == 1) {
        const std::uint32_t purpose = profile.purpose;
        bool road = false, tripOk = true, test = true;
        if (purpose == 1) {
            road = lot.HasRoadAccess() && lot.HasJobAccess();                           // vslots 0x70 / 0x6c
            tripOk = g_daily && g_daily->TripLengthAt(x, z) != 0;
        } else if (purpose - 5u <= 3) {
            road = lot.HasOrganicRoadAccess(purpose);                                    // vslot 0x74
        } else {
            float jobs[4] = {};
            lot.GetJobs(jobs);                                                           // vslot 0x100 (unused)
            if (!(lot.GetTravelJobs(1) > 0) && !(lot.GetTravelJobs(2) > 0) && !(lot.GetTravelJobs(3) > 0)) test = false;
            else road = lot.HasRoadAccess();
        }
        if (test && (!road || !tripOk)) {
            const std::uint32_t count = Counter(lot, kLotPropTravelCounter) + 1;
            static const bool trace = std::getenv("SC4_LOTDEBUG") != nullptr;
            static int shown = 0;
            if (trace && shown < 200 && ++shown)
                std::fprintf(stderr, "lot travel: (%d,%d) purpose %u state %d road %d job %d trip %d count %u\n", x, z, purpose, state,
                             int(lot.HasRoadAccess()), int(lot.HasJobAccess()), g_daily ? int(g_daily->TripLengthAt(x, z)) : -1, count);
            SetCounter(lot, kLotPropTravelCounter, count);
            if (!road) {
                AddBuildingZotProp(lot, 0x107a0000, 6);
                return count < 3;
            }
            if (state == 3) {
                if (count > 6) { AddBuildingZotProp(lot, 0x1c440000, 7); return false; }
                if (count > 2) { AddBuildingZotProp(lot, 0x1c440000, 7); return true; }
            }
            RemoveBuildingZotProp(lot, 6);
            keepCounter = true;
        }
    }
    if (!keepCounter) {
        if (lot.Properties().HasProperty(kLotPropTravelCounter)) SetCounter(lot, kLotPropTravelCounter, 0);
        RemoveBuildingZotProp(lot, 6);
    }
    RemoveBuildingZotProp(lot, 7);
    return true;
}

// §5.6: lower zots win (power 4 < water 5 < road 6 < commute 7); the prop floats 3 m over the building (or the lot's centre).
void cSC4LotDeveloper::AddBuildingZotProp(cSC4Lot& lot, std::uint32_t propType, std::uint32_t zot) {
    if (!g_daily) return;
    if (zot == 6) g_daily->PostLotNotification(lot, 1);                                // before the priority test (quirk)
    const std::uint32_t current = Counter(lot, kLotPropZot);
    if (current != 0) {
        if (current <= zot) return;
        g_daily->RemoveLotPropsWithZot(lot, current);
    }
    SetCounter(lot, kLotPropZot, zot);
    float position[3] = {};
    float lo[3] = {}, hi[3] = {};
    cSC4LotConfiguration* configuration = g_construction ? g_construction->Configuration(lot.GetLotConfiguration()) : nullptr;
    if (g_daily->BuildingBounds(lot, lo, hi) && configuration && configuration->GetPrimaryBuildingConfigurationObject()) {
        std::int32_t rotation = 0;
        GetPositionForBuilding(&lot, position, rotation);                               // vslot 0xa0
        position[1] = hi[1];
    } else {
        lot.GetCenter(position);                                                         // vslot 0x3c
    }
    position[1] += 3.0f;
    cISC4Occupant* prop = g_daily->AddZotProp(propType, position);                      // prop manager vslot 0x64
    if (!prop) return;
    prop->SetRemovalFlags(3);                                                            // occupant vslot 0x30
    if (cISCPropertyHolder* holder = prop->AsPropertyHolder()) cSCPropertyHelp::SetPropertyValue(holder, kPropPropZot, zot);
}

void cSC4LotDeveloper::RemoveBuildingZotProp(cSC4Lot& lot, std::uint32_t zot) {
    if (!lot.Properties().HasProperty(kLotPropZot)) return;
    std::uint32_t current = 0;
    cSCPropertyHelp::GetPropertyValue(&lot.Properties(), kLotPropZot, current);
    if (zot == 6 && g_daily) g_daily->PostLotNotification(lot, 2);
    if (zot != 0 && current != zot) return;
    if (current != 0 && g_daily) g_daily->RemoveLotPropsWithZot(lot, current);
    SetCounter(lot, kLotPropZot, 0);
}

// Empty lots show zots on a sparse pattern: a diagonal for residential and commercial, a grid for industry and farms.
bool cSC4LotDeveloper::IsEmptyLotSuitableForZot(const cSC4Lot& lot, int x, int z) {
    const int zone = lot.GetZoneType();
    if (zone >= 1 && zone <= 6) return (x + z) % 4 == 0;
    if (zone >= 7 && zone <= 9) return x % 4 == 0 && z % 4 == 0;
    return false;
}

}  // namespace sc4
