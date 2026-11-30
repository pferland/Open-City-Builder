#include "sc4/WinRegionBuilder.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "gz/DrawContext.h"
#include "gz/RZDraw.h"
#include "gz/WinCtrlMgr.h"
#include "gz/WinFont.h"
#include "rz/PathUtils.h"
#include "sc4/DialogWinProcs.h"
#include "sc4/WinLocationSaver.h"

namespace sc4 {

namespace {

constexpr std::uint32_t kEndDialogCode = 0xf;
constexpr std::uint32_t kCommandFromButton = 0x287259f6;
constexpr std::uint32_t kCommandFromButtonToggle = 0x287259f7;
constexpr std::uint32_t kMsgRegionBuilderStep = 0x7a9671ffu;

struct RegionSizePreset {
    int widthCells;
    int heightCells;
    const char* label;
};

constexpr RegionSizePreset kSizePresets[] = {
    {8,  8,  "8x8 Compact (8.2 km)"},
    {16, 16, "16x16 Classic (16.4 km)"},
    {24, 24, "24x24 Expanded (24.6 km)"},
    {32, 32, "32x32 Huge (32.8 km)"},
    {48, 48, "48x48 Mega (49.2 km)"},
    {64, 64, "64x64 Continental (65.5 km)"},
};
constexpr int kNumSizePresets = static_cast<int>(sizeof(kSizePresets) / sizeof(kSizePresets[0]));

std::uint32_t MakeNativeColor(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    if (IWinGraphics* gfx = WinGraphics()) return gfx->MakeNativeColor(r, g, b);
    return 0xff000000u | (static_cast<std::uint32_t>(r) << 16) |
           (static_cast<std::uint32_t>(g) << 8) | static_cast<std::uint32_t>(b);
}

constexpr std::uint32_t PackRgb(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    return 0xff000000u | (static_cast<std::uint32_t>(r) << 16) |
           (static_cast<std::uint32_t>(g) << 8) | static_cast<std::uint32_t>(b);
}

// Compact 5x7 bitmap glyph table for rendering tile size badges ("1x1", "2x2", "4x4", "8x8", "16x16", "LOCK", "BUILD")
// directly into the 32-bit canvas preview buffer.
const std::uint8_t* Glyph5x7(char c) {
    static constexpr std::uint8_t kSpace[7] = {0, 0, 0, 0, 0, 0, 0};
    static constexpr std::uint8_t k0[7] = {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e};
    static constexpr std::uint8_t k1[7] = {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e};
    static constexpr std::uint8_t k2[7] = {0x0e, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1f};
    static constexpr std::uint8_t k3[7] = {0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e};
    static constexpr std::uint8_t k4[7] = {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02};
    static constexpr std::uint8_t k5[7] = {0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e};
    static constexpr std::uint8_t k6[7] = {0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e};
    static constexpr std::uint8_t k8[7] = {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e};
    static constexpr std::uint8_t kX[7] = {0x00, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x00};
    static constexpr std::uint8_t kL[7] = {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f};
    static constexpr std::uint8_t kO[7] = {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e};
    static constexpr std::uint8_t kC[7] = {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e};
    static constexpr std::uint8_t kK[7] = {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11};
    static constexpr std::uint8_t kB[7] = {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e};
    static constexpr std::uint8_t kU[7] = {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e};
    static constexpr std::uint8_t kI[7] = {0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e};
    static constexpr std::uint8_t kD[7] = {0x1c, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1c};
    switch (c) {
        case '0': return k0;
        case '1': return k1;
        case '2': return k2;
        case '3': return k3;
        case '4': return k4;
        case '5': return k5;
        case '6': return k6;
        case '8': return k8;
        case 'x': case 'X': return kX;
        case 'L': return kL;
        case 'O': return kO;
        case 'C': return kC;
        case 'K': return kK;
        case 'B': return kB;
        case 'U': return kU;
        case 'I': return kI;
        case 'D': return kD;
        default:  return kSpace;
    }
}

void DrawText5x7(cGZBuffer* buf, int bufW, int bufH, int cx, int cy, const char* text,
                 std::uint32_t fgNative, std::uint32_t shadowNative) {
    if (!buf || !text) return;
    const int len = static_cast<int>(std::strlen(text));
    const int totalW = len * 6 - 1;
    const int startX = cx - totalW / 2;
    const int startY = cy - 3;
    if (startX < 2 || startY < 2 || startX + totalW >= bufW - 2 || startY + 7 >= bufH - 2) return;

    auto drawPass = [&](int ox, int oy, std::uint32_t col) {
        for (int i = 0; i < len; ++i) {
            const std::uint8_t* rows = Glyph5x7(text[i]);
            const int gx = startX + i * 6 + ox;
            for (int r = 0; r < 7; ++r) {
                const std::uint8_t bits = rows[r];
                const int py = startY + r + oy;
                for (int b = 0; b < 5; ++b) {
                    if (bits & (1u << (4 - b))) {
                        buf->SetPixel(static_cast<std::uint32_t>(gx + b),
                                      static_cast<std::uint32_t>(py), col);
                    }
                }
            }
        }
    };
    drawPass(1, 1, shadowNative);
    drawPass(0, 0, fgNative);
}

std::uint32_t BlendArgb(std::uint32_t baseArgb, std::uint8_t tr, std::uint8_t tg, std::uint8_t tb, int alpha256) {
    const int br = static_cast<int>((baseArgb >> 16) & 0xffu);
    const int bg = static_cast<int>((baseArgb >> 8) & 0xffu);
    const int bb = static_cast<int>(baseArgb & 0xffu);
    const int inv = 256 - alpha256;
    const std::uint32_t r = static_cast<std::uint32_t>((br * inv + static_cast<int>(tr) * alpha256) >> 8);
    const std::uint32_t g = static_cast<std::uint32_t>((bg * inv + static_cast<int>(tg) * alpha256) >> 8);
    const std::uint32_t b = static_cast<std::uint32_t>((bb * inv + static_cast<int>(tb) * alpha256) >> 8);
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

}  // namespace

// ===================================================================================================================
// cSC4RegionBuilderCanvas
// ===================================================================================================================

cSC4RegionBuilderCanvas::cSC4RegionBuilderCanvas(cIGZWinMgr* mgr, cSC4WinRegionBuilder* owner)
    : cGZWin(mgr), owner_(owner) {
    id_ = kRegionBuilderCanvasId;
}

cSC4RegionBuilderCanvas::~cSC4RegionBuilderCanvas() {
    if (canvasBuffer_) {
        canvasBuffer_->Release();
        canvasBuffer_ = nullptr;
    }
}

bool cSC4RegionBuilderCanvas::Init() {
    if (get_init_flag()) return true;
    cGZWin::Init();
    SetFillColor(18, 28, 44);
    dirtyRender_ = true;
    return true;
}

bool cSC4RegionBuilderCanvas::Shutdown() {
    if (canvasBuffer_) {
        canvasBuffer_->Release();
        canvasBuffer_ = nullptr;
    }
    return cGZWin::Shutdown();
}

void cSC4RegionBuilderCanvas::SetArea(int l, int t, int r, int b) {
    cGZWin::SetArea(l, t, r, b);
    dirtyRender_ = true;
}

void cSC4RegionBuilderCanvas::ResetView() {
    zoom_ = 1.0f;
    panX_ = 0.0f;
    panY_ = 0.0f;
    dirtyRender_ = true;
    InvalidateSelfAndParents();
}

void cSC4RegionBuilderCanvas::ClampPan() {
    zoom_ = std::clamp(zoom_, 1.0f, 8.0f);
    const float maxPan = std::max(0.0f, 1.0f - 1.0f / zoom_);
    panX_ = std::clamp(panX_, 0.0f, maxPan);
    panY_ = std::clamp(panY_, 0.0f, maxPan);
}

void cSC4RegionBuilderCanvas::SetCanvasZoom(float zoom, int anchorScreenX, int anchorScreenY) {
    const float oldZoom = zoom_;
    const float newZoom = std::clamp(zoom, 1.0f, 8.0f);
    if (std::fabs(newZoom - oldZoom) < 1e-4f) return;

    float mapL = 0.0f, mapT = 0.0f, mapW = 1.0f, mapH = 1.0f;
    ComputeMapViewport(mapL, mapT, mapW, mapH);

    if (anchorScreenX >= 0 && anchorScreenY >= 0 && mapW > 1.0f && mapH > 1.0f) {
        const float relX = std::clamp((static_cast<float>(anchorScreenX) - mapL) / mapW, 0.0f, 1.0f);
        const float relY = std::clamp((static_cast<float>(anchorScreenY) - mapT) / mapH, 0.0f, 1.0f);
        const float normU = panX_ + relX / oldZoom;
        const float normV = panY_ + relY / oldZoom;
        zoom_ = newZoom;
        panX_ = normU - relX / newZoom;
        panY_ = normV - relY / newZoom;
    } else {
        const float centerU = panX_ + 0.5f / oldZoom;
        const float centerV = panY_ + 0.5f / oldZoom;
        zoom_ = newZoom;
        panX_ = centerU - 0.5f / newZoom;
        panY_ = centerV - 0.5f / newZoom;
    }
    ClampPan();
    dirtyRender_ = true;
    InvalidateSelfAndParents();
}

void cSC4RegionBuilderCanvas::ComputeMapViewport(float& mapLeft, float& mapTop,
                                                 float& mapWidth, float& mapHeight) const {
    const int availW = std::max(16, GetW() - 8);
    const int availH = std::max(16, GetH() - 8);
    const int cellsX = owner_ ? std::max(1, owner_->Layout().WidthCells()) : 16;
    const int cellsZ = owner_ ? std::max(1, owner_->Layout().HeightCells()) : 16;
    const float aspect = static_cast<float>(cellsX) / static_cast<float>(cellsZ);

    float fitW = static_cast<float>(availW);
    float fitH = fitW / aspect;
    if (fitH > static_cast<float>(availH)) {
        fitH = static_cast<float>(availH);
        fitW = fitH * aspect;
    }
    mapLeft = 4.0f + (static_cast<float>(availW) - fitW) * 0.5f;
    mapTop = 4.0f + (static_cast<float>(availH) - fitH) * 0.5f;
    mapWidth = std::max(1.0f, fitW);
    mapHeight = std::max(1.0f, fitH);
}

bool cSC4RegionBuilderCanvas::ScreenToCell(int px, int py, int& cellX, int& cellZ) const {
    if (!owner_) return false;
    float mapL = 0.0f, mapT = 0.0f, mapW = 1.0f, mapH = 1.0f;
    ComputeMapViewport(mapL, mapT, mapW, mapH);
    if (static_cast<float>(px) < mapL || static_cast<float>(px) >= mapL + mapW ||
        static_cast<float>(py) < mapT || static_cast<float>(py) >= mapT + mapH) {
        return false;
    }
    const float relX = (static_cast<float>(px) - mapL) / mapW;
    const float relY = (static_cast<float>(py) - mapT) / mapH;
    const float u = panX_ + relX / zoom_;
    const float v = panY_ + relY / zoom_;
    if (u < 0.0f || u >= 1.0f || v < 0.0f || v >= 1.0f) return false;

    const int wCells = owner_->Layout().WidthCells();
    const int hCells = owner_->Layout().HeightCells();
    cellX = std::clamp(static_cast<int>(u * static_cast<float>(wCells)), 0, wCells - 1);
    cellZ = std::clamp(static_cast<int>(v * static_cast<float>(hCells)), 0, hCells - 1);
    return true;
}

void cSC4RegionBuilderCanvas::ApplyToolAtCell(int cellX, int cellZ, std::uint32_t modifiers, bool isDrag) {
    if (!owner_ || owner_->IsBuilding()) return;
    if (isDrag && cellX == lastPaintedCellX_ && cellZ == lastPaintedCellZ_) return;

    cSC4RegionLayoutEditor& layout = owner_->Layout();
    bool changed = false;
    switch (owner_->ActiveTool()) {
        case eRegionBuilderTool::kPaintTile: {
            const bool snap = owner_->SnapBrush() || ((modifiers & 1u) != 0);
            changed = layout.PaintTile(cellX, cellZ, owner_->BrushSizeLog2(), snap);
            break;
        }
        case eRegionBuilderTool::kSplitTile:
            if (!isDrag) changed = layout.SplitTileAt(cellX, cellZ);
            break;
        case eRegionBuilderTool::kMergeTiles:
            if (!isDrag) changed = layout.MergeTilesAt(cellX, cellZ);
            break;
    }

    lastPaintedCellX_ = cellX;
    lastPaintedCellZ_ = cellZ;
    if (changed) {
        owner_->OnLayoutModified();
    }
    dirtyRender_ = true;
    InvalidateSelfAndParents();
}

bool cSC4RegionBuilderCanvas::GZOnMouseDownL(int x, int y, std::uint32_t modifiers) {
    int cellX = -1, cellZ = -1;
    if (!ScreenToCell(x, y, cellX, cellZ)) return false;
    paintingDrag_ = true;
    lastPaintedCellX_ = -1;
    lastPaintedCellZ_ = -1;
    hoverCellX_ = cellX;
    hoverCellZ_ = cellZ;
    ApplyToolAtCell(cellX, cellZ, modifiers, false);
    if (owner_) owner_->OnCanvasCursorMoved(cellX, cellZ);
    return true;
}

bool cSC4RegionBuilderCanvas::GZOnMouseUpL(int, int, std::uint32_t) {
    paintingDrag_ = false;
    lastPaintedCellX_ = -1;
    lastPaintedCellZ_ = -1;
    return true;
}

bool cSC4RegionBuilderCanvas::GZOnMouseDownR(int x, int y, std::uint32_t) {
    panningDrag_ = true;
    panStartMouseX_ = x;
    panStartMouseY_ = y;
    panStartX_ = panX_;
    panStartY_ = panY_;
    return true;
}

bool cSC4RegionBuilderCanvas::GZOnMouseUpR(int, int, std::uint32_t) {
    panningDrag_ = false;
    return true;
}

bool cSC4RegionBuilderCanvas::GZOnMouseMove(int x, int y, std::uint32_t modifiers) {
    if (panningDrag_ && zoom_ > 1.0f) {
        float mapL = 0.0f, mapT = 0.0f, mapW = 1.0f, mapH = 1.0f;
        ComputeMapViewport(mapL, mapT, mapW, mapH);
        const float du = static_cast<float>(x - panStartMouseX_) / (mapW * zoom_);
        const float dv = static_cast<float>(y - panStartMouseY_) / (mapH * zoom_);
        panX_ = panStartX_ - du;
        panY_ = panStartY_ - dv;
        ClampPan();
        dirtyRender_ = true;
        InvalidateSelfAndParents();
        return true;
    }

    int cellX = -1, cellZ = -1;
    if (ScreenToCell(x, y, cellX, cellZ)) {
        if (cellX != hoverCellX_ || cellZ != hoverCellZ_) {
            hoverCellX_ = cellX;
            hoverCellZ_ = cellZ;
            if (owner_) owner_->OnCanvasCursorMoved(cellX, cellZ);
            dirtyRender_ = true;
            InvalidateSelfAndParents();
        }
        if (paintingDrag_ && owner_ && owner_->ActiveTool() == eRegionBuilderTool::kPaintTile) {
            ApplyToolAtCell(cellX, cellZ, modifiers, true);
        }
    } else if (hoverCellX_ != -1 || hoverCellZ_ != -1) {
        hoverCellX_ = -1;
        hoverCellZ_ = -1;
        if (owner_) owner_->OnCanvasCursorMoved(-1, -1);
        dirtyRender_ = true;
        InvalidateSelfAndParents();
    }
    return true;
}

bool cSC4RegionBuilderCanvas::GZOnMouseExit(cIGZWin*) {
    paintingDrag_ = false;
    panningDrag_ = false;
    if (hoverCellX_ != -1 || hoverCellZ_ != -1) {
        hoverCellX_ = -1;
        hoverCellZ_ = -1;
        if (owner_) owner_->OnCanvasCursorMoved(-1, -1);
        dirtyRender_ = true;
        InvalidateSelfAndParents();
    }
    return true;
}

bool cSC4RegionBuilderCanvas::GZOnMouseWheel(int x, int y, std::uint32_t, int wheelDelta) {
    if (wheelDelta == 0) return false;
    const float steps = (std::abs(wheelDelta) >= 60) ? (static_cast<float>(wheelDelta) / 120.0f)
                                                     : static_cast<float>(wheelDelta);
    const float factor = std::pow(1.22f, steps);
    SetCanvasZoom(zoom_ * factor, x, y);
    return true;
}

void cSC4RegionBuilderCanvas::RenderToInternalBuffer() {
    const int w = GetW();
    const int h = GetH();
    if (w <= 4 || h <= 4 || !owner_) return;

    if (!canvasBuffer_ ||
        (canvasBuffer_->GetBufferArea()->right - canvasBuffer_->GetBufferArea()->left) != w ||
        (canvasBuffer_->GetBufferArea()->bottom - canvasBuffer_->GetBufferArea()->top) != h) {
        if (canvasBuffer_) canvasBuffer_->Release();
        canvasBuffer_ = new cGZBuffer();
        canvasBuffer_->AddRef();
        if (!canvasBuffer_->Init(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h),
                                 cGZBufferColorType{8, 32})) {
            canvasBuffer_->Release();
            canvasBuffer_ = nullptr;
            return;
        }
    }

