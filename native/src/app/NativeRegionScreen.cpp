#include "app/NativeAudio.h"
#include "app/NativeJobs.h"
#include "app/NativeRegionScreen.h"
#include "app/NativeKeyboard.h"
#include "gz/WinKeyAcceleratorRes.h"
#include "app/NativeAnimationTicks.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>

#include "app/NativeBoot.h"
#include "app/NativeCity.h"
#include "app/NativeRegionTerrainGen.h"
#include "app/NativeUi.h"
#include "dbpf/DBPFReader.h"
#include "gz/Buffer.h"
#include "rz/cRZFile.h"
#include "sc4/cSTETerrain.h"
#include <chrono>
#include <random>
#include "lua/ISCLua.h"
#include "gz/RZServices.h"
#include "gz/WinCtrlMgr.h"
#include "gz/WinFont.h"
#include "gz/cIGZMessage2.h"
#include "rz/cRZMessage2Standard.h"
#include "sc4/App.h"
#include "sc4/Nation.h"
#include "sc4/RegionalCity.h"
#include "sc4/SC4UI.h"
#include "sc4/ServiceLocator.h"
#include "sc4/SCPropertyHelp.h"
#include "sc4/Exemplar.h"

namespace native {

using namespace sc4;

namespace {

RegionScreenServices g_services;

cISC4Nation* Nation() { return g_services.app ? g_services.app->GetNation() : nullptr; }
cISC4Region* ActiveRegion() {
    cISC4Nation* nation = Nation();
    return nation ? nation->GetActiveRegion() : nullptr;
}
cSC4RegionalCity* Concrete(cISC4RegionalCity* city) { return static_cast<cSC4RegionalCity*>(city); }

// Cached procedural heightmap for the active region (<regions>/<dir>/heightmap.bmp), used to render un-saved city
// previews on the Region Screen and seed terrain when entering an empty city tile.
std::string g_regionHmDir;
std::uint32_t g_regionHmW = 0, g_regionHmH = 0;
std::vector<std::uint8_t> g_regionHmGray;

bool EnsureRegionHeightmapLoaded(cISC4Region* region) {
    if (!region) return false;
    cIGZString* dirName = region->GetDirectoryName();
    if (!dirName || dirName->Strlen() == 0) return false;
    std::string dir = std::string(cSC4Nation::msRegionDirectory.ToChar()) + dirName->ToChar();
    if (!dir.empty() && dir.back() != '/') dir.push_back('/');
    if (g_regionHmDir != dir) {
        g_regionHmDir = dir;
        g_regionHmW = g_regionHmH = 0;
        g_regionHmGray.clear();
        const std::string hmPath = dir + "heightmap.bmp";
        if (cRZFile::FileExists(cRZString(hmPath.c_str()))) {
            native::LoadGrayscaleHeightFile(hmPath.c_str(), g_regionHmW, g_regionHmH, g_regionHmGray);
        }
    }
    return g_regionHmW > 0 && g_regionHmH > 0 && g_regionHmGray.size() >= static_cast<std::size_t>(g_regionHmW) * g_regionHmH;
}

bool SliceHeightmap(std::uint32_t srcX, std::uint32_t srcZ, std::uint32_t w, std::uint32_t h, std::vector<std::uint8_t>& out) {
    if (g_regionHmW == 0 || g_regionHmH == 0 || srcX + w > g_regionHmW || srcZ + h > g_regionHmH) return false;
    out.resize(static_cast<std::size_t>(w) * h);
    for (std::uint32_t y = 0; y < h; ++y) {
        std::memcpy(&out[static_cast<std::size_t>(y) * w], &g_regionHmGray[static_cast<std::size_t>(srcZ + y) * g_regionHmW + srcX], w);
    }
    return true;
}

void RegionImportScaleAndSeaLevel(float& outScale, float& outSeaLevel) {
    static bool sCached = false;
    static float sScale = 3.0f;
    static float sSeaLevel = 250.0f;
    if (!sCached && SL::spRM) {
        sCached = true;
        void* raw = nullptr;
        const cGZPersistResourceKey key{0x6534284a, 0x88cd66e9, 1};
        if (SL::spRM->GetResource(key, 0xa52160f5, &raw, 0, nullptr) && raw) {
            auto* exemplar = static_cast<cISCResExemplar*>(raw);
            if (const cISCPropertyHolder* holder = exemplar->AsISCPropertyHolder()) {
                float v = 0.0f;
                if (cSCPropertyHelp::GetPropertyValue(holder, 0x48cd7b28, v) && v > 0.0f) sScale = v;
                if (cSCPropertyHelp::GetPropertyValue(holder, 0x48cd7b21, v) && v > 0.0f) sSeaLevel = v;
            }
            exemplar->Release();
        }
    }
    outScale = sScale;
    outSeaLevel = sSeaLevel;
}

cGZBuffer* BufferFromBgra(std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& bgra) {
    if (w == 0 || h == 0 || bgra.size() < static_cast<std::size_t>(w) * h * 4u) return nullptr;
    auto* buf = new cGZBuffer();
    buf->AddRef();
    buf->Init(w, h, cGZBufferColorType{kBufferColorARGB8888, 32});
    auto* dst = static_cast<std::uint8_t*>(buf->GetColorSurfaceBits());
    const std::uint32_t stride = buf->GetColorSurfaceStride();
    for (std::uint32_t y = 0; y < h; ++y) {
        std::memcpy(dst + static_cast<std::size_t>(y) * stride, &bgra[static_cast<std::size_t>(y) * w * 4u], static_cast<std::size_t>(w) * 4u);
    }
    return buf;
}

// ---- a CPU bitmap as the window system's buffer (the region snapshots) --------------------------------------------------------
class BitmapBuffer final : public IWinBuffer {
public:
    BitmapBuffer() { buffer_ = new cGZBuffer(); buffer_->AddRef(); }
    explicit BitmapBuffer(cGZBuffer* adopted) : buffer_(adopted) {}   // takes the caller's reference
    ~BitmapBuffer() { if (buffer_) buffer_->Release(); }
    bool QueryInterface(std::uint32_t, void**) override { return false; }
    std::uint32_t AddRef() override { return ++refs_; }
    std::uint32_t Release() override { if (--refs_ == 0) { delete this; return 0; } return refs_; }
    const cRZRect* GetBounds() const override { return buffer_->GetBufferArea(); }
    std::uint32_t MakeNativeColor(std::uint8_t r, std::uint8_t g, std::uint8_t b) override { return buffer_->ConvertRGBValueToNative(r, g, b); }
    void NativeToRGB(std::uint32_t n, std::uint8_t& r, std::uint8_t& g, std::uint8_t& b) override { buffer_->ConvertNativeValueToRGB(n, r, g, b); }
    void* GetDrawContext() override { return nullptr; }
    bool SetFadeAlpha(std::uint8_t) override { return false; }
    bool Init(int width, int height) override { return buffer_->Init(std::uint32_t(width), std::uint32_t(height), cGZBufferColorType{kBufferColorARGB8888, 32}); }
    bool Fill(std::uint32_t color, const cRZRect& rect) override { return buffer_->Fill(color, rect, nullptr); }
    gz::IDrawTargetBuffer* AsDrawSource() override { return buffer_; }
    cGZBuffer* Pixels() { return buffer_; }

private:
    int refs_ = 1;
    cGZBuffer* buffer_;
};

// ---- the screen's notification helper (cRZAutoMsg2Notification) --------------------------------------------------------------
class NotificationHelper final : public INotificationHelper {
public:
    void AddMessageTypes(const std::uint32_t* types, int count) override { types_.assign(types, types + count); }
    void AddAllNotifications(cIGZMessageTarget2* target) override {
        if (SL::spMS2) for (std::uint32_t type : types_) SL::spMS2->AddNotification(target, type);
    }
    void RemoveAllNotifications(cIGZMessageTarget2* target) override {
        if (SL::spMS2) for (std::uint32_t type : types_) SL::spMS2->RemoveNotification(target, type);
    }

private:
    std::vector<std::uint32_t> types_;
};

class Renderer final : public IRegionRenderer {
public:
    bool Init(int, int) override { return true; }
    void Shutdown() override {}
    void GetScreenOffsets(float& x, float& y) override { x = y = 0; }
};
// The animation tick manager (GZCOM 0xa9c73857 / iid 0x86ad10ed): Init / Shutdown / DoAnimationTick (vslots 0x18 / 0x20 / 0x48).
class FrameService final : public IRegionFrameService {
public:
    bool Init() override { return StartAnimationTicks(); }
    void Shutdown() override { StopAnimationTicks(); }
    void EndFrame() override { TickAnimation(); }
};
class EffectsManager final : public IEffectsManager {
public:
    bool Init() override { return true; }
    void Shutdown() override {}
};

// ---- a city, as the screen and the view see it ---------------------------------------------------------------------------------
class CityAdapter final : public IRegionalCity, public IRegionCityView {
public:
    explicit CityAdapter(cISC4RegionalCity* city) : city_(city) { city_->AddRef(); }
    ~CityAdapter() { city_->Release(); }
    // both bases are cIGZUnknown: one shared count
    bool QueryInterface(std::uint32_t, void**) override { return false; }
    std::uint32_t AddRef() override { return ++refs_; }
    std::uint32_t Release() override { if (--refs_ == 0) { delete this; return 0; } return refs_; }
    // IRegionalCity
    int GetPopulation() override { return Concrete(city_)->GetPopulation(); }
    bool IsOccupied() override { return Concrete(city_)->GetEstablished(); }
    void GetSize(int& w, int& h) override { Concrete(city_)->GetCitySize(w, h); }
    void GetName(cRZString& out) override { Concrete(city_)->GetCityName(out); }
    // IRegionCityView
    void GetPosition(int& x, int& z) const override { Concrete(city_)->GetPosition(x, z); }
    int GetPopulation() const override { return Concrete(city_)->GetPopulation(); }
    int GetCommercialJobs() const override { return Concrete(city_)->GetCommercialJobs(); }
    int GetIndustrialJobs() const override { return Concrete(city_)->GetIndustrialJobs(); }
    int GetMayorRating() const override { return Concrete(city_)->GetMayorRating(); }
    int GetDifficultyLevel() const override { return int(Concrete(city_)->GetDifficultyLevel()); }
    void GetCityName(cIGZString& out) const override { Concrete(city_)->GetCityName(out); }
    void GetMayorName(cIGZString& out) const override { Concrete(city_)->GetMayorName(out); }
    bool GetEstablished() const override { return Concrete(city_)->GetEstablished(); }
    double GetBudget() const override { return Concrete(city_)->GetBudget(); }
    int GetTutorialGUID() const override { return Concrete(city_)->GetTutorialGUID(); }
    bool IsTutorial() const override { return Concrete(city_)->IsTutorial(); }
    void GetPointsOfInterest(int type, std::vector<RegionalCityPointOfInterest>& out) override {
        out.clear();
        if (!city_) return;
        std::vector<cISC4RegionalCity::PointOfInterest> pts;
        Concrete(city_)->GetPointsOfInterest(static_cast<cISC4RegionalCity::PointOfInterestType>(type), pts);
        for (const auto& p : pts) {
            out.push_back({p.x, p.y, p.z});
        }

        // Fallback: If no POIs were stored in the regional city record (e.g. city was saved prior to POI fix),
        // extract active airport or seaport lots directly from the city package.
        if (out.empty()) {
            auto it = fallbackPois_.find(type);
            if (it != fallbackPois_.end()) {
                out = it->second;
                return;
            }
            cRZString savePath;
            Concrete(city_)->GetCitySaveFilePath(savePath);
            if (savePath.Strlen() > 0) {
                dbpf::Package package;
                if (package.Open(savePath.ToChar())) {
                    const uint32_t targetType = (type == 0) ? 0xaa2049a1 : 0xea230a28;
                    const uint32_t targetDevId = (type == 0) ? 0xca270e9d : 0xea29ad92;
                    const dbpf::Entry* entry = package.FindFirstOfType(targetType);
                    std::vector<uint8_t> bytes;
                    if (entry && package.Read(*entry, bytes)) {
                        std::vector<float> altitudes;
                        uint32_t verts = 0;
                        const dbpf::Entry* altEntry = package.Find(0xa9dd6ff4, 0xe98f9525, 1);
                        std::vector<uint8_t> altBytes;
                        if (altEntry && package.Read(*altEntry, altBytes) && altBytes.size() >= 2 + 65 * 65 * sizeof(float)) {
                            const size_t floatCount = (altBytes.size() - 2) / sizeof(float);
                            const auto side = static_cast<uint32_t>(std::round(std::sqrt(static_cast<double>(floatCount))));
                            if (static_cast<size_t>(side) * side == floatCount) {
                                verts = side;
                                altitudes.resize(floatCount);
                                std::memcpy(altitudes.data(), altBytes.data() + 2, floatCount * sizeof(float));
                            }
                        }

                        for (size_t i = 0; i + 10 <= bytes.size(); ++i) {
                            const uint16_t ver = static_cast<uint16_t>(bytes[i] | (bytes[i + 1] << 8));
                            const uint32_t dev = static_cast<uint32_t>(bytes[i + 2] | (bytes[i + 3] << 8) | (bytes[i + 4] << 16) | (bytes[i + 5] << 24));
                            if (ver == 1 && dev == targetDevId) {
                                const uint16_t count = static_cast<uint16_t>(bytes[i + 8] | (bytes[i + 9] << 8));
                                size_t pos = i + 10;
                                for (uint16_t c = 0; c < count && pos + 10 <= bytes.size(); ++c, pos += 10) {
                                    const int16_t cellX = static_cast<int16_t>(bytes[pos + 6] | (bytes[pos + 7] << 8));
                                    const int16_t cellZ = static_cast<int16_t>(bytes[pos + 8] | (bytes[pos + 9] << 8));
                                    float y = 250.0f;
                                    if (verts > 0 && cellX >= 0 && cellZ >= 0 &&
                                        static_cast<uint32_t>(cellX) < verts && static_cast<uint32_t>(cellZ) < verts) {
                                        y = altitudes[static_cast<size_t>(cellZ) * verts + static_cast<size_t>(cellX)];
                                    }
                                    out.push_back({(static_cast<float>(cellX) + 0.5f) * 16.0f, y, (static_cast<float>(cellZ) + 0.5f) * 16.0f});
                                }
                                break;
                            }
                        }
                    }
                }
            }
            fallbackPois_[type] = out;
        }
    }
    RegionCityRef* Ref() { return &ref_; }
    std::string SavePath() const { cRZString path; city_->GetCitySaveFilePath(path); return path.ToChar(); }
    void Adopt() { ref_ = static_cast<IRegionalCity*>(this); }

private:
    cISC4RegionalCity* city_;
    std::uint32_t refs_ = 0;
    RegionCityRef ref_;
    std::map<int, std::vector<RegionalCityPointOfInterest>> fallbackPois_;
};

// One adapter per regional city, found by its cell. (The region's cells map every cell of a city to the same record.)
std::map<cISC4RegionalCity*, std::unique_ptr<CityAdapter, void (*)(CityAdapter*)>> g_adapters;

CityAdapter* AdapterFor(cISC4RegionalCity* city) {
    auto it = g_adapters.find(city);
    if (it != g_adapters.end()) return it->second.get();
    auto adapter = std::unique_ptr<CityAdapter, void (*)(CityAdapter*)>(new CityAdapter(city), [](CityAdapter* a) { a->AddRef(); a->Release(); });
    CityAdapter* raw = adapter.get();
    raw->Adopt();
    g_adapters.emplace(city, std::move(adapter));
    return raw;
}

// cSC4TutorialRegistry::GetRegionalCity (i386 0x004522ba): the active region's city whose tutorial GUID is `guid` (not for
// -1), else the first whose name holds the GUID as eight hex digits.
CityAdapter* TutorialCityFor(int guid) {
    cISC4Region* region = ActiveRegion();
    if (!region) return nullptr;
    RegionCityList cities;
    region->GetAllCities(cities);
    char hex[16];
    std::snprintf(hex, sizeof hex, "%08x", static_cast<unsigned>(guid));
    for (auto& holder : cities) {
        cISC4RegionalCity* city = holder.get();
        if (!city) continue;
        if (guid != -1 && Concrete(city)->GetTutorialGUID() == guid) return AdapterFor(city);
        cRZString name;
        Concrete(city)->GetCityName(name);
        if (std::strstr(name.ToChar(), hex)) return AdapterFor(city);
    }
    return nullptr;
}

std::int32_t* InactiveTutorials() { return SL::spPreferences ? reinterpret_cast<std::int32_t*>(SL::spPreferences + 0xf34) : nullptr; }

CityAdapter* CityAt(int x, int z) {
    cISC4Region* region = ActiveRegion();
    if (!region) return nullptr;
    cRZAutoRefCount<cISC4RegionalCity>* holder = region->GetCity(x, z);
    return holder && holder->get() ? AdapterFor(holder->get()) : nullptr;
}

// ---- the region map's tiled canvas ----------------------------------------------------------------------------------------------
class TiledCanvas final : public sc4::ITiledScrollingCanvas {
public:
    bool QueryInterface(std::uint32_t, void**) override { return false; }
    std::uint32_t AddRef() override { return ++refs_; }
    std::uint32_t Release() override { if (--refs_ == 0) { delete this; return 0; } return refs_; }

