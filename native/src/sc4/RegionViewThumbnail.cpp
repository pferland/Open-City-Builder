// The city's region view thumbnail (see RegionViewThumbnail.h).
#include "sc4/RegionViewThumbnail.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "gz/GimexFactory.h"
#include "gz/cIGZMessage2.h"
#include "rz/cRZFile.h"
#include "rz/cRZMessage2Standard.h"
#include "rz/cRZString.h"
#include "sc4/AutoHelpers.h"
#include "sc4/CameraControl.h"
#include "sc4/DrawContext.h"
#include "sc4/ISC4App.h"
#include "sc4/LightingManager.h"
#include "sc4/OccupantFilters2.h"
#include "sc4/PackedRenderState.h"
#include "sc4/Render3D.h"
#include "sc4/RenderProperties.h"
#include "sc4/SLBuffer.h"
#include "sc4/SaveGame.h"
#include "sc4/View3DWin.h"
#include "sc4/ViewUtilities.h"
#include "sc4/WinAnimationRecorder.h"
#include "sc4/WinMapView.h"
#include "sc4/cSC4City.h"
#include "sc4/cSTETerrain.h"
#include "sc4/cSTETerrainView3D.h"

namespace sc4 {
namespace {
constexpr std::uint32_t kThumbnailImageType = 0x8a2482b9, kThumbnailGroup = 0x4a2482bb;
// kDefaultBitmapFileExtension (i386 0x00ab9020 -> ".png")
constexpr const char* kDefaultBitmapFileExtension = ".png";
// The stock pictures {0x856ddbac, 0x6a1eed2c, id} per city size (i386 0x00845940 / 0x00845934).
constexpr std::uint32_t kStockPictureType = 0x856ddbac, kStockPictureGroup = 0x6a1eed2c;
constexpr std::uint32_t kARGBInstanceIds[3] = {0x6a231946, 0xea23195d, 0x0a2312d9};
constexpr std::uint32_t kMaskInstanceIds[3] = {0x6a231947, 0xea23195e, 0x0a2312d8};
// The 4-point jitter's sub-pixel offsets (i386 0x00845960, x / y pairs).
constexpr float kJitterOffsets[4][2] = {{1.0f / 6, 1.0f / 3}, {1.0f / 3, -1.0f / 6}, {-1.0f / 6, -1.0f / 3}, {-1.0f / 3, 1.0f / 6}};
// The snapshot below the viewport's center and its width, per city size (i386 0x00845980 / 0x0084598c).
constexpr int kSnapshotPixelBottomHeights[3] = {32, 64, 128};
constexpr std::uint32_t kSnapshotPixelWidths[3] = {128, 256, 512};
// SC4RenderRegionBorderMasks: the ring colors (sBorderColors, i386 0x00ab9024; the second set by its guarded initializer)
// and the two triangles of a cell (sFlippedIndices i386 0x008458f4, sNormalIndices 0x00845900).
constexpr std::uint32_t kBorderColors[2] = {0xffffffff, 0xffffff00};
constexpr std::uint16_t kFlippedIndices[6] = {0, 2, 1, 1, 2, 3};
constexpr std::uint16_t kNormalIndices[6] = {0, 2, 3, 0, 3, 1};
constexpr std::uint32_t kViewManagerBaseView = 0, kViewManagerThumbnailLayer = 0xf3;
constexpr std::uint32_t kRenderPropertyThumbnail = 0x1c;   // SL::spRenderProperties SetBoolValue(0x1c, ...)

cIGZBuffer::eLockFlags Flags(std::uint32_t flags) { return static_cast<cIGZBuffer::eLockFlags>(flags); }

struct ColorVertex {   // the draw context's vertex format 1 (V3F_C4UB): a cS3DVector4 with the color in w
    float x, y, z;
    std::uint32_t color;
};

void SendThumbnailMessage(IRegionViewThumbnailHost& host, cRZMessage2Standard*& message, std::uint32_t type) {
    message = new cRZMessage2Standard();
    message->AddRef();
    message->SetType(type);
    if (cIGZMessageServer2* server = host.MessageServer2()) server->MessageSend(message);
}

void Pump(IRegionViewThumbnailHost& host) {   // SL::spSC4 vslot 0x14 RunMessageServer2Pump(0x14, 100, 0xffffffff)
    if (cISC4App* app = host.App()) app->RunMessageServer2Pump(0x14, 100, 0xffffffff);
}

void PushView(IRegionViewThumbnailHost& host, std::uint32_t view) {
    if (cISC4ViewManager* manager = host.ViewManager()) manager->PushView(view);
}
void PopView(IRegionViewThumbnailHost& host, std::uint32_t view) {
    if (cISC4ViewManager* manager = host.ViewManager()) manager->PopView(view);
}

void ReleaseAll(cIGZBuffer* (&buffers)[4]) {
    for (int i = 3; i >= 0; --i)
        if (buffers[i]) buffers[i]->Release();
}

cIGZBuffer* UpscaleBufferBilinear(IThumbnailBufferSource* source, cIGZBuffer* src, int scale) {
    if (!src || scale <= 1) return nullptr;
    if (!src->Lock(Flags(0x8040))) return nullptr;
    const cRZRect* area = src->GetBufferArea();
    const int sw = area->right - area->left, sh = area->bottom - area->top;
    if (sw <= 0 || sh <= 0) {
        src->Unlock(Flags(0x8040));
        return nullptr;
    }
    const int dw = sw * scale, dh = sh * scale;
    cIGZBuffer* dst = nullptr;
    if (source) {
        if (!source->CreateBuffer(&dst) || !dst) {
            src->Unlock(Flags(0x8040));
            return nullptr;
        }
    } else {
        dst = new cGZBuffer();
        dst->AddRef();
    }
    if (!dst->Init(static_cast<std::uint32_t>(dw), static_cast<std::uint32_t>(dh),
                   cGZBufferColorType{kBufferColorARGB8888, 0x20}) ||
        !dst->Lock(Flags(0x8010))) {
        src->Unlock(Flags(0x8040));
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
                const std::uint32_t v =
                    static_cast<std::uint32_t>(std::clamp(static_cast<int>(top + (bot - top) * ty + 0.5f), 0, 255));
                outPx |= (v << shift);
            }
            dst->SetPixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), outPx);
        }
    }
    dst->Unlock(Flags(0x8010));
    src->Unlock(Flags(0x8040));
    return dst;
}
}  // namespace