    if (!canvasBuffer_->Lock(static_cast<cIGZBuffer::eLockFlags>(0x8080))) return;

    const std::uint32_t bgCol = canvasBuffer_->ConvertRGBValueToNative(16, 24, 38);
    const std::uint32_t frameBorderCol = canvasBuffer_->ConvertRGBValueToNative(72, 98, 132);
    canvasBuffer_->Fill(bgCol, 0, 0, w, h, nullptr);

    float mapLf = 0.0f, mapTf = 0.0f, mapWf = 1.0f, mapHf = 1.0f;
    ComputeMapViewport(mapLf, mapTf, mapWf, mapHf);
    const int mapL = static_cast<int>(std::lround(mapLf));
    const int mapT = static_cast<int>(std::lround(mapTf));
    const int mapW = std::max(1, static_cast<int>(std::lround(mapWf)));
    const int mapH = std::max(1, static_cast<int>(std::lround(mapHf)));
    const int mapR = std::min(w - 1, mapL + mapW);
    const int mapB = std::min(h - 1, mapT + mapH);

    const cSC4RegionLayoutEditor& layout = owner_->Layout();
    const int cellsX = std::max(1, layout.WidthCells());
    const int cellsZ = std::max(1, layout.HeightCells());
    const auto& reliefArgb = owner_->PreviewReliefArgb();
    const int prevW = owner_->PreviewWidth();
    const int prevH = owner_->PreviewHeight();
    const bool hasRelief = !reliefArgb.empty() && prevW > 0 && prevH > 0;

    // 1. Render terrain relief and/or city color fill across the map viewport
    for (int py = mapT; py < mapB; ++py) {
        const float relY = (static_cast<float>(py - mapT) + 0.5f) / static_cast<float>(mapH);
        const float v = panY_ + relY / zoom_;
        if (v < 0.0f || v >= 1.0f) continue;
        const int cellZ = std::clamp(static_cast<int>(v * static_cast<float>(cellsZ)), 0, cellsZ - 1);
        const int prevZ = hasRelief ? std::clamp(static_cast<int>(v * static_cast<float>(prevH)), 0, prevH - 1) : 0;

        for (int px = mapL; px < mapR; ++px) {
            const float relX = (static_cast<float>(px - mapL) + 0.5f) / static_cast<float>(mapW);
            const float u = panX_ + relX / zoom_;
            if (u < 0.0f || u >= 1.0f) continue;
            const int cellX = std::clamp(static_cast<int>(u * static_cast<float>(cellsX)), 0, cellsX - 1);

            std::uint32_t argb = 0xff204060u;
            if (hasRelief && viewMode_ != eRegionCanvasViewMode::kSolidConfigColors) {
                const int prevX = std::clamp(static_cast<int>(u * static_cast<float>(prevW)), 0, prevW - 1);
                argb = reliefArgb[static_cast<std::size_t>(prevZ * prevW + prevX)];
            }

            if (viewMode_ != eRegionCanvasViewMode::kTerrainReliefOnly) {
                if (const RegionLayoutTile* tile = layout.TileAtCell(cellX, cellZ)) {
                    std::uint8_t cr = 0, cg = 0, cb = 0;
                    cSC4RegionLayoutEditor::ColorForSizeLog2(tile->sizeLog2, cr, cg, cb);
                    if (viewMode_ == eRegionCanvasViewMode::kSolidConfigColors) {
                        // Slightly softened config.bmp colors for visual clarity
                        argb = BlendArgb(0xff182230u, cr, cg, cb, 196);
                    } else {
                        // Subtle translucent color tint over sunlit relief
                        argb = BlendArgb(argb, cr, cg, cb, 54);
                    }
                    if (tile->locked && (((px + py) & 7) < 2)) {
                        // Diagonal hatch pattern on locked established cities
                        argb = BlendArgb(argb, 255, 80, 80, 120);
                    }
                }
            }

            const std::uint8_t r = static_cast<std::uint8_t>((argb >> 16) & 0xffu);
            const std::uint8_t g = static_cast<std::uint8_t>((argb >> 8) & 0xffu);
            const std::uint8_t b = static_cast<std::uint8_t>(argb & 0xffu);
            canvasBuffer_->SetPixel(static_cast<std::uint32_t>(px),
                                    static_cast<std::uint32_t>(py),
                                    canvasBuffer_->ConvertRGBValueToNative(r, g, b));
        }
    }

