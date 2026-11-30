#include "gz/GimexFactory.h"
#include "gz/Buffer.h"
#include "app/NativeWinMgr.h"
#include "app/NativeCity.h"
#include "app/NativeHeightField.h"
#include "app/NativeSnapshot.h"
#include "app/NativeAudio.h"
#include "app/NativeJobs.h"
#include "app/NativeRegionScreen.h"
#include "sc4/SLString.h"
#include "app/NativeKeyboard.h"
#include "gz/WinKeyAcceleratorRes.h"
#include "app/NativeAnimationTicks.h"
#include "sc4/AnimationTickManager.h"

#include <algorithm>
#include <list>
#include <spawn.h>
#include <string>
#include <sys/wait.h>

extern char** environ;
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>

#include "app/NativeBoot.h"
#include "app/NativeUi.h"
#include "dbpf/DBPFReader.h"
#include "lua/ISCLua.h"
#include "gz/RZServices.h"
#include "gz/WinCtrlMgr.h"
#include "gz/WinFont.h"
#include "gz/cIGZMessage2.h"
#include "rz/cRZMessage2Standard.h"
#include "sc4/App.h"
#include "sc4/Nation.h"
#include "sc4/RegionCityImages.h"
#include "sc4/RegionGenerator.h"
#include "sc4/RegionLayoutEditor.h"
#include "sc4/RegionalCity.h"
#include "sc4/SaveGame.h"
#include "sc4/SC4UI.h"
#include "sc4/ServiceLocator.h"
#include "sc4/SCPropertyHelp.h"
#include "sc4/Exemplar.h"
#include "sc4/WinRegionBuilder.h"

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
// InitApplicationServices (i386 0x001a114a) creates a NEW manager each time, so the region never inherits the city's pause count
// (cSC4App::PartialCloseCity pauses the animation and nothing resumes it): the shared native manager is shut down first.
class FrameService final : public IRegionFrameService {
public:
    bool Init() override {
        StopAnimationTicks();
        const bool ok = StartAnimationTicks();
        if (std::getenv("SC4_PAUSEDEBUG") && AnimationTickManager())
            std::printf("game pause: region animation ticks start, paused %d\n", int(AnimationTickManager()->IsAnimationSystemPaused()));
        return ok;
    }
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
    void GetPointsOfInterest(int, std::vector<RegionalCityPointOfInterest>&) override {}
    RegionCityRef* Ref() { return &ref_; }
    std::string SavePath() const { cRZString path; city_->GetCitySaveFilePath(path); return path.ToChar(); }
    void Adopt() { ref_ = static_cast<IRegionalCity*>(this); }

private:
    cISC4RegionalCity* city_;
    std::uint32_t refs_ = 0;
    RegionCityRef ref_;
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

// ---- the region map's tiled canvas (world-space LRU tile cache) ----------------------------------------------------------------
class TiledCanvas final : public sc4::ITiledScrollingCanvas {
public:
    static constexpr std::size_t kMaxCachedTiles = 128;   // 128 * 256x256 * 4 B = 32 MB ceiling

    bool QueryInterface(std::uint32_t, void**) override { return false; }
    std::uint32_t AddRef() override { return ++refs_; }
    std::uint32_t Release() override { if (--refs_ == 0) { delete this; return 0; } return refs_; }

    bool Init(int width, int height, int tileWidth, int tileHeight, sc4::ITiledScrollingCanvasSource* source) override {
        const bool sameLayout = (tileW_ == tileWidth && tileH_ == tileHeight && source_ == source);
        width_ = width; height_ = height; tileW_ = tileWidth; tileH_ = tileHeight; source_ = source;
        if (!sameLayout) {
            lru_.clear();
            index_.clear();
        }
        return true;
    }
    bool Shutdown() override {
        lru_.clear();
        index_.clear();
        source_ = nullptr;
        return true;
    }
    void ScrollTo(int x, int y) override { scrollX_ = x; scrollY_ = y; }
    void SetZoom(float zoom) override {
        const float clamped = std::clamp(zoom, 0.02f, 1.0f);
        if (std::fabs(zoom_ - clamped) < 1e-5f) return;
        zoom_ = clamped;
    }
    float Zoom() const override { return zoom_; }
    void InvalidateRect(const cRZRect& rect) override {
        if (tileW_ <= 0 || tileH_ <= 0 || rect.left >= rect.right || rect.top >= rect.bottom) return;
        for (auto& item : lru_) {
            const int lodScale = 1 << item.first.lod;
            const int worldW = tileW_ * lodScale;
            const int worldH = tileH_ * lodScale;
            const int tileLeft = item.first.tx * worldW;
            const int tileTop = item.first.ty * worldH;
            if (rect.left < tileLeft + worldW && tileLeft < rect.right &&
                rect.top < tileTop + worldH && tileTop < rect.bottom) {
                item.second.dirty = true;
            }
        }
    }
    void InvalidateAllTiles() override {
        for (auto& item : lru_) item.second.dirty = true;
    }