// i386 0x0002425c
cIGZBuffer* SC4TakeSnapshot(IRegionViewThumbnailHost& host, long x, long y, unsigned long width, unsigned long height) {
    IWinAnimationColorBuffer* colorBuffer = host.DriverColorBuffer();
    if (!colorBuffer) return nullptr;
    cIGZBuffer* snapshot = colorBuffer->CopyColorBuffer(static_cast<int>(x), static_cast<int>(y), static_cast<int>(width),
                                                        static_cast<int>(height), nullptr);
    colorBuffer->Release();
    return snapshot;
}

// i386 0x00156df0
void SC4RenderRegionBorderMasks(IRegionViewThumbnailHost& host) {
    cISC43DRender* renderer = host.Renderer();
    cSC4City* city = host.City();
    cSTETerrain* terrain = host.Terrain();
    SC4DrawContext* context = renderer ? renderer->GetDrawContext() : nullptr;
    gd::cIGZGDriver* driver = context ? context->Driver() : nullptr;
    if (!city || !terrain || !driver) return;
    const int cellsX = city->CellCountX(), cellsZ = city->CellCountZ();
    const float cellWidthX = city->CellWidthX(), cellWidthZ = city->CellWidthZ();
    cSC4PackedRenderState state;
    state.PackRenderState(true, false, true, false, true, 0, true, 3, 1, 1, -1, -1.0f, -1, -1);
    // the frame's color goes blue, then a far quad blacks out every pixel nothing was drawn on
    driver->ColorMask(true);
    driver->ClearColor(0.0f, 0.0f, 1.0f, 1.0f);
    driver->Clear(0x4000);
    context->SetDefaultRenderStateUnilaterally();
    context->SetRenderState(state);
    const cS3DMatrix4 identity;
    context->SetModelTransform(identity);
    ColorVertex vertices[4] = {};
    context->SetVertexBuffer(1, 4, vertices);
    context->SetModelViewTransformChanged();
    driver->MatrixMode(1);
    driver->LoadIdentity();
    driver->MatrixMode(0);
    driver->LoadIdentity();
    driver->Disable(gd::state::Blend);
    constexpr float kFarDepth = 0.9775994f;
    vertices[0] = {-1.0f, -1.0f, kFarDepth, 0};
    vertices[1] = {1.0f, -1.0f, kFarDepth, 0};
    vertices[2] = {-1.0f, 1.0f, kFarDepth, 0};
    vertices[3] = {1.0f, 1.0f, kFarDepth, 0};
    context->DrawPrims(1, 0, 4);
    // the two outermost rings of cells, on the terrain or the water surface, whichever is higher (both as whole meters)
    renderer->Set3DCameraView();
    context->SetDefaultRenderStateUnilaterally();
    context->ResetModelViewTransform();
    context->SetDepthOffset(0xc);
    const int seaLevel = static_cast<int>(terrain->GetSeaLevel());
    auto height = [&](int x, int z) {
        const int altitude = static_cast<int>(terrain->GetAltitudeAtVertex(x, z));
        return static_cast<float>(seaLevel < altitude ? altitude : seaLevel);
    };
    for (int x = 0; x <= cellsX - 1; ++x) {
        for (int z = 0; z <= cellsZ - 1; ++z) {
            const int toFarEdge = std::min(cellsZ - 1 - z, cellsX - 1 - x);
            const int ring = std::min(toFarEdge, std::min(z, x));
            if (ring >= 2) continue;
            const std::uint32_t color = kBorderColors[ring];
            vertices[0] = {static_cast<float>(x) * cellWidthX, height(x, z), static_cast<float>(z) * cellWidthZ, color};
            vertices[1] = {static_cast<float>(x) * cellWidthX, height(x, z + 1), static_cast<float>(z + 1) * cellWidthZ, color};
            vertices[2] = {static_cast<float>(x + 1) * cellWidthX, height(x + 1, z), static_cast<float>(z) * cellWidthZ, color};
            vertices[3] = {static_cast<float>(x + 1) * cellWidthX, height(x + 1, z + 1), static_cast<float>(z + 1) * cellWidthZ, color};
            const bool flipped = terrain->IsTriangulationFlipped(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z));
            context->DrawPrimsIndexed(0, 6, flipped ? kFlippedIndices : kNormalIndices);
        }
    }
    renderer->SetUICameraView();
}