    auto cellToScreenX = [&](int cx) -> int {
        const float u = static_cast<float>(cx) / static_cast<float>(cellsX);
        const float relX = (u - panX_) * zoom_;
        return mapL + static_cast<int>(std::lround(relX * static_cast<float>(mapW)));
    };
    auto cellToScreenY = [&](int cz) -> int {
        const float v = static_cast<float>(cz) / static_cast<float>(cellsZ);
        const float relY = (v - panY_) * zoom_;
        return mapT + static_cast<int>(std::lround(relY * static_cast<float>(mapH)));
    };

    auto drawClippedHLine = [&](int x0, int x1, int y, std::uint32_t col) {
        if (y < mapT || y >= mapB) return;
        const int cx0 = std::max(mapL, std::min(x0, x1));
        const int cx1 = std::min(mapR - 1, std::max(x0, x1));
        for (int x = cx0; x <= cx1; ++x) {
            canvasBuffer_->SetPixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), col);
        }
    };
    auto drawClippedVLine = [&](int x, int y0, int y1, std::uint32_t col) {
        if (x < mapL || x >= mapR) return;
        const int cy0 = std::max(mapT, std::min(y0, y1));
        const int cy1 = std::min(mapB - 1, std::max(y0, y1));
        for (int y = cy0; y <= cy1; ++y) {
            canvasBuffer_->SetPixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), col);
        }
    };
    auto drawClippedRectOutline = [&](int x0, int y0, int x1, int y1, std::uint32_t col) {
        drawClippedHLine(x0, x1, y0, col);
        drawClippedHLine(x0, x1, y1, col);
        drawClippedVLine(x0, y0, y1, col);
        drawClippedVLine(x1, y0, y1, col);
    };

    // 2. Subtle 1x1 cell sub-grid when showGrid_ is enabled and cell pixel size >= 7 px
    const int sampleCellPx = cellToScreenX(1) - cellToScreenX(0);
    if (showGrid_ && sampleCellPx >= 7) {
        const std::uint32_t subGridCol = canvasBuffer_->ConvertRGBValueToNative(56, 76, 98);
        for (int cx = 1; cx < cellsX; ++cx) {
            drawClippedVLine(cellToScreenX(cx), mapT, mapB - 1, subGridCol);
        }
        for (int cz = 1; cz < cellsZ; ++cz) {
            drawClippedHLine(mapL, mapR - 1, cellToScreenY(cz), subGridCol);
        }
    }

    // 3. City tile boundaries and centered size badges
    if (showGrid_ || viewMode_ != eRegionCanvasViewMode::kTerrainReliefOnly) {
        const std::uint32_t darkOutline = canvasBuffer_->ConvertRGBValueToNative(12, 18, 28);
        const std::uint32_t shadowCol = canvasBuffer_->ConvertRGBValueToNative(8, 12, 18);
        const std::uint32_t whiteCol = canvasBuffer_->ConvertRGBValueToNative(245, 248, 255);
        const std::uint32_t lockCol = canvasBuffer_->ConvertRGBValueToNative(255, 110, 110);
        const std::uint32_t buildCol = canvasBuffer_->ConvertRGBValueToNative(80, 255, 140);
        const RegionLayoutTile* buildingTile = owner_->CurrentlyBuildingTile();

        for (const RegionLayoutTile& tile : layout.Tiles()) {
            const int edge = tile.EdgeCells();
            const int sx0 = cellToScreenX(tile.x);
            const int sy0 = cellToScreenY(tile.z);
            const int sx1 = cellToScreenX(tile.x + edge) - 1;
            const int sy1 = cellToScreenY(tile.z + edge) - 1;
            if (sx1 < mapL || sx0 >= mapR || sy1 < mapT || sy0 >= mapB) continue;

            std::uint8_t tr = 0, tg = 0, tb = 0;
            cSC4RegionLayoutEditor::ColorForSizeLog2(tile.sizeLog2, tr, tg, tb);
            // Brightened border color matching tile tier
            const std::uint8_t br = static_cast<std::uint8_t>(std::min(255, static_cast<int>(tr) + 75));
            const std::uint8_t bg = static_cast<std::uint8_t>(std::min(255, static_cast<int>(tg) + 75));
            const std::uint8_t bb = static_cast<std::uint8_t>(std::min(255, static_cast<int>(tb) + 75));
            const std::uint32_t tierBorder = tile.locked
                ? lockCol
                : canvasBuffer_->ConvertRGBValueToNative(br, bg, bb);

            drawClippedRectOutline(sx0, sy0, sx1, sy1, darkOutline);
            if (sx1 - sx0 >= 4 && sy1 - sy0 >= 4) {
                drawClippedRectOutline(sx0 + 1, sy0 + 1, sx1 - 1, sy1 - 1, tierBorder);
            }

            const bool isBuildingThis = buildingTile &&
                                        buildingTile->x == tile.x &&
                                        buildingTile->z == tile.z;
            if (isBuildingThis) {
                drawClippedRectOutline(sx0 + 2, sy0 + 2, sx1 - 2, sy1 - 2, buildCol);
            }

            // Draw centered text badge if tile rectangle on screen is wide enough
            const int boxW = sx1 - sx0;
            const int boxH = sy1 - sy0;
            const int midX = (sx0 + sx1) / 2;
            const int midY = (sy0 + sy1) / 2;
            if (midX >= mapL + 10 && midX < mapR - 10 && midY >= mapT + 6 && midY < mapB - 6) {
                if (isBuildingThis && boxW >= 34 && boxH >= 14) {
                    DrawText5x7(canvasBuffer_, w, h, midX, midY, "BUILD", buildCol, shadowCol);
                } else if (tile.locked && boxW >= 28 && boxH >= 14) {
                    DrawText5x7(canvasBuffer_, w, h, midX, midY, "LOCK", lockCol, shadowCol);
                } else {
                    const char* badge = cSC4RegionLayoutEditor::SizeTierShortLabel(tile.sizeLog2);
                    const int neededW = static_cast<int>(std::strlen(badge)) * 6 + 4;
                    if (boxW >= neededW && boxH >= 11) {
                        DrawText5x7(canvasBuffer_, w, h, midX, midY, badge, whiteCol, shadowCol);
                    }
                }
            }
        }
    }

    // 4. Hover tool footprint preview
    if (!owner_->IsBuilding() && hoverCellX_ >= 0 && hoverCellZ_ >= 0) {
        int hx0 = hoverCellX_;
        int hz0 = hoverCellZ_;
        int hEdge = 1;
        bool validHover = true;

        if (owner_->ActiveTool() == eRegionBuilderTool::kPaintTile) {
            int sz = owner_->BrushSizeLog2();
            while (sz > 0 && ((1 << sz) > cellsX || (1 << sz) > cellsZ)) --sz;
            hEdge = 1 << sz;
            if (owner_->SnapBrush()) {
                hx0 = (hx0 / hEdge) * hEdge;
                hz0 = (hz0 / hEdge) * hEdge;
            }
            hx0 = std::clamp(hx0, 0, cellsX - hEdge);
            hz0 = std::clamp(hz0, 0, cellsZ - hEdge);
            for (int dz = 0; dz < hEdge && validHover; ++dz) {
                for (int dx = 0; dx < hEdge; ++dx) {
                    const RegionLayoutTile* t = layout.TileAtCell(hx0 + dx, hz0 + dz);
                    if (t && t->locked) { validHover = false; break; }
                }
            }
        } else if (const RegionLayoutTile* hoveredTile = layout.TileAtCell(hoverCellX_, hoverCellZ_)) {
            hx0 = hoveredTile->x;
            hz0 = hoveredTile->z;
            hEdge = hoveredTile->EdgeCells();
            validHover = !hoveredTile->locked &&
                         ((owner_->ActiveTool() == eRegionBuilderTool::kSplitTile && hoveredTile->sizeLog2 > 0) ||
                          (owner_->ActiveTool() == eRegionBuilderTool::kMergeTiles && hoveredTile->sizeLog2 < 4));
        }

        const int sx0 = cellToScreenX(hx0);
        const int sy0 = cellToScreenY(hz0);
        const int sx1 = cellToScreenX(hx0 + hEdge) - 1;
        const int sy1 = cellToScreenY(hz0 + hEdge) - 1;
        const std::uint32_t hoverCol = validHover
            ? canvasBuffer_->ConvertRGBValueToNative(255, 255, 255)
            : canvasBuffer_->ConvertRGBValueToNative(255, 70, 70);
        drawClippedRectOutline(sx0, sy0, sx1, sy1, hoverCol);
        drawClippedRectOutline(sx0 + 1, sy0 + 1, sx1 - 1, sy1 - 1, hoverCol);
    }

    // Outer frame border
    drawClippedRectOutline(mapL, mapT, mapR - 1, mapB - 1, frameBorderCol);

    canvasBuffer_->Unlock(static_cast<cIGZBuffer::eLockFlags>(0x8080));
    dirtyRender_ = false;
}

