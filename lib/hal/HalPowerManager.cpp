#include "HalPowerManager.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <PowerManager.h>
#include <WiFi.h>
#include <esp_sleep.h>
#include <soc/soc_caps.h>

#include <atomic>
#include <cassert>

#ifdef CROSSPOINT_AUTO_LIGHT_SLEEP
#include <esp_pm.h>
#endif

#include "HalGPIO.h"

#if FREEINK_DEVICE_EEGO_A4 || FREEINK_DEVICE_PICCO
#include <HalFrontlight.h>
#endif

#if FREEINK_DEVICE_PICCO
#include <driver/gpio.h>
#endif

#if FREEINK_DEVICE_PAPERMONO
#include <M5Pm1.h>
#endif

HalPowerManager powerManager;  // Singleton instance

// GPIO13 controls the X4 battery latch and the X3 SD power rail on the C3
// Xteink boards. Other boards use it for unrelated signals, including the
// X4 Pro display chip select.
static constexpr gpio_num_t XTEINK_C3_GPIO13 = GPIO_NUM_13;

#if defined(CROSSPOINT_AUTO_LIGHT_SLEEP) && defined(CROSSPOINT_PM_STATS)
#if !CONFIG_PM_LIGHT_SLEEP_CALLBACKS
// The app-side sdkconfig view in this build system does not always reflect the
// custom kernel config (the kernel IS built with CONFIG_PM_LIGHT_SLEEP_CALLBACKS,
// see the env's custom_sdkconfig), so esp_pm.h hides these prototypes from app
// code. Declare the contract locally, layout-matched to IDF 5.5's esp_pm.h; if
// the config view ever heals, the guard yields to the real header.
extern "C" {
typedef esp_err_t (*esp_pm_light_sleep_cb_t)(int64_t sleep_time_us, void* arg);
typedef struct {
  esp_pm_light_sleep_cb_t enter_cb;
  esp_pm_light_sleep_cb_t exit_cb;
  void* enter_cb_user_arg;
  void* exit_cb_user_arg;
  uint32_t enter_cb_prior;
  uint32_t exit_cb_prior;
} esp_pm_sleep_cbs_register_config_t;
esp_err_t esp_pm_light_sleep_register_cbs(esp_pm_sleep_cbs_register_config_t* cbs_conf);
}
#endif

namespace {
// Light-sleep residency counters, replacing the CONFIG_PM_PROFILING mode table
// (kernels built with that option do not boot through the vendor boot chain --
// see the program notes). Written from the IDLE task's sleep-exit callback,
// read from loopTask's CMD:PMSTATS dump: 32-bit relaxed atomics keep the
// callback lock-free, honoring its no-blocking contract. lsUsRemainder is
// callback-only state (light sleep is a chip-wide single event, so the exit
// callback never runs concurrently with itself). Totals wrap after ~49 days
// of accumulated sleep -- fine for a measurement build.
std::atomic<uint32_t> lsEntryCount{0};
std::atomic<uint32_t> lsSleptMs{0};
uint32_t lsUsRemainder = 0;

esp_err_t lightSleepExitCb(int64_t sleepTimeUs, void*) {
  if (sleepTimeUs > 0) {
    lsUsRemainder += static_cast<uint32_t>(sleepTimeUs % 1000);
    const uint32_t ms = static_cast<uint32_t>(sleepTimeUs / 1000) + lsUsRemainder / 1000;
    lsUsRemainder %= 1000;
    lsSleptMs.fetch_add(ms, std::memory_order_relaxed);
  }
  lsEntryCount.fetch_add(1, std::memory_order_relaxed);
  return ESP_OK;
}
}  // namespace

void HalPowerManager::getLightSleepStats(uint32_t& entries, uint32_t& sleptMs) const {
  entries = lsEntryCount.load(std::memory_order_relaxed);
  sleptMs = lsSleptMs.load(std::memory_order_relaxed);
}
#endif

