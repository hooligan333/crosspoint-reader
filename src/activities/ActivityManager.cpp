#include "ActivityManager.h"

#include <BlePageTurner.h>
#include <BoardConfig.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <Memory.h>
#include <VectorFontSupport.h>

#include <algorithm>

#include "Activity.h"
#include "CrossPointSettings.h"
#include "HapticFeedback.h"
#include "OpdsServerStore.h"
#include "SdCardFontSystem.h"
#include "boot_sleep/BootActivity.h"
#include "boot_sleep/SleepActivity.h"
#include "browser/OpdsBookBrowserActivity.h"
#include "components/HeaderBackTapTarget.h"
#include "components/UiAppHelpers.h"
#include "home/CrashActivity.h"
#include "home/FileBrowserActivity.h"
#include "home/HomeActivity.h"
#include "library/LibraryListActivity.h"
#include "network/CrossPointWebServerActivity.h"
#include "network/UsbDriveActivity.h"
#include "plugins/PluginCatalogActivity.h"
#include "util/HomeButtonInput.h"
#ifdef CROSSPOINT_PC_LINK
#include "network/PcLinkActivity.h"
#endif
#ifdef CROSSPOINT_RSS_SYNC
#include "network/RssSyncActivity.h"
#endif
#ifdef CROSSPOINT_FLASHCARDS
#include "flashcards/FlashcardStudyActivity.h"
#include "network/FlashcardSyncActivity.h"
#endif
#include "reader/ReaderActivity.h"
#include "reader/RemoteTurnGate.h"
#include "settings/OpdsServerListActivity.h"
#include "settings/SettingsListActivity.h"
#include "util/BmpViewerActivity.h"
#include "util/FrontlightPanelActivity.h"
#include "util/FullScreenMessageActivity.h"

static portMUX_TYPE activityManagerSpinlock = portMUX_INITIALIZER_UNLOCKED;