    // Re-renders dirty visible world tiles and blits them into viewport space every frame: drifting clouds composite
    // translucently over the map each frame, while off-screen world tiles remain cached in LRU up to kMaxCachedTiles.
    bool Draw() {
        if (!source_ || width_ <= 0 || height_ <= 0 || tileW_ <= 0 || tileH_ <= 0) return false;
        gz::cIGZDrawContext* screen = static_cast<gz::cIGZDrawContext*>(g_services.graphics->Primary()->GetDrawContext());
        const int lod = LodForZoom(zoom_);
        const int lodScale = 1 << lod;
        const int tileWorldW = tileW_ * lodScale;
        const int tileWorldH = tileH_ * lodScale;
        const bool unscaled = (lod == 0 && std::fabs(zoom_ - 1.0f) < 1e-4f);
        const int worldVisW = unscaled ? width_ : static_cast<int>(std::ceil(static_cast<float>(width_) / zoom_)) + 1;
        const int worldVisH = unscaled ? height_ : static_cast<int>(std::ceil(static_cast<float>(height_) / zoom_)) + 1;
        const int tx0 = FloorDiv(scrollX_, tileWorldW);
        const int tx1 = FloorDiv(scrollX_ + worldVisW - 1, tileWorldW);
        const int ty0 = FloorDiv(scrollY_, tileWorldH);
        const int ty1 = FloorDiv(scrollY_ + worldVisH - 1, tileWorldH);
        const float relScale = zoom_ * static_cast<float>(lodScale);
        for (int ty = ty0; ty <= ty1; ++ty) {
            for (int tx = tx0; tx <= tx1; ++tx) {
                TileEntry& tile = AcquireTile(tx, ty, lod);
                const int worldTileX = tx * tileWorldW;
                const int worldTileY = ty * tileWorldH;
                if (tile.dirty) {
                    if (lod == 0) source_->RenderTile(tile.buffer->Pixels(), worldTileX - scrollX_, worldTileY - scrollY_);
                    else source_->RenderTileAtScale(tile.buffer->Pixels(), worldTileX, worldTileY, lod);
                    tile.dirty = false;
                }
                if (unscaled) {
                    const int screenTileX = worldTileX - scrollX_;
                    const int screenTileY = worldTileY - scrollY_;
                    const int sx0 = std::max(0, screenTileX);
                    const int sy0 = std::max(0, screenTileY);
                    const int sx1 = std::min(width_, screenTileX + tileW_);
                    const int sy1 = std::min(height_, screenTileY + tileH_);
                    if (sx0 >= sx1 || sy0 >= sy1) continue;
                    const cRZRect from{sx0 - screenTileX, sy0 - screenTileY, sx1 - screenTileX, sy1 - screenTileY};
                    const cRZRect to{sx0, sy0, sx1, sy1};
                    screen->Resume();
                    screen->Blt(tile.buffer->Pixels(), from, to);
                    screen->Suspend();
                    continue;
                }
                const float screenTileX = static_cast<float>(worldTileX - scrollX_) * zoom_;
                const float screenTileY = static_cast<float>(worldTileY - scrollY_) * zoom_;
                const int sx0 = std::max(0, static_cast<int>(std::floor(screenTileX)));
                const int sy0 = std::max(0, static_cast<int>(std::floor(screenTileY)));
                const int sx1 = std::min(width_, static_cast<int>(std::ceil(static_cast<float>(worldTileX + tileWorldW - scrollX_) * zoom_)));
                const int sy1 = std::min(height_, static_cast<int>(std::ceil(static_cast<float>(worldTileY + tileWorldH - scrollY_) * zoom_)));
                if (sx0 >= sx1 || sy0 >= sy1) continue;
                screen->Resume();
                screen->SetBlt(static_cast<gz::IDrawTargetBuffer*>(tile.buffer->Pixels()), screenTileX, screenTileY,
                               relScale, relScale);
                screen->ClearBltTiling();
                screen->Fill(cRZRect{sx0, sy0, sx1, sy1});
                screen->ClearBlt();
                screen->Suspend();
            }
        }
        return true;
    }
    void MarkDirty() { InvalidateAllTiles(); }

private:
    struct TileKey {
        int tx = 0;
        int ty = 0;
        int lod = 0;
        bool operator<(const TileKey& other) const {
            if (lod != other.lod) return lod < other.lod;
            return ty != other.ty ? ty < other.ty : tx < other.tx;
        }
    };
    struct TileEntry {
        std::unique_ptr<Buffer> buffer;
        bool dirty = true;
    };
    using LruList = std::list<std::pair<TileKey, TileEntry>>;

    static int LodForZoom(float zoom) {
        if (zoom >= 0.9999f) return 0;
        const int lod = static_cast<int>(std::floor(-std::log2(static_cast<double>(zoom))));
        return std::clamp(lod, 0, 5);
    }

    static int FloorDiv(int a, int b) {
        const int q = a / b;
        const int r = a % b;
        return (r != 0 && ((r < 0) != (b < 0))) ? (q - 1) : q;
    }

    TileEntry& AcquireTile(int tx, int ty, int lod) {
        const TileKey key{tx, ty, lod};
        auto it = index_.find(key);
        if (it != index_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second);
            return it->second->second;
        }
        std::unique_ptr<Buffer> recycled;
        if (lru_.size() >= kMaxCachedTiles) {
            auto backIt = std::prev(lru_.end());
            recycled = std::move(backIt->second.buffer);
            index_.erase(backIt->first);
            lru_.pop_back();
        }
        if (!recycled) recycled = std::make_unique<Buffer>(tileW_, tileH_, false);
        lru_.emplace_front(key, TileEntry{std::move(recycled), true});
        index_[key] = lru_.begin();
        return lru_.front().second;
    }

