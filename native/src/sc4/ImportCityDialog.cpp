// cSC4ImportCityDialog (sc4/RegionDialogs.h), apart from RegionDialogs.cpp because gz/WinTreeView.h declares its own types.
#include "sc4/RegionDialogs.h"

#include <cstdio>
#include <cstdlib>

#include "gz/WinTreeView.h"
#include "rz/cRZString.h"
#include "sc4/SLBuffer.h"

namespace sc4 {

namespace {
constexpr std::uint32_t kCityTree = 0x1000;
constexpr int kInsertFirst = -4;   // 0xfffffffc: a top-level node
constexpr int kInsertLast = -3;    // 0xfffffffd: the last child

gz::cIGZWinTreeView* CityTree(cIGZWin* dialog) {
    cIGZWin* child = dialog ? dialog->GetChildWindowFromIDRecursive(kCityTree) : nullptr;
    gz::cIGZWinTreeView* tree = nullptr;
    if (child && child->QueryInterface(gz::kGZIID_cIGZWinTreeView, reinterpret_cast<void**>(&tree)) && tree) return tree;
    return nullptr;
}

int AddImage(gz::cIGZWinTreeView* tree, std::uint32_t instance) {   // cSLBuffer(0, 0x46a006b0, instance), area 0: the whole picture
    cSLBuffer picture(0, 0x46a006b0, instance, 1, false);
    if (!picture.Load() || !picture.GetBuffer()) return -1;
    return tree->AddImage(picture.GetBuffer(), cRZRect{0, 0, 0, 0});
}
}  // namespace

void cSC4ImportCityDialog::GZOnAttach() {
    gz::cIGZWinTreeView* tree = CityTree(Window());
    if (!tree) return;
    // The caption of the tile's size (1, 2, 4, 8 or 16 cells).
    const std::uint32_t caption = width_ == 2 ? 0x2001 : width_ >= 4 ? 0x2002 : width_ == 1 ? 0x2000 : 0;
    if (caption != 0) {
        if (cIGZWin* label = Window()->GetChildWindowFromIDRecursive(caption)) {
            label->SetFlag(1, true);
            if (width_ >= 8) {
                char text[64];
                if (width_ == 8 && height_ == 8) std::snprintf(text, sizeof text, "XL City (8x8 — 512x512)");
                else if (width_ == 16 && height_ == 16) std::snprintf(text, sizeof text, "Mega City (16x16 — 1024x1024)");
                else std::snprintf(text, sizeof text, "Extended City (%dx%d — %dx%d)", width_, height_, width_ * 64, height_ * 64);
                label->SetCaption(cRZString(text));
            }
        }
    }
    const int folder = AddImage(tree, 0x1441624a), folderOpen = AddImage(tree, 0x1441624b), city = AddImage(tree, 0x1441624c);
    const int groupIcons[4] = {folder, folderOpen, folder, folderOpen};
    const int cityIcons[4] = {city, city, city, city};
    int shown = 0;
    for (const ImportCityGroup& group : groups_) {
        const int node = tree->InsertNode(0, kInsertFirst, cRZString(group.name.c_str()), nullptr);
        for (int i = 0; i < 4; ++i) tree->SetNodeIcon(node, static_cast<gz::cIGZWinTreeView::TV_NodeIconIdx>(i), groupIcons[i]);
        for (const ImportCitySource& source : group.cities) {
            if (source.width != width_ || source.height != height_) continue;   // only a city of the tile's size fits
            auto entry = std::make_unique<CityEntry>();
            entry->choice.regionIndex = group.regionIndex;
            entry->choice.x = source.x;
            entry->choice.z = source.z;
            entry->choice.path = source.path;
            const int child = tree->InsertNode(node, kInsertLast, cRZString(source.name.c_str()), entry.get());
            for (int i = 0; i < 4; ++i) tree->SetNodeIcon(child, static_cast<gz::cIGZWinTreeView::TV_NodeIconIdx>(i), cityIcons[i]);
            entries_.push_back(std::move(entry));
            ++shown;
        }
    }
    if (std::getenv("SC4_DEBUG")) std::fprintf(stderr, "import city: %zu sources, %d cities of %dx%d\n", groups_.size(), shown, width_, height_);
    tree->Release();
}

void cSC4ImportCityDialog::GZOnOK() {
    gz::cIGZWinTreeView* tree = CityTree(Window());
    const int selected = tree ? tree->GetSelection() : 0;
    auto* entry = (tree && selected != 0) ? static_cast<CityEntry*>(tree->GetNodeUserData(selected)) : nullptr;
    if (tree) tree->Release();
    if (entry) choice_ = entry->choice;
    EndDialog(entry ? 1u : 0u);
}

bool SC4DisplayImportCityDialog(cIGZWin* parent, int width, int height, std::vector<ImportCityGroup> groups, ImportCityChoice& choice) {
    auto* dialog = new cSC4ImportCityDialog(width, height, std::move(groups));
    dialog->AddRef();
    const bool chosen = dialog->Display(parent) == 1;   // OK with a city; 0 cancel, anything else an aborted loop
    if (chosen) choice = dialog->Choice();
    dialog->Release();
    return chosen;
}

}  // namespace sc4