ActivityManager::ActivityManager(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : renderer(renderer), mappedInput(mappedInput), renderingMutex(xSemaphoreCreateMutex()) {
  assert(renderingMutex != nullptr && "Failed to create rendering mutex");
  stackActivities.reserve(10);
}

ActivityManager::~ActivityManager() { assert(false); /* should never be called */ }

#ifdef CROSSPOINT_HOME_TAP_GO_BACK
bool ActivityManager::goBackOneLevel() {
  if (!currentActivity) return false;
  // Nothing above the home screen to climb out of, and popping it would only
  // bounce through goHome() and repaint Home for no reason.
  if (currentActivity->isHomeActivity()) return false;
  // A transition queued one frame ago has not been adopted yet, and popActivity()
  // would silently reset it -- its "should never happen" LOG_ERR is compiled out
  // at LOG_LEVEL=0. The concrete case under #3516's tracker is the 350 ms
  // double-tap window: a long press that queued the reader menu is adopted on the
  // NEXT frame, and the tap whose action was HELD BACK for that window can land
  // in between and pop the reader instead. It also makes this idempotent within a
  // frame, since homeAction stays latched for the rest of the frame that read it.
  if (pendingAction != PendingAction::None) return false;
  // Screens that own a Home-gesture close path use it, because that path sets the
  // result the parent actually expects, not a bare cancellation --
  // EpubReaderMenuActivity::closeCancelled() arms a MenuResult carrying the
  // orientation and page-turn values the reader reads back on EVERY return,
  // cancelled or not. Popping from the outside would discard them.
  if (currentActivity->handleHomeGesture()) return true;
  // No close path here, so nobody will call setResult() for this screen. Deliver
  // the cancellation ourselves rather than popping silently: every result handler
  // in the tree has a cancel branch, and that branch is exactly the cleanup an
  // abandoned child needs (reopen the library index, reset the wizard state,
  // rebuild the row vector, re-read the bookmark cache). Skipping the dispatch
  // instead would strand the parent in the state it pushed from.
  ActivityResult cancelled;
  cancelled.isCancelled = true;
  currentActivity->setResult(std::move(cancelled));
  popActivity();
  return true;
}
#endif

void ActivityManager::begin() {
#if defined(configNUM_CORES) && configNUM_CORES > 1
  constexpr BaseType_t renderTaskCore = 1;
#else
  constexpr BaseType_t renderTaskCore = 0;
#endif
#if CROSSPOINT_VECTOR_FONTS
  // FreeType rasterization runs on this task, and the deepest observed chain
  // is a glyph fault DURING LAYOUT: expat + parser + line-layout frames
  // (~3.5KB on Xtensa) with the scan converter's FT_RENDER_POOL_SIZE (4KB)
  // stack-resident band pool on top — a measured ~8KB peak that trips the
  // canary on an 8KB stack. Vector-font boards all have PSRAM-class RAM.
  constexpr uint32_t renderTaskStackBytes = 16384;
#else
  constexpr uint32_t renderTaskStackBytes = 8192;
#endif
  xTaskCreatePinnedToCore(&renderTaskTrampoline, "ActivityManagerRender",
                          renderTaskStackBytes,  // Stack size
                          this,                  // Parameters
                          1,                     // Priority
                          &renderTaskHandle,     // Task handle
                          renderTaskCore  // Keep long renders/cover decodes off CPU 0's idle watchdog when available
  );
  assert(renderTaskHandle != nullptr && "Failed to create render task");
}

void ActivityManager::renderTaskTrampoline(void* param) {
  auto* self = static_cast<ActivityManager*>(param);
  self->renderTaskLoop();
}

void ActivityManager::renderTaskLoop() {
  while (true) {
    // ulTaskNotifyTake(pdTRUE) drains the whole counting notification in one
    // go, so N requests that piled up while the previous render was running are
    // answered by this single pass. Release exactly those N — and only once the
    // render below has finished, so hasPendingRender() never reads zero while
    // the panel is still being driven.
    const uint32_t servedRequests = ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    // Acquire the lock before reading currentActivity to avoid a TOCTOU race
    // where the main task deletes the activity between the null-check and render().
    RenderLock lock;
    if (currentActivity) {
      HalPowerManager::Lock powerLock;  // Ensure we don't go into low-power mode while rendering
      // Night mode is a global output polarity applied to every activity.
      // The sleep screen forces normal polarity itself (SleepActivity).
      display.setInverted(SETTINGS.screenInverted != 0);
      const uint32_t renderingVisit = screenVisit;
      currentActivity->render(std::move(lock));
      paintedVisit.store(renderingVisit, std::memory_order_release);
    }
    pendingRenders.fetch_sub(servedRequests, std::memory_order_release);
    // Notify any task blocked in requestUpdateAndWait() that the render is done.
    TaskHandle_t waiter = nullptr;
    taskENTER_CRITICAL(&activityManagerSpinlock);
    waiter = waitingTaskHandle;
    waitingTaskHandle = nullptr;
    taskEXIT_CRITICAL(&activityManagerSpinlock);
    if (waiter) {
      xTaskNotify(waiter, 1, eIncrement);
    }
  }
}

void ActivityManager::loop() {
#if CROSSPOINT_VECTOR_FONTS
  if (sdFontSystem.uiTtfFailed()) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) {
      sdFontSystem.recoverUiFont(renderer);
      refreshSharedUiThemeTokens(makeUiTarget(renderer));
      requestUpdate();
    }
  }