// i386 0x00156cf2
bool SC4WriteCityRegionViewThumbnailBitmapFile(cIGZPersistDBSegment* segment, const cIGZString& path, std::uint32_t instance) {
    const std::uint32_t length = cRZFile::GetLength(path);
    if (length > 4999999) return false;
    cRZFile file(path);
    if (!file.Open(1, 2, 1)) return false;
    std::vector<std::uint8_t> bytes(length);
    bool written = false;
    if (file.Read(bytes.data(), length)) {
        const cGZPersistResourceKey key{kThumbnailImageType, kThumbnailGroup, instance};
        written = segment->WriteRecord(key, bytes.data(), length);
    }
    file.Close();
    return written;
}

// i386 0x0015754e
bool SC4WriteCityRegionViewThumbnails(cIGZPersistDBSegment* segment, cIGZBuffer* image, cIGZBuffer* mask, cIGZBuffer* image2,
                                      cIGZBuffer* mask2) {
    cRZString temp;
    const cRZString extension(kDefaultBitmapFileExtension);
    if (!cRZFile::MakeTempPathName(temp, &extension)) return false;
    auto nameRecord = [&](std::uint32_t instance) {
        cRZString name("Temp");
        name.AppendString(extension);
        return SC4WriteStringRecord(segment, kThumbnailGroup, instance, name);
    };
    cGZGimexFactory factory;
    bool ok = false;
    if (factory.SaveToFile(temp, image, 100) && SC4WriteCityRegionViewThumbnailBitmapFile(segment, temp, 0)) ok = nameRecord(1);
    cIGZBuffer* const more[3] = {mask, image2, mask2};
    for (std::uint32_t i = 0; i < 3; ++i) {
        if (!more[i] || !ok) continue;
        if (factory.SaveToFile(temp, more[i], 100) && !SC4WriteCityRegionViewThumbnailBitmapFile(segment, temp, 2 + 2 * i)) {
            ok = false;
            continue;
        }
        ok = nameRecord(3 + 2 * i);
    }
    cRZFile::Remove(temp);
    return ok;
}