bool cSC4RegionBuilderCanvas::GZPaint() {
    if (dirtyRender_ || !canvasBuffer_) {
        RenderToInternalBuffer();
    }
    if (!canvasBuffer_) return true;

    if (auto* ctx = static_cast<gz::cIGZDrawContext*>(GetDrawContext())) {
        ctx->Blt(canvasBuffer_, *canvasBuffer_->GetBufferArea(), drawArea_);
        return true;
    }
    if (drawBuffer_ && drawBuffer_->Lock(0x8001)) {
        drawBuffer_->Fill(GetFillColor(), drawArea_);
        drawBuffer_->Unlock(0x8001);
    }
    return true;
}

// ===================================================================================================================
// cSC4WinRegionBuilder
// ===================================================================================================================

cSC4WinRegionBuilder::cSC4WinRegionBuilder(cIGZWinMgr* mgr, IRegionBuilderHost* host, bool editCurrentRegion)
    : cGZWin(mgr),
      host_(host),
      editCurrentRegion_(editCurrentRegion),
      layout_(24, 24, 2) {
    id_ = kRegionBuilderWindowId;
    regionName_ = MakeUniqueRegionName("New Horizon");
    if (editCurrentRegion_ && host_) {
        cRZString loadedName;
        if (host_->LoadCurrentRegionLayout(loadedName, layout_)) {
            if (loadedName.Strlen() > 0) regionName_ = loadedName;
            terrainParams_.mode = eRegionTerrainMode::kFlatPlains;
        }
    } else {
        layout_.ApplyPreset(eRegionLayoutPreset::kMixedMetro);
    }
    RegenerateTerrainPreview();
}

cSC4WinRegionBuilder::~cSC4WinRegionBuilder() {
    if (fullHeightBuffer_) {
        fullHeightBuffer_->Release();
        fullHeightBuffer_ = nullptr;
    }
    for (cIGZWin* ctrl : ownedControls_) {
        if (ctrl) ctrl->Release();
    }
    ownedControls_.clear();
}

bool cSC4WinRegionBuilder::NameConflicts(const cIGZString& name) const {
    if (editCurrentRegion_ || !host_) return false;
    for (const std::string& existing : host_->RegionNames()) {
        if (cRZString(existing.c_str()).IsEqualToStringRef(name, false)) return true;
    }
    return false;
}

cRZString cSC4WinRegionBuilder::MakeUniqueRegionName(const char* baseName) const {
    cRZString candidate(baseName ? baseName : "New Horizon");
    for (int n = 1; NameConflicts(candidate); ++n) {
        candidate.Sprintf("%s %d", baseName ? baseName : "New Horizon", n);
    }
    return candidate;
}

bool cSC4WinRegionBuilder::Init() {
    if (get_init_flag()) return true;
    cGZWin::Init();

    int dlgW = 740;
    int dlgH = 500;
    if (cIGZWin* mainWin = GetWindowManager() ? GetWindowManager()->GetMainWindow() : nullptr) {
        if (mainWin->GetW() > 0 && mainWin->GetW() < dlgW) dlgW = mainWin->GetW();
        if (mainWin->GetH() > 0 && mainWin->GetH() < dlgH) dlgH = mainWin->GetH();
    }
    SetArea(0, 0, dlgW, dlgH);
    PrivateBuffer(true);
    SetFillColor(34, 48, 68);

    CreateChildControls();
    SyncControlStates();
    UpdateSummaryLabels();
    return true;
}

bool cSC4WinRegionBuilder::Shutdown() {
    CancelRegionBuild();
    for (cIGZWin* ctrl : ownedControls_) {
        if (ctrl) {
            ChildRemove(ctrl);
            ctrl->Release();
        }
    }
    ownedControls_.clear();
    canvas_ = nullptr;
    nameEdit_ = nullptr;
    seedEdit_ = nullptr;
    titleLabel_ = nullptr;
    sizeValueLabel_ = nullptr;
    archetypeValueLabel_ = nullptr;
    seaLevelValueLabel_ = nullptr;
    reliefValueLabel_ = nullptr;
    roughnessValueLabel_ = nullptr;
    riversValueLabel_ = nullptr;
    erosionValueLabel_ = nullptr;
    cursorInfoLabel_ = nullptr;
    summaryInfoLabel_ = nullptr;
    progressInfoLabel_ = nullptr;
    seaLevelSlider_ = nullptr;
    reliefSlider_ = nullptr;
    roughnessSlider_ = nullptr;
    riversSlider_ = nullptr;
    erosionSlider_ = nullptr;
    return cGZWin::Shutdown();
}