#endif
  if (mappedInput.consumeSuppressedRelease()) return;

  if (currentActivity && currentActivity->requiresExclusiveStorageLoop()) {
    currentActivity->loop();
    // An exclusive-storage activity must restart rather than navigate away:
    // processing a pending action here could re-enable filesystem users while
    // the USB host still owns the raw SD card.
    if (requestedUpdate.exchange(false) && renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
    return;
  }

  // Radio shutdown can defer a screen change after the outgoing activity has released its resources.
  if (currentActivity && pendingAction == PendingAction::None) {
#ifdef CROSSPOINT_HOME_TAP_GO_BACK
    // The fork's Home-key action, dispatched here rather than in main.cpp's loop
    // because it is the activity stack it acts on, and because this is where the
    // sibling Home action (goHome) already lives -- the two are mutually
    // exclusive, homeAction being a single value per frame. Consume first: a
    // stack change must not be run twice off one latched action.
    if (mappedInput.homeButtonAction() == HomeButtonAction::GoBack) {
      mappedInput.consumeHomeButtonAction();
      // Only claim the frame when something actually moved. goBackOneLevel()
      // declines on the home screen (the common case, GoBack being the flagged
      // tap default) and while a transition is already pending -- and the frame
      // it would have eaten is the one that drains that transition, including
      // goToSleep()'s nested loop() that adopts and paints SleepActivity and
      // runs the outgoing reader's onExit(). The action is already consumed, so
      // falling through cannot double-dispatch.
      if (goBackOneLevel()) return;
    }
#endif
    if (!currentActivity->isHomeActivity() && mappedInput.wasHomeGesture()) {
      if (currentActivity->handleHomeGesture()) {
        return;
      }
      goHome();
      return;
    }

    // Tap-first control-center entry: a tap on the status-bar band of the
    // top-level tab screens opens it, mirroring the top-edge swipe (which some
    // panels' etched glass makes unreliable). The reader keeps its clean page
    // (no status bar there to tap). Touch boards only, like the swipe itself.
    bool statusBarTap = false;
    if (mappedInput.hasTouch() && (currentActivity->name == "Home" || currentActivity->name == "FileBrowser" ||
                                   currentActivity->name == "Settings" || currentActivity->name == "SettingsList" ||
                                   currentActivity->name == "NetworkModeSelection")) {
      int tx = 0;
      int ty = 0;
      // The header back button shares this band; its taps stay Back.
      statusBarTap = mappedInput.wasScreenTapped(tx, ty) && ty < 44 && !HeaderBackTapTarget::contains(tx, ty);
    }
    if (mappedInput.hasTouch() && currentActivity->name != "FrontlightPanel" &&
        (statusBarTap || mappedInput.wasLightPanelGesture())) {
      haptic_feedback::touchAction();
      pushActivity(std::make_unique<FrontlightPanelActivity>(renderer, mappedInput));
      return;
    }

    // Note: do not hold a lock here, the loop() method must be responsible for acquire one if needed
    currentActivity->loop();
  }

  while (pendingAction != PendingAction::None) {
    // The page turner's radio gives its heap back before the next screen allocates. Its teardown
    // can span loop passes and runs outside the render lock.
    if (pendingAction != PendingAction::ReplaceForSleep &&
        !bleturner::beforeScreenChange(0, pendingActivity && pendingActivity->isReaderActivity())) {
      return;
    }
    if (pendingAction == PendingAction::Pop) {
      RenderLock lock;

      if (!currentActivity) {
        // Should never happen in practice
        LOG_ERR("ACT", "Pop set but currentActivity is null; ignoring pop request");
        pendingAction = PendingAction::None;
        continue;
      }

      ++screenVisit;
      ActivityResult pendingResult = std::move(currentActivity->result);

      // Destroy the current activity
      exitActivity(lock);
      pendingAction = PendingAction::None;

      if (stackActivities.empty()) {
        LOG_DBG("ACT", "No more activities on stack, going home");
        lock.unlock();  // goHome may acquire its own lock
        goHome();
        continue;  // Will launch goHome immediately

      } else {
        currentActivity = std::move(stackActivities.back());
        stackActivities.pop_back();
        LOG_DBG("ACT", "Popped from activity stack, new size = %zu", stackActivities.size());
        // Handle result if necessary
        if (currentActivity->resultHandler) {
          // Move it here to avoid the case where handler calling another startActivityForResult()
          auto handler = std::move(currentActivity->resultHandler);
          currentActivity->resultHandler = nullptr;
          LOG_DBG("ACT", "Handling result for popped activity");
          lock.unlock();  // Handler may acquire its own lock
          handler(pendingResult);
        }

        // Request an update to ensure the popped activity gets re-rendered
        if (pendingAction == PendingAction::None) {
          requestUpdate();
        }

        // Handler may request another pending action, we will handle it in the next loop iteration
        continue;
      }

    } else if (pendingActivity) {
      // Current activity has requested a new activity to be launched
      RenderLock lock;

      if (pendingAction == PendingAction::Replace || pendingAction == PendingAction::ReplaceForSleep) {
        // Destroy the current activity
        exitActivity(lock);
        // Clear the stack
        while (!stackActivities.empty()) {
          stackActivities.back()->onExit();
          stackActivities.pop_back();
        }
      } else if (pendingAction == PendingAction::Push) {
        // Move current activity to stack
        stackActivities.push_back(std::move(currentActivity));
        // The parent's header back rect must not route taps on the pushed
        // screen (which may draw no header of its own).
        HeaderBackTapTarget::clear();
        LOG_DBG("ACT", "Pushed to activity stack, new size = %zu", stackActivities.size());
      }
      ++screenVisit;
      pendingAction = PendingAction::None;
      currentActivity = std::move(pendingActivity);

      lock.unlock();  // onEnter may acquire its own lock
      currentActivity->onEnter();

      // onEnter may request another pending action, we will handle it in the next loop iteration
      continue;
    }
  }

  if (requestedUpdate.exchange(false)) {
    // Using direct notification to signal the render task to update
    // Increment counter so multiple rapid calls won't be lost
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    } else {
      // The raise already took a pendingRenders count and this dispatch is the
      // only thing that could ever have redeemed it. Give it back, or the idle
      // tail would see a render owed for the rest of the session.
      pendingRenders.fetch_sub(1, std::memory_order_release);
    }
  }
}

