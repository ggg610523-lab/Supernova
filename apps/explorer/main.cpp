// File Explorer — a Windows 11 style file manager built on Mayonnaise, based on the Finder example.
//
//   explorer [folder]
//
// Details and large-icon views, a navigation pane with Reversal icon-theme artwork, a command bar
// (New / Cut / Copy / Paste / Rename / Delete / Sort / View), a breadcrumb address bar that becomes a
// path field (Ctrl+L), recursive search, drag and drop between folders, copy / cut / paste, undo,
// Properties, the freedesktop.org Trash as "Recycle Bin", and folders that update live (inotify).
// Linux only.
#include <mayonnaise/mayonnaise.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "addressbar.hpp"
#include "browser.hpp"
#include "file_icons.hpp"
#include "file_model.hpp"
#include "file_ops.hpp"
#include "icons.hpp"
#include "icon_theme.hpp"
#include "navpane.hpp"
#include "palette.hpp"
#include "panels.hpp"
#include "preview_cache.hpp"
#include "views.hpp"

namespace fs = std::filesystem;
using namespace mayo;
using namespace finder;

namespace {

constexpr float kAddressRowHeight = 46;
constexpr float kCommandBarHeight = 44;
constexpr float kStatusBarHeight = 28;
constexpr float kNavWidth = 228;
constexpr float kHeaderHeight = 32;

/// Chrome-style tab strip living in the title bar: rounded tabs, a close cross per tab and a "+"
/// button that opens another tab. Windows 11's File Explorer has the same idea.
class TabStripView : public Widget {
public:
    std::function<void(int)> onSelect;
    std::function<void(int)> onClose;
    std::function<void()> onNew;
    // Windows 11 caption buttons live on the same row as the tabs, and the empty part of the row
    // drags the window (client-side, because the window is frameless).
    std::function<void()> onMinimize;
    std::function<void()> onMaximize;
    std::function<void()> onWindowClose;
    std::function<bool()> isMaximized;
    std::function<bool()> beginMove;       ///< native window move for the empty strip (X11)
    std::function<void(Rect)> onDragArea;  ///< the same strip, for Wayland's press-time hit test

    void setTabs(std::vector<std::string> titles, int active) {
        if (titles == m_titles && active == m_active) return;
        m_titles = std::move(titles);
        m_active = active;
        invalidate();
    }

    Size measureContent(Size available) override { return available; }
    [[nodiscard]] bool expandsContent(Axis axis) const override { return axis == Axis::Horizontal; }
    [[nodiscard]] bool isInteractive() const override { return true; }

    void draw(Painter& p) override {
        const Theme& t = theme();
        const auto& c = t.colors;
        const Rect r = frame();
        const float h = 34;
        const float y = std::round(r.center().y - h * 0.5f + 2);
        const int n = static_cast<int>(m_titles.size());
        const float plusW = 34;
        constexpr float kCaptionButtonW = 46;
        const float captionW = kCaptionButtonW * 3;
        const float avail = std::max(140.0f, r.width - plusW - captionW - 10);
        float w = n > 0 ? avail / static_cast<float>(n) - 3 : 180;
        w = std::clamp(w, 76.0f, 224.0f);
        float x = r.x + 2;
        m_tabs.clear();
        const Font f = t.font(TextStyle::Subheadline);
        for (int i = 0; i < n; ++i) {
            const Rect tab{x, y, w, h};
            const bool active = i == m_active;
            if (active) {
                p.fillRoundedRect(tab, 8, explorer::palette().window);
            } else if (i == m_hover) {
                p.fillRoundedRect(tab, 8, explorer::palette().hover);
            }
            const float closeW = 20;
            const Rect label{tab.x + 12, tab.y, std::max(0.0f, tab.width - 12 - closeW - 2), tab.height};
            p.pushClip(label);
            p.drawText(truncateEnd(p, m_titles[static_cast<size_t>(i)], f, label.width), label, f,
                       active ? explorer::palette().text : explorer::palette().secondaryText);
            p.popClip();
            const Rect close{tab.right() - closeW - 6, tab.center().y - 9, 18, 18};
            if (active || i == m_hover || m_closeHover == i) {
                if (m_closeHover == i) p.fillRoundedRect(close, 5, c.fill);
                p.drawIcon(Icon::Xmark, close.inset(4.5f), explorer::palette().secondaryText, 1.4f);
            }
            m_tabs.push_back({tab, close});
            x += w + 3;
        }
        const Rect plus{x + 3, r.center().y - 14, 28, 28};
        if (m_plusHover) p.fillRoundedRect(plus, 6, c.hover);
        p.drawIcon(Icon::Plus, plus.inset(7), explorer::palette().secondaryText, 1.4f);
        m_plus = plus;

        // The empty run between the last tab and the caption buttons is the window's drag handle.
        // Declaring it lets a Wayland session start a native move there (X11 asks at press time).
        const Rect dragArea{plus.right() + 3, r.y,
                            std::max(0.0f, r.right() - captionW - (plus.right() + 3)), r.height};
        if (dragArea.x != m_dragArea.x || dragArea.y != m_dragArea.y ||
            dragArea.width != m_dragArea.width || dragArea.height != m_dragArea.height) {
            m_dragArea = dragArea;
            if (onDragArea) onDragArea(dragArea);
        }

        // Fluent caption buttons: minimise, maximise/restore and a close that turns red on hover.
        m_caption.clear();
        const bool maximized = isMaximized && isMaximized();
        for (int i = 0; i < 3; ++i) {
            const Rect b{r.right() - captionW + static_cast<float>(i) * kCaptionButtonW, r.center().y - 17,
                         kCaptionButtonW, 34};
            const bool hovered = m_captionHover == i;
            const bool closeButton = i == 2;
            if (hovered) {
                p.fillRoundedRect(b.inset(1, 3), 4,
                                  closeButton ? Color::hex(0xC42B1C) : explorer::palette().hover);
            }
            const Color glyph = closeButton && hovered ? Color::white() : explorer::palette().text;
            const Point ctr = b.center();
            if (i == 0) {
                p.drawLine({ctr.x - 5, ctr.y + 1}, {ctr.x + 5, ctr.y + 1}, glyph, 1.2f);
            } else if (i == 1) {
                if (maximized) {
                    p.strokeRoundedRect({ctr.x - 5, ctr.y - 3, 8, 8}, 1, glyph, 1.2f);
                    p.strokeRoundedRect({ctr.x - 3, ctr.y - 5, 8, 8}, 1, glyph, 1.2f);
                } else {
                    p.strokeRoundedRect({ctr.x - 5, ctr.y - 5, 10, 10}, 1, glyph, 1.2f);
                }
            } else {
                p.drawLine({ctr.x - 5, ctr.y - 5}, {ctr.x + 5, ctr.y + 5}, glyph, 1.2f);
                p.drawLine({ctr.x + 5, ctr.y - 5}, {ctr.x - 5, ctr.y + 5}, glyph, 1.2f);
            }
            m_caption.push_back(b);
        }
    }

    bool onPointerDown(const PointerEvent& e) override {
        if (e.button == MouseButton::Middle) {
            for (size_t i = 0; i < m_tabs.size(); ++i) {
                if (m_tabs[i].tab.contains(e.position)) {
                    if (onClose) onClose(static_cast<int>(i));
                    return true;
                }
            }
        }
        if (e.button != MouseButton::Left) return false;
        for (size_t i = 0; i < m_caption.size(); ++i) {
            if (m_caption[i].contains(e.position)) {
                if (i == 0 && onMinimize) onMinimize();
                else if (i == 1 && onMaximize) onMaximize();
                else if (i == 2 && onWindowClose) onWindowClose();
                return true;
            }
        }
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            if (m_tabs[i].close.contains(e.position) && (m_closeHover == static_cast<int>(i) ||
                                                        i == static_cast<size_t>(m_active))) {
                if (onClose) onClose(static_cast<int>(i));
                return true;
            }
            if (m_tabs[i].tab.contains(e.position)) {
                if (onSelect) onSelect(static_cast<int>(i));
                return true;
            }
        }
        if (m_plus.contains(e.position)) {
            if (onNew) onNew();
            return true;
        }
        if (e.clickCount >= 2) {  // double-clicking the caption row toggles maximise, like Windows
            if (onMaximize) onMaximize();
            return true;
        }
        // The empty run drags the window: X11 asks the window manager here, Wayland starts the move
        // from the press-time hit test declared through onDragArea.
        if (beginMove) beginMove();
        return true;
    }