void cSC4WinRegionBuilder::CreateChildControls() {
    cIGZWinMgr* mgr = GetWindowManager();
    gz::cIGZWinCtrlMgr* ctrlMgr = gz::WinCtrlMgr();
    gz::IWinFont* sysFont = ctrlMgr ? ctrlMgr->SystemFont(gz::kBtnFontDefaultStyle) : nullptr;
    cIGZFont* rawFont = sysFont ? sysFont->AsFont() : nullptr;

    const std::uint32_t textWhite = MakeNativeColor(240, 245, 255);
    const std::uint32_t textGold = MakeNativeColor(255, 220, 120);
    const std::uint32_t textCyan = MakeNativeColor(145, 230, 255);
    const std::uint32_t textBlack = MakeNativeColor(10, 14, 20);
    const std::uint32_t editBg = MakeNativeColor(245, 248, 255);

    auto makeLabel = [&](std::uint32_t id, const cRZRect& area, const char* caption,
                         std::uint32_t color, std::uint32_t align = 3) -> gz::cIGZWinText* {
        auto* lbl = new gz::cGZWinText(mgr);
        lbl->AddRef();
        ownedControls_.push_back(lbl->AsIGZWin());
        lbl->AsIGZWin()->SetID(id);
        lbl->AsIGZWin()->SetArea(area);
        if (sysFont) lbl->SetFont(sysFont);
        lbl->SetTextColor(color);
        lbl->SetBackgroundOpaque(false);
        lbl->SetAlignment(align);
        lbl->SetCaption(cRZString(caption));
        ChildAdd(lbl->AsIGZWin());
        return lbl;
    };

    auto makeButton = [&](std::uint32_t id, const cRZRect& area, const char* caption,
                          bool toggleStyle = false, std::uint8_t r = 56, std::uint8_t g = 78, std::uint8_t b = 108) -> gz::cIGZWinBtn* {
        auto* btn = new gz::cGZWinBtn(mgr);
        btn->AddRef();
        ownedControls_.push_back(btn->AsIGZWin());
        btn->AsIGZWin()->SetID(id);
        btn->AsIGZWin()->SetArea(area);
        btn->AsIGZWin()->SetFillColor(r, g, b);
        btn->AsIGZWin()->SetNotificationTarget(this);
        if (sysFont) btn->SetFont(sysFont);
        btn->SetStyle(toggleStyle ? 3 : 2, nullptr, nullptr);
        btn->SetBtnFlag(gz::kBtnFitToContent, false);
        btn->SetFontColor(0, textWhite);
        btn->SetFontColor(1, textBlack);
        btn->SetFontColor(2, textGold);
        btn->SetFontColor(3, textBlack);
        btn->AsIGZWin()->SetCaption(cRZString(caption));
        ChildAdd(btn->AsIGZWin());
        return btn;
    };

    auto makeSlider = [&](std::uint32_t id, const cRZRect& area, int minVal, int maxVal, int initialVal) -> gz::cIGZWinSlider* {
        auto* sld = new gz::cGZWinSlider(mgr);
        sld->AddRef();
        ownedControls_.push_back(sld->AsIGZWin());
        sld->AsIGZWin()->SetID(id);
        sld->SetDirection(gz::kSliderHorizontal);
        sld->AsIGZWin()->SetArea(area);
        sld->AsIGZWin()->SetFillColor(44, 62, 86);
        sld->AsIGZWin()->SetNotificationTarget(this);
        sld->SetMinimumValue(minVal);
        sld->SetMaximumValue(maxVal);
        sld->SetValue(initialVal);
        ChildAdd(sld->AsIGZWin());
        return sld;
    };

    // Title Banner
    titleLabel_ = makeLabel(0xea967102, {14, 6, 726, 28},
                            editCurrentRegion_
                                ? "REGION BUILDER - EDIT CURRENT REGION LAYOUT & TERRAIN"
                                : "REGION BUILDER - CREATE CUSTOM REGION & TERRAIN",
                            textGold, 3);

    // ---- 1. Region Setup (Left Panel top) ----
    makeLabel(0xea967103, {14, 34, 68, 54}, "Name:", textWhite, 3);
    {
        auto* edit = new gz::cGZWinTextEdit(mgr, 0x11ff);
        edit->AddRef();
        ownedControls_.push_back(edit->AsIGZWin());
        edit->AsIGZWin()->SetID(kRBCtlNameEdit);
        edit->AsIGZWin()->SetArea({70, 34, 310, 54});
        edit->AsIGZWin()->SetFillColor(245, 248, 255);
        edit->AsIGZWin()->SetNotificationTarget(this);
        edit->SetFlag(0x200);
        edit->SetFlag(0x800);
        if (rawFont) edit->SetFont(rawFont);
        edit->SetFontColor(static_cast<gz::cIGZWinTextEdit::ColorIndex>(0), textBlack);
        edit->SetFontColor(static_cast<gz::cIGZWinTextEdit::ColorIndex>(1), editBg);
        edit->SetMaximumTextToAllow(64);
        edit->AsIGZWin()->SetCaption(regionName_);
        if (editCurrentRegion_) edit->AsIGZWin()->SetFlag(kWinEnabled, false);
        ChildAdd(edit->AsIGZWin());
        nameEdit_ = edit;
    }

    makeLabel(0xea967104, {14, 60, 68, 80}, "Preset:", textWhite, 3);
    makeButton(kRBCtlSizePresetPrev, {70, 60, 92, 80}, "<");
    sizeValueLabel_ = makeLabel(0xea967105, {94, 60, 286, 80}, "24x24 Expanded (24.6 km)", textCyan, 4);
    makeButton(kRBCtlSizePresetNext, {288, 60, 310, 80}, ">");

    makeLabel(0xea967106, {14, 84, 70, 104}, "Width:", textWhite, 3);
    makeButton(kRBCtlWidthMinus, {70, 84, 114, 104}, "W -4");
    makeButton(kRBCtlWidthPlus,  {118, 84, 162, 104}, "W +4");
    makeLabel(0xea967107, {170, 84, 218, 104}, "Height:", textWhite, 3);
    makeButton(kRBCtlHeightMinus, {220, 84, 263, 104}, "H -4");
    makeButton(kRBCtlHeightPlus,  {267, 84, 310, 104}, "H +4");

    // ---- 2. City Tile Layout & Grid Painter ----
    makeLabel(0xea967108, {14, 112, 310, 130}, "2. CITY TILE BRUSH & AUTO-FILL", textGold, 3);

    makeButton(kRBCtlBrushSmall,  {14,  132, 70,  152}, "1x1 S",   true, 130, 42, 42);
    makeButton(kRBCtlBrushMedium, {74,  132, 130, 152}, "2x2 M",   true, 38, 115, 58);
    makeButton(kRBCtlBrushLarge,  {134, 132, 190, 152}, "4x4 L",   true, 42, 82, 155);
    makeButton(kRBCtlBrushXL,     {194, 132, 248, 152}, "8x8 XL",  true, 135, 112, 28);
    makeButton(kRBCtlBrushXXL,    {252, 132, 310, 152}, "16 XXL",  true, 26, 122, 135);

    makeButton(kRBCtlToolPaint,  {14,  156, 84,  176}, "Paint",   true);
    makeButton(kRBCtlToolSplit,  {88,  156, 158, 176}, "Split 4", true);
    makeButton(kRBCtlToolMerge,  {162, 156, 232, 176}, "Merge 4", true);
    makeButton(kRBCtlToggleSnap, {236, 156, 310, 176}, "Snap:ON", true);

    makeButton(kRBCtlPresetAllMedium,  {14,  182, 85,  202}, "All 2x2");
    makeButton(kRBCtlPresetAllLarge,   {89,  182, 160, 202}, "All 4x4");
    makeButton(kRBCtlPresetAllXL,      {164, 182, 235, 202}, "All 8x8");
    makeButton(kRBCtlPresetAllXXL,     {239, 182, 310, 202}, "All 16x16");

    makeButton(kRBCtlPresetMixedMetro, {14,  206, 158, 226}, "Mixed Metro Grid");
    makeButton(kRBCtlPresetSmartCoast, {164, 206, 310, 226}, "Smart Coast/Plains");

    // ---- 3. Terrain & Water Generator ----
    makeLabel(0xea967109, {14, 236, 310, 254}, "3. TERRAIN & WATER GENERATOR", textGold, 3);

    makeButton(kRBCtlModeFlatPlains, {14,  256, 85,  276}, "Plains",     true);
    makeButton(kRBCtlModeFlatWater,  {89,  256, 156, 276}, "Water",      true);
    makeButton(kRBCtlModeProcedural, {160, 256, 236, 276}, "Procedural", true);
    makeButton(kRBCtlModeImport,     {240, 256, 310, 276}, "Heightmap",  true);

    makeLabel(0xea96710a, {14, 282, 68, 302}, "Biome:", textWhite, 3);
    makeButton(kRBCtlArchetypePrev, {70, 282, 92, 302}, "<");
    archetypeValueLabel_ = makeLabel(0xea96710b, {94, 282, 286, 302},
                                     cSC4RegionGenerator::ArchetypeLabel(terrainParams_.archetype), textCyan, 4);
    makeButton(kRBCtlArchetypeNext, {288, 282, 310, 302}, ">");

    makeLabel(0xea96710c, {14, 306, 68, 326}, "Seed:", textWhite, 3);
    {
        auto* sEdit = new gz::cGZWinTextEdit(mgr, 0x11ff);
        sEdit->AddRef();
        ownedControls_.push_back(sEdit->AsIGZWin());
        sEdit->AsIGZWin()->SetID(kRBCtlSeedEdit);
        sEdit->AsIGZWin()->SetArea({70, 306, 178, 326});
        sEdit->AsIGZWin()->SetFillColor(245, 248, 255);
        sEdit->AsIGZWin()->SetNotificationTarget(this);
        sEdit->SetFlag(0x200);
        sEdit->SetFlag(0x800);
        if (rawFont) sEdit->SetFont(rawFont);
        sEdit->SetFontColor(static_cast<gz::cIGZWinTextEdit::ColorIndex>(0), textBlack);
        sEdit->SetFontColor(static_cast<gz::cIGZWinTextEdit::ColorIndex>(1), editBg);
        sEdit->SetMaximumTextToAllow(16);
        char seedBuf[32];
        std::snprintf(seedBuf, sizeof(seedBuf), "%u", terrainParams_.seed);
        sEdit->AsIGZWin()->SetCaption(cRZString(seedBuf));
        ChildAdd(sEdit->AsIGZWin());
        seedEdit_ = sEdit;
    }
    makeButton(kRBCtlSeedRandomize,   {182, 306, 244, 326}, "Random");
    makeButton(kRBCtlBrowseHeightmap, {248, 306, 310, 326}, "Browse");

    // 5 Terrain Sliders
    makeLabel(0xea967175, {14, 334, 88, 352}, "Sea Level:", textWhite, 3);
    seaLevelSlider_ = makeSlider(kRBCtlSliderSeaLevel, {90, 336, 248, 350}, 0, 180, terrainParams_.seaLevel);
    seaLevelValueLabel_ = makeLabel(0xea96717a, {252, 334, 310, 352}, "250m", textCyan, 5);

    makeLabel(0xea967176, {14, 356, 88, 374}, "Relief:", textWhite, 3);
    reliefSlider_ = makeSlider(kRBCtlSliderRelief, {90, 358, 248, 372}, 5, 100,
                               static_cast<int>(std::lround(terrainParams_.elevationScale * 100.0f)));
    reliefValueLabel_ = makeLabel(0xea96717b, {252, 356, 310, 374}, "70%", textCyan, 5);

    makeLabel(0xea967177, {14, 378, 88, 396}, "Roughness:", textWhite, 3);
    roughnessSlider_ = makeSlider(kRBCtlSliderRoughness, {90, 380, 248, 394}, 0, 100,
                                  static_cast<int>(std::lround(terrainParams_.roughness * 100.0f)));
    roughnessValueLabel_ = makeLabel(0xea96717c, {252, 378, 310, 396}, "50%", textCyan, 5);

    makeLabel(0xea967178, {14, 400, 88, 418}, "Rivers:", textWhite, 3);
    riversSlider_ = makeSlider(kRBCtlSliderRivers, {90, 402, 248, 416}, 0, 100,
                               static_cast<int>(std::lround(terrainParams_.riverStrength * 100.0f)));
    riversValueLabel_ = makeLabel(0xea96717d, {252, 400, 310, 418}, "45%", textCyan, 5);

    makeLabel(0xea967179, {14, 422, 88, 440}, "Erosion:", textWhite, 3);
    erosionSlider_ = makeSlider(kRBCtlSliderErosion, {90, 424, 248, 438}, 0, 100,
                                static_cast<int>(std::lround(terrainParams_.erosionStrength * 100.0f)));
    erosionValueLabel_ = makeLabel(0xea96717e, {252, 422, 310, 440}, "40%", textCyan, 5);

    // ---- Right Column: View Toolbar + 2D Interactive Canvas + Summary ----
    makeButton(kRBCtlViewModeCycle,  {324, 34, 464, 54}, "View: Relief+Grid");
    makeButton(kRBCtlViewToggleGrid, {468, 34, 554, 54}, "Grid: ON", true);
    makeButton(kRBCtlViewZoomOut,    {560, 34, 608, 54}, "Zoom -");
    makeButton(kRBCtlViewZoomIn,     {612, 34, 660, 54}, "Zoom +");
    makeButton(kRBCtlViewZoomFit,    {664, 34, 726, 54}, "Fit All");

    canvas_ = new cSC4RegionBuilderCanvas(mgr, this);
    canvas_->AddRef();
    ownedControls_.push_back(canvas_);
    canvas_->SetArea(324, 58, 726, 412);
    ChildAdd(canvas_);

    cursorInfoLabel_ = makeLabel(0xea967190, {324, 414, 726, 432},
                                 "Cursor: Click or drag on the map to paint city tiles (Wheel: Zoom, R-Drag: Pan)",
                                 textCyan, 3);
    summaryInfoLabel_ = makeLabel(0xea967191, {324, 434, 726, 452}, "", textWhite, 3);

    // ---- Bottom Action Bar ----
    progressInfoLabel_ = makeLabel(0xea967192, {14, 462, 474, 488},
                                   "Ready - Configure layout & terrain, then click Build Region.",
                                   textGold, 3);
    makeButton(kRBCtlCancel,      {480, 460, 584, 488}, "Cancel", false, 98, 52, 52);
    makeButton(kRBCtlBuildRegion, {592, 460, 726, 488},
               editCurrentRegion_ ? "Apply Region" : "Build Region",
               false, 42, 118, 68);
}