void ActivityManager::exitActivity(const RenderLock& lock) {
  // Note: lock must be held by the caller
  if (currentActivity) {
    currentActivity->onExit();
    currentActivity.reset();
  }
  // The outgoing screen's header back button must not eat taps on the next
  // screen; the next header draw re-records it.
  HeaderBackTapTarget::clear();
}

void ActivityManager::replaceActivity(std::unique_ptr<Activity>&& newActivity) {
  mappedInput.resetHomeButtonInput();
  // Note: no lock here, this is usually called by loop() and we may run into deadlock
  if (currentActivity) {
    // Defer launch if we're currently in an activity, to avoid deleting the current activity
    // leading to the "delete this" problem
    pendingActivity = std::move(newActivity);
    pendingAction = PendingAction::Replace;
  } else {
    // No current activity, safe to launch immediately
    currentActivity = std::move(newActivity);
    currentActivity->onEnter();
  }
}

void ActivityManager::goToFileTransfer() {
  replaceActivity(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput));
}

void ActivityManager::goToJoinNetwork() {
  // Post heap-defrag reboot: enter the web-server activity straight in Join
  // Network mode (skips mode selection, does not reboot again).
  replaceActivity(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput, /*startInJoinNetwork=*/true));
}

void ActivityManager::goToUsbDrive() {
#if FREEINK_CAP_USB_MSC
  auto activity = makeUniqueNoThrow<UsbDriveActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: USB Drive activity");
    return;
  }
  replaceActivity(std::move(activity));
#else
  LOG_ERR("ACT", "USB Drive requested in a build without USB Drive capability");
#endif
}

#ifdef CROSSPOINT_PC_LINK
void ActivityManager::goToPcLink() {
  auto activity = makeUniqueNoThrow<PcLinkActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: PC Link activity");
    return;
  }
  replaceActivity(std::move(activity));
}
#endif

void ActivityManager::goToSettings(const SettingsSection openSection) {
  replaceActivity(std::make_unique<SettingsListActivity>(renderer, mappedInput, openSection));
}

void ActivityManager::goToFileBrowser(std::string path) {
  replaceActivity(std::make_unique<FileBrowserActivity>(renderer, mappedInput, std::move(path)));
}

void ActivityManager::goToLibrary() {
  auto activity = makeUniqueNoThrow<LibraryListActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: library activity");
    return;
  }
  replaceActivity(std::move(activity));
}

void ActivityManager::goToBrowser() {
  const auto& servers = OPDS_STORE.getServers();
  // Skip the server picker when there's only one server configured
  if (servers.size() == 1) {
    replaceActivity(std::make_unique<OpdsBookBrowserActivity>(renderer, mappedInput, servers[0]));
  } else {
    replaceActivity(std::make_unique<OpdsServerListActivity>(renderer, mappedInput, true));
  }
}

void ActivityManager::goToPlugins() {
  replaceActivity(std::make_unique<PluginCatalogActivity>(renderer, mappedInput, /*rootMode=*/true));
}

#ifdef CROSSPOINT_RSS_SYNC
void ActivityManager::goToRssSync() { replaceActivity(std::make_unique<RssSyncActivity>(renderer, mappedInput)); }
#endif

#ifdef CROSSPOINT_FLASHCARDS
void ActivityManager::goToFlashcardStudy() {
  replaceActivity(std::make_unique<FlashcardStudyActivity>(renderer, mappedInput));
}

void ActivityManager::goToFlashcardSync() {
  replaceActivity(std::make_unique<FlashcardSyncActivity>(renderer, mappedInput));
}
#endif