    bool Init(int width, int height, int tileWidth, int tileHeight, sc4::ITiledScrollingCanvasSource* source) override {
        width_ = width; height_ = height; tileW_ = tileWidth; tileH_ = tileHeight; source_ = source;
        cols_ = (width + tileWidth - 1) / tileWidth;
        rows_ = (height + tileHeight - 1) / tileHeight;
        tiles_.clear();
        for (int i = 0; i < cols_ * rows_; ++i) tiles_.emplace_back(new Buffer(tileWidth, tileHeight, false), true);
        dirty_ = true;
        return true;
    }
    bool Shutdown() override { tiles_.clear(); cols_ = rows_ = 0; dirty_ = false; source_ = nullptr; return true; }
    void ScrollTo(int x, int y) override {
        scrollX_ = x;
        scrollY_ = y;
        InvalidateAllTiles();
    }
    void InvalidateRect(const cRZRect& rect) override {
        const int left = rect.left - scrollX_;
        const int top = rect.top - scrollY_;
        const int right = rect.right - scrollX_;
        const int bottom = rect.bottom - scrollY_;
        for (int r = 0; r < rows_; ++r)
            for (int c = 0; c < cols_; ++c)
                if (left < (c + 1) * tileW_ && right > c * tileW_ && top < (r + 1) * tileH_ && bottom > r * tileH_) {
                    tiles_[std::size_t(r * cols_ + c)].second = true;
                    dirty_ = true;
                }
    }
    void InvalidateAllTiles() override { for (auto& tile : tiles_) tile.second = true; dirty_ = true; }