void HalPowerManager::begin() {
  if (BoardConfig::ACTIVE.batteryAdc >= 0) {
    pinMode(BoardConfig::ACTIVE.batteryAdc, INPUT);
  }
  // Board charger setup (Picco SGM41562: stock charge voltage and limits); a
  // no-op on boards without a configurable charger.
  if (BatteryMonitor::configureCharger()) LOG_INF("PWR", "Charger configured");
  normalFreq = getCpuFrequencyMhz();
  modeMutex = xSemaphoreCreateMutex();
  assert(modeMutex != nullptr);
#ifdef CROSSPOINT_AUTO_LIGHT_SLEEP
#if !BOARD_HAS_PSRAM
#error \
    "CROSSPOINT_AUTO_LIGHT_SLEEP assumes a PSRAM board: min DFS = LOW_POWER_FREQ (80) keeps APB pinned at 80 MHz. On a non-PSRAM board LOW_POWER_FREQ is 10, and a 10 MHz APB under the lock-less peripheral drivers (SPI.writeBytes, Wire, LEDC) is unvalidated -- review before enabling."
#endif
  // Automatic light sleep: let esp_pm scale the clock between LOW_POWER_FREQ
  // and the boot clock, and light-sleep the chip whenever every task is idle
  // (FreeRTOS tickless idle) instead of burning the loop's delays awake. Needs
  // CONFIG_PM_ENABLE + CONFIG_FREERTOS_USE_TICKLESS_IDLE in the env's
  // sdkconfig; without them esp_pm_configure() fails and everything below
  // degrades to a logged no-op — including the manual DFS this replaces, so
  // the flag and the sdkconfig must ship together (they do, in [env:x4pro-combo]).
  esp_pm_config_t pmCfg = {};
  pmCfg.max_freq_mhz = normalFreq > 0 ? normalFreq : 240;
  pmCfg.min_freq_mhz = LOW_POWER_FREQ;
  pmCfg.light_sleep_enable = true;
  const esp_err_t pmErr = esp_pm_configure(&pmCfg);
  if (pmErr != ESP_OK) {
    LOG_ERR("PWR", "esp_pm_configure failed (%d); auto light sleep unavailable", static_cast<int>(pmErr));
    return;
  }

  esp_pm_lock_handle_t active = nullptr;
  esp_pm_lock_handle_t render = nullptr;
  esp_pm_lock_handle_t noSleep = nullptr;
  esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "cpActive", &active);
  esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "cpRender", &render);
  esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "cpAwake", &noSleep);
  if (active == nullptr || render == nullptr || noSleep == nullptr) {
    // Locks are the only way back to full speed (and the only way to hold sleep
    // off for WiFi/USB) once this config is live, so a config applied without
    // them would strand the device at the floor. Revert to a fixed-max
    // no-sleep config and disable the feature for this session.
    LOG_ERR("PWR", "esp_pm lock creation failed; auto light sleep disabled");
    esp_pm_config_t fixed = {};
    fixed.max_freq_mhz = pmCfg.max_freq_mhz;
    fixed.min_freq_mhz = pmCfg.max_freq_mhz;
    fixed.light_sleep_enable = false;
    esp_pm_configure(&fixed);
    if (active != nullptr) esp_pm_lock_delete(active);
    if (render != nullptr) esp_pm_lock_delete(render);
    if (noSleep != nullptr) esp_pm_lock_delete(noSleep);
    return;
  }

  pmActiveLock = active;
  pmRenderLock = render;
  pmNoSleepLock = noSleep;
  // Boot continues at full speed; the first setPowerSaving(true) releases it.
  setPmLockHeld(pmActiveLock, pmActiveHeld, true);
  LOG_INF("PWR", "Auto light sleep on (DFS %d-%d MHz)", pmCfg.min_freq_mhz, pmCfg.max_freq_mhz);
#ifdef CROSSPOINT_PM_STATS
  // Registration copies the config (idle-task callbacks, exit only). Failure
  // costs the counters, never the feature.
  esp_pm_sleep_cbs_register_config_t lsCbs = {};
  lsCbs.exit_cb = lightSleepExitCb;
  if (esp_pm_light_sleep_register_cbs(&lsCbs) != ESP_OK) {
    LOG_ERR("PWR", "Light-sleep stats callback registration failed; LSSTATS stays at zero");
  }