void cSC4WinRegionBuilder::SyncControlStates() {
    if (syncingControls_) return;
    syncingControls_ = true;
    auto setBtnChecked = [&](std::uint32_t id, bool checked) {
        cIGZWin* child = GetChildWindowFromID(id);
        if (!child) return;
        gz::cIGZWinBtn* btn = nullptr;
        if (child->QueryInterface(gz::kGZIID_cIGZWinBtn, reinterpret_cast<void**>(&btn)) && btn) {
            btn->SetChecked(checked);
            btn->Release();
        }
    };
    auto setBtnCaption = [&](std::uint32_t id, const char* text) {
        if (cIGZWin* child = GetChildWindowFromID(id)) {
            child->SetCaption(cRZString(text));
        }
    };

    setBtnChecked(kRBCtlBrushSmall,  brushSizeLog2_ == 0);
    setBtnChecked(kRBCtlBrushMedium, brushSizeLog2_ == 1);
    setBtnChecked(kRBCtlBrushLarge,  brushSizeLog2_ == 2);
    setBtnChecked(kRBCtlBrushXL,     brushSizeLog2_ == 3);
    setBtnChecked(kRBCtlBrushXXL,    brushSizeLog2_ == 4);

    setBtnChecked(kRBCtlToolPaint,  activeTool_ == eRegionBuilderTool::kPaintTile);
    setBtnChecked(kRBCtlToolSplit,  activeTool_ == eRegionBuilderTool::kSplitTile);
    setBtnChecked(kRBCtlToolMerge,  activeTool_ == eRegionBuilderTool::kMergeTiles);
    setBtnChecked(kRBCtlToggleSnap, snapBrush_);
    setBtnCaption(kRBCtlToggleSnap, snapBrush_ ? "Snap:ON" : "Snap:OFF");

    setBtnChecked(kRBCtlModeFlatPlains, terrainParams_.mode == eRegionTerrainMode::kFlatPlains);
    setBtnChecked(kRBCtlModeFlatWater,  terrainParams_.mode == eRegionTerrainMode::kFlatWater);
    setBtnChecked(kRBCtlModeProcedural, terrainParams_.mode == eRegionTerrainMode::kProcedural);
    setBtnChecked(kRBCtlModeImport,     terrainParams_.mode == eRegionTerrainMode::kImportHeightmap);

    if (archetypeValueLabel_) {
        if (terrainParams_.mode == eRegionTerrainMode::kImportHeightmap && !terrainParams_.importPath.empty()) {
            archetypeValueLabel_->SetCaption(cRZString(terrainParams_.importPath.c_str()));
        } else {
            archetypeValueLabel_->SetCaption(cRZString(cSC4RegionGenerator::ArchetypeLabel(terrainParams_.archetype)));
        }
    }

    if (canvas_) {
        setBtnChecked(kRBCtlViewToggleGrid, canvas_->ShowGrid());
        setBtnCaption(kRBCtlViewToggleGrid, canvas_->ShowGrid() ? "Grid: ON" : "Grid: OFF");
        switch (canvas_->ViewMode()) {
            case eRegionCanvasViewMode::kTerrainWithOverlay:
                setBtnCaption(kRBCtlViewModeCycle, "View: Relief+Tiles");
                break;
            case eRegionCanvasViewMode::kSolidConfigColors:
                setBtnCaption(kRBCtlViewModeCycle, "View: Config Colors");
                break;
            case eRegionCanvasViewMode::kTerrainReliefOnly:
                setBtnCaption(kRBCtlViewModeCycle, "View: Pure Relief");
                break;
        }
    }

    if (seaLevelValueLabel_) {
        char buf[32];
        const int meters = static_cast<int>(std::lround(static_cast<float>(terrainParams_.seaLevel) * 3.0f));
        std::snprintf(buf, sizeof(buf), "%dm (%u)", meters, static_cast<unsigned>(terrainParams_.seaLevel));
        seaLevelValueLabel_->SetCaption(cRZString(buf));
    }
    if (reliefValueLabel_) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d%%", static_cast<int>(std::lround(terrainParams_.elevationScale * 100.0f)));
        reliefValueLabel_->SetCaption(cRZString(buf));
    }
    if (roughnessValueLabel_) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d%%", static_cast<int>(std::lround(terrainParams_.roughness * 100.0f)));
        roughnessValueLabel_->SetCaption(cRZString(buf));
    }
    if (riversValueLabel_) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d%%", static_cast<int>(std::lround(terrainParams_.riverStrength * 100.0f)));
        riversValueLabel_->SetCaption(cRZString(buf));
    }
    if (erosionValueLabel_) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d%%", static_cast<int>(std::lround(terrainParams_.erosionStrength * 100.0f)));
        erosionValueLabel_->SetCaption(cRZString(buf));
    }
    if (building_) {
        setBtnCaption(kRBCtlCancel, "Stop Gen");
    } else {
        setBtnCaption(kRBCtlCancel, "Cancel");
    }
    syncingControls_ = false;
}

void cSC4WinRegionBuilder::UpdateSummaryLabels() {
    const RegionLayoutStats stats = layout_.ComputeStats();
    if (sizeValueLabel_) {
        char dimBuf[96];
        std::snprintf(dimBuf, sizeof(dimBuf), "%dx%d cells (%.1f x %.1f km)",
                      layout_.WidthCells(), layout_.HeightCells(), stats.widthKm, stats.heightKm);
        sizeValueLabel_->SetCaption(cRZString(dimBuf));
    }
    if (summaryInfoLabel_) {
        char sumBuf[160];
        std::snprintf(sumBuf, sizeof(sumBuf),
                      "%.0f km^2 | %d Cities (XXL:%d XL:%d L:%d M:%d S:%d)%s",
                      stats.areaSqKm, stats.totalCities,
                      stats.countBySize[4], stats.countBySize[3], stats.countBySize[2],
                      stats.countBySize[1], stats.countBySize[0],
                      (terrainParams_.mode == eRegionTerrainMode::kFlatPlains ||
                       terrainParams_.mode == eRegionTerrainMode::kFlatWater)
                          ? " | Instant Layout"
                          : " | Pre-Terraformed");
        summaryInfoLabel_->SetCaption(cRZString(sumBuf));
    }
}

void cSC4WinRegionBuilder::RegenerateTerrainPreview() {
    cSC4RegionGenerator::GenerateHeightField(previewW_, previewH_, terrainParams_,
                                             previewHeights_, &importedHeights_, importedW_, importedH_);
    cSC4RegionGenerator::RenderShadedReliefPreview(previewHeights_.data(), previewW_, previewH_,
                                                   terrainParams_.seaLevel, previewReliefArgb_);
    if (canvas_) canvas_->MarkDirty();
    UpdateSummaryLabels();
}

void cSC4WinRegionBuilder::OnLayoutModified() {
    if (canvas_) canvas_->MarkDirty();
    UpdateSummaryLabels();
}

std::uint8_t cSC4WinRegionBuilder::SamplePreviewElevationAtCell(int cellX, int cellZ) const {
    if (previewHeights_.empty() || previewW_ <= 0 || previewH_ <= 0) return terrainParams_.seaLevel;
    const int wCells = std::max(1, layout_.WidthCells());
    const int hCells = std::max(1, layout_.HeightCells());
    const int px = std::clamp(((cellX * 2 + 1) * previewW_) / (wCells * 2), 0, previewW_ - 1);
    const int pz = std::clamp(((cellZ * 2 + 1) * previewH_) / (hCells * 2), 0, previewH_ - 1);
    return previewHeights_[static_cast<std::size_t>(pz * previewW_ + px)];
}

void cSC4WinRegionBuilder::OnCanvasCursorMoved(int cellX, int cellZ) {
    if (!cursorInfoLabel_) return;
    if (cellX < 0 || cellZ < 0) {
        cursorInfoLabel_->SetCaption(
            cRZString("Cursor: Click or drag on the map to paint city tiles (Wheel: Zoom, R-Drag: Pan)"));
        return;
    }
    const RegionLayoutTile* tile = layout_.TileAtCell(cellX, cellZ);
    const std::uint8_t elev = SamplePreviewElevationAtCell(cellX, cellZ);
    const int meters = static_cast<int>(std::lround(static_cast<float>(elev) * 3.0f));
    const bool isWater = elev < terrainParams_.seaLevel;
    char buf[160];
    if (tile) {
        std::snprintf(buf, sizeof(buf), "Cell (%d, %d) | Tile (%d, %d): %s%s | Elev: %dm (%s)",
                      cellX, cellZ, tile->x, tile->z,
                      cSC4RegionLayoutEditor::SizeTierLabel(tile->sizeLog2),
                      tile->locked ? " [LOCKED]" : "",
                      meters, isWater ? "Water" : "Land");
    } else {
        std::snprintf(buf, sizeof(buf), "Cell (%d, %d) | Elev: %dm (%s)",
                      cellX, cellZ, meters, isWater ? "Water" : "Land");
    }
    cursorInfoLabel_->SetCaption(cRZString(buf));
}

void cSC4WinRegionBuilder::SetBrushSizeLog2(int sizeLog2) {
    brushSizeLog2_ = std::clamp(sizeLog2, kCityMinSizeLog2, kCityMaxSizeLog2);
    activeTool_ = eRegionBuilderTool::kPaintTile;
    SyncControlStates();
    if (canvas_) canvas_->MarkDirty();
}

void cSC4WinRegionBuilder::SetActiveTool(eRegionBuilderTool tool) {
    activeTool_ = tool;
    SyncControlStates();
    if (canvas_) canvas_->MarkDirty();
}

void cSC4WinRegionBuilder::SetSnapBrush(bool snap) {
    snapBrush_ = snap;
    SyncControlStates();
    if (canvas_) canvas_->MarkDirty();
}

void cSC4WinRegionBuilder::SetTerrainMode(eRegionTerrainMode mode) {
    terrainParams_.mode = mode;
    SyncControlStates();
    RegenerateTerrainPreview();
}

void cSC4WinRegionBuilder::SetArchetype(eRegionTerrainArchetype archetype) {
    terrainParams_.mode = eRegionTerrainMode::kProcedural;
    terrainParams_.archetype = archetype;
    SyncControlStates();
    RegenerateTerrainPreview();
}

void cSC4WinRegionBuilder::SetRegionDimensions(int widthCells, int heightCells) {
    if (building_) return;
    if (!layout_.Resize(widthCells, heightCells, brushSizeLog2_)) {
        if (host_) {
            host_->ShowNotification(
                cRZString("Cannot shrink region smaller than locked established cities."),
                cRZString("Region Builder"));
        }
        return;
    }
    if (canvas_) canvas_->ResetView();
    SyncControlStates();
    UpdateSummaryLabels();
}

void cSC4WinRegionBuilder::RandomizeSeed() {
    terrainParams_.seed = terrainParams_.seed * 1664525u + 1013904223u;
    if (terrainParams_.seed == 0) terrainParams_.seed = 847291u;
    terrainParams_.mode = eRegionTerrainMode::kProcedural;
    if (seedEdit_) {
        char seedBuf[32];
        std::snprintf(seedBuf, sizeof(seedBuf), "%u", terrainParams_.seed);
        seedEdit_->AsIGZWin()->SetCaption(cRZString(seedBuf));
    }
    SyncControlStates();
    RegenerateTerrainPreview();
}