// i386 0x001578a4
bool SC4WriteDefaultCityRegionViewThumbnail(cIGZPersistDBSegment* segment, int citySizeType) {
    const int baseSize = std::clamp(citySizeType, 0, 2);
    const int scale = citySizeType >= 3 ? (1 << (std::min(citySizeType, 4) - 2)) : 1;
    cSLBuffer image(cGZPersistResourceKey{kStockPictureType, kStockPictureGroup, kARGBInstanceIds[baseSize]}, kBufferColorARGB8888, false);
    cSLBuffer mask(cGZPersistResourceKey{kStockPictureType, kStockPictureGroup, kMaskInstanceIds[baseSize]}, kBufferColorARGB8888, false);
    if (!image.GetBuffer() || !mask.GetBuffer()) return false;
    if (scale <= 1)
        return SC4WriteCityRegionViewThumbnails(segment, image.GetBuffer(), mask.GetBuffer(), nullptr, nullptr);
    cIGZBuffer* scaledImage = UpscaleBufferBilinear(nullptr, image.GetBuffer(), scale);
    cIGZBuffer* scaledMask = scaledImage ? UpscaleBufferBilinear(nullptr, mask.GetBuffer(), scale) : nullptr;
    const bool ok = scaledImage && scaledMask &&
                    SC4WriteCityRegionViewThumbnails(segment, scaledImage, scaledMask, nullptr, nullptr);
    if (scaledMask) scaledMask->Release();
    if (scaledImage) scaledImage->Release();
    return ok;
}