    // Re-renders the dirty tiles and blits every tile onto the screen, every frame: the drifting clouds draw translucently
    // over the map each frame, so the map under them must be fresh (blitting only after a change let the clouds stack
    // up into solid white blocks). Returns false when there is nothing to draw.
    bool Draw() {
        if (!source_) return false;
        dirty_ = false;
        gz::cIGZDrawContext* screen = static_cast<gz::cIGZDrawContext*>(g_services.graphics->Primary()->GetDrawContext());
        for (int r = 0; r < rows_; ++r)
            for (int c = 0; c < cols_; ++c) {
                auto& tile = tiles_[std::size_t(r * cols_ + c)];
                if (tile.second) {
                    source_->RenderTile(tile.first->Pixels(), c * tileW_, r * tileH_);   // the CPU pixels: the cities are blended by hand
                    tile.second = false;
                }
                screen->Resume();
                const cRZRect from{0, 0, tileW_, tileH_}, to{c * tileW_, r * tileH_, (c + 1) * tileW_, (r + 1) * tileH_};
                screen->Blt(tile.first->Pixels(), from, to);
                screen->Suspend();
            }
        return true;
    }
    void MarkDirty() { dirty_ = true; }

private:
    std::uint32_t refs_ = 0;
    int width_ = 0, height_ = 0, tileW_ = 256, tileH_ = 256, cols_ = 0, rows_ = 0;
    int scrollX_ = 0, scrollY_ = 0;
    sc4::ITiledScrollingCanvasSource* source_ = nullptr;
    std::vector<std::pair<std::unique_ptr<Buffer>, bool>> tiles_;   // buffer, dirty
    bool dirty_ = false;
};
std::vector<TiledCanvas*> g_layers;

class ViewHost final : public sc4::IRegionViewHost {
public:
    sc4::ITiledScrollingCanvas* CreateTiledScrollingCanvas() override { auto* canvas = new TiledCanvas(); canvas->AddRef(); return canvas; }
    void AddRenderLayer(sc4::ITiledScrollingCanvas* canvas) override { g_layers.push_back(static_cast<TiledCanvas*>(canvas)); }
    void RemoveRenderLayer(sc4::ITiledScrollingCanvas* canvas) override {
        g_layers.erase(std::remove(g_layers.begin(), g_layers.end(), static_cast<TiledCanvas*>(canvas)), g_layers.end());
    }
    void InvalidateRenderer() override { for (TiledCanvas* layer : g_layers) layer->MarkDirty(); }
    int NextActiveTutorialCity() override {   // GetNextActive(region) -> the item's GUID
        sc4::cSC4TutorialRegistry* registry = TutorialRegistry();
        cISC4Region* region = ActiveRegion();
        cIGZString* dir = region ? region->GetDirectoryName() : nullptr;
        if (!registry || !dir) return -1;
        const sc4::cSC4TutorialRegistry::Item* item =
            registry->GetNextActive(dir->ToChar(), [](int guid) { return TutorialCityFor(guid) != nullptr; });
        return item ? item->guid : -1;
    }
    sc4::IRegionCityView* TutorialCity(int guid) override { return TutorialCityFor(guid); }
    bool TutorialItemHidesMayorName(int guid) override {
        sc4::cSC4TutorialRegistry* registry = TutorialRegistry();
        const sc4::cSC4TutorialRegistry::Item* item = registry ? registry->GetItem(guid) : nullptr;
        return item && item->active;
    }
    sc4::IRegionCityView* FindRegionalCity(int, int x, int z) override { return CityAt(x, z); }
    cIGZWin* CreateWindowFromScript(const cGZPersistResourceKey& key, cIGZWin* parent, std::uint32_t id) override {
        return g_services.createWindowFromScript ? g_services.createWindowFromScript(key, parent, id) : nullptr;
    }
    bool CreateRegionEffect(const char*, sc4::IRegionViewEffect**) override { return false; }
    // RZ::WCM()'s system font; a host without the control manager service (the Mac viewer) has the font seam.
    cIGZFont* LabelFont(std::uint32_t id) override {
        if (gz::cIGZWinCtrlMgr* controls = RZ::WCM()) {
            gz::IWinFont* font = controls->SystemFont(static_cast<int>(id));
            return font ? font->AsFont() : nullptr;
        }
        gz::IWinFontSource* fonts = gz::WinFontSource();
        gz::IWinFont* font = fonts ? fonts->Font(id) : nullptr;
        return font ? font->AsFont() : nullptr;
    }
    void LabelEllipsis(cIGZString& out) override {
        gz::cIGZWinCtrlMgr* controls = RZ::WCM();
        cIGZString* text = controls ? controls->DefaultText(0x5377be31) : nullptr;
        out.AssignFromCString(text ? text->ToChar() : "...");
    }
    sc4::cISCPropertyHolder* SignpostTuning() override { return nullptr; }
    cIGZWin* ChildWindowForCursorPos(cIGZWin* window, int x, int y) override { return nSC4UI::GetChildWindowForCursorPos(window, x, y); }
} g_viewHost;

// ---- the region view as the screen's IRegionView ------------------------------------------------------------------------------
class ViewAdapter final : public IRegionView {
public:
    ViewAdapter() {
        view_ = new sc4::cSC4WinRegionView(g_services.graphics ? static_cast<cIGZWinMgr*>(mgr()) : nullptr);
        view_->AddRef();
    }
    ~ViewAdapter() override {
        for (sc4::cSC4RegionViewCity* city : mirrors_) delete city;
        view_->Release();
    }
    static cIGZWinMgr* mgr();

