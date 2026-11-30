// The load-height-field dialog (sc4/WinLoadHeightField.h) for the game: its host (the file browser, its gutters and filter
// title), the run cSC4WinRegionScreen::MakeWholeRegion makes of it, and the app's hook for the establish-city dialog's
// height-field button (cSC4App::DoMessage). Apart from the other files because gz/WinFileBrowser.h declares its own seams.
#include "app/NativeHeightField.h"

#include <cstdio>
#include <cstdlib>

#include "app/NativeUi.h"
#include "app/NativeWinMgr.h"
#include "gz/WinFileBrowser.h"
#include "sc4/App.h"
#include "sc4/WinLoadHeightField.h"
#include "sc4/WinLocationSaver.h"
#include "sc4/ServiceLocator.h"

namespace native {
namespace {

struct LoadHeightFieldHost final : sc4::ILoadHeightFieldHost {
    cIGZWinFileBrowser* CreateFileBrowser() override {   // GZCOM (0x1aa52ea4, 0x3aa52e64)
        WinMgr* manager = ActiveWinMgr();
        auto* browser = new cGZWinFileBrowser(manager);
        browser->AddRef();
        return browser;
    }
    void SetBrowserGutters(cIGZWinFileBrowser* browser, std::uint32_t a, std::uint32_t b, std::uint32_t c) override {
        if (auto* concrete = dynamic_cast<cGZWinFileBrowser*>(browser)) concrete->SetGutters(a, b, c);
    }
    std::string FilterSetTitle() override {   // cSLString(0x6a231eaa, 0x4a9f1428)
        cRZString text;
        return LoadLocalizedString(0x6a231eaa, 0x4a9f1428, text) ? std::string(text.ToChar()) : std::string("Image Files");
    }
};

// cSC4App's view of the dialog.
class HeightFieldDialog final : public sc4::ILoadHeightFieldDialog {
public:
    explicit HeightFieldDialog(sc4::cSC4WinLoadHeightField* dialog) : dialog_(dialog) {}
    void AddRef() override { dialog_->AddRef(); ++refs_; }
    void Release() override {
        dialog_->Release();
        if (--refs_ == 0) delete this;
    }
    void SetFlag(std::uint32_t flag, bool on) override { dialog_->SetFlag(flag, on); }
    bool Init() override { return dialog_->Init(); }
    void GZWinMoveTo(int x, int y) override { dialog_->GZWinMoveTo(x, y); }
    int GetW() override { return dialog_->GetW(); }
    int GetH() override { return dialog_->GetH(); }
    void SetInitialDirectory(const cRZString& directory) override { dialog_->SetInitialDirectory(directory); }
    void GetInitialDirectory(cRZString& out) override { dialog_->GetInitialDirectory(out); }
    bool GetSelection(cRZString& fullPath) override {
        FileBrowserSelection selection;
        if (!dialog_->GetSelection(selection) || !selection.fullPath) return false;
        fullPath = *selection.fullPath;
        return fullPath.Strlen() != 0;
    }
    cIGZWin* AsWindow() override { return dialog_; }
private:
    ~HeightFieldDialog() override = default;
    sc4::cSC4WinLoadHeightField* dialog_;
    int refs_ = 0;
};

cSLWinLocationSaver* LocationSaver() { return static_cast<cSLWinLocationSaver*>(SL::spWinLocationSaver); }

}  // namespace

void InstallLoadHeightFieldHost(cSC4App* app) {
    static LoadHeightFieldHost host;
    sc4::SetLoadHeightFieldHost(&host);
    if (!app) return;
    auto& hooks = app->CityHooks();
    if (!hooks.createLoadHeightFieldDialog) {
        hooks.createLoadHeightFieldDialog = []() -> sc4::ILoadHeightFieldDialog* {
            WinMgr* manager = ActiveWinMgr();
            return manager ? new HeightFieldDialog(new sc4::cSC4WinLoadHeightField(manager)) : nullptr;
        };
    }
    if (!hooks.restoreDialogLocation)
        hooks.restoreDialogLocation = [](cIGZWin* window) { if (cSLWinLocationSaver* saver = LocationSaver()) saver->RestoreWindowLocation(window, true); };
    if (!hooks.saveDialogLocation)
        hooks.saveDialogLocation = [](cIGZWin* window) { if (cSLWinLocationSaver* saver = LocationSaver()) saver->SaveWindowLocation(window); };
}

// cSC4WinRegionScreen::MakeWholeRegion's dialog (i386 0x001a3f6e..0x001a4040): private buffer, centered over the main window,
// its place restored and saved by the location saver, run modally; the chosen file's full path.
bool RunLoadHeightFieldDialog(cRZString& path) {
    if (const char* env = std::getenv("SC4_HEIGHTFIELD_PATH"); env && *env) {
        path = cRZString(env);
        return true;
    }
    WinMgr* manager = ActiveWinMgr();
    if (!manager) return false;
    auto* dialog = new sc4::cSC4WinLoadHeightField(manager);
    dialog->AddRef();
    dialog->SetFlag(0x10000, true);
    dialog->SetFlag(0x100, true);
    dialog->Init();   // (the original lets the modal run initialize it; its size is needed for the centering here)
    if (cIGZWin* main = manager->GetMainWindow())
        dialog->GZWinMoveTo((main->GetW() - dialog->GetW()) / 2, (main->GetH() - dialog->GetH()) / 2);
    if (cSLWinLocationSaver* saver = LocationSaver()) saver->RestoreWindowLocation(dialog, true);
    bool chosen = false;
    if (manager->RunPopup(dialog) == 1) {   // a file chosen; 0 cancel, anything else an aborted loop
        FileBrowserSelection selection;
        if (dialog->GetSelection(selection) && selection.fullPath) {
            path = *selection.fullPath;
            chosen = path.Strlen() != 0;
        }
    }
    if (cSLWinLocationSaver* saver = LocationSaver()) saver->SaveWindowLocation(dialog);
    manager->DestroyWindow(dialog);
    dialog->Release();
    if (std::getenv("SC4_DEBUG")) std::fprintf(stderr, "height field dialog: %s\n", chosen ? path.ToChar() : "(none)");
    return chosen;
}

}  // namespace native