void ActivityManager::goToReader(std::string path, const bool allowFastInitialRefresh) {
  if (path.empty()) {
    goToFileBrowser("/");
    return;
  }

  if (FsHelpers::hasImageExtension(path)) {
    auto activity = makeUniqueNoThrow<BmpViewerActivity>(renderer, mappedInput, std::move(path));
    if (!activity) {
      LOG_ERR("ACT", "OOM: bitmap viewer activity");
      return;
    }
    replaceActivity(std::move(activity));
    return;
  }

  auto activity = ReaderActivity::create(renderer, mappedInput, std::move(path), allowFastInitialRefresh);
  if (activity) {
    replaceActivity(std::move(activity));
  }
}

void ActivityManager::goToSleep(bool fromTimeout) {
  replaceActivity(std::make_unique<SleepActivity>(renderer, mappedInput, fromTimeout));
  if (pendingAction == PendingAction::Replace) pendingAction = PendingAction::ReplaceForSleep;
  loop();  // Important: sleep screen must be rendered immediately, the caller will go to sleep right after this returns
}

void ActivityManager::goToBoot() { replaceActivity(std::make_unique<BootActivity>(renderer, mappedInput)); }

void ActivityManager::goToFullScreenMessage(std::string message, EpdFontFamily::Style style) {
  replaceActivity(std::make_unique<FullScreenMessageActivity>(renderer, mappedInput, std::move(message), style));
}

void ActivityManager::goHome(HomeMenuItem initialMenuItem, bool cleanInitialRefresh) {
  if (initialMenuItem == HomeMenuItem::NONE && currentActivity) {
    const auto& activityName = currentActivity->name;
    if (activityName == "FileBrowser") {
      initialMenuItem = HomeMenuItem::FILE_BROWSER;
    } else if (activityName == "Library") {
      initialMenuItem = HomeMenuItem::LIBRARY;
    } else if (activityName == "PluginCatalog") {
      initialMenuItem = HomeMenuItem::PLUGINS;
    } else if (activityName == "OpdsBookBrowser") {
      initialMenuItem = HomeMenuItem::OPDS_BROWSER;
    } else if (activityName == "CrossPointWebServer") {
      initialMenuItem = HomeMenuItem::FILE_TRANSFER;
#ifdef CROSSPOINT_RSS_SYNC
    } else if (activityName == "RssSync") {
      initialMenuItem = HomeMenuItem::RSS_SYNC;
#endif
#ifdef CROSSPOINT_FLASHCARDS
    } else if (activityName == "FlashcardStudy") {
      // A study session is never restored mid-card: the state file is current
      // after every answer, so coming back lands on the deck picker and the
      // home cursor sits on the row that opened it.
      initialMenuItem = HomeMenuItem::FLASHCARD_STUDY;
    } else if (activityName == "FlashcardSync") {
      initialMenuItem = HomeMenuItem::FLASHCARD_SYNC;
#endif
    } else if (activityName == "Settings" || activityName == "SettingsList") {
      initialMenuItem = HomeMenuItem::SETTINGS_MENU;
    }
  }
  // EEGO A4: after a gray reader page, a fast refresh leaves the page ghosting
  // in Home's dithered areas.
  if (BoardConfig::isEegoA4() && isReaderActivity()) cleanInitialRefresh = true;
  replaceActivity(std::make_unique<HomeActivity>(renderer, mappedInput, initialMenuItem, cleanInitialRefresh));
}
void ActivityManager::goToCrashReport() { replaceActivity(std::make_unique<CrashActivity>(renderer, mappedInput)); }

void ActivityManager::pushActivity(std::unique_ptr<Activity>&& activity) {
  mappedInput.resetHomeButtonInput();
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while pushActivity is not expected");
    pendingActivity.reset();
  }
  pendingActivity = std::move(activity);
  pendingAction = PendingAction::Push;
}

void ActivityManager::popActivity() {
  mappedInput.resetHomeButtonInput();
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while popActivity is not expected");
    pendingActivity.reset();
  }
  pendingAction = PendingAction::Pop;
}

bool ActivityManager::preventAutoSleep() const { return currentActivity && currentActivity->preventAutoSleep(); }

bool ActivityManager::requiresExclusiveStorageLoop() const {
  return currentActivity && currentActivity->requiresExclusiveStorageLoop();
}

bool ActivityManager::isReaderActivity() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isReaderActivity(); }) ||
         (currentActivity && currentActivity->isReaderActivity());
}