    void AddCity(const RegionViewCity& city) override {
        auto* mirror = new sc4::cSC4RegionViewCity();
        mirror->left = city.left; mirror->top = city.top; mirror->x = city.x; mirror->z = city.z;
        mirror->mapX = city.mapX; mirror->mapY = city.mapY; mirror->size = city.size;
        if (city.snapshot) mirror->image = static_cast<BitmapBuffer*>(city.snapshot.get())->Pixels();
        if (city.mask) mirror->mask = static_cast<BitmapBuffer*>(city.mask.get())->Pixels();
        if (city.snapshotSmall) mirror->imageSmall = static_cast<BitmapBuffer*>(city.snapshotSmall)->Pixels();
        if (city.maskSmall) mirror->imageSmallAlt = static_cast<BitmapBuffer*>(city.maskSmall)->Pixels();
        BuildHitSpans(*mirror);
        BuildGridSpans(*mirror);
        mirrors_.push_back(mirror);
        copies_.push_back(std::make_unique<RegionViewCity>(city));
        view_->AddCity(mirror);
    }
    void UpdateCity(RegionViewCity* city) override {
        if (auto* m = MirrorOf(city->x, city->z)) {
            if (city->snapshot) m->image = static_cast<BitmapBuffer*>(city->snapshot.get())->Pixels();
            if (city->mask) m->mask = static_cast<BitmapBuffer*>(city->mask.get())->Pixels();
            if (city->snapshotSmall) m->imageSmall = static_cast<BitmapBuffer*>(city->snapshotSmall)->Pixels();
            if (city->maskSmall) m->imageSmallAlt = static_cast<BitmapBuffer*>(city->maskSmall)->Pixels();
            BuildHitSpans(*m);
            BuildGridSpans(*m);
            view_->UpdateCity(m);
        }
    }
    void SetScrollPos(int x, int y) override { view_->SetScrollPos(x, y); }
    RegionViewCity* GetCityAtPoint(int x, int y) override { return CopyOf(view_->GetCityAtPoint(x, y)); }
    RegionViewCity* GetSelectedCity() override { return CopyOf(view_->GetSelectedCity()); }
    void ClearSelection() override { view_->ClearSelection(); }
    void SetSignpostMode(bool mode, bool second) override { view_->SetSignpostMode(mode, second); }
    void EnableLabels(bool labels, bool second) override { view_->EnableLabels(labels, second); }
    void EnableGrid(bool on) override { view_->EnableGrid(on); }
    void EnableTutorialArrow(bool on) override { view_->EnableTutorialArrow(on); }
    void SetMapMode(int mode) override { view_->SetMapMode(mode); }
    void SelectCity(int x, int y) override { view_->SelectCity(x, y); }
    void GetRegionPlayfieldRect(RegionViewCity* city, cRZRect& out) override { if (auto* m = MirrorOf(city->x, city->z)) view_->GetRegionPlayfieldRect(*m, out); }
    void SetSignpostType(std::uint32_t type, std::uint32_t sub) override { view_->SetSignpostType(type, sub); }
    void SetScrollIndicator(bool on) override { view_->SetScrollIndicator(on); }
    void SetRegionIndex(int index) override { view_->SetRegionIndex(index); }
    void SetLabelColours(std::uint32_t a, std::uint32_t b) override { view_->SetLabelColours(a, b); }
    cIGZWin* AsWindow() override { return static_cast<cIGZWin*>(static_cast<cGZWin*>(view_)); }

private:
    // The hit-test runs of SC4CreateSpanList (threshold 0, no alpha bytes): per row, a start marker x | y << 16 and an end marker
    // (exclusive) for every run of pixels with any alpha; GetCityAtPoint tests membership by the parity of a lower_bound.
    static void BuildHitSpans(sc4::cSC4RegionViewCity& city) {
        city.hitSpans.clear();
        cIGZBuffer* image = city.image;
        if (!image) return;
        const std::uint32_t width = image->Width(), height = image->Height();
        for (std::uint32_t row = 0; row < height; ++row) {
            std::uint32_t start = 0;
            bool inside = false;
            for (std::uint32_t col = 0; col <= width; ++col) {
                const bool solid = col < width && (image->GetPixel(col, row) >> 24) != 0;
                if (solid && !inside) { start = col; inside = true; }
                else if (!solid && inside) {
                    city.hitSpans.push_back(start | (row << 16));
                    city.hitSpans.push_back(col | (row << 16));
                    inside = false;
                }
            }
        }
    }
    // The grid runs of SC4CreateSpanList (threshold 0x10, with alpha bytes): per row, start marker x | y << 16,
    // end marker (exclusive), followed by one alpha word per pixel of the run. Used for drawing the selected-city outline.
    static void BuildGridSpans(sc4::cSC4RegionViewCity& city) {
        city.gridSpans.clear();
        cIGZBuffer* mask = city.mask;
        if (!mask) return;
        const std::uint32_t width = mask->Width(), height = mask->Height();
        const bool locked = mask->Lock(cIGZBuffer::kLockRead);
        const auto* mBits = locked ? static_cast<const std::uint8_t*>(mask->GetColorSurfaceBits()) : nullptr;
        const std::uint32_t mPitch = locked ? mask->GetColorSurfaceStride() : 0;
        const std::uint32_t bpp = mask->GetBitsPerPixel();

        std::vector<std::uint32_t> runAlphas;
        for (std::uint32_t row = 0; row < height; ++row) {
            const auto* mrow = (mBits && bpp == 32) ? reinterpret_cast<const std::uint32_t*>(mBits + static_cast<std::size_t>(row) * mPitch) : nullptr;
            std::uint32_t start = 0;
            bool inside = false;
            for (std::uint32_t col = 0; col <= width; ++col) {
                std::uint32_t strength = 0;
                if (col < width) {
                    const std::uint32_t mv = mrow ? mrow[col] : mask->GetPixel(col, row);
                    strength = (mv >> 16) & 0xffu;
                }
                const bool solid = col < width && (strength >= 0x10);
                if (solid) {
                    if (!inside) {
                        start = col;
                        inside = true;
                        runAlphas.clear();
                    }
                    runAlphas.push_back(strength);
                } else if (inside) {
                    city.gridSpans.push_back(start | (row << 16));
                    city.gridSpans.push_back(col | (row << 16));
                    city.gridSpans.insert(city.gridSpans.end(), runAlphas.begin(), runAlphas.end());
                    inside = false;
                }
            }
        }
        if (locked) mask->Unlock(cIGZBuffer::kLockRead);
    }
    sc4::cSC4RegionViewCity* MirrorOf(int x, int z) {
        for (sc4::cSC4RegionViewCity* m : mirrors_) if (m->x == x && m->z == z) return m;
        return nullptr;
    }
    RegionViewCity* CopyOf(sc4::cSC4RegionViewCity* m) {
        if (!m) return nullptr;
        for (auto& c : copies_) if (c->x == m->x && c->z == m->z) return c.get();
        return nullptr;
    }
    sc4::cSC4WinRegionView* view_;
    std::vector<sc4::cSC4RegionViewCity*> mirrors_;
    std::vector<std::unique_ptr<RegionViewCity>> copies_;
};

// ---- the screen's host --------------------------------------------------------------------------------------------------------------
class ScreenHost final : public IRegionScreenHost {
public:
    cIGZMessageServer2* MessageServer2() override { return SL::spMS2; }
    cIGZCommandServer* CommandServer() override { return native::GameCommandServer(); }   // the region keys' commands
    std::uint8_t* Preferences() override { return g_services.app->GetPreferences(); }
    void SavePreferences() override { g_services.app->SavePreferences(); }
    int DoubleClickTimeMs() override { return 500; }
    void PlayUiSound(std::uint32_t soundId) override { PostSoundSystemEvent(1, soundId); }
    cIGZUnknown* GraphicSystemObject() override { return nullptr; }
    void SetTerrainMap(cSC4RegionalTerrainMap*) override {}
    void SetViewUtilities(IRegionRenderer*) override {}
    void ClearEffectsManagerGlobal() override {}
    void ClearViewGlobals() override {}
    void ClearTerrainMapGlobal() override {}
    void FlushResources() override {}
    IRegionRenderer* CreateRenderer() override { return &renderer_; }
    IRegionFrameService* CreateFrameService() override { return &frame_; }
    IEffectsManager* CreateEffectsManager() override { return &effects_; }
    cIGZWinKeyAccelerator* CreateKeyAccelerator() override { return native::CreateGameKeyAccelerator(gz::kKeyAcceleratorRegionView); }
    INotificationHelper* CreateNotificationHelper() override { return &notifications_; }
    cIGZMessage2Standard* CreateStandardMessage() override { auto* m = new cRZMessage2Standard(); m->AddRef(); return m; }
    void PostEngineMessage(std::uint32_t type) override {
        if (!SL::spMS2) return;
        cRZAutoRefCount<cRZMessage2Standard> message(new cRZMessage2Standard());
        message->SetType(type);
        SL::spMS2->MessagePost(message.get(), false);
    }

