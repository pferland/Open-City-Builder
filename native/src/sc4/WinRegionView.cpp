#include "sc4/WinRegionView.h"
#include "platform/Unwired.h"

#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "gz/DrawContext.h"
#include "gz/GZCOM.h"
#include "gz/GZCOMDirector.h"
#include "gz/Font.h"
#include "gz/RZDraw.h"
#include "gz/WinGen.h"
#include "sc4/SC4Utilities.h"
#include "sc4/SCPropertyHelp.h"
#include "sc4/SLBuffer.h"
#include "sc4/SmallWinProcs.h"
#include "sc4/WinAuraAlert.h"

namespace sc4 {

namespace {

IRegionViewHost* g_host = nullptr;

// cIGZWin flags the view toggles (cIGZWin::tWinFlag; the SetFlag slot is 0x220).
constexpr std::uint32_t kFlagPrivateBuffer = 0x10000;
constexpr std::uint32_t kFlagCanFocus = 0x8000;

// 12582912.0f = 1.5 * 2^23: the original's float->int rounding bias. The two forms below are both in the class:
//  * roundss $9 (0x10075b6c5, 0x10075dae2, 0x10075ddc0, 0x10075db8a) is round toward -infinity (verified on x86_64),
//  * the bias added as an int (0x10075d808 / 0x10075d815, `addl $0xb4c00000`) rounds to nearest.
constexpr float kRoundBias = 12582912.0f;      // 0x4b400000
constexpr std::uint32_t kRoundBiasBitsInverse = 0xb4c00000u;   // -0x4b400000: the `addl $0xb4c00000` in 0x10075d808
constexpr float kMapToScreenA = -0.03661165f;    // 0x100a1b8xx rotation constants of the region map
constexpr float kMapToScreenB = 0.088388346f;
constexpr float kMapToScreenC = 0.044194173f;
constexpr float kMapToScreenD = 0.018305825f;
constexpr float kMapToScreenE = -0.08285339f;

// (int)(bits(value + 12582912.0f) + 0xb4c00000): the original's round-to-nearest via the float bias bits.
int RoundToInt(float value) {
    const float biased = value + kRoundBias;
    std::uint32_t bits = 0;
    std::memcpy(&bits, &biased, sizeof bits);
    bits += kRoundBiasBitsInverse;
    return static_cast<int>(bits);
}

template <class T>
void ReleasePtr(T*& pointer) {
    if (pointer) {
        pointer->Release();
        pointer = nullptr;
    }
}

int FloorDiv(int a, int b) {
    const int q = a / b;
    const int r = a % b;
    return (r != 0 && ((r < 0) != (b < 0))) ? (q - 1) : q;
}

template <class Run>
void BuildPremultipliedRuns(const std::vector<std::uint32_t>& pixels, int w, int h, std::vector<Run>& out) {
    out.clear();
    for (int row = 0; row < h; ++row) {
        const std::uint32_t* prow = &pixels[static_cast<std::size_t>(row) * w];
        int state = 0, runStart = 0;
        for (int col = 0; col < w; ++col) {
            const std::uint32_t px = prow[col];
            const int now = (px >> 24) == 0 ? 0 : ((px >> 24) < 0xff ? 1 : 2);
            if (now != state) {
                if (state != 0) out.push_back({row, runStart, col, state == 2});
                runStart = col;
                state = now;
            }
        }
        if (state != 0) out.push_back({row, runStart, w, state == 2});
    }
}

template <class Run>
void BlitPremultipliedRuns(cIGZBuffer* buffer, const cRZRect& tileArea, int left, int top, int width,
                           const std::vector<std::uint32_t>& pixels, const std::vector<Run>& runs) {
    const int labelMargin = 0;
    (void)labelMargin;
    if (!buffer->Lock(cIGZBuffer::kLockWrite)) return;
    auto* destination = static_cast<std::uint8_t*>(buffer->GetColorSurfaceBits());
    const std::uint32_t destinationPitch = buffer->GetColorSurfaceStride();
    for (const Run& run : runs) {
        const int ty = top + run.y;
        if (ty < tileArea.top || ty >= tileArea.bottom) continue;
        const int x0 = std::max(left + run.x0, tileArea.left), x1 = std::min(left + run.x1, tileArea.right);
        if (x0 >= x1) continue;
        const std::uint32_t* from = &pixels[std::size_t(run.y) * width + std::size_t(x0 - left)];
        auto* to = reinterpret_cast<std::uint32_t*>(destination + static_cast<std::size_t>(ty) * destinationPitch) + x0;
        if (run.opaque) {
            std::memcpy(to, from, std::size_t(x1 - x0) * 4);
            continue;
        }
        for (int col = x0; col < x1; ++col, ++from, ++to) {
            const std::uint32_t src = *from, a = src >> 24;
            if (a == 0) continue;
            const std::uint32_t back = *to, keep = 0xffu - a;
            std::uint32_t out = 0xff000000u;
            for (int shift = 0; shift <= 16; shift += 8) {
                const std::uint32_t v = ((((back >> shift) & 0xff) * keep + 0x80) >> 8) + ((src >> shift) & 0xff);
                out |= std::min<std::uint32_t>(v, 0xff) << shift;
            }
            *to = out;
        }
    }
    buffer->Unlock(cIGZBuffer::kLockWrite);
}

void TintSelectionBox(std::uint32_t& px, std::uint32_t c, int weight) {
    if (weight <= 0) return;
    std::uint32_t out = px & 0xff000000u;
    for (int shift = 0; shift <= 16; shift += 8) {
        const int pc = int((px >> shift) & 0xff), sc = int((c >> shift) & 0xff);
        out |= std::uint32_t(std::uint8_t(pc + (((sc - pc) * weight + 0x80) >> 8))) << shift;
    }
    px = out;
}

// (anonymous namespace)::SetupScript @ 0x10075e634: walk the signpost's children, clear flag 0x8000 and point every
// button's notification target (iid 0x8810) at the view's notification target, then recurse.
bool SetupScript(cIGZWin* parent, std::uint32_t id, void* child, void* context) {
    (void)parent;
    (void)id;
    if (!child) return true;
    auto* window = static_cast<cIGZWin*>(child);
    window->SetFlag(kFlagCanFocus, false);
    cIGZUnknown* button = nullptr;
    if (window->QueryInterface(gz::kGZIID_cIGZWinBtn, reinterpret_cast<void**>(&button))) {
        window->SetNotificationTarget(static_cast<cIGZWin*>(context));
        if (button) button->Release();
    }
    window->EnumChildren(kGZIID_cIGZWin, SetupScript, context);
    return true;
}

}  // namespace

IRegionViewHost* RegionViewHost() { return g_host; }
void SetRegionViewHost(IRegionViewHost* host) { g_host = host; }

// ===================================================================================================================
// Construction / destruction
// ===================================================================================================================

cSC4WinRegionView::cSC4WinRegionView(cIGZWinMgr* mgr) : cGZWin(mgr) {   // @ 0x10075afc6
    // The original's store sequence: +0x160..+0x1a0 (six 8-byte zeros), the two option dwords, +0x1b0 and the icon
    // vector. The second vtable pointer at +0x150 is the compiler's.
    regionIndex_ = 0;   // quirk: the original never writes +0x158 (see the header comment)
    backdrop_ = nullptr;
    selected_ = nullptr;
    scrollX_ = 0;                       // +0x170
    scrollY_ = 0;                       // +0x174
    signpostType_ = 0;                  // +0x178
    signpostSubType_ = 0;               // +0x17c
    labelColour1_ = 0;                  // +0x180
    labelColour2_ = 0;                  // +0x184
    // 0x10075aff2: movl $0x00010001, 0x1a9 and movw $0x0100, 0x1ad.
    signpostMode_ = true;               // +0x1a9
    forcedSignposts_ = false;           // +0x1aa
    grid_ = true;                       // +0x1ab
    labels_ = false;                    // +0x1ac
    alwaysLabels_ = false;              // +0x1ad
    tutorialArrow_ = true;              // +0x1ae
    mapMode_ = 0;                       // +0x1b0
    scrollIndicator_ = false;           // +0x1a8
}

cSC4WinRegionView::~cSC4WinRegionView() {   // @ 0x10075b066
    Shutdown();
    // The original then destroys the icon vector, releases the canvas, frees the city vector and releases the backdrop.
    iconBuffers_.clear();
    ReleasePtr(canvas_);
    cities_.clear();
    ReleasePtr(backdrop_);
}

// Both vtable groups forward to the same cGZWin reference count (the +0x150 thunks subtract 0x150, 0x10075b196..).
bool cSC4WinRegionView::QueryInterface(std::uint32_t iid, void** out) {   // @ 0x10075b18c
    return cGZWin::QueryInterface(iid, out);
}

std::uint32_t cSC4WinRegionView::AddRef() {   // @ 0x10075b1a8
    return cGZWin::AddRef();
}

std::uint32_t cSC4WinRegionView::Release() {   // @ 0x10075b1c4
    return cGZWin::Release();
}

// ===================================================================================================================
// Init / Shutdown / area
// ===================================================================================================================

bool cSC4WinRegionView::Init() {   // @ 0x10075b1e0
    if (get_init_flag()) return true;
    cGZWin::Init();
    SetID(kRegionViewWindowId);   // vslot 0x200
    IRegionViewHost* host = RegionViewHost();
    ITiledScrollingCanvas* canvas = host ? host->CreateTiledScrollingCanvas() : nullptr;
    if (canvas_ != canvas) {
        if (canvas) canvas->AddRef();
        ITiledScrollingCanvas* previous = canvas_;
        canvas_ = canvas;
        ReleasePtr(previous);
    }
    if (!canvas_) return false;
    if (!canvas_->Init(GetW(), GetH(), 0x100, 0x100, this)) return false;
    if (host) host->AddRenderLayer(canvas_);
    SetFlag(kFlagPrivateBuffer, false);   // vslot 0x220(0x10000, 0)
    SetFlag(kFlagCanFocus, false);        // vslot 0x220(0x8000, 0)
    {
        cSLBuffer buffer(kSLBitmapResourceType, kRegionViewBackdropGroup, kRegionViewBackdropInstance, 1, false);
        if (cIGZBuffer* loaded = buffer.GetBuffer()) {
            loaded->AddRef();
            if (backdrop_) backdrop_->Release();
            backdrop_ = loaded;
        }
    }
    iconBuffers_.resize(2);
    for (int i = 0; i < 2; ++i) {
        cSLBuffer icon(kSLBitmapResourceType, kRegionViewIconGroup, kRegionViewIconInstance[i], 1, false);
        if (cIGZBuffer* loaded = icon.GetBuffer()) iconBuffers_[i] = loaded;
    }
    return true;
}

bool cSC4WinRegionView::Shutdown() {   // @ 0x10075b4f0
    if (!get_init_flag()) return true;
    ClearCities();
    iconBuffers_.clear();
    if (canvas_) {
        if (IRegionViewHost* host = RegionViewHost()) host->RemoveRenderLayer(canvas_);
        canvas_->Shutdown();
        ReleasePtr(canvas_);
    }
    ReleasePtr(backdrop_);
    cGZWin::Shutdown();
    return true;
}

void cSC4WinRegionView::SetArea(int l, int t, int r, int b) {   // @ 0x10075b652
    cGZWin::SetArea(l, t, r, b);
    // The original re-initialises the canvas in place (no Shutdown first).
    if (canvas_) canvas_->Init(GetW(), GetH(), 0x100, 0x100, this);
}

bool cSC4WinRegionView::GZPaint() {   // @ 0x10075bb5e
    return true;
}

// ===================================================================================================================
// Cities
// ===================================================================================================================

void cSC4WinRegionView::ClearCityEffectList(cSC4RegionViewCity& city) {
    for (cRZAutoRefCount<IRegionViewEffect>& effect : city.effects) {
        if (effect.get()) effect->Stop(0);   // vslot 0x20(0)
    }
    city.effects.clear();
}

void cSC4WinRegionView::ClearCities() {   // @ 0x10075b5c6
    selected_ = nullptr;
    prepared_.clear();   // the prepared pictures are keyed by the city records about to go
    for (cSC4RegionViewCity* city : cities_) {
        if (city) ClearCityEffectList(*city);
    }
    cities_.clear();
    InvalidateAllRegions();
}

void cSC4WinRegionView::InvalidateAllRegions() {   // @ 0x10075bb02
    if (canvas_) canvas_->InvalidateAllTiles();
    for (cSC4RegionViewCity* city : cities_) {
        if (city) city->dirty = 0;   // +0x50
    }
    if (IRegionViewHost* host = RegionViewHost()) host->InvalidateRenderer();
}

void cSC4WinRegionView::InvalidateRegion(cSC4RegionViewCity& city) {   // @ 0x10075b6b0
    if (!city.image) return;
    const float fx = std::floor(city.mapX);   // roundss $9
    const float fy = std::floor(city.mapY);
    const int x = static_cast<int>(fx - static_cast<float>(scrollX_)) + scrollX_;
    const float localY = fy - static_cast<float>(scrollY_);
    const int y = static_cast<int>(localY - static_cast<float>(city.image->Height())) + scrollY_;
    const cRZRect* area = city.image->GetBufferArea();
    cRZRect rect;
    rect.left = x - area->left;
    rect.top = y - area->top;
    rect.right = rect.left + (area->right - area->left);
    rect.bottom = rect.top + (area->bottom - area->top);
    if (canvas_) canvas_->InvalidateRect(rect);
    if (IRegionViewHost* host = RegionViewHost()) host->InvalidateRenderer();
    UpdateSignpost(city);
}

void cSC4WinRegionView::PositionSignpost(cSC4RegionViewCity& city) {
    cIGZWin* signpost = city.signpost;
    if (!signpost) return;
    cRZRect rect;
    GetRegionScreenRect(city, rect);
    // Quirk: the original centres x with half the width but subtracts the whole height for y (0x10075d9dc).
    signpost->GZWinMoveTo((rect.right + rect.left) / 2 - signpost->GetW() / 2,
                          (rect.bottom + rect.top) / 2 - signpost->GetH());
}

void cSC4WinRegionView::AddCity(cSC4RegionViewCity* city) {   // @ 0x10075d58c
    if (!city) return;
    cities_.push_back(city);
    InvalidateRegion(*city);
    UpdateCity(city);
}

void cSC4WinRegionView::UpdateCity(cSC4RegionViewCity* city) {   // @ 0x10075d5e6
    if (!city) return;
    city->dirty = 0;                     // +0x50
    city->icons.clear();                 // +0xd8 end = begin
    ClearCityEffectList(*city);
    InvalidateAllRegions();
    IRegionViewHost* host = RegionViewHost();
    IRegionCityView* regional = host ? host->FindRegionalCity(regionIndex_, city->x, city->z) : nullptr;
    if (!regional) return;
    const float baseX = static_cast<float>(city->x << 10);
    const float baseY = static_cast<float>(city->z << 10);
    const float offsetX = baseY * kMapToScreenA + baseX * kMapToScreenB;
    const float offsetY = baseY * kMapToScreenC + baseX * kMapToScreenD;
    for (int type = 0; type < 2; ++type) {
        if (!iconBuffers_[type].get()) continue;
        std::vector<RegionalCityPointOfInterest> points;
        regional->GetPointsOfInterest(static_cast<int>(kRegionViewIconEffectType[type]), points);
        for (const RegionalCityPointOfInterest& point : points) {
            RegionViewCityIcon icon;
            icon.x = RoundToInt(point.z * kMapToScreenA + point.y * 0.0f + point.x * kMapToScreenB + offsetX);
            icon.y = RoundToInt(point.z * kMapToScreenC + point.y * kMapToScreenE + point.x * kMapToScreenD + offsetY);
            icon.image = iconBuffers_[type].get();
            city->icons.push_back(icon);
            IRegionViewEffect* effect = nullptr;
            if (host && host->CreateRegionEffect(kRegionViewIconName[type], &effect) && effect) {
                cS3DTransform transform;
                transform.changeCounter = 1;
                transform.flags = 1;
                transform.translation[0] = point.x + baseX;
                transform.translation[1] = point.y + 0.0f;
                transform.translation[2] = point.z + baseY;
                effect->SetEffectTransform(transform);   // vslot 0x38
                effect->Start(0);                        // vslot 0x18
                city->effects.emplace_back(effect);
                effect->Release();   // the list holds the counted reference
            }
        }
    }
}

// ===================================================================================================================
// Rendering
// ===================================================================================================================

// The city's picture ready to blend (RenderTile's preparation pass, Mac i386 0x005002da): the prepared picture (the
// screen's RecalculateImagesFromCitySnapshots already resampled it and moved the mask into its alpha, sc4/RegionCityImages)
// or, in map mode 1, the second picture when the city has one; with the grid on, the grid spans (the mask's red) tint the
// outline toward the grid colour by half their weight.
const cSC4WinRegionView::PreparedCity& cSC4WinRegionView::Prepare(const cSC4RegionViewCity& city) {
    PreparedCity& p = prepared_[&city];
    cIGZBuffer* image = (mapMode_ == 1 && city.imageSmall) ? city.imageSmall : city.image;
    if (!p.pixels.empty() && p.image == image && p.grid == grid_ && p.gridColour == labelColour1_ && p.mapMode == mapMode_ &&
        p.gridSpans == city.gridSpans.size())
        return p;
    p = PreparedCity{};
    p.image = image; p.grid = grid_; p.gridColour = labelColour1_; p.mapMode = mapMode_; p.gridSpans = city.gridSpans.size();
    if (!image || !image->Lock(cIGZBuffer::kLockRead)) return p;
    const int w = static_cast<int>(image->Width()), h = static_cast<int>(image->Height());
    p.width = w; p.height = h;
    p.pixels.resize(static_cast<std::size_t>(w) * h);
    const auto* src = static_cast<const std::uint8_t*>(image->GetColorSurfaceBits());
    const std::uint32_t srcPitch = image->GetColorSurfaceStride();
    for (int row = 0; row < h; ++row)
        std::memcpy(&p.pixels[std::size_t(row) * w], src + std::size_t(row) * srcPitch, std::size_t(w) * 4);
    image->Unlock(cIGZBuffer::kLockRead);
    if (grid_ && !city.gridSpans.empty()) {
        const std::uint32_t c = labelColour1_;
        const std::vector<std::uint32_t>& spans = city.gridSpans;
        for (std::size_t i = 0; i + 1 < spans.size();) {
            const std::uint32_t start = spans[i], end = spans[i + 1];
            i += 2;
            const int row = static_cast<int>(start >> 16);
            for (int col = static_cast<int>(start & 0xffff); col < static_cast<int>(end & 0xffff) && i < spans.size(); ++col) {
                const std::uint32_t strength = (spans[i++] & 0xffu) >> 1;
                if (strength == 0 || row >= h || col >= w) continue;
                std::uint32_t& px = p.pixels[std::size_t(row) * w + col];
                std::uint32_t out = px & 0xff000000u;
                for (int shift = 0; shift <= 16; shift += 8) {
                    const int pc = int((px >> shift) & 0xff), gc = int((c >> shift) & 0xff);
                    out |= std::uint32_t(pc + ((gc - pc) * int(strength) + 0x80 >> 8)) << shift;
                }
                px = out;
            }
        }
    }

    // The grown edge: a pixel short of opaque takes in its right and lower neighbours (front-to-back "over"), so the
    // outline fades out over a pixel instead of stepping; then the runs (opaque / partly transparent) are recorded.
    for (int row = 0; row < h; ++row) {
        std::uint32_t* prow = &p.pixels[std::size_t(row) * w];
        const std::uint32_t* below = row + 1 < h ? &p.pixels[std::size_t(row + 1) * w] : nullptr;
        for (int col = 0; col < w; ++col) {
            std::uint32_t px = prow[col];
            if (px < 0xff000000u) {
                const std::uint32_t b = below ? below[col] : 0u;
                const std::uint32_t r = col + 1 < w ? prow[col + 1] : 0u;
                const std::uint32_t ib = 255u - (b >> 24), ip = 255u - (px >> 24);
                std::uint32_t out = 0;
                for (int shift = 0; shift <= 24; shift += 8) {
                    const std::uint32_t pc = (px >> shift) & 0xff, bc = (b >> shift) & 0xff, rc = (r >> shift) & 0xff;
                    const std::uint32_t v = pc + ((((rc * ib + 0x80) >> 8) + bc) * ip + 0x80 >> 8);
                    out |= std::min<std::uint32_t>(v, 0xff) << shift;
                }
                prow[col] = out;
            }
        }
    }
    BuildPremultipliedRuns(p.pixels, w, h, p.runs);
    return p;
}

const cSC4WinRegionView::PreparedCity::MipLevel& cSC4WinRegionView::EnsureMip(const PreparedCity& base, int lod) {
    if (lod <= 0) {
        static const PreparedCity::MipLevel kEmpty{};
        return kEmpty;
    }
    while (static_cast<int>(base.mips.size()) < lod) {
        const int prevIdx = static_cast<int>(base.mips.size());
        const int sw = prevIdx == 0 ? base.width : base.mips[static_cast<std::size_t>(prevIdx - 1)].width;
        const int sh = prevIdx == 0 ? base.height : base.mips[static_cast<std::size_t>(prevIdx - 1)].height;
        const std::vector<std::uint32_t>& src = prevIdx == 0 ? base.pixels : base.mips[static_cast<std::size_t>(prevIdx - 1)].pixels;

        PreparedCity::MipLevel next;
        next.width = std::max(1, (sw + 1) / 2);
        next.height = std::max(1, (sh + 1) / 2);
        next.pixels.resize(static_cast<std::size_t>(next.width) * next.height, 0u);
        for (int dy = 0; dy < next.height; ++dy) {
            const int sy0 = dy * 2;
            const int sy1 = std::min(sy0 + 1, sh - 1);
            const int rowCount = (sy1 != sy0) ? 2 : 1;
            for (int dx = 0; dx < next.width; ++dx) {
                const int sx0 = dx * 2;
                const int sx1 = std::min(sx0 + 1, sw - 1);
                const int colCount = (sx1 != sx0) ? 2 : 1;
                const int count = rowCount * colCount;
                std::uint32_t a = 0, r = 0, g = 0, b = 0;
                for (int ry = 0; ry < rowCount; ++ry) {
                    const std::uint32_t* srow = &src[static_cast<std::size_t>(sy0 + ry) * sw];
                    for (int cx = 0; cx < colCount; ++cx) {
                        const std::uint32_t p = srow[sx0 + cx];
                        a += (p >> 24) & 0xffu;
                        r += (p >> 16) & 0xffu;
                        g += (p >> 8) & 0xffu;
                        b += p & 0xffu;
                    }
                }
                const std::uint32_t half = static_cast<std::uint32_t>(count / 2);
                next.pixels[static_cast<std::size_t>(dy) * next.width + dx] =
                    (((a + half) / static_cast<std::uint32_t>(count)) << 24) |
                    (((r + half) / static_cast<std::uint32_t>(count)) << 16) |
                    (((g + half) / static_cast<std::uint32_t>(count)) << 8) |
                    ((b + half) / static_cast<std::uint32_t>(count));
            }
        }
        BuildPremultipliedRuns(next.pixels, next.width, next.height, next.runs);
        base.mips.push_back(std::move(next));
    }
    return base.mips[static_cast<std::size_t>(lod - 1)];
}

void cSC4WinRegionView::RenderTileAtScale(cIGZBuffer* buffer, int worldX, int worldY, int lod) {
    if (!buffer) return;
    if (lod <= 0) {
        RenderTile(buffer, worldX - scrollX_, worldY - scrollY_);
        return;
    }
    const int scale = 1 << lod;
    const int tileMipX = FloorDiv(worldX, scale);
    const int tileMipY = FloorDiv(worldY, scale);
    if (backdrop_) {
        const cRZRect* source = backdrop_->GetBufferArea();
        const cRZRect* destination = buffer->GetBufferArea();
        RZDrawBltTiled(buffer, backdrop_, *source, *destination, -tileMipX, -tileMipY, nullptr);
    } else {
        buffer->Fill(buffer->ConvertRGBValueToNative(0, 0, 0), static_cast<const cRZRect*>(nullptr));
    }
    if (cities_.empty()) return;
    const cRZRect tileArea = *buffer->GetBufferArea();
    for (cSC4RegionViewCity* city : cities_) {
        if (!city || !city->image) continue;
        const PreparedCity& base = Prepare(*city);
        const PreparedCity::MipLevel& mip = EnsureMip(base, lod);
        const int worldLeft = static_cast<int>(std::floor(city->mapX));
        const int worldTop = static_cast<int>(std::floor(city->mapY)) - base.height;
        const int left = static_cast<int>(std::lround(static_cast<float>(worldLeft) / static_cast<float>(scale))) - tileMipX;
        const int top = static_cast<int>(std::lround(static_cast<float>(worldTop) / static_cast<float>(scale))) - tileMipY;
        if (left >= tileArea.right || top >= tileArea.bottom || left + mip.width <= tileArea.left || top + mip.height <= tileArea.top)
            continue;
        BlitPremultipliedRuns(buffer, tileArea, left, top, mip.width, mip.pixels, mip.runs);
    }
    if (mapMode_ != 0) {
        gz::cIGZDrawContext* context = nullptr;
        for (cSC4RegionViewCity* city : cities_) {
            if (!city || !city->image || city->icons.empty()) continue;
            if (!context) {
                void* raw = nullptr;
                if (cIGZCOM* com = GZCOM(); com && com->CreateInstance(gzcom::kCLSID_cGZDrawContext, gz::kGZIID_cIGZDrawContext, &raw) && raw)
                    context = static_cast<gz::cIGZDrawContext*>(raw);
                if (!context) break;
                context->SetTarget(buffer);
                context->SetColor(0xffffffffu);
                context->SetBltModulate(true);
                context->SetAlphaBlend(1);
            }
            for (const RegionViewCityIcon& icon : city->icons) {
                if (!icon.image) continue;
                const cRZRect source = *icon.image->GetBufferArea();
                const int iw = std::max(1, (source.right - source.left) / std::max(1, scale / 2));
                const int ih = std::max(1, (source.bottom - source.top) / std::max(1, scale / 2));
                const int cx = FloorDiv(icon.x, scale) - tileMipX;
                const int cy = FloorDiv(icon.y, scale) - tileMipY;
                const cRZRect destination{cx - iw / 2, cy - ih / 2, cx - iw / 2 + iw, cy - ih / 2 + ih};
                context->Blt(icon.image, source, destination);
            }
        }
        if (context) context->Release();
    }
    if (selected_ && !selected_->selectSpans.empty() && selected_->image) {
        const PreparedCity& base = Prepare(*selected_);
        const PreparedCity::MipLevel& mip = EnsureMip(base, lod);
        const int worldLeft = static_cast<int>(std::floor(selected_->mapX));
        const int worldTop = static_cast<int>(std::floor(selected_->mapY)) - base.height;
        const int left = static_cast<int>(std::lround(static_cast<float>(worldLeft) / static_cast<float>(scale))) - tileMipX;
        const int top = static_cast<int>(std::lround(static_cast<float>(worldTop) / static_cast<float>(scale))) - tileMipY;
        const int clipLeft = std::max(left, tileArea.left), clipTop = std::max(top, tileArea.top);
        const int clipRight = std::min(left + mip.width, tileArea.right), clipBottom = std::min(top + mip.height, tileArea.bottom);
        if (clipRight > clipLeft && clipBottom > clipTop && buffer->Lock(cIGZBuffer::kLockWrite)) {
            auto* bits = static_cast<std::uint8_t*>(buffer->GetColorSurfaceBits());
            const std::uint32_t pitch = buffer->GetColorSurfaceStride();
            const std::uint32_t c = labelColour2_;
            const std::vector<std::uint32_t>& spans = selected_->selectSpans;
            for (std::size_t i = 0; i + 1 < spans.size();) {
                const int sy = static_cast<int>(spans[i] >> 16);
                const int x0 = static_cast<int>(spans[i] & 0xffff), x1 = static_cast<int>(spans[i + 1] & 0xffff);
                const std::size_t weights = i + 2;
                i = weights + static_cast<std::size_t>(std::max(0, x1 - x0));
                if ((sy % scale) != (scale / 2 % scale) && (scale > 1 && (sy % scale) != 0)) continue;
                const int ty = top + (sy / scale);
                if (ty < clipTop || ty >= clipBottom) continue;
                auto* row = reinterpret_cast<std::uint32_t*>(bits + static_cast<std::size_t>(ty) * pitch);
                const int txStart = std::max(clipLeft, left + (x0 / scale));
                const int txEnd = std::min(clipRight, left + ((x1 + scale - 1) / scale));
                for (int tx = txStart; tx < txEnd; ++tx) {
                    const int sx = std::clamp((tx - left) * scale + scale / 2, x0, x1 - 1);
                    const std::size_t at = weights + static_cast<std::size_t>(sx - x0);
                    if (at < spans.size()) TintSelectionBox(row[tx], c, static_cast<int>(spans[at]));
                }
            }
            buffer->Unlock(cIGZBuffer::kLockWrite);
        }
    }
}

void cSC4WinRegionView::RenderTile(cIGZBuffer* buffer, int x, int y) {   // @ 0x10075bb66 (Mac i386 0x005002da)
    if (!buffer) return;
    if (backdrop_) {
        const cRZRect* source = backdrop_->GetBufferArea();
        const cRZRect* destination = buffer->GetBufferArea();
        RZDrawBltTiled(buffer, backdrop_, *source, *destination, -(scrollX_ + x), -(scrollY_ + y), nullptr);
    } else {
        buffer->Fill(buffer->ConvertRGBValueToNative(0, 0, 0), static_cast<const cRZRect*>(nullptr));
    }
    // The cities, back to front, each prepared once and blended over the tile at its map position: opaque runs copy,
    // partly transparent ones blend with the colours taken as premultiplied (dst = src + dst * (255 - alpha) / 255).
    // Each city locks the tile for its picture and lets go before its label, which the font renderer locks itself.
    if (cities_.empty()) return;
    const std::uint32_t destinationPitch = buffer->GetColorSurfaceStride();
    const cRZRect tileArea = *buffer->GetBufferArea();
    for (cSC4RegionViewCity* city : cities_) {
        if (!city || !city->image) continue;
        cRZRect rect;
        GetRegionPlayfieldRect(*city, rect);
        const int left = rect.left - scrollX_ - x, top = rect.top - scrollY_ - y;
        const int right = rect.right - scrollX_ - x, bottom = rect.bottom - scrollY_ - y;
        const int labelReach = (rect.right - rect.left) / 6 + 1;   // the label may be 4/3 of the picture's width
        if (left - labelReach >= tileArea.right || top >= tileArea.bottom || right + labelReach <= tileArea.left ||
            bottom <= tileArea.top)
            continue;
        const PreparedCity& p = Prepare(*city);
        BlitPremultipliedRuns(buffer, tileArea, left, top, p.width, p.pixels, p.runs);
    }
    // Then, over every picture, each visible city's labels and, in a map mode other than 0, its icons (airports, seaports)
    // through a draw context: white modulation, alpha blending, each centred on its point.
    gz::cIGZDrawContext* context = nullptr;
    for (cSC4RegionViewCity* city : cities_) {
        if (!city || !city->image) continue;
        cRZRect rect;
        GetRegionPlayfieldRect(*city, rect);
        const int left = rect.left - scrollX_ - x, top = rect.top - scrollY_ - y;
        const int right = rect.right - scrollX_ - x, bottom = rect.bottom - scrollY_ - y;
        if (right <= tileArea.left || left >= tileArea.right || bottom <= tileArea.top || top >= tileArea.bottom) continue;
        IRegionViewHost* host = RegionViewHost();
        if (!host || !host->FindRegionalCity(regionIndex_, city->x, city->z)) continue;
        DrawCityLabel(buffer, *city, left, top);
        if (mapMode_ == 0 || city->icons.empty()) continue;
        if (!context) {
            void* raw = nullptr;
            if (cIGZCOM* com = GZCOM(); com && com->CreateInstance(gzcom::kCLSID_cGZDrawContext, gz::kGZIID_cIGZDrawContext, &raw) && raw)
                context = static_cast<gz::cIGZDrawContext*>(raw);
            if (!context) continue;
            context->SetTarget(buffer);
            context->SetColor(0xffffffffu);
            context->SetBltModulate(true);
            context->SetAlphaBlend(1);
        }
        for (const RegionViewCityIcon& icon : city->icons) {
            if (!icon.image) continue;
            const cRZRect source = *icon.image->GetBufferArea();
            const int dx = (icon.x - scrollX_ - x) - (source.right - source.left) / 2;   // the original's icon.x - tile x, in
            const int dy = (icon.y - scrollY_ - y) - (source.bottom - source.top) / 2;   // this port's city coordinates
            const cRZRect destination{dx + source.left, dy + source.top, dx + source.right, dy + source.bottom};
            context->Blt(icon.image, source, destination);
        }
    }
    if (context) context->Release();
    // Last, the selected city: the mask's green (the select spans) tints the tile toward the second colour by its weight.
    if (selected_ && !selected_->selectSpans.empty() && selected_->image) {
        cRZRect rect;
        GetRegionPlayfieldRect(*selected_, rect);
        const int left = rect.left - scrollX_ - x, top = rect.top - scrollY_ - y;
        const int clipLeft = std::max(left, tileArea.left), clipTop = std::max(top, tileArea.top);
        const int clipRight = std::min(rect.right - scrollX_ - x, tileArea.right);
        const int clipBottom = std::min(rect.bottom - scrollY_ - y, tileArea.bottom);
        if (clipRight > clipLeft && clipBottom > clipTop && buffer->Lock(cIGZBuffer::kLockWrite)) {
            auto* bits = static_cast<std::uint8_t*>(buffer->GetColorSurfaceBits());
            const std::uint32_t c = labelColour2_;
            const std::vector<std::uint32_t>& spans = selected_->selectSpans;
            for (std::size_t i = 0; i + 1 < spans.size();) {
                const int ty = static_cast<int>(spans[i] >> 16) + top;
                const int x0 = static_cast<int>(spans[i] & 0xffff) + left, x1 = static_cast<int>(spans[i + 1] & 0xffff) + left;
                const std::size_t weights = i + 2;
                i = weights + static_cast<std::size_t>(std::max(0, x1 - x0));
                if (ty < clipTop || ty >= clipBottom) continue;
                auto* row = reinterpret_cast<std::uint32_t*>(bits + static_cast<std::size_t>(ty) * destinationPitch);
                for (int tx = std::max(x0, clipLeft); tx < std::min(x1, clipRight); ++tx) {
                    const std::size_t at = weights + static_cast<std::size_t>(tx - x0);
                    if (at >= spans.size()) break;
                    TintSelectionBox(row[tx], c, static_cast<int>(spans[at]));
                }
            }
            buffer->Unlock(cIGZBuffer::kLockWrite);
        }
    }
}

// RenderTile's label (Mac i386 0x005002da, the block after the city's picture): the city name and, below it, the mayor
// name, in the size's two system fonts (0x8a8cc984 / 0x8a8cc985, two ids lower per size step), colour (0xde, 0xe8, 0xe3),
// centred on the picture's anchor, each cut to 4/3 of the picture's width with the default ellipsis text 0x5377be31.
// Tutorial cities are always labelled; other established cities only with the labels option on; the selected city only
// with "always labels".
void cSC4WinRegionView::DrawCityLabel(cIGZBuffer* buffer, const cSC4RegionViewCity& city, int left, int top) {
    static const bool trace = std::getenv("SC4_REGIONLABELDEBUG") != nullptr;
    IRegionViewHost* host = RegionViewHost();
    IRegionCityView* regional = host ? host->FindRegionalCity(regionIndex_, city.x, city.z) : nullptr;
    if (trace) {
        static std::map<const cSC4RegionViewCity*, bool> seen;
        if (!seen[&city]) {
            seen[&city] = true;
            cRZString name;
            if (regional) regional->GetCityName(name);
            std::fprintf(stderr, "region label: city (%d, %d) size %u regional %p \"%s\" tutorial %d established %d labels %d\n", city.x, city.z,
                         city.size, static_cast<void*>(regional), name.ToChar(), regional ? int(regional->IsTutorial()) : -1,
                         regional ? int(regional->GetEstablished()) : -1, int(labels_));
        }
    }
    if (!regional) return;
    const bool tutorial = regional->IsTutorial();
    if (!tutorial && !regional->GetEstablished()) return;
    if (&city == selected_ && !alwaysLabels_) return;
    if (!tutorial && !labels_) return;
    const std::uint32_t sizeStep = static_cast<std::uint32_t>(std::min<int>(city.size, 2)) * 2;
    cIGZFont* nameFont = host->LabelFont(0x8a8cc984u - sizeStep);
    cIGZFont* mayorFont = host->LabelFont(0x8a8cc985u - sizeStep);
    if (!nameFont || !mayorFont) {
        static bool reported = false;
        if (!reported && std::getenv("SC4_DEBUG"))
            std::fprintf(stderr, "region view: no label font for size %u (0x%08x)\n", city.size, 0x8a8cc984u - sizeStep);
        reported = true;
        return;
    }
    const std::uint32_t colour = buffer->ConvertRGBValueToNative(0xde, 0xe8, 0xe3);
    cRZString cityName, mayorName;
    regional->GetCityName(cityName);
    regional->GetMayorName(mayorName);
    filter_tutorial_mayor_name(regional, &mayorName);
    const cRZRect* imageArea = city.image ? city.image->GetBufferArea() : nullptr;
    const cRZRect fit{0, 0, imageArea ? (imageArea->right - imageArea->left) * 4 / 3 : 0, nameFont->GetLineHeight()};
    cRZString ellipsis;
    host->LabelEllipsis(ellipsis);
    nameFont->FormatForEllipsis(cityName, ellipsis, fit, false);
    mayorFont->FormatForEllipsis(mayorName, ellipsis, fit, false);
    const int nameWidth = nameFont->GetStringWidth(cityName.ToChar(), cityName.Strlen());
    const int mayorWidth = mayorFont->GetStringWidth(mayorName.ToChar(), mayorName.Strlen());
    const int anchorX = left + city.centerX;   // the label anchor RecalculateImagesFromCitySnapshots weighed
    const int nameY = top + city.centerY - nameFont->GetLineHeight();
    const int mayorY = nameY + mayorFont->GetLineHeight();
    const bool drew = nameFont->DrawTextLine(buffer, anchorX - nameWidth / 2, nameY, cityName.ToChar(), cityName.Strlen(), colour, 0x8000000u, nullptr, nullptr);
    if (trace) {
        static int shown = 0;
        if (shown++ < 12)
            std::fprintf(stderr, "region label: draw \"%s\" at (%d, %d) width %d colour %08x drew %d tile %dx%d\n", cityName.ToChar(),
                         anchorX - nameWidth / 2, nameY, nameWidth, colour, int(drew), int(buffer->Width()), int(buffer->Height()));
    }
    mayorFont->DrawTextLine(buffer, anchorX - mayorWidth / 2, mayorY, mayorName.ToChar(), mayorName.Strlen(), colour, 0x8000000u, nullptr, nullptr);
}

void cSC4WinRegionView::GetRegionScreenRect(const cSC4RegionViewCity& city, cRZRect& out) const {   // @ 0x10075dae2
    const float fx = std::floor(city.mapX);
    const float fy = std::floor(city.mapY);
    const std::uint32_t height = city.image ? city.image->Height() : 0;
    const float topWorld = fy - static_cast<float>(height);
    const cRZRect* area = city.image ? city.image->GetBufferArea() : nullptr;
    const int width = area ? area->right - area->left : 0;
    const int areaHeight = area ? area->bottom - area->top : 0;
    if (std::fabs(zoom_ - 1.0f) < 1e-5f) {
        out.left = static_cast<int>(fx - static_cast<float>(scrollX_));
        out.top = static_cast<int>(topWorld - static_cast<float>(scrollY_));
        out.right = out.left + width;
        out.bottom = out.top + areaHeight;
        return;
    }
    out.left = static_cast<int>(std::floor((fx - static_cast<float>(scrollX_)) * zoom_));
    out.top = static_cast<int>(std::floor((topWorld - static_cast<float>(scrollY_)) * zoom_));
    out.right = static_cast<int>(std::floor((fx + static_cast<float>(width) - static_cast<float>(scrollX_)) * zoom_));
    out.bottom = static_cast<int>(std::floor((topWorld + static_cast<float>(areaHeight) - static_cast<float>(scrollY_)) * zoom_));
}

void cSC4WinRegionView::GetRegionPlayfieldRect(const cSC4RegionViewCity& city, cRZRect& out) const {   // @ 0x10075ddc0
    const float fx = std::floor(city.mapX);
    const float fy = std::floor(city.mapY);
    const std::uint32_t height = city.image ? city.image->Height() : 0;
    const cRZRect* area = city.image ? city.image->GetBufferArea() : nullptr;
    const int width = area ? area->right - area->left : 0;
    const int areaHeight = area ? area->bottom - area->top : 0;
    out.left = static_cast<int>(fx);
    out.top = static_cast<int>(fy - static_cast<float>(height));
    out.right = out.left + width;
    out.bottom = out.top + areaHeight;
}

// ===================================================================================================================
// Hit testing / selection
// ===================================================================================================================

cSC4RegionViewCity* cSC4WinRegionView::GetCityAtPoint(int x, int y) {   // @ 0x10075db8a
    const bool scaled = std::fabs(zoom_ - 1.0f) >= 1e-5f;
    const int worldX = scaled ? static_cast<int>(std::floor(static_cast<float>(scrollX_) + static_cast<float>(x) / zoom_)) : x;
    const int worldY = scaled ? static_cast<int>(std::floor(static_cast<float>(scrollY_) + static_cast<float>(y) / zoom_)) : y;
    for (std::size_t index = cities_.size(); index > 0; --index) {   // last city first (topmost)
        cSC4RegionViewCity* city = cities_[index - 1];
        if (!city || !city->image) continue;
        const int relX = scaled
            ? worldX - static_cast<int>(std::floor(city->mapX))
            : x - static_cast<int>(std::floor(city->mapX) - static_cast<float>(scrollX_));
        const std::uint32_t height = city->image->Height();
        const int relY = scaled
            ? worldY - static_cast<int>(std::floor(city->mapY) - static_cast<float>(height))
            : y - static_cast<int>((std::floor(city->mapY) - static_cast<float>(scrollY_)) - static_cast<float>(height));
        const cRZRect* area = city->image->GetBufferArea();
        if (area->left > relX || relX >= area->right) continue;
        if (area->top > relY || relY >= area->bottom) continue;
        // lower_bound over the packed span list: inside when the found index is odd (a span start is even).
        const std::uint32_t key = static_cast<std::uint32_t>(relX + 1 + relY * 0x10000);
        const std::vector<std::uint32_t>& spans = city->hitSpans;
        const std::ptrdiff_t found =
            std::lower_bound(spans.begin(), spans.end(), key) - spans.begin();
        if ((found & 1) != 0) return city;
    }
    return nullptr;
}

void cSC4WinRegionView::ClearSelection() {   // @ 0x10075dce8
    cSC4RegionViewCity* previous = selected_;
    selected_ = nullptr;
    if (previous) InvalidateRegion(*previous);
}

void cSC4WinRegionView::SelectCity(int x, int y) {   // @ 0x10075dd66
    cSC4RegionViewCity* found = GetCityAtPoint(x, y);
    cSC4RegionViewCity* previous = selected_;
    if (found == previous) return;
    selected_ = found;
    if (found) InvalidateRegion(*found);
    if (previous) InvalidateRegion(*previous);
}

cSC4RegionViewCity* cSC4WinRegionView::GetSelectedCity() const {   // @ 0x10075ddb2
    return selected_;
}

// ===================================================================================================================
// Options / scrolling
// ===================================================================================================================

void cSC4WinRegionView::SetSignpostMode(bool mode, bool forced) {   // @ 0x10075dd0a
    signpostMode_ = mode;
    forcedSignposts_ = forced;
}

void cSC4WinRegionView::EnableLabels(bool labels, bool always) {   // @ 0x10075dd1e
    labels_ = labels;
    alwaysLabels_ = always;
    InvalidateAllRegions();
}

void cSC4WinRegionView::EnableGrid(bool on) {   // @ 0x10075dd36
    grid_ = on;
    InvalidateAllRegions();
}

void cSC4WinRegionView::EnableTutorialArrow(bool on) {   // @ 0x10075dd48
    tutorialArrow_ = on;
}

void cSC4WinRegionView::SetMapMode(int mode) {   // @ 0x10075dd56
    mapMode_ = mode;
    InvalidateAllRegions();
}

void cSC4WinRegionView::SetScrollPos(int x, int y) {   // @ 0x10075d9dc
    if (scrollX_ == x && scrollY_ == y) return;
    scrollX_ = x;
    scrollY_ = y;
    for (cSC4RegionViewCity* city : cities_) {
        if (city && city->signpost) PositionSignpost(*city);
    }
    if (canvas_) canvas_->ScrollTo(scrollX_, scrollY_);
}

void cSC4WinRegionView::SetZoom(float zoom) {
    const float clamped = std::clamp(zoom, 0.02f, 1.0f);
    if (std::fabs(zoom_ - clamped) < 1e-5f) return;
    zoom_ = clamped;
    for (cSC4RegionViewCity* city : cities_) {
        if (city && city->signpost) PositionSignpost(*city);
    }
    if (canvas_) canvas_->SetZoom(zoom_);
    if (IRegionViewHost* host = RegionViewHost()) host->InvalidateRenderer();
}

void cSC4WinRegionView::SetSignpostType(std::uint32_t type, std::uint32_t sub) {   // @ 0x10075de92
    signpostType_ = type;
    signpostSubType_ = sub;
    for (cSC4RegionViewCity* city : cities_) {
        if (city) UpdateSignpost(*city);   // the original does not null-check
    }
}

bool cSC4WinRegionView::is_point_transparent(int x, int y) const {   // @ 0x10075e6ac
    int screenX = x;
    int screenY = y;
    WindowToScreenCoordinates(screenX, screenY);   // vslot 0x1e0
    IRegionViewHost* host = RegionViewHost();
    cIGZWin* child = host ? host->ChildWindowForCursorPos(const_cast<cSC4WinRegionView*>(this), screenX, screenY)
                          : nullptr;
    return child == nullptr;
}

// ===================================================================================================================
// Signposts
// ===================================================================================================================

void cSC4WinRegionView::filter_tutorial_mayor_name(IRegionCityView* city, cIGZString* name) const {   // @ 0x10075d4fc
    if (!city || !name) return;
    if (!city->IsTutorial()) return;
    IRegionViewHost* host = RegionViewHost();
    if (!host) return;
    const int guid = city->GetTutorialGUID();
    if (host->TutorialItemHidesMayorName(guid)) name->Resize(0);   // cIGZString vslot 0x88
}

void cSC4WinRegionView::UpdateSignpostChildText(cIGZWin* signpost, std::uint32_t id, const cIGZString& text) {
    if (!signpost) return;
    if (cIGZWin* child = signpost->GetChildWindowFromIDRecursive(id)) child->SetCaption(text);
}

void cSC4WinRegionView::UpdateSignpostChildFlag(cIGZWin* signpost, std::uint32_t id, int flag, bool on) {
    if (!signpost) return;
    if (cIGZWin* child = signpost->GetChildWindowFromIDRecursive(id)) child->SetFlag(static_cast<std::uint32_t>(flag), on);
}

void cSC4WinRegionView::UpdateSignpost(cSC4RegionViewCity& city) {   // @ 0x10075b7a6
    if (city.signpost) {
        ChildDelete(city.signpost);   // vslot 0x80: deletes the child window
        cIGZWin* previous = city.signpost;
        city.signpost = nullptr;
        ReleasePtr(previous);
    }
    int tutorialX = -1;
    int tutorialZ = -1;
    IRegionViewHost* host = RegionViewHost();
    if (host) {
        // The original null-checks the registry item; a GUID is any 32-bit value (Getting Started is 0xabfad020), so only
        // the host's "none" answer (-1) skips it.
        const int item = host->NextActiveTutorialCity();
        if (item != -1) {
            if (IRegionCityView* tutorialCity = host->TutorialCity(item)) tutorialCity->GetPosition(tutorialX, tutorialZ);
        }
    }
    // The decompiled condition, including the `bVar3 = true` set inside the comma expression (0x10075b884..0x10075b8d4).
    bool tutorialGhost = false;
    const bool special = !tutorialArrow_ || tutorialX != city.x || (tutorialX | tutorialZ) < 0 || tutorialZ != city.z ||
                         selected_ == &city;
    if (special) {
        if (signpostType_ == 0) return;
        if (!signpostMode_ && selected_ != &city) return;
        tutorialGhost = false;
    } else {
        tutorialGhost = true;
    }
    IRegionCityView* regional = host ? host->FindRegionalCity(regionIndex_, city.x, city.z) : nullptr;
    if (!((regional && (tutorialGhost || regional->GetEstablished())) || forcedSignposts_)) return;
    cGZPersistResourceKey key{0, kRegionViewSignpostKeyGroup, kRegionViewSignpostKeyInstance};
    std::uint32_t windowId = kRegionViewSignpostWindowId;
    if (!tutorialGhost) {
        key.instance = signpostType_;
        windowId = signpostSubType_;
    }
    // The original asks RZGetFramework for the window manager first, to save / restore the focus around the script.
    cIGZWinMgr* manager = nullptr;
    cIGZWin* oldFocus = nullptr;
    if (cIGZFrameWork* framework = RZGetFramework()) {
        // cGZWinMgrBase service id 0xa417445e, iid 0x5a4 (cIGZWinMgr), gz/WinMgrBase.h.
        if (framework->GetSystemService(0xa417445e, 0x5a4, reinterpret_cast<void**>(&manager)) && manager) {
            oldFocus = manager->GZGetFocus();
        }
    }
    cIGZWin* window = host ? host->CreateWindowFromScript(key, this, windowId) : nullptr;
    if (std::getenv("SC4_DEBUG"))
        std::fprintf(stderr, "region view: signpost for %d,%d key %08x/%08x/%08x id %08x -> %p (regional %p, forced %d)\n", city.x, city.z,
                     key.type, key.group, key.instance, windowId, static_cast<void*>(window), static_cast<void*>(regional), forcedSignposts_ ? 1 : 0);
    if (city.signpost != window) {
        if (window) window->AddRef();
        cIGZWin* previous = city.signpost;
        city.signpost = window;
        ReleasePtr(previous);
    }
    if (window) {
        window->Release();   // the local reference; the city holds its own
        InitSignpost(&city, regional);
        window = city.signpost;
        cIGZWin* context = GetNotificationTarget();
        if (window) {
            window->EnumChildren(kGZIID_cIGZWin, SetupScript, context);   // vslot 0x100
            gz::cIGZWinGen* gen = nullptr;
            if (window->QueryInterface(gz::kGZIID_cIGZWinGen, reinterpret_cast<void**>(&gen))) {
                auto* animator = new cSC4RegionSignpostAnimatorWinProc();
                gen->SetWinProc(animator);   // vslot 0x38; SetWinProc takes its own reference
                gen->Release();
            }
        }
    }
    if (manager && oldFocus && manager->IsWindowValid(oldFocus)) manager->GZSetFocus(oldFocus);
}

void cSC4WinRegionView::InitSignpost(cSC4RegionViewCity* city, IRegionCityView* regional) {   // @ 0x10075dee0
    if (!city || !city->signpost) return;
    cIGZWin* signpost = city->signpost;
    PositionSignpost(*city);
    double barValue = 0.5;
    bool done = false;
    if (regional && regional->GetEstablished()) {
        regional->AddRef();
        cRZString cityName;
        cRZString mayorName;
        regional->GetCityName(cityName);
        regional->GetMayorName(mayorName);
        filter_tutorial_mayor_name(regional, &mayorName);
        UpdateSignpostChildText(signpost, kSignpostCityNameId, cityName);
        UpdateSignpostChildText(signpost, kSignpostMayorNameId, mayorName);
        const int difficulty = regional->GetDifficultyLevel();
        UpdateSignpostChildFlag(signpost, kSignpostDifficultyLowId, 1, difficulty == 0);
        UpdateSignpostChildFlag(signpost, kSignpostDifficultyMediumId, 1, difficulty == 1);
        UpdateSignpostChildFlag(signpost, kSignpostDifficultyHighId, 1, difficulty == 2);
        cIGZWin* budgetWindow = signpost->GetChildWindowFromIDRecursive(kSignpostBudgetId);
        cIGZWin* negativeWindow = signpost->GetChildWindowFromIDRecursive(kSignpostBudgetNegativeId);
        cRZString money;
        const double budget = regional->GetBudget();
        SC4MakeMoneyString(static_cast<std::int64_t>(budget), money);
        if (!negativeWindow || budget >= 0.0) {
            if (negativeWindow) negativeWindow->HideWindow();
            if (budgetWindow) {
                budgetWindow->SetCaption(money);
                budgetWindow->ShowWindow();
            }
        } else {
            if (budgetWindow) budgetWindow->HideWindow();
            negativeWindow->SetCaption(money);
            negativeWindow->ShowWindow();
        }
        if (ILanguageFormatter* formatter = GetLanguageFormatter()) {
            cRZString text;
            if (signpost->GetChildWindowFromIDRecursive(kSignpostPopulationId)) {
                formatter->FormatNumber(regional->GetPopulation(), text);
                UpdateSignpostChildText(signpost, kSignpostPopulationId, text);
            }
            if (signpost->GetChildWindowFromIDRecursive(kSignpostCommercialId)) {
                formatter->FormatNumber(regional->GetCommercialJobs(), text);
                UpdateSignpostChildText(signpost, kSignpostCommercialId, text);
            }
            if (signpost->GetChildWindowFromIDRecursive(kSignpostIndustrialId)) {
                formatter->FormatNumber(regional->GetIndustrialJobs(), text);
                UpdateSignpostChildText(signpost, kSignpostIndustrialId, text);
            }
        }
        barValue = static_cast<double>(regional->GetMayorRating()) / 200.0 + 0.5;
        regional->Release();
        done = true;
    }
    if (!done) {
        std::int32_t budget = 10000;
        IRegionViewHost* host = RegionViewHost();
        if (host) {
            if (cISCPropertyHolder* holder = host->SignpostTuning()) {
                cSCPropertyHelp::GetPropertyValue(holder, kRegionViewSignpostBudgetProperty, budget);
            }
        }
        cRZString money;
        SC4MakeMoneyString(budget, money);
        UpdateSignpostChildText(signpost, kSignpostBudgetId, money);
        if (!regional) UpdateSignpostChildFlag(signpost, kSignpostEmptyBudgetId, 2, false);
        barValue = 0.5;
    }
    cISC4WinAuraBar* bar = nullptr;
    if (signpost->GetChildAsRecursive(kRegionViewAuraBarId, kGZIID_cISC4WinAuraBar, reinterpret_cast<void**>(&bar)) &&
        bar) {
        bar->SetValue(barValue);   // vslot 0x20
        cSLBuffer image(0, kRegionViewBarImageGroup, kRegionViewBarImageInstance, 9, false);
        if (cIGZBuffer* loaded = image.GetBuffer()) bar->SetImage(loaded);   // vslot 0x18
        bar->Release();
    }
}

// ===================================================================================================================
// Test / hook-up access
// ===================================================================================================================

void cSC4WinRegionView::SetBackdrop(cIGZBuffer* buffer) {
    if (buffer) buffer->AddRef();
    if (backdrop_) backdrop_->Release();
    backdrop_ = buffer;
}

void cSC4WinRegionView::SetCanvas(ITiledScrollingCanvas* canvas) {
    if (canvas) canvas->AddRef();
    if (canvas_) canvas_->Release();
    canvas_ = canvas;
}

}  // namespace sc4