    void onPointerMove(const PointerEvent& e) override {
        int hover = -1;
        int close = -1;
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            if (m_tabs[i].tab.contains(e.position)) hover = static_cast<int>(i);
            if (m_tabs[i].close.contains(e.position)) close = static_cast<int>(i);
        }
        const bool plus = m_plus.contains(e.position);
        int caption = -1;
        for (size_t i = 0; i < m_caption.size(); ++i) {
            if (m_caption[i].contains(e.position)) caption = static_cast<int>(i);
        }
        if (hover != m_hover || close != m_closeHover || plus != m_plusHover || caption != m_captionHover) {
            m_hover = hover;
            m_closeHover = close;
            m_plusHover = plus;
            m_captionHover = caption;
            setCursor(hover >= 0 || plus ? std::optional<CursorShape>(CursorShape::PointingHand) : std::nullopt);
            invalidate();
        }
    }

    void onPointerLeave() override {
        if (m_hover < 0 && m_closeHover < 0 && !m_plusHover && m_captionHover < 0) return;
        m_hover = m_closeHover = m_captionHover = -1;
        m_plusHover = false;
        invalidate();
    }

private:
    struct Geometry {
        Rect tab;
        Rect close;
    };
    std::vector<std::string> m_titles;
    std::vector<Geometry> m_tabs;
    std::vector<Rect> m_caption;
    Rect m_plus;
    Rect m_dragArea;
    int m_active = -1;
    int m_hover = -1;
    int m_closeHover = -1;
    int m_captionHover = -1;
    bool m_plusHover = false;
};

/// Explorer's window layout: tab strip in the title bar, then the address row, command bar, navigation
/// pane and details, with the status bar along the bottom. Laid out by hand so the pane starts under the
/// command bar instead of under the title bar the way a SplitView would put it.
class ExplorerPage : public Widget {
public:
    std::shared_ptr<Widget> addressRow, commandBar, nav, listHeader, listScroll, gridScroll, empty, status;
    std::shared_ptr<Widget> menuAnchor = std::make_shared<Widget>();

    [[nodiscard]] bool expandsContent(Axis /*axis*/) const override { return true; }
    Size measureContent(Size available) override { return available; }

    void arrangeContent(const Rect& c) override {
        auto place = [](const std::shared_ptr<Widget>& w, const Rect& r) {
            w->measure(r.size());
            w->arrange(r);
        };
        const float statusH = status->isVisible() ? kStatusBarHeight : 0.0f;
        place(addressRow, {c.x, c.y, c.width, kAddressRowHeight});
        place(commandBar, {c.x, c.y + kAddressRowHeight, c.width, kCommandBarHeight});
        const float contentTop = c.y + kAddressRowHeight + kCommandBarHeight;
        const float contentH = std::max(0.0f, c.height - kAddressRowHeight - kCommandBarHeight - statusH);
        place(nav, {c.x + 6, contentTop + 8, kNavWidth - 12, std::max(0.0f, contentH - 14)});
        const Rect detail{c.x + kNavWidth, contentTop, std::max(0.0f, c.width - kNavWidth), contentH};
        const bool list = listHeader->isVisible();
        const Rect files = list ? Rect{detail.x, detail.y + kHeaderHeight, detail.width,
                                       std::max(0.0f, detail.height - kHeaderHeight)}
                                : detail;
        place(listHeader, {detail.x, detail.y, detail.width, kHeaderHeight});
        place(listScroll, files);
        place(gridScroll, files);
        place(empty, files);
        place(status, {c.x, c.y + c.height - statusH, c.width, statusH});
        place(menuAnchor, {c.x, c.y, 1, 1});
    }

    void draw(Painter& p) override {
        const auto& c = explorer::palette();
        p.fillRect(frame(), c.window);
        // The command bar is the one strip Windows paints as a toolbar; the rest of the page is the
        // file-list background.
        const Rect barArea = commandBar->frame();
        if (barArea.height > 0) p.fillRect({barArea.x, barArea.y, barArea.width, barArea.height}, c.toolbar);
        paintChildren(p);
        const float px = 1.0f / p.scale();
        const Rect row = addressRow->frame();
        p.fillRect({row.x, p.snap(row.bottom() - px), row.width, px}, c.border);
        const Rect bar = commandBar->frame();
        p.fillRect({bar.x, p.snap(bar.bottom() - px), bar.width, px}, c.border);
        const float top = bar.bottom();
        const float bottom = status->isVisible() && status->frame().height > 0 ? status->frame().y : frame().bottom();
        const float navRight = nav->frame().right() + 6;
        p.fillRect({p.snap(navRight), top, px, std::max(0.0f, bottom - top)}, c.border);
        const Rect sb = status->frame();
        if (sb.height > 0) p.fillRect({sb.x, p.snap(sb.y), sb.width, px}, c.border);
    }
};

std::string expandUser(std::string path) {
    while (!path.empty() && (path.back() == ' ' || path.back() == '\n' || path.back() == '\r')) path.pop_back();
    while (!path.empty() && path.front() == ' ') path.erase(0, 1);
    if (path.rfind("file://", 0) == 0) path = path.substr(7);
    if (!path.empty() && path[0] == '~') path = homeDirectory() + path.substr(1);
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path;
}

}  // namespace