    int RegionCount() override { return Nation() ? int(Nation()->GetRegionCount()) : 0; }
    int CurrentRegionIndex() override { return Nation() ? Nation()->GetActiveRegionIndex() : 0; }
    void UpdateRegionViewState() override {}
    bool PreviousRegionIndex(int&) override { return false; }
    void SelectRegion(int index) override { if (Nation()) Nation()->SetActiveRegion(std::uint32_t(index)); }
    const char* RegionNameAt(int index) override {
        cISC4Region* region = Nation() ? Nation()->GetRegion(std::uint32_t(index)) : nullptr;
        cIGZString* name = region ? region->GetName() : nullptr;
        return name ? name->ToChar() : nullptr;
    }
    const char* RegionName() override { return RegionNameAt(CurrentRegionIndex()); }
    // cISC4App::RequestGoToRegionView(false): the region screen is destroyed and rebuilt for the active region. The
    // region screen's own button calls this, so the rebuild waits for the end of the frame.
    bool ReloadRegion() override {
        static int pending = -1;
        if (pending >= 0) return true;
        pending = RegisterFrameSwap([] {
            UnregisterFrameSwap(pending);
            pending = -1;
            // RequestGoToRegionView(false) with no city open: destroy the current screen, make a region screen. The app's own
            // screen hooks are only installed with a city, so the nation host's (the app window's) do it here.
            if (::INationHost* nation = ::NationHost()) {
                nation->DestroyCurrentScreen();
                nation->CreateRegionScreen();
            }
        });
        return true;
    }
    void RequestQuitFromRegion(bool ask) override { if (cSC4App* app = BootApplication()) app->RequestQuitFromRegion(ask); }
    void DeleteRegion(int index) override { if (Nation() && index >= 0) Nation()->DeleteRegion(std::uint32_t(index)); }
    bool RegionCellBounds(int& left, int& top, int& right, int& bottom) override {
        cISC4Region* region = ActiveRegion();
        if (!region) return false;
        sc4::SC4RectT<int> rect;
        region->GetBoundingRect(rect);
        left = rect.x0; top = rect.z0; right = rect.x1; bottom = rect.z1;
        return true;
    }
    int CitySnapshotSet() override {
        cISC4Region* region = ActiveRegion();
        return region ? static_cast<int>(region->GetBaseTerrainType()) : 0;
    }
    void CityLocations(std::vector<cISC4Region::cLocation>& out) override {
        if (cISC4Region* region = ActiveRegion()) region->GetCityLocations(out);
    }
    RegionCityRef* FindCity(int x, int z) override { CityAdapter* adapter = CityAt(x, z); return adapter ? adapter->Ref() : nullptr; }
    RegionCityRef* FindOrCreateCity(const RegionViewCity& city, bool create) override {
        if (RegionCityRef* existing = FindCity(city.x, city.z)) return existing;
        if (!create) return nullptr;
        cISC4Region* region = ActiveRegion();
        if (!region) return nullptr;
        auto* rc = new cSC4RegionalCity();
        rc->AddRef();
        rc->Init();
        const int edge = 1 << (city.size & 0x1fu);
        rc->SetCitySize(edge, edge);
        rc->SetPosition(city.x, city.z, false);
        cRZString defaultName("New City");
        LoadLocalizedString(0x6a231eaa, 0xaa738c4e, defaultName);
        rc->SetCityName(defaultName);
        region->InsertCity(rc);
        rc->Release();
        return FindCity(city.x, city.z);
    }
    bool LaunchRegionCityByName(const cRZString&, RegionCityRef*) override { return false; }
    void ClearRegionViewSlot() override {}
    std::uint32_t LaunchCityFromRegion(RegionCityRef* ref) override {
        auto* adapter = ref ? dynamic_cast<CityAdapter*>(ref->get()) : nullptr;
        if (std::getenv("SC4_DEBUG")) std::fprintf(stderr, "launch city adapter=%p\n", (void*)adapter);
        if (!adapter) return 0;
        const std::string path = adapter->SavePath();
        if (std::getenv("SC4_DEBUG")) std::fprintf(stderr, "launch city path \"%s\"\n", path.c_str());
        int x = 0, z = 0;
        adapter->GetPosition(x, z);
        cISC4Region* region = ActiveRegion();
        cRZAutoRefCount<cISC4RegionalCity>* holder = region ? region->GetCity(x, z) : nullptr;
        if (!path.empty() && cRZFile::FileExists(cRZString(path.c_str()))) {
            return g_services.loadCity && g_services.loadCity(path, holder) ? 1u : 0u;
        }
        if (!g_services.newCity) return 0u;
        bool hasSub = false;
        if (EnsureRegionHeightmapLoaded(region)) {
            int cw = 1, ch = 1;
            adapter->GetSize(cw, ch);
            const std::uint32_t vertsX = static_cast<std::uint32_t>(cw << 6) + 1u;
            const std::uint32_t vertsZ = static_cast<std::uint32_t>(ch << 6) + 1u;
            std::vector<std::uint8_t> sub;
            if (x >= 0 && z >= 0 && SliceHeightmap(static_cast<std::uint32_t>(x) << 6, static_cast<std::uint32_t>(z) << 6, vertsX, vertsZ, sub)) {
                native::SetNewCityHeightImage(sub.data(), vertsX, vertsZ);
                hasSub = true;
            }
        }
        const bool created = g_services.newCity(holder, false);
        if (hasSub) native::ClearNewCityHeightImage();
        return created ? 1u : 0u;
    }
    void QuitToRegionSelect(bool) override {}

