#pragma once
#include <functional>
#include <vector>

#include "./FileBrowserActivity.h"
#include "RecentBooksStore.h"
#include "activities/Activity.h"
#include "components/CoverGridHomeUi.h"
#include "util/ButtonNavigator.h"

struct Rect;

class HomeActivity final : public Activity {
  std::unique_ptr<CoverGridHomeUi> coverGridUi;
  ButtonNavigator buttonNavigator;
  int selectorIndex = 0;
  bool recentsLoading = false;
  bool recentsLoaded = false;
  bool firstRenderDone = false;
  bool hasOpdsServers = false;
  bool hasPlugins = false;
  // The home "library" slot (index 2) shows Plugins while the plugin system is
  // enabled, otherwise OPDS when a server is configured. NONE hides the slot.
  // NetworkModeSelectionActivity lists OPDS in exactly the other cases.
  HomeMenuItem slotItem() const {
    if (hasPlugins) return HomeMenuItem::PLUGINS;
    return hasOpdsServers ? HomeMenuItem::OPDS_BROWSER : HomeMenuItem::NONE;
  }
  bool hasContinueReading = false;
  int continueReadingProgress = -1;
  bool coverRendered = false;      // Track if cover has been rendered once
  bool coverBufferStored = false;  // Track if cover buffer is stored
  uint8_t* coverBuffer = nullptr;  // HomeActivity's own buffer for cover image
  size_t coverBufferSize = 0;      // Bytes allocated to coverBuffer
  // Output polarity the snapshot was taken in (night mode stores images pre-inverted).
  bool coverBufferInverted = false;
  // Logical rect last passed to drawRecentBookCover. The cover snapshot only
  // needs to cover this region, not the entire framebuffer, so we cache the
  // tile instead of all 48 KB. Set in render() before the call.
  int coverRectX = 0;
  int coverRectY = 0;
  int coverRectW = 0;
  int coverRectH = 0;
  std::vector<RecentBook> recentBooks;
  const HomeMenuItem initialMenuItem;
  const bool cleanInitialRefresh;

  // Convert HomeMenuItem to menu index (used in onEnter)
  static int menuItemToIndex(HomeMenuItem item, HomeMenuItem slot) {
    int i = 0;
    if (item == HomeMenuItem::FILE_BROWSER) return i;
    ++i;
    if (item == HomeMenuItem::LIBRARY) return i;
    ++i;
    if (slot != HomeMenuItem::NONE && item == slot) return i;
    if (item == HomeMenuItem::PLUGINS) return 0;
    if (slot != HomeMenuItem::NONE) ++i;
    // File Transfer also opens the OPDS browser, so it returns there without its slot.
    if (item == HomeMenuItem::FILE_TRANSFER || item == HomeMenuItem::OPDS_BROWSER) return i;
    ++i;
#ifdef CROSSPOINT_RSS_SYNC
    if (item == HomeMenuItem::RSS_SYNC) return i;
    ++i;
#endif
#ifdef CROSSPOINT_FLASHCARDS
    if (item == HomeMenuItem::FLASHCARD_STUDY) return i;
    ++i;
#ifdef CROSSPOINT_TRACKING
    // Sync Decks lives in the deck picker here; its activity still maps to
    // this item when Home is reached from it.
    if (item == HomeMenuItem::FLASHCARD_SYNC) return i - 1;
#else
    if (item == HomeMenuItem::FLASHCARD_SYNC) return i;
    ++i;
#endif
#endif
#ifdef CROSSPOINT_TRACKING
    if (item == HomeMenuItem::TRACKING) return i;
    ++i;
#endif
    if (item == HomeMenuItem::SETTINGS_MENU) return i;
    return 0;
  }

  // Convert menu index to HomeMenuItem (used in loop)
  // ORDER-SENSITIVE: the library slot's test is `slot != HomeMenuItem::NONE &&
  // idx == i++`, so the post-increment runs ONLY on a device that has the row.
  // Swapping the two operands to `idx == i++ && slot != HomeMenuItem::NONE`
  // would consume an index on every device and shift every row below the slot
  // by one where the row is absent.
  static HomeMenuItem indexToMenuItem(int idx, HomeMenuItem slot) {
    int i = 0;
    if (idx == i++) return HomeMenuItem::FILE_BROWSER;
    if (idx == i++) return HomeMenuItem::LIBRARY;
    if (slot != HomeMenuItem::NONE && idx == i++) return slot;
    if (idx == i++) return HomeMenuItem::FILE_TRANSFER;
#ifdef CROSSPOINT_RSS_SYNC
    if (idx == i++) return HomeMenuItem::RSS_SYNC;
#endif
#ifdef CROSSPOINT_FLASHCARDS
    if (idx == i++) return HomeMenuItem::FLASHCARD_STUDY;
#ifndef CROSSPOINT_TRACKING
    if (idx == i++) return HomeMenuItem::FLASHCARD_SYNC;
#endif
#endif
#ifdef CROSSPOINT_TRACKING
    if (idx == i++) return HomeMenuItem::TRACKING;
#endif
    if (idx == i) return HomeMenuItem::SETTINGS_MENU;
    return HomeMenuItem::NONE;
  }
  void onRecentBookSelected(const std::string& path);
  void onFileBrowserOpen();
  void onLibraryOpen();
  void onSettingsOpen();
  void onFileTransferOpen();
#ifdef CROSSPOINT_RSS_SYNC
  void onRssSyncOpen();
#endif
#ifdef CROSSPOINT_FLASHCARDS
  void onFlashcardStudyOpen();
  void onFlashcardSyncOpen();
#endif
#ifdef CROSSPOINT_TRACKING
  void onTrackingOpen();
#endif
  void onOpdsBrowserOpen();
  void onPluginsOpen();

  // Selector rows the recent-books axis contributes; see the definition.
  int recentRowCount() const;
  int getMenuItemCount() const;
  bool storeCoverBuffer();    // Store frame buffer for cover image
  bool restoreCoverBuffer();  // Restore frame buffer from stored cover
  void freeCoverBuffer();     // Free the stored cover buffer
  void loadRecentBooks(int maxBooks);
  void loadRecentCovers(int coverHeight);
  void fillCoverGridFromLibrary();
  void resolveGridCoverPaths();
  void loadGridCover(RecentBook& book, int height, bool& showingLoading, Rect& popupRect);

 public:
  explicit HomeActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                        HomeMenuItem initialMenuItemValue = HomeMenuItem::NONE, bool cleanInitialRefresh = false)
      : Activity("Home", renderer, mappedInput),
        initialMenuItem(initialMenuItemValue),
        cleanInitialRefresh(cleanInitialRefresh) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isHomeActivity() const override { return true; }
};