bool cSC4WinRegionBuilder::LoadHeightFieldFromPath(const cIGZString& path) {
    int w = 0, h = 0;
    std::vector<std::uint8_t> loaded;
    if (!cSC4RegionGenerator::LoadHeightFieldFile(path, loaded, w, h)) {
        if (host_) {
            host_->ShowNotification(
                cRZString("Could not decode heightmap file. Supported formats: 8/24/32-bit BMP, PNG, or square RAW."),
                cRZString("Heightmap Import Error"));
        }
        return false;
    }
    importedHeights_ = std::move(loaded);
    importedW_ = w;
    importedH_ = h;
    terrainParams_.mode = eRegionTerrainMode::kImportHeightmap;
    terrainParams_.importPath = path.ToChar() ? path.ToChar() : "";
    SyncControlStates();
    RegenerateTerrainPreview();
    return true;
}

const RegionLayoutTile* cSC4WinRegionBuilder::CurrentlyBuildingTile() const {
    if (!building_ || buildTileIndex_ < 0 || buildTileIndex_ >= static_cast<int>(buildQueue_.size())) {
        return nullptr;
    }
    return &buildQueue_[static_cast<std::size_t>(buildTileIndex_)];
}

bool cSC4WinRegionBuilder::BeginRegionBuild() {
    if (building_) return false;
    if (!layout_.ValidateCoverage()) return false;

    if (nameEdit_) {
        regionName_ = cRZString(nameEdit_->AsIGZWin()->GetCaption());
    }
    if (!editCurrentRegion_) {
        if (!IsFileNameValid(regionName_, nullptr) || regionName_.Strlen() == 0) {
            if (host_) {
                host_->ShowNotification(cRZString("Please enter a valid region name."),
                                        cRZString("Region Builder"));
            }
            return false;
        }
        if (NameConflicts(regionName_)) {
            if (host_) {
                host_->ShowNotification(cRZString("That region name is already in use."),
                                        cRZString("Region Builder"));
            }
            return false;
        }
    }

    const std::uint32_t baseTerrainType =
        (terrainParams_.mode == eRegionTerrainMode::kFlatWater ||
         (terrainParams_.mode == eRegionTerrainMode::kProcedural &&
          terrainParams_.archetype == eRegionTerrainArchetype::kFlatOcean))
            ? 1u
            : 0u;

    if (editCurrentRegion_) {
        if (host_ && !host_->ApplyLayoutToCurrentRegion(layout_)) return false;
        resultRegionIndex_ = 0;
    } else {
        resultRegionIndex_ = host_ ? host_->CreateAndSelectRegion(regionName_, baseTerrainType, layout_) : 0;
        if (resultRegionIndex_ < 0) return false;
    }

    // If Flat Plains or Flat Water is selected, layout creation is instant (<10 ms) — no .sc4 pre-baking required!
    if (terrainParams_.mode == eRegionTerrainMode::kFlatPlains ||
        terrainParams_.mode == eRegionTerrainMode::kFlatWater) {
        if (GetWindowManager()) {
            GetWindowManager()->EndDialog(kEndDialogCode, this, static_cast<std::uint32_t>(resultRegionIndex_));
        }
        return true;
    }

    // Procedural or Imported Heightmap mode: queue all unlocked tiles for chunked per-frame city terraforming
    buildQueue_.clear();
    for (const RegionLayoutTile& tile : layout_.Tiles()) {
        if (!tile.locked) buildQueue_.push_back(tile);
    }
    if (buildQueue_.empty()) {
        if (GetWindowManager()) {
            GetWindowManager()->EndDialog(kEndDialogCode, this, static_cast<std::uint32_t>(resultRegionIndex_));
        }
        return true;
    }

    if (fullHeightBuffer_) {
        fullHeightBuffer_->Release();
        fullHeightBuffer_ = nullptr;
    }
    fullHeightBuffer_ = cSC4RegionGenerator::CreateFullRegionHeightBuffer(
        layout_.WidthCells(), layout_.HeightCells(), terrainParams_,
        &importedHeights_, importedW_, importedH_);
    if (!fullHeightBuffer_) return false;

    building_ = true;
    buildTileIndex_ = 0;
    if (progressInfoLabel_ && !buildQueue_.empty()) {
        const RegionLayoutTile& first = buildQueue_[0];
        char msg[160];
        std::snprintf(msg, sizeof(msg), "Generating City 1 / %zu (0%%) - Tile (%d, %d) %s...",
                      buildQueue_.size(), first.x, first.z,
                      cSC4RegionLayoutEditor::SizeTierLabel(first.sizeLog2));
        progressInfoLabel_->SetCaption(cRZString(msg));
    }
    SyncControlStates();
    if (canvas_) canvas_->MarkDirty();
    InvalidateSelfAndParents();
    PostMsg(this, kMsgRegionBuilderStep, 0, 0, 0);
    return true;
}

bool cSC4WinRegionBuilder::StepRegionBuild() {
    if (!building_) return false;
    if (buildTileIndex_ >= static_cast<int>(buildQueue_.size())) {
        building_ = false;
        if (fullHeightBuffer_) {
            fullHeightBuffer_->Release();
            fullHeightBuffer_ = nullptr;
        }
        if (GetWindowManager()) {
            GetWindowManager()->EndDialog(kEndDialogCode, this, static_cast<std::uint32_t>(resultRegionIndex_));
        }
        return false;
    }

    const RegionLayoutTile& tile = buildQueue_[static_cast<std::size_t>(buildTileIndex_)];
    if (progressInfoLabel_) {
        const int pct = ((buildTileIndex_ + 1) * 100) / std::max(1, static_cast<int>(buildQueue_.size()));
        char msg[160];
        std::snprintf(msg, sizeof(msg), "Generating City %d / %zu (%d%%) - Tile (%d, %d) %s...",
                      buildTileIndex_ + 1, buildQueue_.size(), pct,
                      tile.x, tile.z, cSC4RegionLayoutEditor::SizeTierLabel(tile.sizeLog2));
        progressInfoLabel_->SetCaption(cRZString(msg));
    }

    if (host_ && fullHeightBuffer_) {
        host_->GenerateCityFromRegionHeightBuffer(tile, fullHeightBuffer_);
    }

    ++buildTileIndex_;
    if (canvas_) canvas_->MarkDirty();
    InvalidateSelfAndParents();

    if (buildTileIndex_ >= static_cast<int>(buildQueue_.size())) {
        building_ = false;
        if (fullHeightBuffer_) {
            fullHeightBuffer_->Release();
            fullHeightBuffer_ = nullptr;
        }
        if (GetWindowManager()) {
            GetWindowManager()->EndDialog(kEndDialogCode, this, static_cast<std::uint32_t>(resultRegionIndex_));
        }
        return false;
    }
    return true;
}

void cSC4WinRegionBuilder::CancelRegionBuild() {
    if (!building_) return;
    building_ = false;
    buildQueue_.clear();
    buildTileIndex_ = 0;
    if (fullHeightBuffer_) {
        fullHeightBuffer_->Release();
        fullHeightBuffer_ = nullptr;
    }
    if (progressInfoLabel_) {
        progressInfoLabel_->SetCaption(cRZString("Generation stopped. Closing Region Builder..."));
    }
    SyncControlStates();
}