    IRegionView* CreateRegionView() override { return new ViewAdapter(); }
    IWinBuffer* LoadRegionScreenSnapshot(std::uint32_t instance) override {
        cGZBuffer* image = g_services.loadBitmap ? g_services.loadBitmap(0x6a1eed2c, instance) : nullptr;
        return image ? new BitmapBuffer(image) : nullptr;
    }
    IWinBuffer* CreateBlankDisplayBuffer() override { return new BitmapBuffer(); }
    // The pictures a city file carries for the region map: PNG records {0x8a2482b9, 0x4a2482bb, 0} (satellite) and 2 (its mask),
    // and {0x8a2482b9, 0x4a2482bb, 4} (transportation map) and 6 (its mask).
    bool LoadCityThumbnails(int x, int z, IWinBuffer** image, IWinBuffer** mask,
                            IWinBuffer** imageSmall = nullptr, IWinBuffer** maskSmall = nullptr) override {
        cISC4Region* region = ActiveRegion();
        cRZAutoRefCount<cISC4RegionalCity>* holder = region ? region->GetCity(x, z) : nullptr;
        if (holder && holder->get() && DecodeFunction()) {
            cRZString path;
            Concrete(holder->get())->GetCitySaveFilePath(path);
            dbpf::Package package;
            if (package.Open(path.ToChar())) {
                auto load = [&](std::uint32_t instance) -> IWinBuffer* {
                    const dbpf::Entry* entry = package.Find(0x8a2482b9, 0x4a2482bb, instance);
                    std::vector<std::uint8_t> bytes;
                    if (!entry || !package.Read(*entry, bytes)) return nullptr;
                    cGZBuffer* decoded = DecodeFunction()(bytes);
                    return decoded ? new BitmapBuffer(decoded) : nullptr;
                };
                *image = load(0);
                *mask = load(2);
                if (imageSmall) *imageSmall = load(4);
                if (maskSmall) *maskSmall = load(6);

                if (*image) {
                    if (std::getenv("SC4_DEBUG")) std::printf("region: city %d,%d thumbnail loaded from %s\n", x, z, path.ToChar());
                    return true;
                }
            }
        }
        if (region && x >= 0 && z >= 0 && EnsureRegionHeightmapLoaded(region)) {
            std::vector<cISC4Region::cLocation> locations;
            region->GetCityLocations(locations);
            for (const auto& loc : locations) {
                if (loc.x != x || loc.z != z) continue;
                const std::uint32_t edge = 1u << (loc.size & 0x1fu);
                const std::uint32_t verts = (edge << 6) + 1u;
                std::vector<std::uint8_t> sub;
                if (!SliceHeightmap(static_cast<std::uint32_t>(x) << 6, static_cast<std::uint32_t>(z) << 6, verts, verts, sub)) break;
                float scale = 3.0f;
                float seaLevel = 250.0f;
                RegionImportScaleAndSeaLevel(scale, seaLevel);
                std::vector<float> altitudes(sub.size());
                for (std::size_t i = 0; i < sub.size(); ++i) altitudes[i] = static_cast<float>(sub[i]) * scale;
                std::uint32_t tw = 0, th = 0;
                std::vector<std::uint8_t> colorBgra, maskBgra;
                if (native::RenderRegionCityThumbnail(altitudes.data(), verts, verts, seaLevel, tw, th, colorBgra, maskBgra, false)) {
                    cGZBuffer* imgBuf = BufferFromBgra(tw, th, colorBgra);
                    cGZBuffer* mskBuf = BufferFromBgra(tw, th, maskBgra);
                    if (imgBuf && mskBuf) {
                        *image = new BitmapBuffer(imgBuf);
                        *mask = new BitmapBuffer(mskBuf);

                        // Also render transportation thumbnail for map mode 1
                        if (imageSmall && maskSmall) {
                            std::uint32_t twT = 0, thT = 0;
                            std::vector<std::uint8_t> colorTransBgra, maskTransBgra;
                            if (native::RenderRegionCityThumbnail(altitudes.data(), verts, verts, seaLevel, twT, thT, colorTransBgra, maskTransBgra, true)) {
                                cGZBuffer* imgTBuf = BufferFromBgra(twT, thT, colorTransBgra);
                                cGZBuffer* mskTBuf = BufferFromBgra(twT, thT, maskTransBgra);
                                if (imgTBuf && mskTBuf) {
                                    *imageSmall = new BitmapBuffer(imgTBuf);
                                    *maskSmall = new BitmapBuffer(mskTBuf);
                                } else {
                                    if (imgTBuf) imgTBuf->Release();
                                    if (mskTBuf) mskTBuf->Release();
                                }
                            }
                        }
                        return true;
                    }
                    if (imgBuf) imgBuf->Release();
                    if (mskBuf) mskBuf->Release();
                }
                break;
            }
        }
        return false;
    }