bool ActivityManager::isForegroundReader() const {
  return pendingAction == PendingAction::None && currentActivity && currentActivity->isReaderActivity();
}

bool ActivityManager::isRemoteReaderContext() const {
  return pendingAction == PendingAction::None && currentActivity && currentActivity->acceptsRemoteInput();
}

bool ActivityManager::remoteClick(const RemoteButton button) {
  if (!isRemoteReaderContext() || RenderLock::peek() || requestedUpdate.load()) return false;
  return mappedInput.injectRemoteClick(button);
}

bool ActivityManager::isForegroundHomeShown() const {
  return pendingAction == PendingAction::None && currentActivity && currentActivity->name == "Home" &&
         paintedVisit.load(std::memory_order_acquire) == screenVisit;
}

bool ActivityManager::remoteShortcut(const bool readerMenu) {
  if (!isForegroundReader()) return false;
  auto* reader = static_cast<ReaderActivity*>(currentActivity.get());
  if (!remoteTurnAccepted(reader->pageRendered.load(std::memory_order_acquire), RenderLock::peek(),
                          reader->inputOverPage())) {
    return false;
  }
  return reader->remoteShortcut(readerMenu);
}

bool ActivityManager::remoteTurn(const bool forward, const bool chapter) {
  if (!isRemoteReaderContext() || mappedInput.hasRemoteClick()) return false;
  auto* reader = isForegroundReader() ? static_cast<ReaderActivity*>(currentActivity.get()) : nullptr;
  if (!reader || reader->inputOverPage()) {
    return !chapter && remoteClick(forward ? RemoteButton::Next : RemoteButton::Previous);
  }
  if (!remoteTurnAccepted(reader->pageRendered.load(std::memory_order_acquire), RenderLock::peek(),
                          reader->inputOverPage())) {
    return false;
  }
  const bool turned = chapter ? reader->skipPages(forward ? 1 : -1) : reader->pageTurn(forward);
  if (turned) requestUpdate();
  return turned;
}

bool ActivityManager::handleForcedRefresh() { return currentActivity && currentActivity->handleForcedRefresh(); }

bool ActivityManager::skipLoopDelay() const { return currentActivity && currentActivity->skipLoopDelay(); }

ScreenshotInfo ActivityManager::getScreenshotInfo() const {
  if (currentActivity) {
    return currentActivity->getScreenshotInfo();
  }
  return {};
}

void ActivityManager::prepareForSleep() {
  RenderLock lock;
  for (const auto& activity : stackActivities) activity->prepareForSleep();
  if (currentActivity) currentActivity->prepareForSleep();
}

#ifdef FREEINK_UC8179_RAIL_POWEROFF
// Panel rail prewarm, fired the moment a render is REQUESTED — before the
// notify, on whichever task is doing the queuing. That is the only edge that
// covers every render: the user-input edge it replaces missed the automatic page
// turn, the background-build completion redraw, the bookmark/dictionary message
// expiry and the USB plug/unplug battery repaint, each of which then paid the
// full measured 127 ms PON in front of its waveform. Queuing time is also the
// earliest useful moment — the ~127 ms ramp now overlaps the render task's whole
// CPU-side composition instead of only the tail of it.
//
// The driver commands PON and returns without waiting, so this is a single SPI
// byte. That byte must not interleave with the render task streaming a plane, so
// it only goes out when the calling task can prove no render is in flight:
//   * this task already holds the rendering mutex — the render task therefore
//     cannot be inside render(). This case is real, not theoretical: the reader
//     consumes its background-build completion under a blocking RenderLock and
//     calls requestUpdate() from inside it, and a plain try-acquire would fail
//     there (the mutex is not recursive) and silently drop the prewarm.
//   * otherwise, a non-blocking acquire succeeds. Never a blocking one: the loop
//     task must not park behind an in-flight render, which would stop input
//     polling for a whole refresh.
// Failing to acquire means another task holds the lock, i.e. a refresh is
// running — so the rails are already up, or that refresh is bringing them up.
void ActivityManager::prewarmDisplayRails() {
  if (xSemaphoreGetMutexHolder(renderingMutex) == xTaskGetCurrentTaskHandle()) {
    display.beginDisplayWork();
    return;
  }
  RenderLock prewarmLock(RenderLock::Mode::Try);
  if (prewarmLock.ownsLock()) display.beginDisplayWork();
}
#endif