bool cSC4WinRegionBuilder::HandleButtonCommand(std::uint32_t controlId) {
    if (building_ && controlId != kRBCtlCancel) return true;

    switch (controlId) {
        case kRBCtlSizePresetPrev:
        case kRBCtlSizePresetNext: {
            const int delta = (controlId == kRBCtlSizePresetNext) ? 1 : -1;
            sizePresetIndex_ = (sizePresetIndex_ + delta + kNumSizePresets) % kNumSizePresets;
            SetRegionDimensions(kSizePresets[sizePresetIndex_].widthCells,
                                kSizePresets[sizePresetIndex_].heightCells);
            return true;
        }
        case kRBCtlWidthMinus:
            SetRegionDimensions(std::max(kRegionMinCells, layout_.WidthCells() - 4), layout_.HeightCells());
            return true;
        case kRBCtlWidthPlus:
            SetRegionDimensions(std::min(kRegionMaxCells, layout_.WidthCells() + 4), layout_.HeightCells());
            return true;
        case kRBCtlHeightMinus:
            SetRegionDimensions(layout_.WidthCells(), std::max(kRegionMinCells, layout_.HeightCells() - 4));
            return true;
        case kRBCtlHeightPlus:
            SetRegionDimensions(layout_.WidthCells(), std::min(kRegionMaxCells, layout_.HeightCells() + 4));
            return true;

        case kRBCtlBrushSmall:  SetBrushSizeLog2(0); return true;
        case kRBCtlBrushMedium: SetBrushSizeLog2(1); return true;
        case kRBCtlBrushLarge:  SetBrushSizeLog2(2); return true;
        case kRBCtlBrushXL:     SetBrushSizeLog2(3); return true;
        case kRBCtlBrushXXL:    SetBrushSizeLog2(4); return true;

        case kRBCtlToolPaint:   SetActiveTool(eRegionBuilderTool::kPaintTile);  return true;
        case kRBCtlToolSplit:   SetActiveTool(eRegionBuilderTool::kSplitTile);  return true;
        case kRBCtlToolMerge:   SetActiveTool(eRegionBuilderTool::kMergeTiles); return true;
        case kRBCtlToggleSnap:  SetSnapBrush(!snapBrush_); return true;

        case kRBCtlPresetAllMedium:
            layout_.ApplyPreset(eRegionLayoutPreset::kAllMedium);
            OnLayoutModified();
            return true;
        case kRBCtlPresetAllLarge:
            layout_.ApplyPreset(eRegionLayoutPreset::kAllLarge);
            OnLayoutModified();
            return true;
        case kRBCtlPresetAllXL:
            layout_.ApplyPreset(eRegionLayoutPreset::kAllXL);
            OnLayoutModified();
            return true;
        case kRBCtlPresetAllXXL:
            layout_.ApplyPreset(eRegionLayoutPreset::kAllXXL);
            OnLayoutModified();
            return true;
        case kRBCtlPresetMixedMetro:
            layout_.ApplyPreset(eRegionLayoutPreset::kMixedMetro);
            OnLayoutModified();
            return true;
        case kRBCtlPresetSmartCoast:
            layout_.ApplySmartTerrainFill(previewHeights_.data(), previewW_, previewH_, terrainParams_.seaLevel);
            OnLayoutModified();
            return true;

        case kRBCtlModeFlatPlains: SetTerrainMode(eRegionTerrainMode::kFlatPlains); return true;
        case kRBCtlModeFlatWater:  SetTerrainMode(eRegionTerrainMode::kFlatWater);  return true;
        case kRBCtlModeProcedural: SetTerrainMode(eRegionTerrainMode::kProcedural); return true;
        case kRBCtlModeImport:
        case kRBCtlBrowseHeightmap: {
            if (host_) {
                cRZString chosenPath;
                if (host_->BrowseForHeightField(chosenPath) && chosenPath.Strlen() > 0) {
                    LoadHeightFieldFromPath(chosenPath);
                    return true;
                }
            }
            if (controlId == kRBCtlModeImport && !importedHeights_.empty()) {
                SetTerrainMode(eRegionTerrainMode::kImportHeightmap);
            }
            return true;
        }

        case kRBCtlArchetypePrev:
        case kRBCtlArchetypeNext: {
            constexpr int kCount = 6;  // 6 procedural archetypes
            const int cur = static_cast<int>(terrainParams_.archetype) % kCount;
            const int delta = (controlId == kRBCtlArchetypeNext) ? 1 : -1;
            const int next = (cur + delta + kCount) % kCount;
            SetArchetype(static_cast<eRegionTerrainArchetype>(next));
            return true;
        }
        case kRBCtlSeedRandomize:
            RandomizeSeed();
            return true;

        case kRBCtlViewModeCycle:
            if (canvas_) {
                const int next = (static_cast<int>(canvas_->ViewMode()) + 1) % 3;
                canvas_->SetViewMode(static_cast<eRegionCanvasViewMode>(next));
                SyncControlStates();
            }
            return true;
        case kRBCtlViewToggleGrid:
            if (canvas_) {
                canvas_->SetShowGrid(!canvas_->ShowGrid());
                SyncControlStates();
            }
            return true;
        case kRBCtlViewZoomOut:
            if (canvas_) canvas_->SetCanvasZoom(canvas_->CanvasZoom() / 1.35f);
            return true;
        case kRBCtlViewZoomIn:
            if (canvas_) canvas_->SetCanvasZoom(canvas_->CanvasZoom() * 1.35f);
            return true;
        case kRBCtlViewZoomFit:
            if (canvas_) canvas_->ResetView();
            return true;

        case kRBCtlBuildRegion:
            BeginRegionBuild();
            return true;

        case kRBCtlCancel:
            if (building_) {
                CancelRegionBuild();
                if (GetWindowManager()) {
                    GetWindowManager()->EndDialog(kEndDialogCode, this,
                                                  static_cast<std::uint32_t>(resultRegionIndex_));
                }
            } else {
                resultRegionIndex_ = -1;
                if (GetWindowManager()) {
                    GetWindowManager()->EndDialog(kEndDialogCode, this, 0xffffffffu);
                }
            }
            return true;

        default:
            return false;
    }
}

bool cSC4WinRegionBuilder::HandleSliderChanged(std::uint32_t controlId) {
    if (building_) return false;
    switch (controlId) {
        case kRBCtlSliderSeaLevel:
            if (seaLevelSlider_) {
                terrainParams_.seaLevel = static_cast<std::uint8_t>(std::clamp(seaLevelSlider_->GetValue(), 0, 220));
            }
            break;
        case kRBCtlSliderRelief:
            if (reliefSlider_) {
                terrainParams_.elevationScale = static_cast<float>(std::clamp(reliefSlider_->GetValue(), 5, 100)) / 100.0f;
            }
            break;
        case kRBCtlSliderRoughness:
            if (roughnessSlider_) {
                terrainParams_.roughness = static_cast<float>(std::clamp(roughnessSlider_->GetValue(), 0, 100)) / 100.0f;
            }
            break;
        case kRBCtlSliderRivers:
            if (riversSlider_) {
                terrainParams_.riverStrength = static_cast<float>(std::clamp(riversSlider_->GetValue(), 0, 100)) / 100.0f;
            }
            break;
        case kRBCtlSliderErosion:
            if (erosionSlider_) {
                terrainParams_.erosionStrength = static_cast<float>(std::clamp(erosionSlider_->GetValue(), 0, 100)) / 100.0f;
            }
            break;
        default:
            return false;
    }
    if (terrainParams_.mode != eRegionTerrainMode::kImportHeightmap) {
        terrainParams_.mode = eRegionTerrainMode::kProcedural;
    }
    SyncControlStates();
    RegenerateTerrainPreview();
    return true;
}

bool cSC4WinRegionBuilder::DoMessage(cGZMessage& message) {
    if (message.type == kMsgRegionBuilderStep) {
        if (building_ && StepRegionBuild()) {
            PostMsg(this, kMsgRegionBuilderStep, 0, 0, 0);
        }
        return true;
    }
    if (message.type == kGZMsgCommand) {
        if (syncingControls_) return true;
        const auto p1 = static_cast<std::uint32_t>(message.param1);
        const auto p2 = static_cast<std::uint32_t>(message.param2);
        if (p1 == kCommandFromButton) {
            if (HandleButtonCommand(p2)) return true;
        } else if (p1 == kCommandFromButtonToggle) {
            if (p2 == kRBCtlToggleSnap || p2 == kRBCtlViewToggleGrid) {
                if (HandleButtonCommand(p2)) return true;
            }
            return true;
        } else if (p1 == gz::kGZSliderValueChanged || p1 == gz::kGZSliderReleased) {
            if (HandleSliderChanged(p2)) return true;
        } else if (p2 == gz::kGZSliderValueChanged || p2 == gz::kGZSliderReleased) {
            if (HandleSliderChanged(p1)) return true;
        }
    } else if (message.type == gz::kTextEditMsgChanged || message.type == 0x9b1552d8u) {
        if (seedEdit_ && message.param1 == reinterpret_cast<std::uint64_t>(seedEdit_)) {
            const char* text = seedEdit_->AsIGZWin()->GetCaption().ToChar();
            if (text && *text) {
                const unsigned long parsed = std::strtoul(text, nullptr, 10);
                if (parsed > 0) {
                    terrainParams_.seed = static_cast<std::uint32_t>(parsed);
                    RegenerateTerrainPreview();
                }
            }
            return true;
        }
        if (nameEdit_) {
            regionName_ = cRZString(nameEdit_->AsIGZWin()->GetCaption());
            return true;
        }
    }
    return cGZWin::DoMessage(message);
}

bool cSC4WinRegionBuilder::GZPaint() {
    if (auto* ctx = static_cast<gz::cIGZDrawContext*>(GetDrawContext())) {
        ::RZDrawRaisedRect(ctx, drawArea_, PackRgb(34, 48, 68), true, true);
        // Left & right section group boxes
        const cRZRect leftSetup{10, 30, 316, 108};
        const cRZRect leftGrid{10, 110, 316, 232};
        const cRZRect leftTerrain{10, 234, 316, 448};
        const cRZRect rightBox{320, 30, GetW() - 10, 456};
        ::RZDrawRaisedRect(ctx, leftSetup, PackRgb(26, 38, 54), false, true);
        ::RZDrawRaisedRect(ctx, leftGrid, PackRgb(26, 38, 54), false, true);
        ::RZDrawRaisedRect(ctx, leftTerrain, PackRgb(26, 38, 54), false, true);
        ::RZDrawRaisedRect(ctx, rightBox, PackRgb(24, 34, 48), false, true);

        // Live progress bar fill when chunked city generation is running
        if (building_ && !buildQueue_.empty()) {
            const cRZRect barOuter{12, 460, 474, 488};
            ::RZDrawRaisedRect(ctx, barOuter, PackRgb(18, 26, 38), false, true);
            const int innerW = (barOuter.right - barOuter.left - 4);
            const int fillW = (innerW * buildTileIndex_) / std::max(1, static_cast<int>(buildQueue_.size()));
            if (fillW > 0) {
                const cRZRect barFill{barOuter.left + 2, barOuter.top + 2,
                                      barOuter.left + 2 + fillW, barOuter.bottom - 2};
                ctx->SetColor(MakeNativeColor(46, 156, 88));
                ctx->Fill(barFill);
            }
        }
    } else if (drawBuffer_ && drawBuffer_->Lock(0x8001)) {
        drawBuffer_->Fill(GetFillColor(), drawArea_);
        drawBuffer_->Unlock(0x8001);
    }
    return true;
}

bool cSC4WinRegionBuilder::GZOnKeyDown(std::uint32_t key, std::uint32_t modifiers) {
    if (key == 0x1b) {  // Escape
        HandleButtonCommand(kRBCtlCancel);
        return true;
    }
    return cGZWin::GZOnKeyDown(key, modifiers);
}

int SC4DisplayRegionBuilderDialog(cIGZWin* parent, IRegionBuilderHost* host, bool editCurrentRegion) {
    cIGZWinMgr* manager = parent ? parent->GetWindowManager() : nullptr;
    if (!manager) return -1;

    auto* dialog = new cSC4WinRegionBuilder(manager, host, editCurrentRegion);
    dialog->AddRef();
    dialog->SetFlag(0x10000, true);
    dialog->SetFlag(0x100, true);
    dialog->Init();

    if (cIGZWin* main = manager->GetMainWindow()) {
        dialog->GZWinMoveTo(std::max(0, (main->GetW() - dialog->GetW()) / 2),
                            std::max(0, (main->GetH() - dialog->GetH()) / 2));
    }

    cSLWinLocationSaver* saver = GetDialogServices().locationSaver ? GetDialogServices().locationSaver() : nullptr;
    if (saver) saver->RestoreWindowLocation(dialog, true);

    const std::uint32_t rawResult = static_cast<std::uint32_t>(manager->RunPopup(dialog));
    const int finalIndex = (rawResult == 0xffffffffu) ? -1 : dialog->ResultRegionIndex();

    if (saver) saver->SaveWindowLocation(dialog);
    manager->DestroyWindow(dialog);
    dialog->Release();
    return finalIndex;
}

}  // namespace sc4