int main(int argc, char** argv) {
    // Inside the desktop shell the session can be nested on the host (an Xwayland display with no
    // WAYLAND_DISPLAY of its own). libwayland then falls back to the host's wayland-0, which would put
    // the window on the host desktop instead of in the shell. DISPLAY without WAYLAND_DISPLAY means
    // this really is an X11 session, so pin SDL to X11 before it initialises.
    if (!std::getenv("WAYLAND_DISPLAY") && std::getenv("DISPLAY")) {
        setenv("SDL_VIDEODRIVER", "x11", 0);  // an explicit SDL_VIDEODRIVER still wins
    }
    App app("explorer", MAYO_DESKTOP_ID);
    auto& window = app.createWindow(
        {.title = "File Explorer", .width = 1180, .height = 760, .minWidth = 780, .minHeight = 480,
         .autosaveName = "main"});
    Settings& prefs = app.settings();
    // The command bar and address bar carry the chrome; the window keeps its own
    // Mayonnaise traffic lights, so the shell adds no Windows caption of its own.
    window.setTitleVisible(false);
    const bool demo = std::getenv("MAYO_DEMO") != nullptr;

    auto browser = std::make_shared<Browser>();
    ViewMode mode = ViewMode::List;

    struct HistoryItem {
        std::string path;
        std::string select;
    };
    std::vector<HistoryItem> back, forward;
    struct Clipboard {
        std::vector<std::string> paths;
        bool cut = false;
    } clipboard;
    std::map<std::string, std::vector<FileEntry>> listingCache;
    std::string searchQuery;
    std::string searchRoot;
    int searchGeneration = 0;

    // Tabs: each one keeps its own folder, selection and back/forward history.
    struct TabSession {
        std::string path;
        std::string select;
        std::vector<HistoryItem> back, forward;
    };
    std::vector<TabSession> tabs(1);
    int activeTab = 0;

    // Icons -------------------------------------------------------------------------------------
    std::function<void()> refreshIcons;
    std::function<void()> updateTabs;
    explorer::IconTheme icons(app, "Reversal", [&] {
        if (refreshIcons) refreshIcons();
    });
    explorer::setIconTheme(&icons);

    // The navigation pane (Home, Desktop, pinned folders, drives) draws from the Windows 11 icon
    // theme; file types above keep the Reversal artwork.
    explorer::IconTheme placeIcons(app, "Win11", [&] {
        if (refreshIcons) refreshIcons();
    });
    explorer::setPlaceIconTheme(&placeIcons);
    for (const char* name : {"user-home", "user-desktop", "user-trash", "folder", "folder-download",
                             "folder-documents", "folder-pictures", "folder-music", "folder-videos",
                             "folder-publicshare", "drive-harddisk", "network-workgroup"}) {
        placeIcons.prefetch(name, 24);
    }

    const std::string home = homeDirectory();

    std::function<void()> updateAfterPreview;
    PreviewCache previews(app, [&] {
        if (updateAfterPreview) updateAfterPreview();
    });
    browser->previews = &previews;

    // Views -------------------------------------------------------------------------------------
    auto iconView = std::make_shared<IconGridView>(browser);
    auto iconScroll = ScrollView(Element(iconView));
    iconView->setScroller(iconScroll.node().get());

    auto columns = std::make_shared<ListColumns>();
    auto listHeader = std::make_shared<ListHeaderView>(browser, columns);
    auto listRows = std::make_shared<ListRowsView>(browser, columns);
    auto listScroll = ScrollView(Element(listRows));
    listRows->setScroller(listScroll.node().get());
    listHeader->onColumnsResized = [&] {
        listRows->invalidate();
        prefs.set("list.modifiedWidth", columns->modified);
        prefs.set("list.typeWidth", columns->kind);
        prefs.set("list.sizeWidth", columns->size);
    };

    auto emptyLabel = Label("").font(TextStyle::Title3).tertiary().textAlign(TextAlign::Center);
    auto emptyDetail = Label("").secondary().textAlign(TextAlign::Center).maxWidth(380);
    auto empty = VStack({emptyLabel, emptyDetail}).spacing(6).align(Alignment::Center);
    empty.setHidden(true);

    auto navPane = std::make_shared<explorer::NavPaneView>(icons);
    auto tabStrip = std::make_shared<TabStripView>();
    auto addressBar = Custom<explorer::AddressBarView>();
    addressBar.height(30);

    auto backButton = Button(Icon::ArrowLeft).style(ButtonStyle::Borderless).tooltip("Back (Alt+Left)");
    auto forwardButton = Button(Icon::ArrowRight).style(ButtonStyle::Borderless).tooltip("Forward (Alt+Right)");
    auto addressRefresh = Button(Icon::Repeat).style(ButtonStyle::Borderless).tooltip("Refresh (F5)");
    auto searchField = SearchField("Search").width(210);
    auto viewControl = SegmentedControl({Icon::List, Icon::Grid}, 0).tooltip("Change your view");
    auto overflowMenu = Menu("", {}).icon(Icon::Ellipsis).borderless().tooltip("More");

    // Command bar -------------------------------------------------------------------------------
    auto newMenu = Menu("New", {});
    auto sortMenu = Menu("Sort", {});
    auto viewMenu = Menu("View", {});
    auto cutButton = Button(Icon::DocOnDoc, "Cut").style(ButtonStyle::Borderless);
    auto copyButton = Button(Icon::DocOnDoc, "Copy").style(ButtonStyle::Borderless);
    auto pasteButton = Button(Icon::Import, "Paste").style(ButtonStyle::Borderless);
    auto renameButton = Button(Icon::Pencil, "Rename").style(ButtonStyle::Borderless);
    auto deleteButton = Button(Icon::Trash, "Delete").style(ButtonStyle::Borderless);
    auto refreshButton = Button(Icon::Repeat, "Refresh").style(ButtonStyle::Borderless);
    auto emptyBinButton = Button("Empty Recycle Bin").style(ButtonStyle::Borderless);
    auto commandBar = HStack({Element(newMenu), Divider(), cutButton, copyButton, pasteButton, renameButton,
                              deleteButton, sortMenu, viewMenu, Spacer(), emptyBinButton, refreshButton,
                              overflowMenu})
                          .spacing(4)
                          .padding(Insets(6, 14));

    auto opSpinner = ProgressSpinner();
    auto opLabel = Label("").font(TextStyle::Subheadline).secondary();
    auto statusLabel = Label("").font(TextStyle::Subheadline).secondary();
    auto freeLabel = Label("").font(TextStyle::Subheadline).tertiary();
    auto statusBar = HStack({opSpinner, opLabel, statusLabel, Spacer(), freeLabel}).spacing(10).padding(Insets(0, 16));
    auto addressRow = HStack({backButton, forwardButton, addressRefresh, Element(addressBar), searchField, viewControl})
                          .spacing(6)
                          .padding(Insets(5, 12));

    updateTabs = [&] {
        std::vector<std::string> titles;
        titles.reserve(tabs.size());
        for (size_t i = 0; i < tabs.size(); ++i) {
            const std::string& path = static_cast<int>(i) == activeTab ? browser->path : tabs[i].path;
            titles.push_back(path.empty() ? "New tab" : displayName(path));
        }
        tabStrip->setTabs(std::move(titles), activeTab);
    };

    auto page = std::make_shared<ExplorerPage>();
    page->addressRow = addressRow.node();
    page->commandBar = commandBar.node();
    page->nav = navPane;
    page->listHeader = listHeader;
    page->listScroll = listScroll.node();
    page->gridScroll = iconScroll.node();
    page->empty = empty.node();
    page->status = statusBar.node();
    for (auto& w : {page->addressRow, page->commandBar, page->nav, page->listHeader, page->listScroll,
                    page->gridScroll, page->empty, page->status, page->menuAnchor}) {
        page->addChild(w);
    }
    window.setContent(Element(page));

    auto menu = std::make_shared<MenuView>(std::vector<MenuItem>{});
    auto quickLook = std::make_shared<QuickLookView>(browser);

    FileOps ops(app, [&](const std::string& message) {
        auto alert = std::make_shared<AlertView>("The operation can't be completed.", message,
                                                 std::vector<AlertButton>{{"OK", {}, ButtonStyle::Prominent}}, true);
        if (page->host()) alert->show(*page->host());
    });

    // Helpers -----------------------------------------------------------------------------------
    auto currentView = [&]() -> FileView* {
        return mode == ViewMode::List ? static_cast<FileView*>(listRows.get()) : static_cast<FileView*>(iconView.get());
    };
    auto focusView = [&] {
        if (FileView* v = currentView(); v && v->host()) v->host()->setFocus(v, false);
    };
    auto isRealFolder = [&] { return !browser->searching; };
    auto inTrash = [&] { return isInside(browser->path, trashFilesDirectory()); };

    refreshIcons = [&] {
        if (auto* v = currentView()) v->invalidate();
        listHeader->invalidate();
        navPane->invalidate();
        addressBar->invalidate();
    };

    browser->listing = [&](const std::string& folder) -> const std::vector<FileEntry>& {
        auto it = listingCache.find(folder);
        if (it != listingCache.end()) return it->second;
        auto entries = listDirectory(folder, browser->showHidden);
        sortEntries(entries, browser->sort);
        return listingCache.emplace(folder, std::move(entries)).first->second;
    };

    // Status, chrome, listing --------------------------------------------------------------------
    std::function<void()> updateStatus, updateChrome, refreshViews, reload, refreshCommandBar;
    std::string listError;

    auto updateEmptyState = [&] {
        const bool none = browser->entries.empty();
        empty.setHidden(!none);
        if (!none) return;
        if (!listError.empty()) {
            emptyLabel.setText("Can't open this folder");
            emptyDetail.setText("You may not have permission to see its contents.");
        } else if (browser->searching) {
            emptyLabel.setText("No items match your search");
            emptyDetail.setText("Try a different name below “" + displayName(searchRoot) + "”.");
        } else if (inTrash()) {
            emptyLabel.setText("Recycle Bin is empty");
            emptyDetail.setText("");
        } else {
            emptyLabel.setText("This folder is empty");
            emptyDetail.setText("");
        }
    };

    updateStatus = [&] {
        Browser& b = *browser;
        const size_t n = b.entries.size();
        std::string text;
        if (b.searching) {
            text = (n == 1 ? "1 item" : std::to_string(n) + " items");
        } else if (!b.selection.empty()) {
            text = std::to_string(b.selection.size()) + " of " + std::to_string(n) + " selected";
        } else {
            text = itemCount(n);
        }
        statusLabel.setText(text);
        if (auto free = availableSpace(isRealFolder() ? b.path : home)) freeLabel.setText(formatSize(*free) + " free");
        else freeLabel.setText("");
        const bool busy = ops.busy();
        opSpinner.setHidden(!busy);
        opLabel.setText(busy ? ops.status() : std::string());
        emptyBinButton.setHidden(!inTrash() || b.searching);
        emptyBinButton.setDisabled(b.entries.empty());
        cutButton.setDisabled(b.selection.empty());
        copyButton.setDisabled(b.selection.empty());
        deleteButton.setDisabled(b.selection.empty());
        renameButton.setDisabled(b.selection.size() != 1 || inTrash());
        pasteButton.setDisabled(!isRealFolder() || inTrash());
        addressBar->invalidate();
        navPane->invalidate();
        if (refreshCommandBar) refreshCommandBar();
    };

    updateChrome = [&] {
        const std::string name = browser->searching ? "Search results" : displayName(browser->path);
        window.setTitle(browser->searching ? "Search - File Explorer" : name + " - File Explorer");
        addressBar->setPath(browser->path);
        navPane->setSelection(browser->path);
        backButton.setDisabled(back.empty());
        forwardButton.setDisabled(forward.empty());
        if (activeTab >= 0 && activeTab < static_cast<int>(tabs.size()) && !browser->searching) {
            tabs[activeTab].path = browser->path;
        }
        if (updateTabs) updateTabs();
    };

    refreshViews = [&] {
        iconView->reload();
        listRows->reload();
        updateStatus();
    };

    reload = [&] {
        listingCache.clear();
        if (browser->searching) {
            updateStatus();
            return;
        }
        listError.clear();
        auto entries = listDirectory(browser->path, browser->showHidden, &listError);
        sortEntries(entries, browser->sort);
        browser->entries = std::move(entries);
        std::erase_if(browser->selection, [](const std::string& p) {
            std::error_code ec;
            return !fs::exists(fs::symlink_status(p, ec));
        });
        std::erase_if(browser->cut, [](const std::string& p) {
            std::error_code ec;
            return !fs::exists(fs::symlink_status(p, ec));
        });
        refreshViews();
        updateEmptyState();
    };

    FolderWatcher watcher(app, [&] { reload(); });
    Searcher searcher(app);
    ops.onChanged = [&] { updateStatus(); };
    updateAfterPreview = [&] {
        if (auto* v = currentView()) v->invalidate();
        quickLook->invalidate();
    };

    auto revealLater = [&](const std::string& path) {
        app.post([&, path] {
            if (auto* v = currentView()) v->reveal(path, false);
        });
    };

    // Navigation ---------------------------------------------------------------------------------
    std::function<void(const std::string&, const std::string&, bool)> navigateTo;
    navigateTo = [&](const std::string& rawPath, const std::string& select, bool recordHistory) {
        std::string path = expandUser(rawPath);
        if (path.empty()) return;
        std::error_code ec;
        if (!fs::is_directory(path, ec)) {
            if (fs::exists(path, ec)) {  // a file: show it selected in its folder
                navigateTo(parentPath(path), path, recordHistory);
                return;
            }
            if (page->host()) {
                auto alert = std::make_shared<AlertView>("This folder can't be found.", path,
                                                         std::vector<AlertButton>{{"OK", {}, ButtonStyle::Prominent}},
                                                         true);
                alert->show(*page->host());
            }
            return;
        }
        if (browser->searching) {
            searcher.cancel();
            browser->searching = false;
            searchQuery.clear();
            searchField.setText("");
        }
        const bool changed = path != browser->path;
        if (changed && recordHistory && !browser->path.empty()) {
            back.push_back({browser->path, browser->lead});
            forward.clear();
        }
        if (changed) {
            browser->path = path;
            prefs.set("lastFolder", path);
            previews.cancelPending();
            watcher.watch(path);
            listRows->collapseAll();
            iconScroll.scrollTo({0, 0}, false);
            listScroll.scrollTo({0, 0}, false);
            browser->cut.clear();
        }
        browser->selection.clear();
        browser->lead = browser->anchor = {};
        reload();
        if (!select.empty()) {
            browser->select(select, false);
            revealLater(select);
        }
        focusView();
        browser->notifySelection();
        updateChrome();
        updateEmptyState();
    };
    browser->navigate = [&](const std::string& folder, const std::string& select) { navigateTo(folder, select, true); };

    auto goBack = [&] {
        if (back.empty()) return;
        forward.push_back({browser->path, browser->lead});
        HistoryItem h = back.back();
        back.pop_back();
        navigateTo(h.path, h.select, false);
    };
    auto goForward = [&] {
        if (forward.empty()) return;
        back.push_back({browser->path, browser->lead});
        HistoryItem h = forward.back();
        forward.pop_back();
        navigateTo(h.path, h.select, false);
    };
    auto goUp = [&] {
        if (browser->searching) return;
        const std::string parent = parentPath(browser->path);
        if (parent != browser->path) navigateTo(parent, browser->path, true);
    };

    // Tabs ----------------------------------------------------------------------------------------
    auto storeActiveTab = [&] {
        if (activeTab < 0 || activeTab >= static_cast<int>(tabs.size())) return;
        tabs[activeTab].path = browser->path;
        tabs[activeTab].select = browser->lead;
        tabs[activeTab].back = back;
        tabs[activeTab].forward = forward;
    };
    auto switchToTab = [&](int index) {
        if (index < 0 || index >= static_cast<int>(tabs.size()) || index == activeTab) return;
        storeActiveTab();
        activeTab = index;
        back = tabs[index].back;
        forward = tabs[index].forward;
        navigateTo(tabs[index].path, tabs[index].select, false);
        updateTabs();
    };
    auto newTab = [&](const std::string& path) {
        storeActiveTab();
        TabSession tab;
        tab.path = path.empty() ? home : path;
        tabs.push_back(std::move(tab));
        activeTab = static_cast<int>(tabs.size()) - 1;
        back.clear();
        forward.clear();
        navigateTo(tabs[activeTab].path, {}, false);
        updateTabs();
    };
    auto closeTab = [&](int index) {
        if (index < 0 || index >= static_cast<int>(tabs.size())) return;
        if (tabs.size() == 1) {
            window.close();
            return;
        }
        if (index == activeTab) {
            tabs.erase(tabs.begin() + index);
            const int next = std::min(index, static_cast<int>(tabs.size()) - 1);
            activeTab = -1;  // the closed tab's state must not be stored back
            switchToTab(next);
        } else {
            if (index < activeTab) --activeTab;
            tabs.erase(tabs.begin() + index);
            updateTabs();
        }
    };
    tabStrip->onSelect = [&](int index) { switchToTab(index); };
    tabStrip->onClose = [&](int index) { closeTab(index); };
    tabStrip->onNew = [&] { newTab(home); };
    tabStrip->onMinimize = [&] { window.minimize(); };
    tabStrip->onMaximize = [&] { window.toggleMaximize(); };
    tabStrip->onWindowClose = [&] { window.close(); };
    tabStrip->isMaximized = [&] { return window.isMaximized(); };
    tabStrip->beginMove = [&] { return window.beginWindowMove(); };
    tabStrip->onDragArea = [&](Rect r) {
        if (r.width > 8) window.setDragRegions({r});
        else window.setDragRegions({});
    };

    std::function<void()> setMode;
    setMode = [&] {
        const bool list = mode == ViewMode::List;
        listHeader->setHidden(!list);
        listScroll.setHidden(!list);
        iconScroll.setHidden(list);
        page->invalidateLayout();
        viewControl->setSelected(list ? 0 : 1);
        listRows->invalidate();
        iconView->invalidateLayout();
        focusView();
        updateEmptyState();
    };

    auto setView = [&](ViewMode m) {
        if (m == mode) return;
        mode = m;
        prefs.set("view", m == ViewMode::List ? "details" : "largeIcons");
        setMode();
        updateStatus();
    };

    // Opening and file actions --------------------------------------------------------------------
    std::function<void(const FileEntry&)> openEntry;
    openEntry = [&](const FileEntry& e) {
        if (e.isDir) {
            navigateTo(e.path, {}, true);
        } else if (isInTrash(e.path)) {
            if (page->host()) {
                auto alert = std::make_shared<AlertView>(
                    "This item is in the Recycle Bin.",
                    "To use “" + e.name + "”, restore it to its original location first.",
                    std::vector<AlertButton>{{"OK", {}, ButtonStyle::Prominent}}, true);
                alert->show(*page->host());
            }
        } else if (!demo) {
            openWithDefaultApp(e.path);
        }
    };
    browser->open = openEntry;

    auto openSelection = [&] {
        auto paths = browser->selectedPaths();
        for (const auto& p : paths) {
            if (auto e = statEntry(p)) {
                openEntry(*e);
                if (e->isDir) break;
            }
        }
    };

    auto selectAfterOp = [&](const std::vector<std::string>& paths) {
        reload();
        browser->selection.clear();
        for (const auto& p : paths) {
            if (parentPath(p) == browser->path) browser->selection.insert(p);
        }
        browser->lead = browser->anchor = paths.empty() ? std::string() : paths.front();
        browser->notifySelection();
        if (!paths.empty()) revealLater(paths.front());
    };

    auto copySelection = [&](bool cut) {
        auto paths = browser->selectedPaths();
        if (paths.empty()) return;
        clipboard = {paths, cut};
        browser->cut = cut ? std::set<std::string>(paths.begin(), paths.end()) : std::set<std::string>{};
        std::string text;
        for (const auto& p : paths) text += (text.empty() ? "" : "\n") + p;
        if (auto* h = page->host()) h->setClipboardText(text);
        if (auto* v = currentView()) v->invalidate();
        updateStatus();
    };

    auto copyPath = [&] {
        auto paths = browser->selectedPaths();
        if (paths.empty() && isRealFolder()) paths.push_back(browser->path);
        std::string text;
        for (const auto& p : paths) text += (text.empty() ? "" : "\n") + p;
        if (auto* h = page->host()) h->setClipboardText(text);
    };

    auto paste = [&] {
        if (!isRealFolder() || inTrash()) return;
        std::vector<std::string> sources = clipboard.paths;
        bool cut = clipboard.cut;
        if (sources.empty()) {
            // Paths copied by other programs (one per line, or file:// URIs).
            std::stringstream ss(page->host() ? page->host()->clipboardText() : std::string());
            std::string line;
            while (std::getline(ss, line)) {
                line = expandUser(line);
                std::error_code ec;
                if (!line.empty() && line[0] == '/' && fs::exists(line, ec)) sources.push_back(line);
            }
            cut = false;
        }
        if (sources.empty()) return;
        auto done = [&](std::vector<std::string> created) { selectAfterOp(created); };
        if (cut) {
            ops.move(sources, browser->path, done);
            clipboard = {};
            browser->cut.clear();
        } else {
            ops.copy(sources, browser->path, done);
        }
        updateStatus();
    };

    auto duplicate = [&] {
        auto paths = browser->selectedPaths();
        if (paths.empty() || !isRealFolder() || inTrash()) return;
        ops.copy(paths, browser->path, [&](std::vector<std::string> created) { selectAfterOp(created); });
    };

    auto renameSelected = [&] {
        if (browser->selection.size() != 1 || inTrash()) return;
        if (auto* v = currentView()) {
            v->beginRename(*browser->selection.begin());
        }
    };
    browser->renameSelection = renameSelected;
    browser->rename = [&](const std::string& path, const std::string& newName) {
        const std::string renamed = ops.rename(path, newName);
        if (renamed.empty()) return;
        if (browser->searching) {
            for (auto& e : browser->entries) {
                if (e.path == path) {
                    if (auto st = statEntry(renamed)) e = *st;
                }
            }
            browser->select(renamed);
            refreshViews();
            return;
        }
        reload();
        browser->select(renamed);
        revealLater(renamed);
        updateStatus();
    };

    auto newFolder = [&] {
        if (!isRealFolder() || inTrash()) return;
        const std::string created = ops.newFolder(browser->path);
        if (created.empty()) return;
        reload();
        browser->select(created);
        app.post([&, created] {
            if (browser->isSelected(created)) renameSelected();
        });
    };

    auto newTextDocument = [&] {
        if (!isRealFolder() || inTrash()) return;
        const std::string name = uniqueName(browser->path, "New text document.txt");
        const std::string path = (fs::path(browser->path) / name).string();
        std::ofstream out(path);
        if (!out) return;
        out.close();
        reload();
        browser->select(path);
        revealLater(path);
    };

    std::function<void()> deleteSelected, restoreSelected, emptyRecycleBin;
    deleteSelected = [&] {
        auto paths = browser->selectedPaths();
        if (paths.empty()) return;
        if (inTrash()) {
            const std::string what = paths.size() == 1
                                         ? "“" + fs::path(paths[0]).filename().string() + "”"
                                         : "these " + std::to_string(paths.size()) + " items";
            auto alert = std::make_shared<AlertView>(
                "Are you sure you want to permanently delete " + what + "?", "This action can't be undone.",
                std::vector<AlertButton>{
                    {"Cancel", {}},
                    {"Delete", [&, paths] { ops.deleteImmediately(paths, [&](auto) { reload(); }); },
                     ButtonStyle::Destructive}},
                true);
            if (page->host()) alert->show(*page->host());
            return;
        }
        ops.trash(paths, [&](auto) {
            reload();
            updateStatus();
        });
    };

    restoreSelected = [&] {
        auto paths = browser->selectedPaths();
        if (!paths.empty()) ops.putBack(paths, [&](auto) { reload(); });
    };

    emptyRecycleBin = [&] {
        auto alert = std::make_shared<AlertView>(
            "Are you sure you want to permanently delete everything in the Recycle Bin?",
            "This action can't be undone.",
            std::vector<AlertButton>{{"Cancel", {}},
                                     {"Empty Recycle Bin", [&] { ops.emptyTrash([&](auto) { reload(); }); },
                                      ButtonStyle::Destructive}},
            true);
        if (page->host()) alert->show(*page->host());
    };

    browser->drop = [&](const std::vector<std::string>& paths, const std::string& folder, bool copy) {
        auto done = [&](std::vector<std::string> results) {
            if (!browser->searching) selectAfterOp(results);
        };
        if (isInside(folder, trashFilesDirectory())) {
            ops.trash(paths, [&](auto) { reload(); });
        } else if (copy) {
            ops.copy(paths, folder, done);
        } else {
            ops.move(paths, folder, done);
        }
    };

    window.onFilesDropped([&](const std::vector<std::string>& paths) {
        if (isRealFolder() && !inTrash()) ops.copy(paths, browser->path, [&](auto c) { selectAfterOp(c); });
    });

    auto openTerminalHere = [&] {
        auto paths = browser->selectedPaths();
        std::string folder = isRealFolder() ? browser->path : home;
        if (paths.size() == 1) {
            if (auto e = statEntry(paths.front()); e && e->isDir) folder = e->path;
        }
        if (!demo) openTerminal(folder);
    };

    auto toggleHidden = [&] {
        browser->showHidden = !browser->showHidden;
        prefs.set("showHidden", browser->showHidden);
        reload();
        refreshCommandBar();
    };

    auto selectAll = [&] {
        for (const auto& e : browser->entries) browser->selection.insert(e.path);
        browser->notifySelection();
    };

    auto undo = [&] {
        if (!ops.canUndo()) return;
        ops.undo([&](std::vector<std::string> restored) { selectAfterOp(restored); });
    };

    auto showProperties = [&] {
        auto paths = browser->selectedPaths();
        const std::string path =
            paths.size() == 1 ? paths.front() : (paths.empty() && isRealFolder() ? browser->path : std::string());
        auto st = path.empty() ? std::nullopt : statEntry(path);
        if (!st || !page->host()) return;
        const FileEntry e = *st;
        auto sizeValue = Label(e.isDir ? "Calculating…" : formatSize(e.size) + " (" + std::to_string(e.size) + " bytes)");
        auto row = [](const std::string& key, const Element& value) {
            return HStack({Label(key + ":").secondary().textAlign(TextAlign::Trailing).width(96), value}).spacing(10);
        };
        auto icon = Canvas([e](Painter& p, const Rect& r) { drawFileIcon(p, r, e); });
        icon.frame(52, 52);
        std::vector<Element> rows{
            HStack({icon, VStack({Label(e.name).font(TextStyle::Headline).lineLimit(2).maxWidth(260),
                                  Label(kindDescription(e)).secondary()})
                               .spacing(2)})
                .spacing(14),
            Divider(),
            row("Type", Label(kindDescription(e))),
            row("Location", Label(parentPath(e.path)).lineLimit(3).maxWidth(240)),
            row("Size", sizeValue),
            row("Modified", Label(formatDate(e.modified))),
        };
        if (e.created > 0) rows.push_back(row("Created", Label(formatDate(e.created))));
        rows.push_back(row("Permissions", Label(formatPermissions(e.mode, e.isDir))));
        if (isInTrash(e.path)) {
            if (auto original = trashOriginalPath(e.path)) {
                rows.push_back(row("Restore to", Label(parentPath(*original)).maxWidth(240)));
            }
        }
        auto panel = std::make_shared<CenteredPanel>(Material::Popover);
        panel->setPadding(Insets(20));
        auto stack = VStack(rows).spacing(9);
        stack.width(380);
        panel->addChild(stack.node());
        if (e.isDir) {
            std::weak_ptr<Widget> weak = panel;
            ops.folderSize(e.path, [weak, sizeValue](std::uintmax_t bytes, size_t items) mutable {
                if (!weak.lock()) return;
                sizeValue.setText(formatSize(bytes) + " for " + itemCount(items));
            });
        }
        panel->present(*page->host());
    };

    // Preview (Space) ----------------------------------------------------------------------------
    auto quickLookEntry = [&]() -> std::optional<FileEntry> {
        auto paths = browser->selectedPaths();
        const std::string p = !browser->lead.empty() && browser->isSelected(browser->lead) ? browser->lead
                              : paths.empty()                                            ? std::string()
                                                                                         : paths.front();
        if (p.empty()) return std::nullopt;
        return statEntry(p);
    };
    browser->quickLook = [&] {
        if (quickLook->isShown()) {
            quickLook->dismiss();
            return;
        }
        auto e = quickLookEntry();
        if (!e || !page->host()) return;
        quickLook->setEntry(*e);
        quickLook->present(*page->host());
    };
    quickLook->onArrow = [&](Key key) {
        if (auto* v = currentView()) v->onKeyDown(KeyEvent{key});
    };
    quickLook->onOpen = [&](const FileEntry& e) {
        quickLook->dismiss();
        openEntry(e);
    };
    quickLook->setOnDismiss([&] {
        app.post([&] { focusView(); });
    });

    browser->selectionChanged = [&] {
        updateStatus();
        if (quickLook->isShown()) {
            if (auto e = quickLookEntry()) quickLook->setEntry(*e);
        }
        if (auto* v = currentView()) v->invalidate();
    };

    browser->sortChanged = [&] {
        constexpr const char* kSortNames[] = {"name", "modified", "size", "kind"};
        prefs.set("sortBy", kSortNames[static_cast<int>(browser->sort.key)]);
        prefs.set("sortAscending", browser->sort.ascending);
        prefs.set("foldersOnTop", browser->sort.foldersFirst);
        if (browser->searching) {
            sortEntries(browser->entries, browser->sort);
            refreshViews();
        } else {
            reload();
        }
        refreshCommandBar();
    };

    browser->resizeIcons = [&](float size) {
        browser->iconSize = std::clamp(std::round(size), 32.0f, 256.0f);
        prefs.set("iconSize", browser->iconSize);
        iconView->reload();
    };
    iconView->invalidate();

    // Search -------------------------------------------------------------------------------------
    auto startSearch = [&](const std::string& q) {
        searchQuery = q;
        if (q.empty()) {
            if (!browser->searching) return;
            searcher.cancel();
            browser->searching = false;
            reload();
            updateEmptyState();
            updateChrome();
            return;
        }
        if (!browser->searching) searchRoot = browser->path;
        browser->searching = true;
        browser->entries.clear();
        browser->selection.clear();
        browser->lead.clear();
        refreshViews();
        updateChrome();
        searcher.start(searchRoot, q, browser->showHidden,
                       [&](std::vector<FileEntry> batch) {
                           for (auto& e : batch) browser->entries.push_back(std::move(e));
                           sortEntries(browser->entries, browser->sort);
                           refreshViews();
                           updateEmptyState();
                       },
                       [&] {
                           updateEmptyState();
                           updateStatus();
                       });
        updateEmptyState();
    };
    searchField.onChange([&](const std::string& q) {
        const int gen = ++searchGeneration;
        app.after(q.empty() ? 0.0 : 0.25, [&, gen, q] {
            if (gen == searchGeneration) startSearch(q);
        });
    });
    searchField.onSubmit([&](const std::string&) { focusView(); });

    // Settings window (Ctrl+,) --------------------------------------------------------------------
    Window* settingsWindow = nullptr;
    std::function<void()> openSettings = [&] {
        if (settingsWindow) {
            settingsWindow->raise();
            return;
        }
        auto& w = app.createWindow({.title = "File Explorer Settings",
                                    .width = 560,
                                    .height = 560,
                                    .minWidth = 480,
                                    .minHeight = 380});
        auto hidden = Toggle("", browser->showHidden).onChange([&](bool on) {
            if (on != browser->showHidden) toggleHidden();
        });
        auto foldersOnTop = Toggle("", browser->sort.foldersFirst).onChange([&](bool on) {
            if (on == browser->sort.foldersFirst) return;
            browser->sort.foldersFirst = on;
            browser->sortChanged();
        });
        auto showStatus = Toggle("", statusBar->isVisible()).onChange([&](bool on) {
            statusBar.setHidden(!on);
            prefs.set("showStatusBar", on);
            page->invalidateLayout();
        });
        auto form = Form({AppearanceSettings(app),
                          FormSection("General", {FormRow("Show hidden items", hidden, "Ctrl+H"),
                                                  FormRow("Sort folders before files", foldersOnTop)}),
                          FormSection("Window", {FormRow("Show status bar", showStatus)},
                                      "Icons come from the Reversal icon theme when it is installed.")});
        w.setContent(ScrollView(VStack({form}).padding(Insets(12, 24, 24, 24))));
        w.onKey([&w](const KeyEvent& e) {
            if (e.key == Key::Escape || (e.primary() && e.key == Key::W)) {
                w.close();
                return true;
            }
            return false;
        });
        w.onClosed([&] { settingsWindow = nullptr; });
        settingsWindow = &w;
    };

    // Menus --------------------------------------------------------------------------------------
    auto sortItems = [&]() {
        std::vector<MenuItem> items;
        const std::pair<SortKey, const char*> keys[] = {
            {SortKey::Name, "Name"},
            {SortKey::Modified, "Date modified"},
            {SortKey::Kind, "Type"},
            {SortKey::Size, "Size"},
        };
        for (auto [key, title] : keys) {
            items.push_back(MenuItem(std::string("Sort by ") + title, [&, key] {
                                if (browser->sort.key == key) {
                                    browser->sort.ascending = !browser->sort.ascending;
                                } else {
                                    browser->sort.key = key;
                                    browser->sort.ascending = key == SortKey::Name || key == SortKey::Kind;
                                }
                                browser->sortChanged();
                            }).setChecked(browser->sort.key == key));
        }
        items.push_back(MenuItem::separator());
        items.push_back(MenuItem("Ascending", [&] {
                            browser->sort.ascending = true;
                            browser->sortChanged();
                        }).setChecked(browser->sort.ascending));
        items.push_back(MenuItem("Descending", [&] {
                            browser->sort.ascending = false;
                            browser->sortChanged();
                        }).setChecked(!browser->sort.ascending));
        items.push_back(MenuItem::separator());
        items.push_back(MenuItem("Folders before files", [&] {
                            browser->sort.foldersFirst = !browser->sort.foldersFirst;
                            browser->sortChanged();
                        }).setChecked(browser->sort.foldersFirst));
        return items;
    };

    auto viewItems = [&]() {
        std::vector<MenuItem> items;
        items.push_back(MenuItem("Details", [&] { setView(ViewMode::List); }).setChecked(mode == ViewMode::List));
        items.push_back(MenuItem("Large icons", [&] { setView(ViewMode::Icons); })
                            .setChecked(mode == ViewMode::Icons));
        items.push_back(MenuItem::separator());
        items.push_back(MenuItem("Show hidden items", toggleHidden)
                            .setChecked(browser->showHidden)
                            .withShortcut("Ctrl+H"));
        items.push_back(MenuItem("Refresh", reload).withShortcut("F5"));
        return items;
    };

    auto backgroundItems = [&]() {
        std::vector<MenuItem> items;
        const bool editable = isRealFolder() && !inTrash();
        items.push_back(MenuItem("New folder", newFolder).withIcon(Icon::FolderPlus).withShortcut("Ctrl+Shift+N")
                            .disabled(!editable));
        items.push_back(MenuItem("New text document", newTextDocument).disabled(!editable));
        items.push_back(MenuItem::separator());
        const size_t clip = clipboard.paths.size();
        items.push_back(MenuItem(clip > 1 ? "Paste " + std::to_string(clip) + " items" : "Paste", paste)
                            .withShortcut("Ctrl+V")
                            .disabled(!editable || clip == 0));
        items.push_back(MenuItem::separator());
        for (auto& it : viewItems()) items.push_back(std::move(it));
        items.push_back(MenuItem::separator());
        for (auto& it : sortItems()) items.push_back(std::move(it));
        items.push_back(MenuItem::separator());
        items.push_back(MenuItem("Open in Terminal", openTerminalHere).withIcon(Icon::Terminal));
        items.push_back(MenuItem("Properties", showProperties).withIcon(Icon::Info).disabled(!isRealFolder()));
        if (inTrash()) {
            items.push_back(MenuItem::separator());
            items.push_back(MenuItem("Empty Recycle Bin", emptyRecycleBin).asDestructive());
        }
        return items;
    };

    auto itemItems = [&]() {
        std::vector<MenuItem> items;
        auto paths = browser->selectedPaths();
        const bool single = paths.size() == 1;
        const bool trashed = !paths.empty() && isInTrash(paths.front());
        items.push_back(MenuItem("Open", openSelection).withShortcut("Enter"));
        if (trashed) items.push_back(MenuItem("Restore", restoreSelected));
        items.push_back(MenuItem::separator());
        items.push_back(MenuItem(single ? "Preview “" + fs::path(paths.front()).filename().string() + "”" : "Preview",
                                 [&] { browser->quickLook(); })
                            .withShortcut("Space"));
        items.push_back(MenuItem(single ? "Rename" : "Rename", renameSelected)
                            .withIcon(Icon::Pencil)
                            .withShortcut("F2")
                            .disabled(!single || trashed));
        items.push_back(MenuItem::separator());
        items.push_back(MenuItem("Cut", [&] { copySelection(true); }).withShortcut("Ctrl+X").disabled(trashed));
        items.push_back(MenuItem("Copy", [&] { copySelection(false); }).withShortcut("Ctrl+C"));
        items.push_back(MenuItem("Copy as path", copyPath).withShortcut("Ctrl+Shift+C"));
        items.push_back(MenuItem("Duplicate", duplicate).withShortcut("Ctrl+D").disabled(trashed));
        items.push_back(MenuItem::separator());
        items.push_back(MenuItem("Open in Terminal", openTerminalHere).withIcon(Icon::Terminal));
        items.push_back(MenuItem("Properties", showProperties).withIcon(Icon::Info).withShortcut("Alt+Enter"));
        items.push_back(MenuItem::separator());
        items.push_back(MenuItem(trashed ? "Delete permanently…" : "Delete", deleteSelected)
                            .withIcon(Icon::Trash)
                            .withShortcut("Delete")
                            .asDestructive());
        return items;
    };

    browser->contextMenu = [&](Widget& /*from*/, Point at, bool onItem) {
        menu->setItems(onItem ? itemItems() : backgroundItems());
        menu->setGap(2);
        page->menuAnchor->arrange({at.x, at.y, 1, 1});
        menu->showFrom(*page->menuAnchor);
        if (auto* h = page->host()) h->setFocus(menu.get(), false);
    };
    menu->setOnDismiss([&] {
        app.post([&] {
            if (!quickLook->isShown()) focusView();
        });
    });

    refreshCommandBar = [&] {
        const bool editable = isRealFolder() && !inTrash();
        newMenu.setItems({
            MenuItem("Folder", newFolder).withIcon(Icon::FolderPlus).withShortcut("Ctrl+Shift+N").disabled(!editable),
            MenuItem("Text document", newTextDocument).disabled(!editable),
            MenuItem::separator(),
            MenuItem("Terminal", openTerminalHere).withIcon(Icon::Terminal),
        });
        sortMenu.setItems(sortItems());
        viewMenu.setItems(viewItems());
        std::vector<MenuItem> overflow{
            MenuItem(ops.undoTitle(), undo).withShortcut("Ctrl+Z").disabled(!ops.canUndo()),
            MenuItem::separator(),
            MenuItem("Select all", selectAll).withShortcut("Ctrl+A"),
            MenuItem("Copy as path", copyPath).withShortcut("Ctrl+Shift+C"),
            MenuItem("Open in Terminal", openTerminalHere).withIcon(Icon::Terminal),
            MenuItem::separator(),
            MenuItem("Properties", showProperties).withIcon(Icon::Info).withShortcut("Alt+Enter"),
            MenuItem("Settings", openSettings).withIcon(Icon::Gear).withShortcut("Ctrl+,"),
        };
        overflowMenu.setItems(std::move(overflow));
        emptyBinButton.setHidden(!inTrash() || browser->searching);
        emptyBinButton.setDisabled(browser->entries.empty());
    };

    // Navigation pane ----------------------------------------------------------------------------
    std::function<void()> rebuildNav = [&] {
        struct Place {
            const char* key;
            const char* fallback;
            const char* title;
            const char* theme;
            Icon glyph;
        };
        static constexpr Place kPlaces[] = {
            {"DESKTOP", "Desktop", "Desktop", "user-desktop", Icon::Display},
            {"DOWNLOAD", "Downloads", "Downloads", "folder-download", Icon::ArrowDownCircle},
            {"DOCUMENTS", "Documents", "Documents", "folder-documents", Icon::Document},
            {"PICTURES", "Pictures", "Pictures", "folder-pictures", Icon::Photo},
            {"MUSIC", "Music", "Music", "folder-music", Icon::MusicNote},
            {"VIDEOS", "Videos", "Videos", "folder-videos", Icon::Film},
        };
        std::vector<explorer::NavEntry> items;
        items.push_back({"", "Quick access", "", Icon::None, true});
        items.push_back({home, "Home", "user-home", Icon::House});
        for (const auto& p : kPlaces) {
            const std::string path = userDirectory(p.key, p.fallback);
            std::error_code ec;
            if (!path.empty() && fs::is_directory(path, ec)) {
                items.push_back({path, p.title, p.theme, p.glyph});
            }
        }
        items.push_back({"", "This PC", "", Icon::None, true, true});
        items.push_back({"/", "Local Disk (/)", "drive-harddisk", Icon::HardDrive});
        for (const auto& v : mountedVolumes()) {
            items.push_back({v.mountPoint, v.name, "drive-harddisk", Icon::HardDrive});
        }
        items.push_back({"", "Other", "", Icon::None, true, true});
        items.push_back({trashFilesDirectory(), "Recycle Bin", "user-trash", Icon::Trash});
        navPane->setItems(std::move(items));
        navPane->setSelection(browser->path);
    };
    navPane->onSelect = [&](const std::string& path) {
        std::error_code ec;
        if (path == trashFilesDirectory()) fs::create_directories(path, ec);
        navigateTo(path, {}, true);
    };
    navPane->dropHighlight = [&] { return browser->dropHover; };

    // Toolbar and command bar wiring --------------------------------------------------------------
    backButton.onClick(goBack);
    forwardButton.onClick(goForward);
    addressRefresh.onClick([&] { reload(); });
    viewControl.onChange([&](int i) { setView(i == 0 ? ViewMode::List : ViewMode::Icons); });
    addressBar->onNavigate = [&](const std::string& path) { navigateTo(path, {}, true); };
    addressBar->onEditFinished = [&] { focusView(); };
    cutButton.onClick([&] { copySelection(true); });
    copyButton.onClick([&] { copySelection(false); });
    pasteButton.onClick(paste);
    renameButton.onClick(renameSelected);
    deleteButton.onClick(deleteSelected);
    refreshButton.onClick([&] { reload(); });
    emptyBinButton.onClick([&] { emptyRecycleBin(); });

    window.setToolbar(Toolbar({Element(tabStrip)}));

    window.onKey([&](const KeyEvent& e) {
        const bool ctrl = e.primary();
        const bool shift = e.shift();
        if (e.alt() && !ctrl) {
            if (e.key == Key::Left) return goBack(), true;
            if (e.key == Key::Right) return goForward(), true;
            if (e.key == Key::Up) return goUp(), true;
            if (e.key == Key::Enter) return showProperties(), true;
        }
        if (ctrl && shift) {
            if (e.key == Key::N) return newFolder(), true;
            if (e.key == Key::C) return copyPath(), true;
            if (e.key == Key::Delete) return emptyRecycleBin(), true;
            if (e.key == Key::Tab) {
                if (!tabs.empty()) switchToTab((activeTab - 1 + static_cast<int>(tabs.size())) % static_cast<int>(tabs.size()));
                return true;
            }
        }
        if (ctrl && !shift) {
            switch (e.key) {
                case Key::L: addressBar->beginEdit(); return true;
                case Key::F:
                    if (auto* h = page->host()) {
                        h->setFocus(searchField.node().get(), true);
                        searchField->selectAll();
                    }
                    return true;
                case Key::C: copySelection(false); return true;
                case Key::X: copySelection(true); return true;
                case Key::V: paste(); return true;
                case Key::A: selectAll(); return true;
                case Key::Z: undo(); return true;
                case Key::D: duplicate(); return true;
                case Key::H: toggleHidden(); return true;
                case Key::R: reload(); return true;
                case Key::T: newTab(home); return true;
                case Key::W: closeTab(activeTab); return true;
                case Key::Tab:
                    if (!tabs.empty()) switchToTab((activeTab + 1) % static_cast<int>(tabs.size()));
                    return true;
                case Key::Num1: case Key::Num2: case Key::Num3: case Key::Num4:
                case Key::Num5: case Key::Num6: case Key::Num7: case Key::Num8: {
                    const int index = static_cast<int>(e.key) - static_cast<int>(Key::Num1);
                    if (index < static_cast<int>(tabs.size())) switchToTab(index);
                    return true;
                }
                case Key::Num9:
                    if (!tabs.empty()) switchToTab(static_cast<int>(tabs.size()) - 1);
                    return true;
                case Key::Comma: openSettings(); return true;
                default: break;
            }
        }
        if (!ctrl && !e.alt()) {
            switch (e.key) {
                case Key::Delete: deleteSelected(); return true;
                case Key::F2: renameSelected(); return true;
                case Key::F5: reload(); return true;
                case Key::Backspace: goUp(); return true;
                case Key::Space: browser->quickLook(); return true;
                case Key::Enter: openSelection(); return true;
                case Key::Escape:
                    if (browser->searching) {
                        searchField.setText("");
                        startSearch("");
                        return true;
                    }
                    if (!browser->selection.empty()) browser->select({});
                    return true;
                default: break;
            }
        }
        return false;
    });

    // Restore the last session's choices -----------------------------------------------------------
    browser->showHidden = prefs.getBool("showHidden", false);
    {
        const std::string by = prefs.getString("sortBy", "name");
        browser->sort.key = by == "modified" ? SortKey::Modified : by == "size" ? SortKey::Size
                            : by == "kind"   ? SortKey::Kind
                                             : SortKey::Name;
        browser->sort.ascending = prefs.getBool("sortAscending", true);
        browser->sort.foldersFirst = prefs.getBool("foldersOnTop", true);
    }
    browser->iconSize = std::clamp(std::round(prefs.getFloat("iconSize", 96)), 32.0f, 256.0f);
    columns->modified = std::clamp(prefs.getFloat("list.modifiedWidth", columns->modified), 50.0f, 400.0f);
    columns->kind = std::clamp(prefs.getFloat("list.typeWidth", columns->kind), 50.0f, 400.0f);
    columns->size = std::clamp(prefs.getFloat("list.sizeWidth", columns->size), 50.0f, 400.0f);
    statusBar.setHidden(!prefs.getBool("showStatusBar", true));
    mode = prefs.getString("view", "details") == "largeIcons" ? ViewMode::Icons : ViewMode::List;
    setMode();
    refreshCommandBar();

    rebuildNav();
    std::string start = prefs.getString("lastFolder", home);
    if (argc > 1) start = expandUser(argv[1]);
    {
        std::error_code ec;
        if (!fs::is_directory(start, ec)) start = home;
    }
    navigateTo(start, {}, false);

    // MAYO_DEMO=<step>[,<step>...] drives the window for smoke tests: list, icons, select:<name>,
    // search:<text>, open:<name>, back, up, newfolder, trash:<name>, undo, duplicate:<name>, copy:<name>,
    // cut:<name>, paste, renameto:<old>=<new>, hidden, quicklook[:name], info[:name], menu[:name],
    // settings, closesettings, type:<letters>, newtab, closetab, wait:<seconds>.
    if (const char* env = std::getenv("MAYO_DEMO")) {
        auto selectNamed = [&](const std::string& name) {
            for (const auto& e : browser->entries) {
                if (e.name == name) {
                    browser->select(e.path);
                    revealLater(e.path);
                    return;
                }
            }
            if (!browser->entries.empty() && name.empty()) browser->select(browser->entries.back().path);
        };
        std::stringstream steps(env);
        std::string step;
        double at = 0.2;
        while (std::getline(steps, step, ',')) {
            const auto colon = step.find(':');
            const std::string what = step.substr(0, colon);
            const std::string arg = colon == std::string::npos ? std::string() : step.substr(colon + 1);
            app.after(at, [&, what, arg, selectNamed] {
                if (what == "list") setView(ViewMode::List);
                else if (what == "icons") setView(ViewMode::Icons);
                else if (what == "select") selectNamed(arg);
                else if (what == "search") {
                    searchField.setText(arg);
                    startSearch(arg);
                } else if (what == "open") {
                    selectNamed(arg);
                    openSelection();
                }                 else if (what == "back") goBack();
                else if (what == "up") goUp();
                else if (what == "newtab") newTab(home);
                else if (what == "closetab") closeTab(activeTab);
                else if (what == "tab") switchToTab(std::atoi(arg.c_str()));
                else if (what == "newfolder") newFolder();
                else if (what == "trash") {
                    selectNamed(arg);
                    deleteSelected();
                } else if (what == "undo") undo();
                else if (what == "duplicate") {
                    selectNamed(arg);
                    duplicate();
                } else if (what == "copy" || what == "cut") {
                    selectNamed(arg);
                    copySelection(what == "cut");
                } else if (what == "paste") paste();
                else if (what == "renameto") {  // renameto:old=new
                    const auto eq = arg.find('=');
                    selectNamed(arg.substr(0, eq));
                    if (!browser->selection.empty()) browser->rename(*browser->selection.begin(), arg.substr(eq + 1));
                } else if (what == "hidden") toggleHidden();
                else if (what == "quicklook") {
                    if (!arg.empty()) selectNamed(arg);
                    browser->quickLook();
                } else if (what == "info") {
                    if (!arg.empty()) selectNamed(arg);
                    showProperties();
                } else if (what == "menu") {
                    if (!arg.empty()) selectNamed(arg);
                    if (auto* v = currentView()) {
                        const Rect r = v->frame();
                        browser->contextMenu(*v, {r.x + 160, r.y + 160}, !arg.empty());
                    }
                } else if (what == "settings") openSettings();
                else if (what == "closesettings") {
                    if (settingsWindow) settingsWindow->close();
                } else if (what == "type") {
                    for (char ch : arg) {
                        if (auto* v = currentView(); v && ch >= 'a' && ch <= 'z') {
                            v->onKeyDown(KeyEvent{static_cast<Key>(static_cast<int>(Key::A) + (ch - 'a'))});
                        }
                    }
                }
            });
            at += what == "wait" ? std::atof(arg.c_str()) : 0.15;
        }
    }

    const int code = app.run();
    explorer::setPlaceIconTheme(nullptr);
    explorer::setIconTheme(nullptr);
    return code;
}