#endif
#endif
}

#ifdef CROSSPOINT_AUTO_LIGHT_SLEEP
void HalPowerManager::setPmLockHeld(void* const lock, bool& held, const bool want) {
  if (lock == nullptr || held == want) {
    return;
  }
  auto* const handle = static_cast<esp_pm_lock_handle_t>(lock);
  if (want) {
    esp_pm_lock_acquire(handle);
  } else {
    esp_pm_lock_release(handle);
  }
  held = want;
}

#if defined(FREEINK_CAP_BLE_HID_HOST) && FREEINK_CAP_BLE_HID_HOST
// Builds with the page-turner radio: setPowerSaving() can run on the render
// task too (see noteBleActive() in the header), so the loop-task setters
// serialize with it on modeMutex. Nothing under it blocks (flag writes and one
// esp_pm acquire/release), and no caller holds modeMutex already: the only
// holder, setPowerSaving(), calls updateNoLightSleepLock() directly.
namespace {
class PmFlagsGuard {
  SemaphoreHandle_t mutex;

 public:
  explicit PmFlagsGuard(SemaphoreHandle_t m) : mutex(m) {
    if (mutex) xSemaphoreTake(mutex, portMAX_DELAY);
  }
  ~PmFlagsGuard() {
    if (mutex) xSemaphoreGive(mutex);
  }
  PmFlagsGuard(const PmFlagsGuard&) = delete;
  PmFlagsGuard& operator=(const PmFlagsGuard&) = delete;
};
}  // namespace
#define PM_FLAGS_GUARD() PmFlagsGuard pmFlagsGuard(modeMutex)
#else
#define PM_FLAGS_GUARD() \
  do {                   \
  } while (false)
#endif

void HalPowerManager::updateNoLightSleepLock() {
#if defined(FREEINK_CAP_BLE_HID_HOST) && FREEINK_CAP_BLE_HID_HOST
  setPmLockHeld(pmNoSleepLock, pmNoSleepHeld, pmWifiBlocked || pmUsbBlocked || pmBleBlocked);
#else
  setPmLockHeld(pmNoSleepLock, pmNoSleepHeld, pmWifiBlocked || pmUsbBlocked);
#endif
}

void HalPowerManager::noteUsbConnected(const bool connected) {
  PM_FLAGS_GUARD();
  pmUsbBlocked = connected;
  updateNoLightSleepLock();
}

void HalPowerManager::noteWifiEnabled(const bool enabled) {
  PM_FLAGS_GUARD();
  pmWifiBlocked = enabled;
  updateNoLightSleepLock();
}

#if defined(FREEINK_CAP_BLE_HID_HOST) && FREEINK_CAP_BLE_HID_HOST
void HalPowerManager::noteBleActive(const bool active) {
  PM_FLAGS_GUARD();
  if (active != pmBleBlocked) {
    LOG_DBG("PWR", "Bluetooth radio %s: light sleep %s", active ? "up" : "stopped", active ? "held off" : "allowed");
  }
  pmBleBlocked = active;
  updateNoLightSleepLock();
}
#endif
#undef PM_FLAGS_GUARD
#endif