    // The region screen's tuning exemplar {0x6534284a, 0x690f693f, 0xaa383bfe} (ReadTunableValues, Mac i386 0x0019fbde): scroll
    // speeds, city half-sizes, water erosion, the grid / label colours and the cloud opacity. One reference, released by the
    // caller through the holder (it is the exemplar itself).
    cISCPropertyHolder* CreateTuningProperties() override {
        if (!SL::spRM) return nullptr;
        void* raw = nullptr;
        const cGZPersistResourceKey key{0x6534284a, 0x690f693f, 0xaa383bfe};
        if (!SL::spRM->GetResource(key, 0xa52160f5, &raw, 0, nullptr) || !raw) return nullptr;
        return static_cast<cISCResExemplar*>(raw)->AsISCPropertyHolder();
    }
    // Property 0xca383cb1: the clouds' opacity range, two bytes.
    bool CloudOpacityBytes(cISCPropertyHolder* holder, std::uint8_t& first, std::uint8_t& second) override {
        std::vector<std::uint8_t> bytes;
        if (!holder || !cSCPropertyHelp::GetPropertyValue(holder, 0xca383cb1, bytes) || bytes.size() < 2) return false;
        first = bytes[0];
        second = bytes[1];
        return true;
    }
    bool CameraBasis(RegionCameraBasis&) override { return false; }
    void SetWaterErosionTunables(std::uint32_t clicks, std::uint32_t flowSteps, std::uint32_t smoothing) override {
        auto& s = sc4::cSTETerrain::Statics();
        s.imageImportWaterErosionIterations = static_cast<std::int32_t>(clicks);
        s.imageImportFlowSteps = static_cast<std::int32_t>(flowSteps);
        s.imageImportSmoothingIterations = static_cast<std::int32_t>(smoothing);
    }
    void SetRegionHeightGlobals(std::uint32_t base, std::uint32_t other) override {
        cSC4Region::sBaseTerrainTypeHeight[0] = base;
        cSC4Region::sBaseTerrainTypeHeight[1] = other;
    }
    void ActivatePanelButton(cIGZWin*, cIGZWin*) override {}
    void RunGameOptionsDialog() override {
        native::RunGameOptionsDialog([] { return BootApplication() ? BootApplication()->GetPreferences() : nullptr; });
    }
    void RunAudioOptionsDialog() override {
        native::RunAudioOptionsDialog([] { return BootApplication() ? BootApplication()->GetPreferences() : nullptr; });
    }
    void RunGraphicOptionsDialog() override {
        native::RunGraphicOptionsDialog([] { return BootApplication() ? BootApplication()->GetPreferences() : nullptr; });
    }
    void FormatNumber(int value, cRZString& out) override {
        // thousands separated by commas, as the English language utility makes them
        std::string digits = std::to_string(value < 0 ? -value : value);
        for (int i = int(digits.size()) - 3; i > 0; i -= 3) digits.insert(std::size_t(i), ",");
        out = cRZString(((value < 0 ? "-" : "") + digits).c_str());
    }
    int CreateNewRegion(const std::string& name, std::uint32_t baseTerrainType) override {
        cISC4Nation* nation = Nation();
        if (!nation || name.empty()) return -1;
        const std::uint32_t index = nation->AddNewRegion(cRZString(name.c_str()));
        cISC4Region* region = nation->GetRegion(index);
        if (!region) return -1;
        region->Init();
        std::vector<cISC4Region::cLocation> locations;
        region->GetCityLocations(locations);
        region->SetBaseTerrainType(baseTerrainType == 1 ? cISC4Region::kBaseTerrainType1 : cISC4Region::kBaseTerrainType0);
        region->Shutdown();

        const char* flatEnv = std::getenv("SC4_FLAT_REGION");
        if ((!flatEnv || !*flatEnv) && !locations.empty()) {
            std::uint32_t maxX = 0, maxZ = 0;
            for (const auto& loc : locations) {
                const std::uint32_t edge = 1u << (loc.size & 0x1fu);
                maxX = std::max(maxX, static_cast<std::uint32_t>(loc.x) + edge);
                maxZ = std::max(maxZ, static_cast<std::uint32_t>(loc.z) + edge);
            }
            if (cIGZString* dirName = region->GetDirectoryName(); dirName && dirName->Strlen() != 0 && maxX > 0 && maxZ > 0) {
                std::uint64_t seed = 0;
                if (const char* seedEnv = std::getenv("SC4_REGION_SEED"); seedEnv && *seedEnv) {
                    seed = std::strtoull(seedEnv, nullptr, 0);
                } else {
                    std::random_device rd;
                    const auto now = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
                    seed = (static_cast<std::uint64_t>(rd()) << 32) ^ rd() ^ std::hash<std::string>{}(name) ^ now;
                }
                std::vector<std::uint8_t> gray;
                const std::uint32_t hmW = (maxX << 6) + 1u;
                const std::uint32_t hmH = (maxZ << 6) + 1u;
                float scale = 3.0f;
                float seaLevel = 250.0f;
                RegionImportScaleAndSeaLevel(scale, seaLevel);
                if (native::GenerateProceduralRegionHeightmap({hmW, hmH, baseTerrainType, seed, seaLevel, scale}, gray)) {
                    std::string dir = std::string(cSC4Nation::msRegionDirectory.ToChar()) + dirName->ToChar();
                    if (!dir.empty() && dir.back() != '/') dir.push_back('/');
                    native::SaveGrayscaleBmp(dir + "heightmap.bmp", hmW, hmH, gray);
                    g_regionHmDir.clear();
                }
            }
        }
        return static_cast<int>(index);
    }
    void ShowRegionMessage(std::uint32_t group, std::uint32_t titleInstance, std::uint32_t bodyInstance) override {
        cRZString title, body;
        LoadLocalizedString(group, titleInstance, title);
        LoadLocalizedString(group, bodyInstance, body);
        ShowRegionErrorDialog(title.Strlen() ? title.ToChar() : "Error", body.Strlen() ? body.ToChar() : "");
    }
    void ShowRegionErrorDialog(const std::string& title, const std::string& message) override {
        std::fprintf(stderr, "region dialog: %s - %s\n", title.c_str(), message.c_str());
        if (RZ::WM() && nSC4UI::Host() && nSC4UI::Host()->PopupModalDialogsEnabled()) {
            nSC4UI::GenericNotificationDialog(cRZString(title.c_str()), cRZString(message.c_str()));
        }
    }
    bool PickHeightFieldFile(cRZString& outPath) override {
        if (const char* env = std::getenv("SC4_HEIGHTMAP_FILE"); env && *env) {
            outPath = cRZString(env);
            return true;
        }
        std::string picked;
        if (!g_services.pickHeightFieldFile || !g_services.pickHeightFieldFile(picked) || picked.empty()) return false;
        outPath = cRZString(picked.c_str());
        return true;
    }
    bool LoadHeightFieldGrayscale(const cRZString& path, std::uint32_t& outWidth, std::uint32_t& outHeight,
                                  std::vector<std::uint8_t>& outGray) override {
        return native::LoadGrayscaleHeightFile(path.ToChar(), outWidth, outHeight, outGray);
    }
    bool DeleteRegionalCity(RegionCityRef* ref) override {
        auto* adapter = ref ? dynamic_cast<CityAdapter*>(ref->get()) : nullptr;
        cISC4Region* region = ActiveRegion();
        if (!adapter || !region) return false;
        int x = 0, z = 0;
        adapter->GetPosition(x, z);
        cRZAutoRefCount<cISC4RegionalCity>* holder = region->GetCity(x, z);
        if (!holder || !holder->get()) return false;
        cISC4RegionalCity* rc = holder->get();
        g_adapters.erase(rc);
        region->DeleteCity(holder);
        return true;
    }
    bool BuildCityFromHeightMap(const RegionViewCity& city, const std::uint8_t* grayPixels,
                                std::uint32_t width, std::uint32_t height) override {
        cSC4App* app = g_services.app;
        cISC4Region* region = ActiveRegion();
        if (!app || !region || !g_services.newCity || !grayPixels || width == 0 || height == 0) return false;
        native::SetNewCityHeightImage(grayPixels, width, height);
        FindOrCreateCity(city, true);
        cRZAutoRefCount<cISC4RegionalCity>* holder = region->GetCity(city.x, city.z);
        const bool created = holder && g_services.newCity(holder, true);
        native::ClearNewCityHeightImage();
        if (!created) return false;
        cRZString savePath;
        if (cISC4City* c = app->GetCity()) c->GetCitySaveFilePath(savePath);
        const bool saved = savePath.Strlen() != 0 && app->SaveCity(savePath, false);
        app->CloseCity();
        if (SL::spMS2) {
            for (int i = 0; i < 16 && SL::spMS2->GetMessageQueueSize() != 0; ++i) SL::spMS2->OnTick(0);
        }
        return saved;
    }

private:
    Renderer renderer_;
    FrameService frame_;
    EffectsManager effects_;
    NotificationHelper notifications_;
} g_screenHost;

cIGZWinMgr* g_winMgr = nullptr;

}  // namespace

cIGZWinMgr* ViewAdapter::mgr() { return g_winMgr; }

void InstallRegionScreenHost(const RegionScreenServices& services) {
    g_services = services;
    g_winMgr = RZ::WM();
    sc4::SetRegionScreenHost(&g_screenHost);
    sc4::SetRegionViewHost(&g_viewHost);
}

bool DrawRegionLayers() {
    bool drew = false;
    for (TiledCanvas* layer : g_layers) drew = layer->Draw() || drew;
    return drew;
}

void InstallScriptResources();   // app/NativeAutomataScripts.cpp

// The app's scripting host (SL::spLua's cISCLua view, iid 0xea10c4a2; borrowed).
static cISCLua* RegistryLua() {
    cISCLua* lua = nullptr;
    if (SL::spLua && SL::spLua->QueryInterface(0xea10c4a2, reinterpret_cast<void**>(&lua)) && lua) lua->Release();
    return lua;
}

namespace {
sc4::cSC4TutorialRegistry& RegistryObject() {
    static auto* registry = new sc4::cSC4TutorialRegistry();   // program lifetime
    return *registry;
}
cISCLua* g_registryLua = nullptr;   // the Lua the registry was last read from (cSC4TutorialRegistry +0x30)
bool g_registryReady = false;
}  // namespace

sc4::cSC4TutorialRegistry* TutorialRegistry() {
    sc4::cSC4TutorialRegistry& registry = RegistryObject();
    static bool tried = false;
    bool& ready = g_registryReady;
    if (!tried) {
        cISCLua* lua = RegistryLua();
        if (!lua) return nullptr;   // try again once the app has its Lua
        tried = true;
        g_registryLua = lua;
        InstallScriptResources();   // the loader reads tutorial_registry.lua from the game's packages
        bool listChanged = false;
        ready = registry.Init(lua, InactiveTutorials(), &listChanged);
        if (ready && listChanged && g_services.app) g_services.app->SavePreferences();
        if (std::getenv("SC4_DEBUG")) {
            std::size_t count = 0;
            for (const auto& entry : registry.Items()) count += entry.second.size();
            std::fprintf(stderr, "tutorial registry: %s, %zu tutorials\n", ready ? "read" : "FAILED", count);
        }
    }
    return ready ? &registry : nullptr;
}

// cSC4TutorialRegistry::SetLua (Mac i386 0x00452f2e), reached through cSC4AdvisorSystem::reload_data: a city's scripts have
// run its tutorials' task tables (set_task_range fills each tutorial's task_first / task_count), so the registry is read
// again from the city's Lua. Deviation: the original skips a Lua it already holds; the native region screen reads the
// registry early from the one Lua the app and the city share, before any tutorial script ran, so the city's call re-reads.
bool SetTutorialRegistryLua(cISCLua* lua) {
    if (!lua) return false;
    sc4::cSC4TutorialRegistry& registry = RegistryObject();
    registry.Shutdown();
    g_registryLua = lua;
    g_registryReady = registry.Init(lua, InactiveTutorials(), nullptr);
    if (std::getenv("SC4_DEBUG")) std::fprintf(stderr, "tutorial registry: read again from the city's scripts: %s\n", g_registryReady ? "ok" : "FAILED");
    return g_registryReady;
}

void SetTutorialActive(int guid, bool active) {
    sc4::cSC4TutorialRegistry* registry = TutorialRegistry();
    if (registry && registry->SetActive(guid, active, InactiveTutorials()) && g_services.app) g_services.app->SavePreferences();
}

}  // namespace native