    std::uint32_t refs_ = 0;
    int width_ = 0, height_ = 0, tileW_ = 256, tileH_ = 256, scrollX_ = 0, scrollY_ = 0;
    float zoom_ = 1.0f;
    sc4::ITiledScrollingCanvasSource* source_ = nullptr;
    LruList lru_;
    std::map<TileKey, LruList::iterator> index_;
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
        for (auto& copy : copies_) ReleaseSmall(*copy);
        view_->Release();
    }
    static cIGZWinMgr* mgr();

    // The view's record of a city borrows the copy's buffers: the prepared picture (its alpha = the mask), the second picture,
    // the three span lists and the label anchor (RecalculateImagesFromCitySnapshots' results).
    void AddCity(const RegionViewCity& city) override {
        auto* mirror = new sc4::cSC4RegionViewCity();
        mirror->left = city.left; mirror->top = city.top; mirror->x = city.x; mirror->z = city.z;
        mirror->mapX = city.mapX; mirror->mapY = city.mapY; mirror->size = city.size;
        auto copy = std::make_unique<RegionViewCity>(city);
        if (copy->snapshotSmall) copy->snapshotSmall->AddRef();   // the copy holds its own references to the raw pair
        if (copy->maskSmall) copy->maskSmall->AddRef();
        Mirror(*copy, *mirror);
        mirrors_.push_back(mirror);
        copies_.push_back(std::move(copy));
        view_->AddCity(mirror);
    }
    void UpdateCity(RegionViewCity* city) override {
        if (auto* m = MirrorOf(city->x, city->z)) {
            if (RegionViewCity* copy = CopyOf(m); copy == city) Mirror(*copy, *m);   // the screen re-prepared the copy (delete city)
            view_->UpdateCity(m);
        }
    }
    void SetScrollPos(int x, int y) override { view_->SetScrollPos(x, y); }
    void SetZoom(float zoom) override { view_->SetZoom(zoom); }
    float Zoom() const override { return view_->Zoom(); }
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
    static void Mirror(const RegionViewCity& city, sc4::cSC4RegionViewCity& mirror) {
        mirror.image = city.snapshot ? static_cast<BitmapBuffer*>(city.snapshot.get())->Pixels() : nullptr;
        mirror.imageSmall = city.snapshotSmall ? static_cast<BitmapBuffer*>(city.snapshotSmall)->Pixels() : nullptr;
        mirror.mask = nullptr;   // moved into the picture's alpha
        mirror.hitSpans = city.spans0;
        mirror.gridSpans = city.spans10;
        mirror.selectSpans = city.spans8;
        mirror.centerX = city.centerX;
        mirror.centerY = city.centerY;
    }
    static void ReleaseSmall(RegionViewCity& city) {
        if (city.snapshotSmall) city.snapshotSmall->Release();
        if (city.maskSmall) city.maskSmall->Release();
        city.snapshotSmall = city.maskSmall = nullptr;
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
    // cSC4NewRegionDialog's nation: the regions' names; a new region (AddNewRegion, then the region's Init,
    // SetBaseTerrainType and Shutdown, as GZOnOK does)
    struct NewRegion final : sc4::INewRegionNation {
        std::vector<std::string> RegionNames() override {
            std::vector<std::string> names;
            cISC4Nation* nation = Nation();
            for (std::uint32_t i = 0; nation && i < nation->GetRegionCount(); ++i) {
                cISC4Region* region = nation->GetRegion(i);
                cIGZString* name = region ? region->GetName() : nullptr;
                names.emplace_back(name ? name->ToChar() : "");
            }
            return names;
        }
        int AddNewRegion(const cIGZString& name, std::uint32_t baseTerrainType) override {
            cISC4Nation* nation = Nation();
            if (!nation) return -1;
            const std::uint32_t index = nation->AddNewRegion(name);
            cISC4Region* region = nation->GetRegion(index);
            if (region) {
                region->Init();
                region->SetBaseTerrainType(static_cast<cISC4Region::eBaseTerrainType>(baseTerrainType));
                region->Shutdown();
            }
            return static_cast<int>(index);
        }
        void NotifyNameInUse() override {
            nSC4UI::GenericNotificationDialog(sc4::cSLString(0x6a231eaa, 0x4a78b7e8, true), sc4::cSLString(0x6a231eaa, 0x8a78b80e, true));
        }
    } newRegion_;
    sc4::INewRegionNation* NewRegionNation() override { return Nation() ? &newRegion_ : nullptr; }

    // Phase 3 In-Game Region Builder host: creates/edits regions, writes config.bmp, and generates cities from height buffers.
    struct RegionBuilderHostImpl final : sc4::IRegionBuilderHost {
        explicit RegionBuilderHostImpl(ScreenHost* h) : owner(h) {}
        ScreenHost* owner = nullptr;

        static cRZString ConfigBmpPathForRegion(cISC4Region* region) {
            cRZString path;
            if (!region) return path;
            if (IRegionHost* rHost = RegionHost()) {
                rHost->GetRegionDirectory(path);
            } else if (cISC4Nation* nation = Nation()) {
                if (cRZString* dir = nation->GetRegionDirectory()) path = *dir;
            }
            if (cIGZString* dirName = region->GetDirectoryName()) {
                path.AppendChars(dirName->ToChar(), dirName->Strlen());
            }
            path.AppendChars("/config.bmp", 11);
            return path;
        }

        std::vector<std::string> RegionNames() override {
            return owner->newRegion_.RegionNames();
        }

        int CreateAndSelectRegion(const cIGZString& name,
                                  std::uint32_t baseTerrainType,
                                  const sc4::cSC4RegionLayoutEditor& layout) override {
            cISC4Nation* nation = Nation();
            if (!nation) return -1;
            const std::uint32_t index = nation->AddNewRegion(name);
            cISC4Region* region = nation->GetRegion(index);
            if (!region) return -1;

            const cRZString configPath = ConfigBmpPathForRegion(region);
            layout.SaveToBmpFile(configPath);

            region->Init();
            region->SetBaseTerrainType(static_cast<cISC4Region::eBaseTerrainType>(baseTerrainType));
            region->Shutdown();

            nation->SetActiveRegion(index);
            return static_cast<int>(index);
        }

        bool LoadCurrentRegionLayout(cRZString& outName, sc4::cSC4RegionLayoutEditor& outLayout) override {
            cISC4Region* region = ActiveRegion();
            if (!region) return false;
            if (cIGZString* rName = region->GetName()) outName = cRZString(*rName);

            const cRZString configPath = ConfigBmpPathForRegion(region);
            if (!outLayout.LoadFromBmpFile(configPath)) {
                sc4::SC4RectT<int> bounds{0, 0, 15, 15};
                region->GetBoundingRect(bounds);
                const int w = std::clamp(bounds.x1 - bounds.x0 + 1, sc4::kRegionMinCells, sc4::kRegionMaxCells);
                const int h = std::clamp(bounds.z1 - bounds.z0 + 1, sc4::kRegionMinCells, sc4::kRegionMaxCells);
                outLayout.Resize(w, h, 2);
                std::vector<cISC4Region::cLocation> locs;
                region->GetCityLocations(locs);
                for (const auto& loc : locs) {
                    outLayout.PaintTile(loc.x, loc.z, loc.size, false);
                }
            }

            // Lock any tiles that already have an established .sc4 save in the active region
            outLayout.ClearAllLocks();
            for (const sc4::RegionLayoutTile& tile : outLayout.Tiles()) {
                cRZAutoRefCount<cISC4RegionalCity>* holder = region->GetCity(tile.x, tile.z);
                if (holder && holder->get() && Concrete(holder->get())->GetEstablished()) {
                    outLayout.SetTileLockedAtCell(tile.x, tile.z, true);
                }
            }
            return true;
        }

        bool ApplyLayoutToCurrentRegion(const sc4::cSC4RegionLayoutEditor& layout) override {
            cISC4Region* region = ActiveRegion();
            if (!region) return false;
            const cRZString configPath = ConfigBmpPathForRegion(region);
            region->Shutdown();
            const bool saved = layout.SaveToBmpFile(configPath);
            region->Init();
            return saved;
        }

        bool BrowseForHeightField(cRZString& outPath) override {
            return native::RunLoadHeightFieldDialog(outPath);
        }

        bool GenerateCityFromRegionHeightBuffer(const sc4::RegionLayoutTile& tile,
                                                cIGZBuffer* regionHeightBuffer) override {
            if (!owner || !regionHeightBuffer) return false;
            sc4::RegionViewCity viewCity;
            viewCity.x = tile.x;
            viewCity.z = tile.z;
            viewCity.size = tile.sizeLog2;
            viewCity.left = tile.x + tile.EdgeCells() - 1;
            viewCity.top = tile.z + tile.EdgeCells() - 1;
            owner->DeleteCity(viewCity);
            sc4::RegionCityRef* ref = owner->FindOrCreateCity(viewCity, true);
            if (!ref) return false;

            cIGZBuffer* savedBitmap = owner->heightBitmap_;
            owner->heightBitmap_ = regionHeightBuffer;
            const bool ok = owner->NewCityFromHeightField(ref, tile.x * 64, tile.z * 64, tile.CityCells());
            owner->heightBitmap_ = savedBitmap;
            return ok;
        }

        void ShowNotification(const cIGZString& message, const cIGZString& title) override {
            if (owner) owner->ShowMessageBox(cRZString(message), cRZString(title));
        }
    } regionBuilderHost_{this};

    sc4::IRegionBuilderHost* RegionBuilderHost() override {
        return Nation() ? &regionBuilderHost_ : nullptr;
    }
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
    void RequestQuit(bool a, bool b) override { if (cSC4App* app = BootApplication()) app->RequestQuit(a, b); }
    // The desktop's own opener (xdg-open: the portal / the user's default browser), started detached without a shell.
    bool ViewExternalWebBrowser(const cRZString& url) override {
        if (url.Strlen() == 0) return false;
        std::string target = url.ToChar();
        char* argv[] = {const_cast<char*>("xdg-open"), target.data(), nullptr};
        pid_t pid = 0;
        if (posix_spawnp(&pid, "xdg-open", nullptr, nullptr, argv, environ) != 0) return false;
        int status = 0;
        waitpid(pid, &status, 0);   // xdg-open hands the page over and returns at once
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    void DeleteRegion(int index) override { if (Nation() && index >= 0) Nation()->DeleteRegion(std::uint32_t(index)); }
    bool RegionCellBounds(int& left, int& top, int& right, int& bottom) override {
        cISC4Region* region = ActiveRegion();
        if (!region) return false;
        sc4::SC4RectT<int> rect;
        region->GetBoundingRect(rect);
        left = rect.x0; top = rect.z0; right = rect.x1; bottom = rect.z1;
        return true;
    }
    int CitySnapshotSet() override { return 0; }
    void CityLocations(std::vector<cISC4Region::cLocation>& out) override {
        if (cISC4Region* region = ActiveRegion()) region->GetCityLocations(out);
    }
    RegionCityRef* FindCity(int x, int z) override { CityAdapter* adapter = CityAt(x, z); return adapter ? adapter->Ref() : nullptr; }
    // cSC4WinRegionScreen::GetOrCreateRegionalCity (i386 0x0019f368): the region's city at the tile, else (when asked) a new
    // regional city made there: Init, square of (1 << size) cells, the tile's position, the localized "New City" name
    // (0x6a231eaa, 0xaa738c4e), inserted into the region (vslot 0x30), then looked up again.
    RegionCityRef* FindOrCreateCity(const RegionViewCity& city, bool create) override {
        if (RegionCityRef* found = FindCity(city.x, city.z)) return found;
        cISC4Region* region = ActiveRegion();
        auto& services = sc4::GetSaveGameServices();
        if (!create || !region || !services.createRegionalCity) return nullptr;
        cISC4RegionalCity* made = services.createRegionalCity();   // one reference
        if (!made) return nullptr;
        made->Init();
        cSC4RegionalCity* concrete = Concrete(made);
        const int side = 1 << (city.size & 0x1f);
        concrete->SetCitySize(side, side);
        concrete->SetPosition(city.x, city.z, false);
        cRZString name;
        if (!LoadLocalizedString(0x6a231eaa, 0xaa738c4e, name)) name = cRZString("New City");
        concrete->SetCityName(name);
        region->InsertCity(made);
        made->Release();
        return FindCity(city.x, city.z);
    }
    void DeleteCity(const RegionViewCity& city) override {
        cISC4Region* region = ActiveRegion();
        cRZAutoRefCount<cISC4RegionalCity>* holder = region ? region->GetCity(city.x, city.z) : nullptr;
        cISC4RegionalCity* object = holder ? holder->get() : nullptr;
        if (!object) return;
        region->DeleteCity(holder);   // the holder dangles from here (the region freed it)
        g_adapters.erase(object);     // the screen's adapter of the deleted city lets go of it
    }
    // The import-city dialog's sources (i386 cSC4ImportCityDialog::GZOnAttach 0x002ec39c): every region's cities, the regions other
    // than the active one Init'ed around GetAllCities, then the cities of the nation's download folder ("Downloads", string
    // 0x2a8f9a7d) with their file paths.
    std::vector<ImportCityGroup> ImportCityGroups() override {
        std::vector<ImportCityGroup> groups;
        cISC4Nation* nation = Nation();
        if (!nation) return groups;
        cISC4Region* active = nation->GetActiveRegion();
        auto describe = [](cISC4RegionalCity* city, bool withPath) {
            ImportCitySource source;
            auto* concrete = Concrete(city);
            cRZString text;
            concrete->GetCityName(text);
            source.name.assign(text.ToChar(), text.Strlen());
            concrete->GetPosition(source.x, source.z);
            concrete->GetCitySize(source.width, source.height);
            if (withPath) {
                cRZString path;
                concrete->GetCitySaveFilePath(path);
                source.path.assign(path.ToChar(), path.Strlen());
            }
            return source;
        };
        for (std::uint32_t i = 0; i < nation->GetRegionCount(); ++i) {
            cISC4Region* region = nation->GetRegion(i);
            if (!region) continue;
            if (region != active) region->Init();
            RegionCityList cities;
            region->GetAllCities(cities);
            ImportCityGroup group;
            if (cIGZString* name = region->GetName()) group.name.assign(name->ToChar(), name->Strlen());
            group.regionIndex = static_cast<int>(i);
            for (auto& city : cities)
                if (city.get()) group.cities.push_back(describe(city.get(), false));
            groups.push_back(std::move(group));
            if (region != active) region->Shutdown();
        }
        cRZString downloads;
        if (!LoadLocalizedString(0x6a231eaa, 0x2a8f9a7d, downloads)) downloads = cRZString("Downloads");
        ImportCityGroup group;
        group.name.assign(downloads.ToChar(), downloads.Strlen());
        if (cRZString* directory = nation->GetRegionDownloadDirectory()) {
            RegionCityList cities;
            cSC4Region::LoadCitiesFromDirectory(cities, *directory);
            for (auto& city : cities)
                if (city.get()) group.cities.push_back(describe(city.get(), true));
        }
        groups.push_back(std::move(group));
        return groups;
    }
    // i386 GZOnCommand 0x4a560002 after the dialog: MoveCity from the chosen region, or the city read from its file.
    bool ImportCity(const ImportCityChoice& choice, int toX, int toZ) override {
        cISC4Nation* nation = Nation();
        cISC4Region* active = nation ? nation->GetActiveRegion() : nullptr;
        if (!active) return false;
        if (choice.path.empty()) {
            cISC4Region* source = nation->GetRegion(static_cast<std::uint32_t>(choice.regionIndex));
            if (!source) return false;
            if (source != active) source->Init();
            cRZAutoRefCount<cISC4RegionalCity>* holder = source->GetCity(choice.x, choice.z);
            return holder && holder->get() && active->MoveCity(source, holder->get(), toX, toZ);
        }
        cISC4RegionalCity* city = nullptr;
        const cRZString path(choice.path.c_str());
        IRegionHost* regionHost = RegionHost();   // SC4ReadRegionalCity
        if (!regionHost || !regionHost->ReadRegionalCity(path, &city) || !city) return false;
        Concrete(city)->SetCitySaveFilePath(path);
        const bool moved = active->MoveCity(nullptr, city, toX, toZ);
        city->Release();
        return moved;
    }
    void CreateSnapshotTaker(cIGZWin* parent) override { native::CreateSnapshotTaker(parent, 1); }
    void ShowSnapshotAlbum(cIGZWin* parent) override { native::ShowRegionSnapshotAlbum(parent); }
    // MakeWholeRegion (i386 0x001a3f1c): the dialog, the 8-bit picture (cSLBuffer(path, 2, 0)), the error box and the
    // per-city step.
    bool RunLoadHeightFieldDialog(cRZString& path) override { return native::RunLoadHeightFieldDialog(path); }
    bool LoadHeightFieldBitmap(const cRZString& path, int& width, int& height) override {
        ReleaseHeightFieldBitmap();
        auto* factory = new cGZGimexFactory();
        factory->AddRef();
        const bool loaded = factory->LoadFromFile(path, &heightBitmap_, 2);
        factory->Release();
        if (loaded && heightBitmap_) {
            const cRZRect* area = heightBitmap_->GetBufferArea();
            width = area->right - area->left;
            height = area->bottom - area->top;
            return true;
        }
        // Fallback to universal heightmap loader (supports 8/24/32-bit BMP, PNG, and square RAW files)
        std::vector<std::uint8_t> heights;
        int w = 0, h = 0;
        if (!sc4::cSC4RegionGenerator::LoadHeightFieldFile(path, heights, w, h) || w <= 0 || h <= 0) {
            return false;
        }
        auto* buf = new cGZBuffer();
        buf->AddRef();
        if (!buf->Init(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), cGZBufferColorType{2, 8})) {
            buf->Release();
            return false;
        }
        if (buf->Lock(static_cast<cIGZBuffer::eLockFlags>(0x8080))) {
            for (int z = 0; z < h; ++z) {
                for (int x = 0; x < w; ++x) {
                    buf->SetPixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z),
                                  heights[static_cast<std::size_t>(z * w + x)]);
                }
            }
            buf->Unlock(static_cast<cIGZBuffer::eLockFlags>(0x8080));
        }
        heightBitmap_ = buf;
        width = w;
        height = h;
        return true;
    }
    bool ResampleHeightFieldBitmap(int targetW, int targetH) override {
        if (!heightBitmap_ || targetW <= 1 || targetH <= 1) return false;
        std::vector<std::uint8_t> srcHeights;
        int srcW = 0, srcH = 0;
        if (!sc4::cSC4RegionGenerator::ExtractHeightsFromBuffer(heightBitmap_, srcHeights, srcW, srcH)) {
            return false;
        }
        std::vector<std::uint8_t> resampled(static_cast<std::size_t>(targetW * targetH), 0);
        sc4::cSC4RegionGenerator::ResampleBicubic(srcHeights.data(), srcW, srcH,
                                                  resampled.data(), targetW, targetH);
        auto* buf = new cGZBuffer();
        buf->AddRef();
        if (!buf->Init(static_cast<std::uint32_t>(targetW), static_cast<std::uint32_t>(targetH), cGZBufferColorType{2, 8})) {
            buf->Release();
            return false;
        }
        if (buf->Lock(static_cast<cIGZBuffer::eLockFlags>(0x8080))) {
            for (int z = 0; z < targetH; ++z) {
                for (int x = 0; x < targetW; ++x) {
                    buf->SetPixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z),
                                  resampled[static_cast<std::size_t>(z * targetW + x)]);
                }
            }
            buf->Unlock(static_cast<cIGZBuffer::eLockFlags>(0x8080));
        }
        ReleaseHeightFieldBitmap();
        heightBitmap_ = buf;
        return true;
    }
    void ReleaseHeightFieldBitmap() override {
        if (heightBitmap_) heightBitmap_->Release();
        heightBitmap_ = nullptr;
    }
    void ShowMessageBox(const cRZString& text, const cRZString& title) override {
        if (WinMgr* manager = ActiveWinMgr()) manager->GZMsgBox(text, title, 0, true, 0);
    }
    bool NewCityFromHeightField(RegionCityRef* ref, int left, int top, int size) override {
        auto* adapter = ref ? dynamic_cast<CityAdapter*>(ref->get()) : nullptr;
        cISC4Region* region = ActiveRegion();
        if (!adapter || !region || !heightBitmap_ || !g_services.app || size <= 0) return false;
        int x = 0, z = 0;
        adapter->GetPosition(x, z);
        cRZAutoRefCount<cISC4RegionalCity>* holder = region->GetCity(x, z);
        if (!holder || !holder->get()) return false;
        // The tile's square of the picture, pixel for pixel (i386 0x001a4441: a (size x size) 8-bit buffer, GetPixel / SetPixel).
        auto* square = new cGZBuffer();
        square->AddRef();
        bool made = false;
        if (square->Init(static_cast<std::uint32_t>(size), static_cast<std::uint32_t>(size), cGZBufferColorType{2, 8}) &&
            heightBitmap_->Lock(static_cast<cIGZBuffer::eLockFlags>(0x800))) {
            if (square->Lock(static_cast<cIGZBuffer::eLockFlags>(0x8080))) {
                for (int i = 0; i < size; ++i)
                    for (int j = 0; j < size; ++j)
                        square->SetPixel(static_cast<std::uint32_t>(i), static_cast<std::uint32_t>(j),
                                         heightBitmap_->GetPixel(static_cast<std::uint32_t>(left + i), static_cast<std::uint32_t>(top + j)));
                square->Unlock(static_cast<cIGZBuffer::eLockFlags>(0x8080));
            }
            heightBitmap_->Unlock(static_cast<cIGZBuffer::eLockFlags>(0x800));
            made = native::NewRegionCityFromHeightField(*g_services.app, holder, square);
        }
        square->Release();
        return made;
    }
    bool LaunchRegionCityByName(const cRZString&, RegionCityRef*) override { return false; }
    cIGZBuffer* heightBitmap_ = nullptr;   // MakeWholeRegion's picture while it runs
    void ClearRegionViewSlot() override {}
    std::uint32_t LaunchCityFromRegion(RegionCityRef* ref) override {
        auto* adapter = ref ? dynamic_cast<CityAdapter*>(ref->get()) : nullptr;
        if (std::getenv("SC4_DEBUG")) std::fprintf(stderr, "launch city adapter=%p\n", (void*)adapter);
        if (!adapter || !g_services.loadCity) return 0;
        const std::string path = adapter->SavePath();
        if (std::getenv("SC4_DEBUG")) std::fprintf(stderr, "launch city path \"%s\"\n", path.c_str());
        int x = 0, z = 0;
        adapter->GetPosition(x, z);
        cISC4Region* region = ActiveRegion();
        return !path.empty() && g_services.loadCity(path, region ? region->GetCity(x, z) : nullptr) ? 1 : 0;
    }
    void QuitToRegionSelect(bool) override {}

    IRegionView* CreateRegionView() override { return new ViewAdapter(); }
    IWinBuffer* LoadRegionScreenSnapshot(std::uint32_t instance) override {
        cGZBuffer* image = g_services.loadBitmap ? g_services.loadBitmap(0x6a1eed2c, instance) : nullptr;
        return image ? new BitmapBuffer(image) : nullptr;
    }
    IWinBuffer* CreateBlankDisplayBuffer() override { return new BitmapBuffer(); }
    bool ScaleDefaultSnapshot(IWinBuffer* baseImage, IWinBuffer* baseMask, int scale,
                              IWinBuffer** outImage, IWinBuffer** outMask) override {
        if (scale <= 1 || !baseImage || !baseMask || !outImage || !outMask) return false;
        auto resample = [scale](IWinBuffer* srcWin) -> IWinBuffer* {
            cGZBuffer* src = static_cast<BitmapBuffer*>(srcWin)->Pixels();
            if (!src || !src->Lock(cIGZBuffer::kLockRead)) return nullptr;
            const cRZRect* area = src->GetBufferArea();
            const int sw = area->right - area->left, sh = area->bottom - area->top;
            if (sw <= 0 || sh <= 0) {
                src->Unlock(cIGZBuffer::kLockRead);
                return nullptr;
            }
            const int dw = sw * scale, dh = sh * scale;
            auto* dst = new cGZBuffer();
            dst->AddRef();
            if (!dst->Init(static_cast<std::uint32_t>(dw), static_cast<std::uint32_t>(dh),
                           cGZBufferColorType{kBufferColorARGB8888, 32}) ||
                !dst->Lock(cIGZBuffer::kLockWrite)) {
                src->Unlock(cIGZBuffer::kLockRead);
                dst->Release();
                return nullptr;
            }
            for (int y = 0; y < dh; ++y) {
                const float fy = (static_cast<float>(y) + 0.5f) / static_cast<float>(scale) - 0.5f;
                const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, sh - 1);
                const int y1 = std::min(y0 + 1, sh - 1);
                const float ty = std::clamp(fy - static_cast<float>(y0), 0.0f, 1.0f);
                for (int x = 0; x < dw; ++x) {
                    const float fx = (static_cast<float>(x) + 0.5f) / static_cast<float>(scale) - 0.5f;
                    const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, sw - 1);
                    const int x1 = std::min(x0 + 1, sw - 1);
                    const float tx = std::clamp(fx - static_cast<float>(x0), 0.0f, 1.0f);
                    const std::uint32_t p00 = src->GetPixel(static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0));
                    const std::uint32_t p10 = src->GetPixel(static_cast<std::uint32_t>(x1), static_cast<std::uint32_t>(y0));
                    const std::uint32_t p01 = src->GetPixel(static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y1));
                    const std::uint32_t p11 = src->GetPixel(static_cast<std::uint32_t>(x1), static_cast<std::uint32_t>(y1));
                    std::uint32_t outPx = 0;
                    for (int shift = 0; shift <= 24; shift += 8) {
                        const float c00 = static_cast<float>((p00 >> shift) & 0xffu);
                        const float c10 = static_cast<float>((p10 >> shift) & 0xffu);
                        const float c01 = static_cast<float>((p01 >> shift) & 0xffu);
                        const float c11 = static_cast<float>((p11 >> shift) & 0xffu);
                        const float top = c00 + (c10 - c00) * tx;
                        const float bot = c01 + (c11 - c01) * tx;
                        const std::uint32_t v = static_cast<std::uint32_t>(std::clamp(static_cast<int>(top + (bot - top) * ty + 0.5f), 0, 255));
                        outPx |= (v << shift);
                    }
                    dst->SetPixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), outPx);
                }
            }
            dst->Unlock(cIGZBuffer::kLockWrite);
            src->Unlock(cIGZBuffer::kLockRead);
            return new BitmapBuffer(dst);
        };
        IWinBuffer* img = resample(baseImage);
        IWinBuffer* msk = img ? resample(baseMask) : nullptr;
        if (!img || !msk) {
            if (img) img->Release();
            if (msk) msk->Release();
            return false;
        }
        *outImage = img;
        *outMask = msk;
        return true;
    }
    // The pictures a city file carries for the region map: PNG records {0x8a2482b9, 0x4a2482bb, 0} (the city's block) and 2 (its mask).
    bool LoadCityThumbnails(int x, int z, IWinBuffer** image, IWinBuffer** mask, IWinBuffer** altImage, IWinBuffer** altMask) override {
        cISC4Region* region = ActiveRegion();
        cRZAutoRefCount<cISC4RegionalCity>* holder = region ? region->GetCity(x, z) : nullptr;
        if (!holder || !holder->get() || !DecodeFunction()) {
            if (std::getenv("SC4_DEBUG")) std::printf("region: city %d,%d no thumbnail (region %d, city %d, decoder %d)\n", x, z, region != nullptr, holder && holder->get(), DecodeFunction() != nullptr);
            return false;
        }
        cRZString path;
        Concrete(holder->get())->GetCitySaveFilePath(path);
        dbpf::Package package;
        if (!package.Open(path.ToChar())) {
            if (std::getenv("SC4_DEBUG")) std::printf("region: city %d,%d cannot open %s\n", x, z, path.ToChar());
            return false;
        }
        auto load = [&](std::uint32_t instance) -> IWinBuffer* {
            const dbpf::Entry* entry = package.Find(0x8a2482b9, 0x4a2482bb, instance);
            std::vector<std::uint8_t> bytes;
            if (!entry || !package.Read(*entry, bytes)) return nullptr;
            cGZBuffer* decoded = DecodeFunction()(bytes);
            return decoded ? new BitmapBuffer(decoded) : nullptr;
        };
        *image = load(0);
        *mask = load(2);
        *altImage = load(4);
        *altMask = load(6);
        if (std::getenv("SC4_DEBUG")) std::printf("region: city %d,%d thumbnail %s from %s\n", x, z, *image ? "loaded" : "MISSING", path.ToChar());
        return *image != nullptr;
    }
    bool BufferHasPixels(IWinBuffer* buffer) override {
        cGZBuffer* pixels = buffer ? static_cast<BitmapBuffer*>(buffer)->Pixels() : nullptr;
        if (!pixels || !pixels->Lock(cIGZBuffer::kLockRead)) return false;
        bool any = false;
        const cRZRect* area = pixels->GetBufferArea();
        for (int y = 0; y < area->bottom - area->top && !any; ++y)
            for (int x = 0; x < area->right - area->left && !any; ++x) any = pixels->GetPixel(std::uint32_t(x), std::uint32_t(y)) != 0;
        pixels->Unlock(cIGZBuffer::kLockRead);
        return any;
    }
    void RecalculateCityImages(RegionViewCity& city) override {
        auto unwrap = [](IWinBuffer* b) -> cIGZBuffer* { return b ? static_cast<BitmapBuffer*>(b)->Pixels() : nullptr; };
        sc4::RegionCityImages out;
        sc4::SC4RecalculateRegionCityImages(unwrap(city.snapshot.get()), unwrap(city.mask.get()), unwrap(city.snapshotSmall),
                                            unwrap(city.maskSmall), city.mapX, city.mapY, out);
        auto wrap = [](cIGZBuffer* b) -> IWinBuffer* { return b ? new BitmapBuffer(static_cast<cGZBuffer*>(b)) : nullptr; };
        IWinBuffer* image = wrap(out.image);   // adopts the reference
        city.snapshot = image;
        if (image) image->Release();
        city.mask = nullptr;   // the original shuts the mask down once it is in the alpha and the span lists
        if (city.snapshotSmall) city.snapshotSmall->Release();
        if (city.maskSmall) city.maskSmall->Release();
        city.snapshotSmall = wrap(out.altImage);
        city.maskSmall = nullptr;
        city.spans0 = std::move(out.hitSpans);
        city.spans10 = std::move(out.gridSpans);
        city.spans8 = std::move(out.selectSpans);
        city.centerX = out.centerX;
        city.centerY = out.centerY;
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
    void SetWaterErosionTunables(std::uint32_t, std::uint32_t, std::uint32_t) override {}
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