void HalPowerManager::setPowerSaving(bool enabled) {
  if (normalFreq <= 0) {
    return;  // invalid state
  }

  auto wifiMode = WiFi.getMode();
  if (wifiMode != WIFI_MODE_NULL) {
    // Wifi is active, force disabling power saving
    enabled = false;
  }

  // Held across the check and the switch: a Lock taken in between would find full speed, do
  // nothing, and then run at LOW_POWER_FREQ until the next key press.
  xSemaphoreTake(modeMutex, portMAX_DELAY);
#ifdef CROSSPOINT_AUTO_LIGHT_SLEEP
  // PM mode: "power saving" means releasing the interactive CPU_FREQ_MAX lock
  // and letting DFS drop to the floor with tickless light sleep between wakes.
  // Render Locks hold their own counted lock, so no mode bookkeeping is
  // consulted here — the PM subsystem arbitrates the concurrent requests.
  // modeMutex (upstream #3847) still brackets this path, so the held-flag
  // bookkeeping below is serialized the same way upstream's switch is. Nothing
  // under it blocks: esp_pm_lock_acquire/release are short critical sections.
  if (pmActiveLock == nullptr) {
    xSemaphoreGive(modeMutex);
    return;  // esp_pm unavailable; no manual DFS either (see begin())
  }
  // Sleep is also suppressed outright while WiFi is up. Capping the clock is
  // not enough on this path: unlike the manual-DFS branch below, where "no
  // power saving" simply meant staying at full speed, light sleep here would
  // halt the whole chip and drop the association. Sampled from the same
  // WiFi.getMode() read the branch above already does. Under modeMutex, which
  // the note*() setters also take in builds with the page turner's radio (where
  // this can run on the render task too), so the halves never race.
  pmWifiBlocked = wifiMode != WIFI_MODE_NULL;
  updateNoLightSleepLock();
  if (enabled == pmActiveHeld) {  // the lock state is about to change
    if (enabled) {
      LOG_DBG("PWR", "Going to low-power mode (pm)");
    } else {
      LOG_DBG("PWR", "Restoring full speed (pm)");
    }
  }
  setPmLockHeld(pmActiveLock, pmActiveHeld, !enabled);
  isLowPower = enabled;
#else
  const LockMode mode = currentLockMode;

  if (mode == None && enabled && !isLowPower) {
    LOG_DBG("PWR", "Going to low-power mode");
    if (!setCpuFrequencyMhz(LOW_POWER_FREQ)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", LOW_POWER_FREQ);
      xSemaphoreGive(modeMutex);
      return;
    }
    isLowPower = true;

  } else if ((!enabled || mode != None) && isLowPower) {
    LOG_DBG("PWR", "Restoring normal CPU frequency");
    if (!setCpuFrequencyMhz(normalFreq)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", normalFreq);
      xSemaphoreGive(modeMutex);
      return;
    }
    isLowPower = false;
  }

  // Otherwise, no change needed
#endif
  xSemaphoreGive(modeMutex);
}

void HalPowerManager::startDeepSleep(HalGPIO& gpio, const bool wakeOnHeldButton) const {
#ifdef CROSSPOINT_AUTO_LIGHT_SLEEP
  // esp_pm's auto light sleep keeps ESP_SLEEP_WAKEUP_TIMER armed: esp_pm_configure()
  // with light_sleep_enable enables the RTC timer trigger globally, and every tickless
  // window re-arms it with that window's duration. esp_sleep's wakeup config is shared
  // with deep sleep — and the S3 deep-sleep path applies it with no minimum-duration
  // guard — so "off" would become a nap of whatever the last light-sleep window was,
  // and the device would boot-loop instead of powering down. Reconfiguring with light
  // sleep disabled is the documented way out: it disarms the timer source itself.
  // Done first, so nothing can re-arm the timer during the power-button-release wait
  // at the bottom of this function.
  esp_pm_config_t pmOff = {};
  pmOff.max_freq_mhz = normalFreq > 0 ? normalFreq : 240;
  pmOff.min_freq_mhz = pmOff.max_freq_mhz;
  pmOff.light_sleep_enable = false;
  esp_pm_configure(&pmOff);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);  // belt and braces
#endif
#if FREEINK_DEVICE_EEGO_A4 || FREEINK_DEVICE_PICCO
  // The frontlight driver and touch share I2C; turn the light off before touch
  // releases the bus. On Picco this also puts the TMA525C to sleep.
  Frontlight.setOn(false);
  gpio.prepareForDeepSleep();
#endif
#ifdef ENABLE_SERIAL_LOG
  // Tear down HWCDC so the host sees a clean disconnect and the peripheral
  // doesn't hold power domains that interfere with USB-powered GPIO wake.
  // logSerial is the raw HWCDC reference; Serial is the MySerialImpl proxy
  // (which doesn't expose end()).
  logSerial.end();
#endif