void ActivityManager::notifyRenderTask() {
  if (!renderTaskHandle) {
    return;
  }
  pendingRenders.fetch_add(1, std::memory_order_release);
  xTaskNotify(renderTaskHandle, 1, eIncrement);
}

// pendingRenders pairing. Every increment is matched by exactly one
// xTaskNotify() to the render task, and the render task releases exactly the
// number of notifications each ulTaskNotifyTake() drained — so the counter is
// "requests raised minus requests served" at all times, and cannot drift in
// either direction:
//   * immediate / requestUpdateAndWait: increment and notify together, inside
//     notifyRenderTask(), or neither if there is no render task to notify.
//   * deferred: the count tracks the RAISE of requestedUpdate, not the call,
//     because loop() collapses however many requests arrive during one pass
//     into a single notify. Only the false->true transition may add to it, and
//     the matching clear either notifies or hands the count straight back.
// It can never read zero early either: the increment precedes its notify, and
// the release happens after the render it paid for has completed.
void ActivityManager::requestUpdate(bool immediate) {
#ifdef FREEINK_UC8179_RAIL_POWEROFF
  prewarmDisplayRails();
#endif
  if (immediate) {
    notifyRenderTask();
  } else {
    // Deferring the update until current loop is finished
    // This is to avoid multiple updates being requested in the same loop
    if (!requestedUpdate.exchange(true)) {
      pendingRenders.fetch_add(1, std::memory_order_release);
    }
  }
}
void ActivityManager::requestUpdateAndWait() {
  if (!renderTaskHandle) {
    return;
  }

#ifdef FREEINK_UC8179_RAIL_POWEROFF
  // Before the critical section below (it takes a semaphore) and before the
  // notify, same as requestUpdate(). The caller of this one provably does not
  // hold the rendering mutex — that is asserted a few lines down — so the
  // prewarm always goes through the try-acquire arm.
  prewarmDisplayRails();
#endif

  // Atomic section to perform checks
  taskENTER_CRITICAL(&activityManagerSpinlock);
  auto currTaskHandler = xTaskGetCurrentTaskHandle();
  auto mutexHolder = xSemaphoreGetMutexHolder(renderingMutex);
  bool isRenderTask = (currTaskHandler == renderTaskHandle);
  bool alreadyWaiting = (waitingTaskHandle != nullptr);
  bool holdingRenderLock = (mutexHolder == currTaskHandler);
  if (!alreadyWaiting && !isRenderTask && !holdingRenderLock) {
    waitingTaskHandle = currTaskHandler;
  }
  taskEXIT_CRITICAL(&activityManagerSpinlock);

  // Render task cannot call requestUpdateAndWait() or it will cause a deadlock
  assert(!isRenderTask && "Render task cannot call requestUpdateAndWait()");

  // There should never be the case where 2 tasks are waiting for a render at the same time
  assert(!alreadyWaiting && "Already waiting for a render to complete");

  // Cannot call while holding RenderLock or it will cause a deadlock
  assert(!holdingRenderLock && "Cannot call requestUpdateAndWait() while holding RenderLock");

  notifyRenderTask();
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

// RenderLock

RenderLock::RenderLock(Mode mode) {
  isLocked = xSemaphoreTake(activityManager.renderingMutex, mode == Mode::Try ? 0 : portMAX_DELAY) == pdTRUE;
  assert((mode == Mode::Try || isLocked) && "Blocking render lock acquisition failed");
}

RenderLock::RenderLock(Activity&) : RenderLock(Mode::Blocking) {}

RenderLock::~RenderLock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

void RenderLock::unlock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

/**
 *
 * Checks if renderingMutex is busy.
 *
 * @return true if renderingMutex is busy, otherwise false.
 *
 */
bool RenderLock::peek() { return xQueuePeek(activityManager.renderingMutex, NULL, 0) != pdTRUE; };

#ifdef CROSSPOINT_TRACKING
// At the end of the file, with its include: the assert()s above embed their
// __LINE__ in the image, and flag-off builds must stay byte-identical.
#include "tracking/TrackingMenuActivity.h"

void ActivityManager::goToTracking() {
  auto activity = makeUniqueNoThrow<TrackingMenuActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: tracking activity");
    return;
  }
  replaceActivity(std::move(activity));
}
#endif