// i386 0x0015856e
bool SC4WriteCityRegionViewThumbnail(cIGZPersistDBSegment* segment, IRegionViewThumbnailHost& host) {
    cSC4City* city = host.City();
    cISC4View3DWin* view = host.View();
    SC4ViewUtilities* utilities = host.ViewUtilities();
    cISC43DRender* renderer = host.Renderer();
    cSC4CameraControl* camera = renderer ? renderer->GetCameraControl() : nullptr;
    cSC4RenderProperties* properties = host.RenderProperties();
    cISC4LightingManager* lighting = host.LightingManager();
    cSTETerrainView3D* terrainView = host.TerrainView();
    // the original dereferences every one of these without a check (the city view is up whenever a city is saved)
    if (!city || !view || !utilities || !renderer || !camera || !properties || !lighting || !terrainView) {
        SC4WriteDefaultCityRegionViewThumbnail(segment, city ? city->GetCitySizeType() : 0);
        return false;
    }

    cSC4ViewLevelInformation savedLevel{0};
    cSC4ViewFilterInformation savedFilter{nullptr};
    SC4GamePause(true, true, true, true, true);
    Pump(host);
    const int savedZoom = camera->Zoom();
    const int savedRotation = camera->Rotation();
    view->GetCurrentViewLevelInfo(savedLevel);
    view->GetCurrentViewFilterInfo(savedFilter);
    const cS3DVector3 savedTarget = camera->ViewTarget();
    const float savedMagnification = camera->GetCustomMagnification();
    const float savedDevicePixelScale = cSC4CameraControl::DevicePixelScale();
    cSC4CameraControl::SetDevicePixelScale(1.0f);
    bool savedBackgroundVisible = false;
    cIGZBuffer* savedBackground = renderer->GetBackgroundPicture(&savedBackgroundVisible);
    if (savedBackground) savedBackground->AddRef();
    const float savedTimeOfDay = lighting->GetTimeOfDay();
    const bool savedWaterGlare = terrainView->IsWaterGlareEnabled();
    terrainView->SetWaterGlareStatus(false);
    properties->SetBoolValue(kRenderPropertyThumbnail, true);
    lighting->SetTimeOfDay(12.0f);
    PushView(host, kViewManagerBaseView);

    // a 64 x 64 black background picture (not shown)
    bool backgroundSet = false;
    {
        cIGZBuffer* black = nullptr;
        if (host.CreateBuffer(&black) && black && black->Init(0x40, 0x40, cGZBufferColorType{kBufferColorARGB8888, 0x20})) {
            if (black->Lock(Flags(0x8001))) {
                black->Fill(0, nullptr);
                black->Unlock(Flags(0x8001));
            }
            renderer->SetBackgroundPicture(black, false);
            backgroundSet = true;
        }
        if (black) black->Release();
    }

    bool written = false;
    if (backgroundSet) {
        auto* filter = new cSC4RealisticOccupantFilter();
        filter->AddRef();
        cSC4ViewLevelInformation level{1};
        cSC4ViewFilterInformation filterInfo{static_cast<cISC4OccupantFilter*>(filter)};
        cRZMessage2Standard* begin = nullptr;
        cRZMessage2Standard* end = nullptr;
        SendThumbnailMessage(host, begin, kMsgRegionViewThumbnailBegin);
        view->SetZoomAndRotation(0, 0);
        Pump(host);
        view->SetCurrentViewLevelInfo(level);
        Pump(host);
        view->SetCurrentViewFilterInfo(filterInfo);
        Pump(host);
        SendThumbnailMessage(host, end, kMsgRegionViewThumbnailEnd);
        end->Release();
        begin->Release();
        filter->Release();

        const cS3DVector3 center{city->SizeX() * 0.5f, 0.0f, city->SizeZ() * 0.5f};
        const int size = city->GetCitySizeType();
        const int baseSize = std::clamp(size, 0, 2);
        const int scale = size >= 3 ? (1 << (std::min(size, 4) - 2)) : 1;
        // Extended cities (> 256 cells) zoom out by 4/edge so the whole city fits inside the viewport, then upscale
        // the cropped 512-px capture by `scale` to match Region View's 1024-px / 2048-px isometric diamond.
        camera->SetCustomMagnification(0.25f / static_cast<float>(scale));
        camera->SetViewTargetPosition(center);
        Pump(host);
        const unsigned long height = static_cast<unsigned long>(utilities->ViewportHeight() / 2 + kSnapshotPixelBottomHeights[baseSize]);
        const int halfWidth = utilities->ViewportWidth() / 2;
        const int right = halfWidth + 1 + static_cast<int>(kSnapshotPixelWidths[baseSize] >> 1);
        const int left = halfWidth - static_cast<int>(kSnapshotPixelWidths[baseSize] >> 1) - 1;
        const unsigned long width = static_cast<unsigned long>(right - left);
        cIGZBuffer* images[4] = {};
        cIGZBuffer* masks[4] = {};
        cIGZBuffer* layerImages[4] = {};
        cIGZBuffer* layerMasks[4] = {};
        // four jittered frames, each snapped as it is drawn and again with the border masks over it
        auto snapPasses = [&](cIGZBuffer* (&colors)[4], cIGZBuffer* (&borders)[4]) {
            for (int i = 0; i < 4; ++i) {
                renderer->SetSubpixelImageBias(kJitterOffsets[i][0], kJitterOffsets[i][1]);
                host.ForceFullRedraw();
                host.Draw();
                colors[i] = SC4TakeSnapshot(host, left, 0, width, height);
                if (!colors[i]) return false;
                SC4RenderRegionBorderMasks(host);
                borders[i] = SC4TakeSnapshot(host, left, 0, width, height);
                if (!borders[i]) return false;
            }
            return true;
        };
        bool snapped = snapPasses(images, masks);
        if (snapped) {
            PushView(host, kViewManagerThumbnailLayer);
            Pump(host);
            snapped = snapPasses(layerImages, layerMasks);
            PopView(host, kViewManagerThumbnailLayer);
        }
        renderer->SetSubpixelImageBias(0.0f, 0.0f);
        if (snapped) {
            cIGZBuffer* image = SC4Make4PtAntialiasedImage(host, images);
            cIGZBuffer* mask = SC4Make4PtAntialiasedImage(host, masks);
            cIGZBuffer* layerImage = SC4Make4PtAntialiasedImage(host, layerImages);
            cIGZBuffer* layerMask = SC4Make4PtAntialiasedImage(host, layerMasks);
            if (image && mask) {
                int top = 0;
                if (SC4MarkRegionViewThumbnailOpaque(image, top) && top != 0) {
                    const cRZRect crop{0, top, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)};
                    auto replace = [&](cIGZBuffer*& buffer) {
                        if (cIGZBuffer* cropped = SC4CropImage(host, buffer, crop)) {
                            buffer->Release();
                            buffer = cropped;
                        }
                    };
                    replace(image);
                    replace(mask);
                    if (layerImage && layerMask) {
                        replace(layerImage);
                        replace(layerMask);
                    }
                }
                if (scale > 1) {
                    auto upscale = [&](cIGZBuffer*& buffer) {
                        if (!buffer) return;
                        if (cIGZBuffer* scaled = UpscaleBufferBilinear(&host, buffer, scale)) {
                            buffer->Release();
                            buffer = scaled;
                        }
                    };
                    upscale(image);
                    upscale(mask);
                    upscale(layerImage);
                    upscale(layerMask);
                }
                written = SC4WriteCityRegionViewThumbnails(segment, image, mask, layerImage, layerMask);
            }
            if (layerMask) layerMask->Release();
            if (layerImage) layerImage->Release();
            if (mask) mask->Release();
            if (image) image->Release();
        }
        ReleaseAll(layerMasks);
        ReleaseAll(layerImages);
        ReleaseAll(masks);
        ReleaseAll(images);
    }
    if (!written) SC4WriteDefaultCityRegionViewThumbnail(segment, city->GetCitySizeType());

    properties->SetBoolValue(kRenderPropertyThumbnail, false);
    lighting->SetTimeOfDay(savedTimeOfDay);
    terrainView->SetWaterGlareStatus(savedWaterGlare);
    renderer->SetBackgroundPicture(savedBackground, savedBackgroundVisible);
    camera->SetViewTargetPosition(savedTarget);
    cSC4CameraControl::SetDevicePixelScale(savedDevicePixelScale);
    camera->SetCustomMagnification(savedMagnification);
    view->SetCurrentViewLevelInfo(savedLevel);
    view->SetCurrentViewFilterInfo(savedFilter);
    if (savedFilter.filter) savedFilter.filter->Release();
    view->SetZoomAndRotation(savedZoom, savedRotation);
    PopView(host, kViewManagerBaseView);
    Pump(host);
    host.ForceFullRedraw();
    host.Draw();
    SC4GamePause(false, true, true, true, true);
    if (savedBackground) savedBackground->Release();
    return written;
}

}  // namespace sc4