#if !SOC_PM_SUPPORT_EXT1_WAKEUP
  if (gpio.isXteinkDevice()) {
    // GPIO13 gates the battery MOSFET on both Xteink C3 boards; driving it low
    // is the battery power-off (the SDK wake source still handles USB power).
    // Release any surviving pad hold first: hold_en survives deep sleep via
    // the SDK's deepSleep() (esp_sleep_config_gpio_isolate +
    // gpio_deep_sleep_hold_en), and a held pad silently ignores the drive.
    gpio_hold_dis(XTEINK_C3_GPIO13);
    gpio_set_direction(XTEINK_C3_GPIO13, GPIO_MODE_OUTPUT);
    gpio_set_level(XTEINK_C3_GPIO13, 0);
    gpio_hold_en(XTEINK_C3_GPIO13);
  }
#endif

  // Hold every configured power-latch pin HIGH through deep sleep. These are
  // keep-alive enables (the X4 Pro's master peripheral rail on GPIO1, the
  // Sticky's PWR_HOLD/PWR_LOCK): deepSleep() isolates all pads
  // (esp_sleep_config_gpio_isolate), so a latch without an armed hold loses its
  // output driver and floats — on the X4 Pro the latch drops as soon as
  // external power leaves (serial/pogo adapter unplugged), and the next power-
  // button press cold-boots instead of fast-waking. holdPowerRails() asserted
  // the latches at boot but arms no sleep hold; arm it here instead. Skips
  // XTEINK_C3_GPIO13: it IS power.latch0 on the C3 Xteink boards, where the
  // block above drives it LOW on purpose (battery power-off).
  for (const int8_t pin : {BoardConfig::ACTIVE.power.latch0, BoardConfig::ACTIVE.power.latch1}) {
    if (pin < 0 || static_cast<gpio_num_t>(pin) == XTEINK_C3_GPIO13) continue;
    const auto g = static_cast<gpio_num_t>(pin);
    // Release any surviving pad hold first: a held pad silently ignores the
    // drive below (same trap as the GPIO13 block above).
    gpio_hold_dis(g);
    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);
    gpio_hold_en(g);
  }

  // Cut the gated peripheral rails (touch/SD/EPD on boards like the Sticky) and
  // hold the enables off through deep sleep — otherwise the GT911 and SD card
  // stay powered all through "off" and drain the battery. No-op on boards with
  // no switched rails (X4/X3). Trade-off: no touch-to-wake; wake is the power
  // button. Must run after display.deepSleep() so the panel controller gets its
  // deep-sleep command while its rail is still up (enterDeepSleep() in main.cpp
  // guarantees that ordering).
  freeink::PowerManager::powerDownRailsForSleep();

#if FREEINK_DEVICE_PAPERMONO
  // Its power button is behind the M5PM1 PMIC rather than an ESP GPIO, so
  // normal GPIO deep sleep would have no wake source. Ask the PMIC to shut the
  // device down; a button click then restarts it through a cold boot.
  if (freeink::m5pm1::requestShutdown()) {
    delay(1000);  // allow the PMIC firmware time to drop power
  }
#endif
#if FREEINK_DEVICE_METALIO_EINK4
  // Deep sleep leaves the board, 4G modem and audio module powered, so cut
  // power instead; the button cold-boots it. Returns only on USB power.
  freeink::metalio::powerOff();
#endif

  if (wakeOnHeldButton) {
    freeink::PowerManager::armPowerButtonWakeup();
    freeink::PowerManager::deepSleep();
  }
  // Waits for the power button to be physically released (so holding it doesn't
  // immediately wake the device again), then arms the wake source and sleeps.
  freeink::PowerManager::deepSleepUntilPowerButton();
}

#if FREEINK_DEVICE_PICCO
// ponytail: 30 s poll; the SGM41562 status is I2C-only, so USB unplug and
// charge progress are only seen when the timer fires.
static constexpr uint64_t USB_HOLD_POLL_US = 30ULL * 1000 * 1000;

bool HalPowerManager::holdWhileUsbPowered(HalGPIO& gpio, void (*onStatus)(bool charging, uint16_t percent)) const {
  if (!gpio.isUsbConnected()) return false;
  LOG_DBG("PWR", "USB power present, holding in light sleep");
  const auto powerPin = static_cast<gpio_num_t>(BoardConfig::ACTIVE.input.power);
  // The press that requested sleep may still be down; it must not end the hold.
  while (digitalRead(powerPin) == LOW) delay(10);  // Picco power button is active-low
  const BatteryMonitor battery;
  int lastCharging = -1;
  int lastPercent = -1;
  while (gpio.isUsbConnected()) {
    const bool charging = battery.isCharging();
    const uint16_t percent = getBatteryPercentage();
    if (static_cast<int>(charging) != lastCharging || percent != lastPercent) {
      lastCharging = charging;
      lastPercent = percent;
      onStatus(charging, percent);
    }
    esp_sleep_enable_timer_wakeup(USB_HOLD_POLL_US);
    gpio_wakeup_enable(powerPin, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
    esp_light_sleep_start();
    gpio_wakeup_disable(powerPin);
    // gpio_wakeup_disable() keeps the LOW_LEVEL type, and a later pinMode() would
    // enable it as an interrupt that storms while the button is held.
    gpio_set_intr_type(powerPin, GPIO_INTR_DISABLE);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if (digitalRead(powerPin) == LOW) return true;
  }
  return false;
}
#endif

bool HalPowerManager::readBatteryPercentage(uint16_t& percent) const {
  static const BatteryMonitor battery;
  return battery.readPercentageChecked(percent);
}

uint16_t HalPowerManager::getBatteryPercentage() const {
  static const BatteryMonitor battery;
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    const unsigned long now = millis();
    if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
      return _batteryCachedPercent;
    }

    _batteryLastPollMs = now;
    uint16_t percent = 0;
    if (!battery.readPercentageChecked(percent)) {
      return _batteryCachedPercent;
    }
    _batteryCachedPercent = percent;
    return _batteryCachedPercent;
  }

  // smooth the battery %. Same poll throttle as the gauge branch above: the
  // ADC read + EMA step otherwise runs on EVERY call, and callers that redraw
  // the status bar several times per frame (the reader's per-band grayscale
  // plane passes) would re-sample mid-frame — a percent flip between bands
  // tears the bar across a band seam.
  const unsigned long now = millis();
  if (_batteryCachedPercent != 0 && _batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
    return _batteryCachedPercent / 10;
  }
  _batteryLastPollMs = now;
  if (_batteryCachedPercent == 0) {
    _batteryCachedPercent = 10 * battery.readPercentage();
  } else {
    _batteryCachedPercent = (_batteryCachedPercent * 9 + battery.readPercentage() * 10) / 10;
  }
  return _batteryCachedPercent / 10;
}

#ifdef CROSSPOINT_AUTO_LIGHT_SLEEP
HalPowerManager::Lock::Lock() {
  // esp_pm locks are counted, so concurrent Locks compose naturally — the
  // manual-DFS path's one-Lock-at-a-time limitation does not apply here. valid
  // records whether this instance took a reference, so the dtor returns exactly
  // the ones the ctor took.
  valid = powerManager.pmRenderLock != nullptr;
  if (valid) {
    esp_pm_lock_acquire(static_cast<esp_pm_lock_handle_t>(powerManager.pmRenderLock));
  }
}

HalPowerManager::Lock::~Lock() {
  if (valid) {
    esp_pm_lock_release(static_cast<esp_pm_lock_handle_t>(powerManager.pmRenderLock));
  }
}
#else
HalPowerManager::Lock::Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  // Current limitation: only one lock at a time
  if (powerManager.currentLockMode != None) {
    LOG_ERR("PWR", "Lock already held, ignore");
    valid = false;
  } else {
    powerManager.currentLockMode = NormalSpeed;
    valid = true;
  }
  xSemaphoreGive(powerManager.modeMutex);
  if (valid) {
    // Immediately restore normal CPU frequency if currently in low-power mode
    powerManager.setPowerSaving(false);
  }
}

HalPowerManager::Lock::~Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  if (valid) {
    powerManager.currentLockMode = None;
  }
  xSemaphoreGive(powerManager.modeMutex);
}
#endif
