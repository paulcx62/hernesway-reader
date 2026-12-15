#include "HerneswayReaderActivity.h"

#include <Bitmap.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalStorage.h>
#include <Logging.h>
#include <TrustedTime.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_system.h>
#include <mbedtls/sha256.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "CrossPointSettings.h"
#include "HerneswayCover.h"
#include "HerneswayCoverStore.h"
#include "HerneswayKeys.h"
#include "HerneswayLand.h"
#include "HerneswaySleepScreen.h"
#include "ReaderUtils.h"
#include "SdCardFontSystem.h"
#include "activities/RenderLock.h"
#include "activities/settings/TextSettingsActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

using namespace hernesway;

namespace {
constexpr const char* TAG = "HWB";
constexpr const char* READINGS_DIR = "/hernesway/readings";
// Present on the card (development builds only): show "Last time…" on every opening of a reading past its first page.
constexpr const char* ALWAYS_RECAP_PATH = "/hernesway/always-recap";
// The recap's journal summary is at most this many lines.
constexpr int RECAP_LINES = 3;

// True for the first opening of a reading after a power-on when the clock can't
// be trusted (no RTC), so the time away is unknown. Read lazily, after the IDF
// has recorded the reset reason.
bool takeFirstOpenAfterUntrustedPowerOn() {
  static bool pending = esp_reset_reason() == ESP_RST_POWERON && !halClock.isAvailable();
  const bool was = pending;
  pending = false;
  return was;
}
// Story styles: REGULAR, BOLD and ITALIC.
constexpr uint8_t STYLE_MASK = 0x07;
// Core's block cache (S4 v2 ruling, 11 Dec 2026). Raise to 2 MB if hub turns feel slow.
constexpr uint32_t BLOCK_CACHE_BYTES = 1024u * 1024u;
// A turn still running after this long shows the "turning" cue. Segment hand-offs take
// 1.4-2.4 s; ordinary turns on the owner's full read had a p95 of 291 ms.
constexpr uint32_t TURN_CUE_AFTER_MS = 700;
// While a book is open, heap allocations above this size go to PSRAM, keeping
// internal RAM for the display, SD and USB drivers.
constexpr size_t EXTMEM_THRESHOLD_OPEN = 64;
// A save larger than this is not read: a whole reading's save is under 100 KB.
constexpr size_t MAX_SAVE_BYTES = 1024u * 1024u;
// Core's answers that mean the save itself is damaged or not for this book. Only
// these set a save aside; a read error or lack of memory leaves it in place.
bool saveIsUnusable(const HwStatus st) {
  return st == HwStatus::ErrSaveCorrupt || st == HwStatus::ErrSaveFormat || st == HwStatus::ErrUnsupportedVersion ||
         st == HwStatus::ErrSaveDigestMismatch;
}
#ifdef CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL
constexpr size_t EXTMEM_THRESHOLD_DEFAULT = CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL;
#else
constexpr size_t EXTMEM_THRESHOLD_DEFAULT = 4096;
#endif

std::string view(const HwStrView& v) { return v.data ? std::string(v.data, v.len) : std::string(); }

std::string clockText(uint16_t minutes) {
  char buf[8];
  std::snprintf(buf, sizeof(buf), "%02u:%02u", unsigned((minutes / 60) % 24), unsigned(minutes % 60));
  return buf;
}

// The header as two parts: the first (bold) and the second (regular, may be empty).
void headerLines(const HwPageHeader& h, std::string& first, std::string& second) {
  const std::string label = view(h.headerLabel);
  second.clear();
  switch (h.mode) {
    case HwHeaderMode::Epilogue:
    case HwHeaderMode::EndOfChapter:
    case HwHeaderMode::CustomText:
      first = label;
      return;
    case HwHeaderMode::DayOnly:
      first = label + " " + std::to_string(h.day);
      return;
    case HwHeaderMode::Standard:
    default:
      break;
  }
  first = label + " " + std::to_string(h.day);
  const std::string place = view(h.place);
  if (!place.empty()) first += " \xC2\xB7 " + place;
  second = clockText(h.clockMinutes);
  const std::string weather = view(h.weather);
  if (!weather.empty()) second += " \xC2\xB7 " + weather;
}

struct Token {
  std::string text;
  EpdFontFamily::Style style;
  // Where the word sits in the page prose (story pages only), as hwreadings::TextWord.
  uint32_t rawStart = 0;
  uint32_t rawEnd = 0;
  uint32_t erased[2] = {0, 0};
  int erasedCount = 0;
  // A first-time lexicon word: the term and the underlined part of `text`.
  int16_t lexTerm = -1;
  uint16_t lexStart = 0;
  uint16_t lexLen = 0;
};

// The words of a paragraph in the reader's styles: *text* runs are italic, everything else `base`.
std::vector<Token> tokenize(const std::string& para, EpdFontFamily::Style base, uint32_t paraStart = 0) {
  std::vector<Token> out;
  for (auto& w : hwreadings::splitWords(para, paraStart)) {
    Token t;
    t.text = std::move(w.text);
    t.style = w.italic ? EpdFontFamily::ITALIC : base;
    t.rawStart = w.rawStart;
    t.rawEnd = w.rawEnd;
    t.erased[0] = w.erased[0];
    t.erased[1] = w.erased[1];
    t.erasedCount = w.erasedCount;
    out.push_back(std::move(t));
  }
  return out;
}
}  // namespace

// ---------------------------------------------------------------------------
// Platform hooks for Core

size_t HerneswayReaderActivity::readBytesCb(void* ud, uint64_t offset, void* dst, size_t len) {
  auto* self = static_cast<HerneswayReaderActivity*>(ud);
  if (!self->bookFile.seek64(offset)) return 0;
  size_t done = 0;
  auto* out = static_cast<uint8_t*>(dst);
  while (done < len) {
    const int n = self->bookFile.read(out + done, len - done);
    if (n <= 0) break;
    done += static_cast<size_t>(n);
  }
  return done;
}

void* HerneswayReaderActivity::allocCb(void* ud, size_t bytes, size_t alignment) {
  auto* self = static_cast<HerneswayReaderActivity*>(ud);
  if (bytes == 0) bytes = 1;
  if (alignment < sizeof(void*)) alignment = sizeof(void*);
  void* p = heap_caps_aligned_alloc(alignment, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) {
    LOG_ERR(TAG, "Core alloc of %u B failed (PSRAM free %u, largest %u)", unsigned(bytes),
            unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
            unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
    return nullptr;
  }
  self->coreLiveBytes += heap_caps_get_allocated_size(p);
  self->corePeakBytes = std::max(self->corePeakBytes, self->coreLiveBytes);
  return p;
}

void HerneswayReaderActivity::freeCb(void* ud, void* ptr) {
  if (!ptr) return;
  auto* self = static_cast<HerneswayReaderActivity*>(ud);
  const size_t sz = heap_caps_get_allocated_size(ptr);
  self->coreLiveBytes = self->coreLiveBytes >= sz ? self->coreLiveBytes - sz : 0;
  heap_caps_free(ptr);
}

void HerneswayReaderActivity::logCb(void*, HwLogLevel level, const char* msg) {
  if (level == HwLogLevel::Error) {
    LOG_ERR(TAG, "Core: %s", msg);
  } else {
    LOG_INF(TAG, "Core: %s", msg);
  }
}

// ---------------------------------------------------------------------------
// The Core task

void HerneswayReaderActivity::coreTaskMain(void* arg) {
  auto* self = static_cast<HerneswayReaderActivity*>(arg);
  for (;;) {
    xSemaphoreTake(self->coreStart, portMAX_DELAY);
    if (self->coreQuit) break;
    self->coreJobFn(self->coreJobArg);
    xSemaphoreGive(self->coreDone);
  }
  xSemaphoreGive(self->coreDone);
  vTaskSuspend(nullptr);
}

bool HerneswayReaderActivity::startCoreTask() {
  if (coreTask) return true;
  coreMutex = xSemaphoreCreateMutex();
  coreStart = xSemaphoreCreateBinary();
  coreDone = xSemaphoreCreateBinary();
  coreTcb = static_cast<StaticTask_t*>(heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  coreStack = static_cast<StackType_t*>(heap_caps_malloc(CORE_STACK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!coreMutex || !coreStart || !coreDone || !coreTcb || !coreStack) {
    LOG_ERR(TAG, "Could not set up the Core task");
    stopCoreTask();
    return false;
  }
  coreQuit = false;
  coreTask = xTaskCreateStaticPinnedToCore(&HerneswayReaderActivity::coreTaskMain, "HwCore", CORE_STACK_BYTES, this,
                                           uxTaskPriorityGet(nullptr), coreStack, coreTcb, xPortGetCoreID());
  if (!coreTask) {
    LOG_ERR(TAG, "Could not start the Core task");
    stopCoreTask();
    return false;
  }
  LOG_INF(TAG, "Core task up: %u KB stack in PSRAM", unsigned(CORE_STACK_BYTES / 1024));
  return true;
}

void HerneswayReaderActivity::stopCoreTask() {
  if (coreTask) {
    xSemaphoreTake(coreMutex, portMAX_DELAY);
    coreQuit = true;
    xSemaphoreGive(coreStart);
    xSemaphoreTake(coreDone, portMAX_DELAY);
    vTaskDelete(coreTask);
    coreTask = nullptr;
    xSemaphoreGive(coreMutex);
  }
  if (coreStack) heap_caps_free(coreStack);
  if (coreTcb) heap_caps_free(coreTcb);
  coreStack = nullptr;
  coreTcb = nullptr;
  if (coreDone) vSemaphoreDelete(coreDone);
  if (coreStart) vSemaphoreDelete(coreStart);
  if (coreMutex) vSemaphoreDelete(coreMutex);
  coreDone = coreStart = coreMutex = nullptr;
}

// ---------------------------------------------------------------------------
// Book, readings and saves

namespace {
std::string headerTitle(const HwPageHeader& h) {
  return hwreadings::endOfDayTitle(view(h.headerLabel), h.day, view(h.endPlace), view(h.place));
}

// Storage.replaceFile moves the old file to <path>.bak while it swaps in the
// new one; power lost in between leaves the .bak. The SDK restores it (keeping
// the .bak even if the new file landed, so at most one turn is lost).
void recoverBackup(const std::string& path) {
  if (!Storage.recoverWrittenFile(path.c_str())) LOG_ERR(TAG, "Could not recover %s", path.c_str());
}

// Writes data to path through a temporary file; the old file survives any failure.
bool writeReplacing(const std::string& path, const uint8_t* data, size_t len) {
  const std::string tmp = path + ".tmp";
  HalFile f;
  bool ok = Storage.openFileForWrite(TAG, tmp, f) && f.write(data, len) == len;
  if (f.isOpen()) {
    f.flush();
    ok = f.close() && ok;
  }
  if (!ok || !Storage.replaceFile(tmp.c_str(), path.c_str())) {
    Storage.remove(tmp.c_str());
    return false;
  }
  return true;
}
}  // namespace

std::string HerneswayReaderActivity::readingsDir() const { return std::string(READINGS_DIR) + "/" + bookId; }

std::string HerneswayReaderActivity::savePath(const uint16_t number) const {
  return readingsDir() + "/r" + std::to_string(number) + ".hws2";
}

bool HerneswayReaderActivity::openCore() {
  openStatus = HwStatus::Ok;
  if (!Storage.openFileForRead(TAG, bookPath, bookFile)) {
    LOG_ERR(TAG, "Cannot open %s", bookPath.c_str());
    bookFileMissing = true;
    return false;
  }
  savedExtmemThreshold = EXTMEM_THRESHOLD_DEFAULT;
  heap_caps_malloc_extmem_enable(EXTMEM_THRESHOLD_OPEN);

  if (!startCoreTask()) return false;

  platform.userData = this;
  platform.readBytes = &HerneswayReaderActivity::readBytesCb;
  platform.alloc = &HerneswayReaderActivity::allocCb;
  platform.free = &HerneswayReaderActivity::freeCb;
  platform.log = &HerneswayReaderActivity::logCb;

  HwOpenConfig cfg{};
  // The keys this build trusts (HerneswayKeys.h): the owner's production keys, and the
  // development key only in a development build (HERNESWAY_DEV, set in env:x4pro).
  for (const auto& key : hernesway_keys::TRUSTED) cfg.trustedKeys[cfg.trustedKeyCount++] = key.bytes;
  cfg.allowDevSigned = hernesway_keys::DEV_BUILD;
  cfg.enableDiagnostics = hernesway_keys::DEV_BUILD;  // block counts for the per-turn log
  cfg.blockCacheBytes = BLOCK_CACHE_BYTES;
  cfg.verifySegmentChecksums = true;

  const uint32_t t0 = millis();
  HwStatus st = HwStatus::ErrInternal;
  onCore([&] { st = openBook(platform, cfg, &book); });
  if (st != HwStatus::Ok) {
    LOG_ERR(TAG, "openBook failed: %d", int(st));
    openStatus = st;
    book = nullptr;
    return false;
  }
  HwBookInfo info{};
  onCore([&] { bookInfo(book, &info); });
  bookId = view(info.bookId);
  title = "Hernesway";
  const char* signedBy = info.verifiedKeySlot >= 0 && size_t(info.verifiedKeySlot) < hernesway_keys::TRUSTED.size()
                             ? hernesway_keys::TRUSTED[info.verifiedKeySlot].name
                             : "?";
  LOG_INF(TAG, "Opened %s (%s), %u segments, resident %u B, %s, signed with the %s key, in %u ms", bookId.c_str(),
          view(info.editionLabel).c_str(), info.segmentCount, unsigned(info.residentBytes),
          info.devSigned ? "dev-signed" : "release", signedBy, unsigned(millis() - t0));
  return !bookId.empty();
}

void HerneswayReaderActivity::closeCore() {
  closeCurrentReading();
  if (book) {
    onCore([&] { closeBook(book); });
    book = nullptr;
  }
  stopCoreTask();
  if (bookFile.isOpen()) bookFile.close();
  if (savedExtmemThreshold) {
    heap_caps_malloc_extmem_enable(savedExtmemThreshold);
    savedExtmemThreshold = 0;
  }
}

bool HerneswayReaderActivity::loadReadingsIndex() {
  readings = hwreadings::Index{};
  const std::string dir = readingsDir();
  const std::string indexPath = dir + "/index.txt";
  recoverBackup(indexPath);
  std::string text;
  const bool parsed = Storage.exists(indexPath.c_str()) && Storage.readFileToString(TAG, indexPath, 16 * 1024, text) &&
                      hwreadings::parse(text, readings);
  if (!parsed) readings = hwreadings::Index{};

  // The saves on the card are the truth: any the index lacks are added back.
  std::vector<uint16_t> onCard;
  HalFile root = Storage.open(dir.c_str());
  if (root && root.isDirectory()) {
    char name[32];
    for (HalFile entry = root.openNextFile(); entry; entry = root.openNextFile()) {
      if (entry.isDirectory() || entry.getName(name, sizeof(name)) == 0) continue;
      const uint16_t n = hwreadings::numberFromSaveName(name);
      if (n && std::find(onCard.begin(), onCard.end(), n) == onCard.end()) onCard.push_back(n);
    }
  }
  for (const uint16_t n : onCard) recoverBackup(savePath(n));
  bool changed = hwreadings::reconcile(readings, onCard) || !parsed;

  // Before v3.6 a book had one save, /hernesway/readings/<bookId>.hws2: it becomes a reading, unchanged.
  const std::string legacy = std::string(READINGS_DIR) + "/" + bookId + ".hws2";
  recoverBackup(legacy);
  if (Storage.exists(legacy.c_str())) {
    uint16_t n = readings.nextNumber();
    while (Storage.exists(savePath(n).c_str())) n++;
    Storage.mkdir(dir.c_str());
    if (!Storage.rename(legacy.c_str(), savePath(n).c_str())) {
      LOG_ERR(TAG, "Could not move %s; not opening the book", legacy.c_str());
      return false;
    }
    hwreadings::Entry e;
    e.number = n;
    readings.entries.push_back(e);
    readings.current = n;
    changed = true;
    LOG_INF(TAG, "Moved %s to Reading %u", legacy.c_str(), unsigned(n));
  }
  if (changed && !readings.entries.empty()) saveReadingsIndex();
  LOG_INF(TAG, "%u reading(s), current %u%s", unsigned(readings.entries.size()), unsigned(readings.current),
          parsed ? "" : " (index rebuilt)");
  return true;
}

void HerneswayReaderActivity::saveReadingsIndex() {
  const std::string dir = readingsDir();
  Storage.mkdir(dir.c_str());
  const std::string path = dir + "/index.txt";
  const std::string text = hwreadings::serialize(readings);
  if (!writeReplacing(path, reinterpret_cast<const uint8_t*>(text.data()), text.size())) {
    LOG_ERR(TAG, "Could not save the readings index");
  }
}

void HerneswayReaderActivity::closeCurrentReading() {
  if (reading) {
    onCore([&] { closeReading(reading); });
    reading = nullptr;
  }
  readingNumber = 0;
}

bool HerneswayReaderActivity::openReading(const uint16_t number) {
  // Turns within a page and stepping through a multi-page turn aren't saved as they happen: keep the open reading's
  // place.
  saveProgress();
  closeCurrentReading();
  restoreFailed = false;
  restoreMayRetry = false;
  const std::string path = savePath(number);
  recoverBackup(path);
  HalFile f;
  const bool hadSave = Storage.exists(path.c_str());
  if (hadSave && Storage.openFileForRead(TAG, path, f)) {
    const size_t len = f.fileSize();
    HwStatus st = HwStatus::ErrSaveCorrupt;  // an oversized save is not a save this reader wrote
    uint8_t* buf = nullptr;
    if (len > MAX_SAVE_BYTES) {
      LOG_ERR(TAG, "Reading %u: save is %u B, over the %u B limit", unsigned(number), unsigned(len),
              unsigned(MAX_SAVE_BYTES));
    } else {
      st = HwStatus::ErrIo;
      buf = static_cast<uint8_t*>(heap_caps_malloc(len ? len : 1, MALLOC_CAP_SPIRAM));
      size_t got = 0;
      if (buf) {
        while (got < len) {
          const int n = f.read(buf + got, len - got);
          if (n <= 0) break;
          got += static_cast<size_t>(n);
        }
      }
      if (!buf) st = HwStatus::ErrOutOfMemory;
      if (buf && got == len) onCore([&] { st = restoreBinary(book, buf, len, &reading); });
    }
    f.close();
    heap_caps_free(buf);
    if (st != HwStatus::Ok && !saveIsUnusable(st)) {
      // Not the save's fault (a card read or memory): keep it where it is and say so.
      reading = nullptr;
      restoreFailed = true;
      LOG_ERR(TAG, "Reading %u could not be read now (%d); save left in place", unsigned(number), int(st));
      restoreMayRetry = true;
      return false;
    }
    if (st != HwStatus::Ok) {
      reading = nullptr;
      restoreFailed = true;
      // The unreadable save is set aside under a free .old name, never deleted, and leaves the list.
      // If it can't be moved it stays in the list, and opening it says so again.
      std::string old = path + ".old";
      for (int i = 2; Storage.exists(old.c_str()) && i <= 9; i++) old = path + ".old" + std::to_string(i);
      if (Storage.exists(old.c_str()) || !Storage.rename(path.c_str(), old.c_str())) {
        LOG_ERR(TAG, "Reading %u could not be restored (%d) or set aside; left in place", unsigned(number), int(st));
        return false;
      }
      LOG_ERR(TAG, "Reading %u could not be restored (%d); kept as %s", unsigned(number), int(st), old.c_str());
      readings.entries.erase(std::remove_if(readings.entries.begin(), readings.entries.end(),
                                            [&](const hwreadings::Entry& e) { return e.number == number; }),
                             readings.entries.end());
      if (readings.current == number) readings.current = readings.entries.empty() ? 0 : readings.entries.back().number;
      saveReadingsIndex();
      return false;
    }
  } else if (hadSave) {
    LOG_ERR(TAG, "Reading %u: save could not be opened", unsigned(number));
    restoreFailed = true;
    restoreMayRetry = true;
    return false;
  }

  hwreadings::Entry* entry = readings.find(number);
  if (!entry) {
    readings.entries.push_back(hwreadings::Entry{});
    entry = &readings.entries.back();
    entry->number = number;
  }
  if (!reading) {
    // No save yet: begin this reading under its number.
    char readingId[24];
    std::snprintf(readingId, sizeof(readingId), "x4-%08lx", static_cast<unsigned long>(esp_random()));
    HwStatus st = HwStatus::ErrInternal;
    onCore([&] { st = newReading(book, computeIdentitySeedUtf8(readingId, std::strlen(readingId)), &reading); });
    if (st != HwStatus::Ok) {
      LOG_ERR(TAG, "newReading failed: %d", int(st));
      reading = nullptr;
      return false;
    }
    *entry = hwreadings::Entry{};
    entry->number = number;
    entry->begun = trustedtime::trustedNow();
    LOG_INF(TAG, "Reading %u begun (%s)", unsigned(number), readingId);
  }

  const int64_t lastRead = entry->lastRead;
  readingNumber = number;
  readings.current = number;
  host = HostScreen::None;
  underHost = HostScreen::None;
  underScreen = 0;
  hostLaidOut = false;
  highlight = -1;
  screenIndex = 0;
  laidOutPending = true;
  fullRefreshNext = true;
  HwPageView p{};
  uint32_t openedPage = 0;
  if (page(p)) {
    openedPage = p.pageIndex;
    // The screen and any end-of-day pause belong to the saved page only.
    if (entry->page == p.pageIndex) {
      screenIndex = entry->screen;
      if (entry->hostState == hwreadings::HostState::EndOfDay && !entry->endOfDayTitle.empty()) {
        endOfDayTitle = entry->endOfDayTitle;
        host = HostScreen::EndOfDay;
        screenIndex = 0;
      } else if (entry->hostState == hwreadings::HostState::EndOfBook && p.complete) {
        host = HostScreen::EndOfBook;
        screenIndex = 0;
      }
    }
    LOG_INF(TAG, "Reading %u at page %u (day %u)", unsigned(number), unsigned(p.pageIndex), p.header.day);
  }
  const bool due = hwreadings::recapDue(trustedtime::trustedNow(), lastRead, takeFirstOpenAfterUntrustedPowerOn()) ||
                   (hernesway_keys::DEV_BUILD && openedPage > 0 && Storage.exists(ALWAYS_RECAP_PATH));
  if (due) buildRecap();
  saveProgress();
  return true;
}

bool HerneswayReaderActivity::startNewReading() {
  // Never reuse a number that has a save on the card, even one the index has lost.
  uint16_t number = readings.nextNumber();
  while (Storage.exists(savePath(number).c_str()) || Storage.exists((savePath(number) + ".bak").c_str()) ||
         Storage.exists((savePath(number) + ".old").c_str())) {
    number++;
  }
  // openReading saves the open reading, then adds the new entry, so a failed start leaves none in the index.
  if (openReading(number)) return true;
  readings.entries.erase(std::remove_if(readings.entries.begin(), readings.entries.end(),
                                        [&](const hwreadings::Entry& e) { return e.number == number; }),
                         readings.entries.end());
  return false;
}

void HerneswayReaderActivity::saveProgress() {
  if (!reading || readingNumber == 0) return;
  size_t need = 0;
  HwStatus sizeSt = HwStatus::ErrInternal;
  onCore([&] { sizeSt = saveBinary(reading, nullptr, 0, &need); });
  if (sizeSt != HwStatus::Ok || need == 0) {
    LOG_ERR(TAG, "Could not size the save");
    return;
  }
  // Never write a save the reader would refuse to open; the last good save stays.
  if (need > MAX_SAVE_BYTES) {
    LOG_ERR(TAG, "Save of %u B is over the %u B limit; previous save kept", unsigned(need), unsigned(MAX_SAVE_BYTES));
    return;
  }
  auto* buf = static_cast<uint8_t*>(heap_caps_malloc(need, MALLOC_CAP_SPIRAM));
  if (!buf) {
    LOG_ERR(TAG, "No memory for the save (%u B)", unsigned(need));
    return;
  }
  size_t written = 0;
  bool ok = false;
  onCore([&] { ok = saveBinary(reading, buf, need, &written) == HwStatus::Ok; });
  if (ok) {
    Storage.mkdir(readingsDir().c_str());
    ok = writeReplacing(savePath(readingNumber), buf, written);
  }
  heap_caps_free(buf);
  if (!ok) LOG_ERR(TAG, "Could not save progress");

  if (hwreadings::Entry* e = readings.find(readingNumber)) {
    HwPageView p{};
    if (page(p)) {
      std::string head1, head2;
      headerLines(p.header, head1, head2);
      e->summary = head1;
      e->page = p.pageIndex;
    }
    const HostScreen placeHost = readingHost();
    e->screen = static_cast<uint16_t>(std::max(readingScreen(), 0));
    e->hostState = placeHost == HostScreen::EndOfDay    ? hwreadings::HostState::EndOfDay
                   : placeHost == HostScreen::EndOfBook ? hwreadings::HostState::EndOfBook
                                                        : hwreadings::HostState::None;
    e->endOfDayTitle = placeHost == HostScreen::EndOfDay ? endOfDayTitle : std::string();
    // -1: read, but the clock was unknown (the recap then falls back to power-on).
    const int64_t now = trustedtime::trustedNow();
    e->lastRead = now > 0 ? now : (e->lastRead > 0 ? e->lastRead : -1);
    readings.current = readingNumber;
    saveReadingsIndex();
  }
}

bool HerneswayReaderActivity::loadBook() {
  if (!openCore()) {
    closeCore();
    return false;
  }
  installCover();
  bool ok = loadReadingsIndex();
  if (!ok) {
    closeCore();
    return false;
  }
  if (readings.entries.empty()) {
    ok = startNewReading();
  } else if (readings.entries.size() == 1) {
    ok = openReading(readings.entries.front().number);
    if (!ok && restoreFailed) {
      // The book stays open so the reader can begin again.
      showUnopenable(restoreMessage());
      return true;
    }
  } else {
    showHost(HostScreen::Readings);
  }
  if (!ok) {
    closeCore();
    return false;
  }
  return true;
}

// A book that can't be opened gets a message and a way back, not a silent return to the library.
bool HerneswayReaderActivity::handleLoadFailure() {
  if (bookFileMissing) {
    showUnopenable("This book can\xE2\x80\x99t be found on the card.");
  } else if (openStatus == HwStatus::ErrBadSignature || openStatus == HwStatus::ErrBadMagic) {
    showUnopenable("This book can\xE2\x80\x99t be opened. It isn\xE2\x80\x99t a signed Hernesway book.");
  } else if (openStatus == HwStatus::ErrUnsupportedVersion) {
    showUnopenable("This book needs a newer version of Hernesway Reader.");
  } else if (openStatus != HwStatus::Ok) {
    showUnopenable("This book can\xE2\x80\x99t be opened. The file may be damaged.");
  } else {
    showUnopenable("This book can\xE2\x80\x99t be opened just now. Try again after restarting the reader.");
  }
  requestUpdate();
  return true;
}

HerneswayReaderActivity::~HerneswayReaderActivity() { closeCore(); }

void HerneswayReaderActivity::onExit() {
  // The ActivityManager calls onExit with the render lock already held (see
  // ActivityManager::exitActivity), and that lock is not recursive: taking it
  // here deadlocked the device on Home. The render task can't run meanwhile.
  saveProgress();
  ReaderActivity::onExit();
  screens.clear();
  closeCore();
}

// The cover thumbnail Home makes from the image beside the book (HerneswayCover); Home shows none
// when there is no image.
std::string HerneswayReaderActivity::getBookThumbBmpPath() const { return hernesway_cover::thumbTemplate(bookPath); }

void HerneswayReaderActivity::applyInitialOrientation() { renderer.setOrientation(GfxRenderer::Orientation::Portrait); }

// ---------------------------------------------------------------------------
// Page helpers

bool HerneswayReaderActivity::page(HwPageView& out) const {
  if (!reading) return false;
  HwStatus st = HwStatus::ErrInternal;
  onCore([&] { st = currentPage(reading, &out); });
  return st == HwStatus::Ok;
}

int HerneswayReaderActivity::availableChoices(const HwPageView& p) const {
  int n = 0;
  for (uint32_t i = 0; i < p.choiceCount; i++) {
    if (p.choices[i].available) n++;
  }
  return n;
}

bool HerneswayReaderActivity::realChoiceHere() const {
  HwPageView p{};
  return page(p) && p.atEdge && availableChoices(p) >= 2;
}

void HerneswayReaderActivity::layoutPage(const HwPageView& p) {
  screens.clear();
  lexiconCard = -1;
  const int fontId = SETTINGS.getReaderFontId();

  std::string head1, head2;
  headerLines(p.header, head1, head2);
  const std::string prose = view(p.prose);

  if (renderer.isSdCardFont(fontId)) {
    std::string all = head1 + " " + head2 + " " + prose;
    for (uint32_t i = 0; i < p.choiceCount; i++) all += " " + view(p.choices[i].label);
    renderer.ensureSdCardFontReady(fontId, all.c_str(), STYLE_MASK);
  }

  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int margin = SETTINGS.screenMargin;
  const int x0 = left + margin;
  const int width = renderer.getScreenWidth() - left - right - 2 * margin;
  const int y0 = top + margin;
  const int yMax = renderer.getScreenHeight() - bottom - margin;
  const int lineHeight = renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression());
  const int paraGap = lineHeight / 2;
  const int smallLine = renderer.getLineHeight(SMALL_FONT_ID);

  // Running head on continuation screens: the first header line, shortened to fit.
  runningHead = renderer.truncatedText(SMALL_FONT_ID, head1.c_str(), width);

  Screen screen;
  int y = y0;

  auto newScreen = [&]() {
    screens.push_back(std::move(screen));
    screen = Screen{};
    screen.ruleY = static_cast<int16_t>(y0 + smallLine + lineHeight / 4);
    y = y0 + smallLine + lineHeight / 2;
  };

  const int space = renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR);
  auto layoutTokens = [&](const std::vector<Token>& tokens, std::vector<Word>& sink, int indent, bool justify,
                          int& yRef, bool allowBreak) {
    size_t i = 0;
    while (i < tokens.size()) {
      if (allowBreak && yRef + lineHeight > yMax) newScreen();
      // Gather one line.
      std::vector<int> widths;
      int used = 0;
      size_t j = i;
      while (j < tokens.size()) {
        const int w = renderer.getTextAdvanceX(fontId, tokens[j].text.c_str(), tokens[j].style);
        const int need = (j == i ? 0 : space) + w;
        if (j > i && used + need > width - indent) break;
        widths.push_back(w);
        used += need;
        j++;
      }
      const bool lastLine = j >= tokens.size();
      const int gaps = static_cast<int>(j - i) - 1;
      const int extra = (justify && !lastLine && gaps > 0) ? (width - indent - used) : 0;
      int x = x0 + indent;
      for (size_t k = i; k < j; k++) {
        auto& target = allowBreak ? screen.words : sink;
        const Token& t = tokens[k];
        Word word{static_cast<int16_t>(x), static_cast<int16_t>(yRef), t.style, t.text};
        if (t.lexTerm >= 0) {
          word.lexTerm = t.lexTerm;
          word.underlineX = static_cast<int16_t>(
              t.lexStart == 0 ? 0 : renderer.getTextAdvanceX(fontId, t.text.substr(0, t.lexStart).c_str(), t.style));
          word.underlineWidth = static_cast<int16_t>(
              renderer.getTextAdvanceX(fontId, t.text.substr(t.lexStart, t.lexLen).c_str(), t.style));
        }
        target.push_back(std::move(word));
        const int idx = static_cast<int>(k - i);
        x += widths[idx] + space;
        if (extra > 0) x += extra / gaps + (idx < extra % gaps ? 1 : 0);
      }
      yRef += lineHeight;
      i = j;
    }
  };

  // Header block on the first screen: Day and place in bold, then time and
  // weather; each wraps to the page width.
  layoutTokens(tokenize(head1, EpdFontFamily::BOLD), screen.words, 0, false, y, false);
  if (!head2.empty()) layoutTokens(tokenize(head2, EpdFontFamily::REGULAR), screen.words, 0, false, y, false);
  screen.ruleY = static_cast<int16_t>(y + lineHeight / 4);
  y += lineHeight / 2;

  // Body. Lexicon words met here for the first time are underlined (Core marks them).
  for (const auto& para : hwreadings::splitParagraphs(prose)) {
    auto tokens = tokenize(para.second, EpdFontFamily::REGULAR, para.first);
    for (uint32_t m = 0; m < p.lexiconMarkCount; m++) {
      const HwLexiconMark& mark = p.lexiconMarks[m];
      if (!mark.firstExposure) continue;
      for (auto& t : tokens) {
        size_t shownStart = 0;
        size_t shownLen = 0;
        if (hwreadings::markInWord(t.rawStart, t.rawEnd, t.erased, t.erasedCount, mark.startByte, mark.byteLen,
                                   shownStart, shownLen)) {
          t.lexTerm = static_cast<int16_t>(mark.lexiconId);
          t.lexStart = static_cast<uint16_t>(shownStart);
          t.lexLen = static_cast<uint16_t>(shownLen);
        }
      }
    }
    layoutTokens(tokens, screen.words, 0, true, y, true);
    y += paraGap;
  }

  // Choices (live pages only): measure the block, move to a fresh screen if it does not fit.
  std::vector<ChoiceRow> rows;
  int blockHeight = lineHeight;  // ornament gap
  if (p.atEdge) {
    for (uint32_t i = 0; i < p.choiceCount; i++) {
      if (!p.choices[i].available) continue;
      ChoiceRow row;
      row.choiceId = p.choices[i].id;
      int rowY = 0;
      layoutTokens(tokenize(view(p.choices[i].label), EpdFontFamily::ITALIC), row.words, lineHeight, false, rowY,
                   false);
      row.height = static_cast<int16_t>(rowY + lineHeight / 3);
      blockHeight += row.height;
      rows.push_back(std::move(row));
    }
  }
  if (!rows.empty() && y + blockHeight > yMax) newScreen();
  if (!rows.empty()) {
    y += lineHeight / 2;  // the ornament is drawn in this gap
    for (auto& row : rows) {
      row.top = static_cast<int16_t>(y);
      for (auto& w : row.words) w.y = static_cast<int16_t>(w.y + y);
      y += row.height;
    }
    screen.choiceRows = std::move(rows);
  }
  screens.push_back(std::move(screen));
  laidOutPageIndex = p.pageIndex;
  laidOutAtEdge = p.atEdge;
}

int HerneswayReaderActivity::choiceRowAt(const int x, const int y) const {
  (void)x;
  if (screens.empty() || !onLastScreen()) return -1;
  const auto& rows = screens.back().choiceRows;
  for (size_t i = 0; i < rows.size(); i++) {
    if (y >= rows[i].top && y < rows[i].top + rows[i].height) return static_cast<int>(i);
  }
  return -1;
}

void HerneswayReaderActivity::logTurn(const char* what, const uint32_t fromPage, const uint32_t ms,
                                      const uint32_t pages) {
  HwDiagnostics d{};
  onCore([&] { getDiagnostics(book, &d); });
  LOG_INF(TAG, "%s from page %u: %u ms, %u page(s), %u blocks/%u B read | core %u KB (peak %u KB), cache %u KB", what,
          unsigned(fromPage), unsigned(ms), unsigned(pages), unsigned(d.lastTurnBlockReads),
          unsigned(d.lastTurnBytesRead), unsigned(coreLiveBytes / 1024), unsigned(corePeakBytes / 1024),
          unsigned(d.cacheBytesUsed / 1024));
  if (coreTask) {
    const unsigned freeMin = unsigned(uxTaskGetStackHighWaterMark(coreTask));
    LOG_INF(TAG, "Core stack: peak %u of %u KB", unsigned((CORE_STACK_BYTES - freeMin) / 1024),
            unsigned(CORE_STACK_BYTES / 1024));
  }
  LOG_INF(TAG, "Mem: internal free %u, min %u, largest %u | PSRAM free %u, largest %u",
          unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
          unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL)),
          unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
          unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
          unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
}

// ---------------------------------------------------------------------------
// Host screens

void HerneswayReaderActivity::showHost(const HostScreen screen) {
  // Entering an overlay from the reading's own screen keeps that screen for Continue.
  if (isOverlay(screen) && !isOverlay(host)) {
    underHost = host;
    underScreen = screenIndex;
  }
  host = screen;
  hostLaidOut = false;
  lexiconCard = -1;
  highlight = -1;
  screenIndex = 0;
  fullRefreshNext = true;
  if (screen == HostScreen::Readings || screen == HostScreen::Menu) {
    // The first row is already highlighted: one tap or long press takes it.
    highlight = 0;
  }
}

void HerneswayReaderActivity::continueReading() {
  recapJournal.clear();
  host = underHost;
  hostLaidOut = false;
  highlight = -1;
  screenIndex = underHost == HostScreen::None ? underScreen : 0;
  laidOutPending = true;
  fullRefreshNext = true;
  underHost = HostScreen::None;
  underScreen = 0;
}

void HerneswayReaderActivity::showUnopenable(std::string text) {
  unopenableText = std::move(text);
  showHost(HostScreen::Unopenable);
  highlight = 0;
}

// Back from a screen goes one level up: page -> menu -> page; Journal or Readings -> menu.
// Mirrors ReaderUtils::handleBackNavigation's test so a long press is caught too.
bool HerneswayReaderActivity::backPressed() const {
  if (mappedInput.wasBackGesture()) return false;
  const bool sharedWithPower = BoardConfig::ACTIVE.input.back == BoardConfig::ACTIVE.input.power &&
                               BoardConfig::ACTIVE.input.back != BoardConfig::PIN_UNASSIGNED;
  return (!sharedWithPower &&
          mappedInput.wasLongPressed(MappedInputManager::Button::Back, ReaderUtils::GO_BACK_OR_HOME_MS)) ||
         (mappedInput.wasReleased(MappedInputManager::Button::Back) &&
          (!sharedWithPower || mappedInput.getHeldTime() < ReaderUtils::GO_BACK_OR_HOME_MS));
}

bool HerneswayReaderActivity::handleHomeGesture() {
  if (!reading) return false;  // nothing to come back to: Home leaves as usual
  toggleMenu();
  return true;
}

// A Bluetooth remote's reader-menu button opens the Hernesway menu; while it is open the remote's
// buttons act on its rows, so this never closes it.
bool HerneswayReaderActivity::remoteShortcut(const bool readerMenu) {
  if (!readerMenu || !reading) return false;
  toggleMenu();
  return true;
}

void HerneswayReaderActivity::toggleMenu() {
  RenderLock lock(*this);
  if (host == HostScreen::Menu) {
    continueReading();
  } else {
    showHost(HostScreen::Menu);
  }
  requestUpdate();
}

// A Bluetooth remote acts as the buttons over host screens and while the input
// guard holds, so the guard and the menu rows see its presses.
bool HerneswayReaderActivity::inputOverPage() const { return inputGuard || (isOverlay(host) && !isPaged(host)); }

void HerneswayReaderActivity::openTextSettings() {
  startActivityForResult(std::make_unique<TextSettingsActivity>(renderer, mappedInput, &sdFontSystem.registry(),
                                                                TextSettingsActivity::Tab::Family),
                         [this](const ActivityResult&) {
                           // Runs after the activity manager has released the render lock.
                           RenderLock lock(*this);
                           // The font or margins may have changed.
                           applyInitialOrientation();
                           laidOutPending = true;
                           showHost(HostScreen::Menu);
                           highlight = menuIndex(ROW_SETTINGS);
                           requestUpdate();
                         });
}

// The journal's entries, oldest first, without their leading "Day N"; only the newest `last` when non-zero.
std::vector<hwreadings::JournalLine> HerneswayReaderActivity::readJournal(const uint32_t last) const {
  std::vector<hwreadings::JournalLine> journal;
  if (!reading) return journal;
  onCore([&] {
    uint32_t n = 0;
    if (journalCount(reading, &n) != HwStatus::Ok) return;
    const uint32_t from = (last != 0 && n > last) ? n - last : 0;
    journal.reserve(n - from);
    for (uint32_t i = from; i < n; i++) {
      HwJournalEntryView e{};
      if (journalEntry(reading, i, &e) == HwStatus::Ok) {
        journal.push_back({e.day, hwreadings::journalBody(view(e.text))});
      }
    }
  });
  return journal;
}

// "Last time…": the place now, and a short summary from the journal.
void HerneswayReaderActivity::buildRecap() {
  HwPageView p{};
  if (!page(p)) return;
  // recapText uses at most the newest two entries.
  std::vector<hwreadings::JournalLine> journal = readJournal(2);
  std::string head2;
  headerLines(p.header, recapHead, head2);
  if (host == HostScreen::EndOfDay && !endOfDayTitle.empty()) recapHead = endOfDayTitle;
  // The summary is fitted to the font when the screen is laid out (layoutHost).
  recapJournal = std::move(journal);
  LOG_INF(TAG, "Last time: %u journal entries", unsigned(recapJournal.size()));
  showHost(HostScreen::Recap);
}

// What the sleep screen shows; HerneswaySleepScreen draws it after the reader has closed, in the same boot.
void HerneswayReaderActivity::setSleepCard() {
  hernesway_sleep::clearCard();
  if (!reading) return;
  std::string first, second;
  if (readingHost() == HostScreen::EndOfDay && !endOfDayTitle.empty()) {
    first = endOfDayTitle;
  } else {
    HwPageView p{};
    if (!page(p)) return;
    headerLines(p.header, first, second);
  }
  hernesway_sleep::setCard(std::move(first), std::move(second));
}

void HerneswayReaderActivity::prepareForSleep() {
  ReaderActivity::prepareForSleep();
  setSleepCard();
}

// Rows taken with a highlight and Confirm. A single row normally follows Next;
// the can't-open screen has no page to turn, so its single row is selectable too.
bool HerneswayReaderActivity::hostRowsSelectable() const {
  return hostRowCount() >= 2 || (host == HostScreen::Unopenable && hostRowCount() == 1);
}

int HerneswayReaderActivity::hostRowCount() const {
  if (host == HostScreen::None || screens.empty()) return 0;
  return static_cast<int>(screens.back().choiceRows.size());
}

// Hernesway host strings (here, in the Journal, Pack, Lexicon and The Land, the definition
// card, the can't-open messages, the wait cues and HerneswaySleepScreen) are English and
// not in the i18n tables: the book is English, and fork-only keys would conflict with
// every upstream sync.
void HerneswayReaderActivity::layoutHost() {
  switch (host) {
    case HostScreen::Journal:
      layoutJournal();
      return;
    case HostScreen::Pack:
      layoutPack();
      return;
    case HostScreen::Lexicon:
      layoutLexicon();
      return;
    case HostScreen::Land:
      hostLaidOut = true;  // drawn by renderLand()
      return;
    default:
      break;
  }
  screens.clear();
  const int fontId = SETTINGS.getReaderFontId();
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int margin = SETTINGS.screenMargin;
  const int x0 = left + margin;
  const int width = renderer.getScreenWidth() - left - right - 2 * margin;
  const int yMax = renderer.getScreenHeight() - bottom - margin;
  const int lineHeight = renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression());
  const int space = renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR);

  std::string heading;
  std::string bodyLead;  // bold, before the body
  std::string body;
  std::vector<std::pair<std::string, uint32_t>> rows;
  switch (host) {
    case HostScreen::Menu: {
      heading = "Hernesway";
      if (underHost == HostScreen::EndOfDay) {
        bodyLead = endOfDayTitle;
      } else {
        HwPageView p{};
        std::string second;
        if (page(p)) headerLines(p.header, bodyLead, second);
      }
      for (const RowAction action : menuRows()) {
        const char* label = "";
        switch (action) {
          case ROW_HOME:
            label = "Library";
            break;
          case ROW_CONTINUE:
            label = "Continue reading";
            break;
          case ROW_JOURNAL:
            label = "Journal";
            break;
          case ROW_PACK:
            label = "Pack";
            break;
          case ROW_LEXICON:
            label = "Lexicon";
            break;
          case ROW_LAND:
            label = "The Land";
            break;
          case ROW_READINGS:
            label = "Readings";
            break;
          case ROW_SETTINGS:
            label = "Settings";
            break;
          default:
            break;
        }
        rows.push_back({label, rowCode(action)});
      }
      break;
    }
    case HostScreen::Recap: {
      heading = "Last time\xE2\x80\xA6";
      bodyLead = recapHead;
      if (renderer.isSdCardFont(fontId)) {
        std::string all;
        for (const auto& j : recapJournal) all += j.text + " ";
        renderer.ensureSdCardFontReady(fontId, all.c_str(), STYLE_MASK);
      }
      const auto fits = [&](const std::string& text) {
        return renderer.wrappedText(fontId, text.c_str(), width, RECAP_LINES + 1).size() <= size_t(RECAP_LINES);
      };
      body = hwreadings::recapText(recapJournal, fits);
      rows.push_back({"Continue reading", rowCode(ROW_CONTINUE)});
      break;
    }
    case HostScreen::Unopenable:
      heading = unopenableText;
      if (book) {
        rows.push_back({"Begin a new reading", rowCode(ROW_CONFIRM_NEW)});
        if (!readings.entries.empty()) rows.push_back({"Readings", rowCode(ROW_READINGS)});
      }
      rows.push_back({"Back to Library", rowCode(ROW_HOME)});
      break;
    case HostScreen::Journal:
    case HostScreen::Pack:
    case HostScreen::Lexicon:
    case HostScreen::Land:
      return;
    case HostScreen::EndOfDay:
      heading = endOfDayTitle;
      rows.push_back({"Begin the next morning", rowCode(ROW_MORNING)});
      break;
    case HostScreen::EndOfBook:
      heading = "The end of this reading";
      rows.push_back({"Begin a new reading", rowCode(ROW_NEW_READING)});
      rows.push_back({"Library", rowCode(ROW_HOME)});
      break;
    case HostScreen::Readings: {
      heading = "Readings";
      std::vector<const hwreadings::Entry*> order;
      for (const auto& e : readings.entries) order.push_back(&e);
      // Most recent first: the current reading, then the rest newest-numbered first.
      std::stable_sort(order.begin(), order.end(), [&](const hwreadings::Entry* a, const hwreadings::Entry* b) {
        if ((a->number == readings.current) != (b->number == readings.current)) return a->number == readings.current;
        return a->number > b->number;
      });
      for (const auto* e : order) rows.push_back({hwreadings::rowLabel(*e), rowCode(ROW_OPEN, e->number)});
      rows.push_back({"Begin a new reading", rowCode(ROW_NEW_READING)});
      break;
    }
    case HostScreen::ConfirmNew: {
      heading = "Begin a new reading from the beginning?";
      const hwreadings::Entry* cur = readings.find(readings.current);
      if (cur && !cur->summary.empty()) {
        body = "Your current reading (" + cur->summary + ") stays in Readings.";
      } else {
        body = "Your current reading stays in Readings.";
      }
      rows.push_back({"Begin the new reading", rowCode(ROW_CONFIRM_NEW)});
      rows.push_back({"Go back", rowCode(ROW_CANCEL_NEW)});
      break;
    }
    case HostScreen::None:
      return;
  }

  if (renderer.isSdCardFont(fontId)) {
    std::string all = heading + " " + bodyLead + " " + body;
    for (const auto& r : rows) all += " " + r.first;
    renderer.ensureSdCardFontReady(fontId, all.c_str(), STYLE_MASK);
  }

  // Lays tokens out from x0 + indent, wrapping to the page width.
  auto run = [&](const std::vector<Token>& tokens, std::vector<Word>& sink, int indent, int& y) {
    size_t i = 0;
    while (i < tokens.size()) {
      int x = x0 + indent;
      size_t j = i;
      while (j < tokens.size()) {
        const int w = renderer.getTextAdvanceX(fontId, tokens[j].text.c_str(), tokens[j].style);
        if (j > i && x + w > x0 + width) break;
        sink.push_back({static_cast<int16_t>(x), static_cast<int16_t>(y), tokens[j].style, tokens[j].text});
        x += w + space;
        j++;
      }
      y += lineHeight;
      i = j;
    }
  };

  Screen screen;
  int y = top + margin;
  run(tokenize(heading, EpdFontFamily::BOLD), screen.words, 0, y);
  screen.ruleY = static_cast<int16_t>(y + lineHeight / 4);
  y += lineHeight;
  if (!bodyLead.empty()) {
    run(tokenize(bodyLead, EpdFontFamily::BOLD), screen.words, 0, y);
    y += lineHeight / 2;
  }
  if (!body.empty()) {
    run(tokenize(body, EpdFontFamily::REGULAR), screen.words, 0, y);
    y += lineHeight / 2;
  }
  y += lineHeight / 2;  // the ornament is drawn in this gap
  // A long Readings list keeps the most recent readings that fit; the last row
  // ("Begin a new reading") always stays. Older readings stay on the card.
  const int lastRowHeight = lineHeight + lineHeight / 3;
  bool full = false;
  for (size_t i = 0; i < rows.size(); i++) {
    const bool last = i + 1 == rows.size();
    if (full && !last) continue;
    ChoiceRow row;
    row.choiceId = rows[i].second;
    row.top = static_cast<int16_t>(y);
    int rowY = y;
    run(tokenize(rows[i].first, EpdFontFamily::ITALIC), row.words, lineHeight, rowY);
    row.height = static_cast<int16_t>(rowY - y + lineHeight / 3);
    if (!last && !screen.choiceRows.empty() && y + row.height + lastRowHeight > yMax) {
      full = true;
      continue;
    }
    y += row.height;
    screen.choiceRows.push_back(std::move(row));
  }
  screens.push_back(std::move(screen));
  hostLaidOut = true;
}

// The menu's rows. Pack appears once the book says the explorer has one (Day 2);
// The Land once the book says a map has been seen; Lexicon once a word has been met.
std::vector<HerneswayReaderActivity::RowAction> HerneswayReaderActivity::menuRows() const {
  bool packShown = false;
  uint32_t words = 0;
  if (reading) {
    onCore([&] {
      HwPackView pack{};
      packShown = packView(reading, &pack) == HwStatus::Ok && pack.available;
      if (lexiconSeenCount(reading, &words) != HwStatus::Ok) words = 0;
    });
  }
  std::vector<RowAction> rows = {ROW_CONTINUE, ROW_JOURNAL};
  if (packShown) rows.push_back(ROW_PACK);
  if (landAvailable()) rows.push_back(ROW_LAND);
  if (words > 0) rows.push_back(ROW_LEXICON);
  rows.push_back(ROW_READINGS);
  rows.push_back(ROW_SETTINGS);
  rows.push_back(ROW_HOME);
  return rows;
}

int HerneswayReaderActivity::menuIndex(const RowAction action) const {
  const auto rows = menuRows();
  const auto it = std::find(rows.begin(), rows.end(), action);
  return it == rows.end() ? 0 : static_cast<int>(it - rows.begin());
}

// A host screen paged like a story page; the running head on later screens is the heading.
void HerneswayReaderActivity::layoutPaged(const char* heading, const std::vector<PagedPara>& paras) {
  screens.clear();
  const int fontId = SETTINGS.getReaderFontId();
  if (renderer.isSdCardFont(fontId)) {
    std::string all = heading;
    for (const auto& para : paras) all += " " + para.text;
    renderer.ensureSdCardFontReady(fontId, all.c_str(), STYLE_MASK);
  }
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int margin = SETTINGS.screenMargin;
  const int x0 = left + margin;
  const int width = renderer.getScreenWidth() - left - right - 2 * margin;
  const int y0 = top + margin;
  const int yMax = renderer.getScreenHeight() - bottom - margin;
  const int lineHeight = renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression());
  const int smallLine = renderer.getLineHeight(SMALL_FONT_ID);
  const int space = renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR);
  runningHead = heading;

  Screen screen;
  int y = y0;
  auto newScreen = [&]() {
    screens.push_back(std::move(screen));
    screen = Screen{};
    screen.ruleY = static_cast<int16_t>(y0 + smallLine + lineHeight / 4);
    y = y0 + smallLine + lineHeight / 2;
  };
  // Lays out one paragraph, moving to a new screen at the foot.
  auto paragraph = [&](const std::string& text, EpdFontFamily::Style style) {
    const auto tokens = tokenize(text, style);
    size_t i = 0;
    while (i < tokens.size()) {
      if (y + lineHeight > yMax) newScreen();
      int x = x0;
      size_t j = i;
      while (j < tokens.size()) {
        const int w = renderer.getTextAdvanceX(fontId, tokens[j].text.c_str(), tokens[j].style);
        if (j > i && x + w > x0 + width) break;
        screen.words.push_back({static_cast<int16_t>(x), static_cast<int16_t>(y), tokens[j].style, tokens[j].text});
        x += w + space;
        j++;
      }
      y += lineHeight;
      i = j;
    }
  };

  paragraph(heading, EpdFontFamily::BOLD);
  screen.ruleY = static_cast<int16_t>(y + lineHeight / 4);
  y += lineHeight / 2;
  for (const auto& para : paras) {
    if (para.keepWithNext && y + 2 * lineHeight > yMax) newScreen();
    paragraph(para.text, para.style);
    y += para.gapAfter * lineHeight / 6;
  }
  screens.push_back(std::move(screen));
  hostLaidOut = true;
}

// The Journal: Days newest first, each Day's entries in the order they were written.
void HerneswayReaderActivity::layoutJournal() {
  const std::vector<hwreadings::JournalLine> journal = readJournal(0);
  // Group by Day, newest Day first.
  std::vector<std::pair<uint16_t, std::vector<std::string>>> days;
  for (auto it = journal.rbegin(); it != journal.rend(); ++it) {
    if (days.empty() || days.back().first != it->day) days.push_back({it->day, {}});
    days.back().second.insert(days.back().second.begin(), it->text);
  }
  std::vector<PagedPara> paras;
  if (days.empty()) paras.push_back({"Nothing written yet.", EpdFontFamily::ITALIC, 0, false});
  for (const auto& day : days) {
    paras.push_back({"Day " + std::to_string(day.first), EpdFontFamily::BOLD, 0, true});
    for (size_t i = 0; i < day.second.size(); i++) {
      paras.push_back({day.second[i], EpdFontFamily::REGULAR, i + 1 == day.second.size() ? 5 : 2, false});
    }
  }
  layoutPaged("Journal", paras);
}

// Pack: what the explorer carries, in the book's words, and coin in words only.
void HerneswayReaderActivity::layoutPack() {
  std::vector<PagedPara> paras;
  onCore([&] {
    HwPackView pack{};
    if (packView(reading, &pack) != HwStatus::Ok || !pack.available) return;
    for (uint32_t i = 0; i < pack.itemCount; i++) {
      HwStrView label{};
      if (packItem(reading, i, &label) == HwStatus::Ok && label.len > 0) {
        paras.push_back({view(label), EpdFontFamily::REGULAR, 0, false});
      }
    }
    std::string coin = view(pack.coinBand);
    if (!coin.empty()) {
      coin[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(coin[0])));
      if (!paras.empty()) paras.back().gapAfter = 4;
      paras.push_back({coin + ".", EpdFontFamily::ITALIC, 0, false});
    }
  });
  if (paras.empty()) paras.push_back({"Nothing carried.", EpdFontFamily::ITALIC, 0, false});
  layoutPaged("Pack", paras);
}

// Lexicon: the words met so far, alphabetically, each with its definition.
void HerneswayReaderActivity::layoutLexicon() {
  std::vector<PagedPara> paras;
  onCore([&] {
    uint32_t n = 0;
    if (lexiconSeenCount(reading, &n) != HwStatus::Ok) return;
    for (uint32_t i = 0; i < n; i++) {
      HwLexiconEntryView e{};
      if (lexiconSeenEntry(reading, i, &e) != HwStatus::Ok) continue;
      paras.push_back({view(e.headword), EpdFontFamily::BOLD, 0, true});
      paras.push_back({view(e.definition), EpdFontFamily::REGULAR, 4, false});
    }
  });
  if (paras.empty()) paras.push_back({"No words yet.", EpdFontFamily::ITALIC, 0, false});
  layoutPaged("Lexicon", paras);
}

// The underlined lexicon word under a tap on the current story screen, or -1.
int HerneswayReaderActivity::lexiconWordAt(const int x, const int y) const {
  if (host != HostScreen::None || screens.empty() || screenIndex >= static_cast<int>(screens.size())) return -1;
  const int lineHeight = renderer.getLineHeight(SETTINGS.getReaderFontId(), SETTINGS.getReaderLineCompression());
  // A little slack round the word, so a fingertip need not be exact.
  const int slack = lineHeight / 4;
  for (const auto& w : screens[screenIndex].words) {
    if (w.lexTerm < 0 || w.underlineWidth <= 0) continue;
    const int wx = w.x + w.underlineX;
    if (x >= wx - slack && x < wx + w.underlineWidth + slack && y >= w.y - slack && y < w.y + lineHeight + slack) {
      return w.lexTerm;
    }
  }
  return -1;
}

// The definition card: a framed box across the lower part of the page.
void HerneswayReaderActivity::drawLexiconCard() const {
  HwLexiconEntryView e{};
  HwStatus st = HwStatus::ErrInvalidArg;
  onCore([&] { st = lexiconEntry(book, static_cast<uint16_t>(lexiconCard), &e); });
  if (st != HwStatus::Ok) return;
  const std::string headword = view(e.headword);
  const std::string definition = view(e.definition);
  const int fontId = SETTINGS.getReaderFontId();
  if (renderer.isSdCardFont(fontId)) {
    renderer.ensureSdCardFontReady(fontId, (headword + " " + definition).c_str(), STYLE_MASK);
  }
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int margin = SETTINGS.screenMargin;
  const int x0 = left + margin;
  const int x1 = renderer.getScreenWidth() - right - margin;
  const int lineHeight = renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression());
  const int pad = lineHeight / 2;
  const int yTop = top + margin;
  const int yBottom = renderer.getScreenHeight() - bottom - margin;
  // As many definition lines as fit below the headword on this screen (at most 8).
  const int fixed = pad + lineHeight + lineHeight / 3 + pad;
  const int maxLines = std::clamp((yBottom - yTop - fixed) / std::max(lineHeight, 1), 1, 8);
  const auto lines = renderer.wrappedText(fontId, definition.c_str(), x1 - x0 - 2 * pad, maxLines);
  const int height = fixed + static_cast<int>(lines.size()) * lineHeight;
  const int y = std::max(yTop, yBottom - height);
  renderer.fillRect(x0, y, x1 - x0, height, false);
  renderer.drawRect(x0, y, x1 - x0, height, 2, true);
  int yy = y + pad;
  renderer.drawText(fontId, x0 + pad, yy, headword.c_str(), true, EpdFontFamily::BOLD);
  yy += lineHeight + lineHeight / 3;
  for (const auto& l : lines) {
    renderer.drawText(fontId, x0 + pad, yy, l.c_str(), true, EpdFontFamily::REGULAR);
    yy += lineHeight;
  }
}

void HerneswayReaderActivity::leaveEndOfDay() {
  host = HostScreen::None;
  hostLaidOut = false;
  screenIndex = 0;
  laidOutPending = true;
  fullRefreshNext = true;
}

void HerneswayReaderActivity::hostAction(const uint32_t code) {
  const auto action = static_cast<RowAction>(code >> 16);
  const auto arg = static_cast<uint16_t>(code & 0xFFFF);
  switch (action) {
    case ROW_MORNING:
      leaveEndOfDay();
      break;
    case ROW_NEW_READING: {
      const hwreadings::Entry* cur = readings.find(readings.current);
      if (host == HostScreen::Readings && cur && !cur->finished) {
        showHost(HostScreen::ConfirmNew);
      } else if (!startNewReading()) {
        showHost(HostScreen::Readings);
      }
      break;
    }
    case ROW_CONFIRM_NEW:
      if (!startNewReading()) showHost(HostScreen::Readings);
      break;
    case ROW_CANCEL_NEW:
      showHost(HostScreen::Readings);
      break;
    case ROW_OPEN:
      if (reading && arg == readingNumber && isOverlay(host)) {
        continueReading();
        break;
      }
      if (!openReading(arg)) {
        if (restoreFailed) {
          showUnopenable(restoreMessage());
        } else {
          showHost(HostScreen::Readings);
        }
      }
      break;
    case ROW_HOME:
      onGoHome();
      break;
    case ROW_CONTINUE:
      continueReading();
      break;
    case ROW_JOURNAL:
      showHost(HostScreen::Journal);
      break;
    case ROW_READINGS:
      showHost(HostScreen::Readings);
      break;
    case ROW_SETTINGS:
      openTextSettings();
      break;
    case ROW_PACK:
      showHost(HostScreen::Pack);
      break;
    case ROW_LEXICON:
      showHost(HostScreen::Lexicon);
      break;
    case ROW_LAND:
      openLand();
      break;
  }
}

// ---------------------------------------------------------------------------
// Turns

void HerneswayReaderActivity::drawTurningCue() const { drawWaitCue("Turning the page\xE2\x80\xA6"); }

void HerneswayReaderActivity::drawWaitCue(const char* text) const {
  // Drawn over the screen already shown, centred low; the next screen replaces it.
  // A built-in font: Core may be reading the SD card on its own task meanwhile, and
  // an SD-card font could need a glyph from the card.
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int fontId = NOTOSANS_14_FONT_ID;
  const int w = renderer.getTextWidth(fontId, text, EpdFontFamily::ITALIC);
  const int h = renderer.getLineHeight(fontId);
  const int x = (renderer.getScreenWidth() - w) / 2;
  const int y = renderer.getScreenHeight() - bottom - SETTINGS.screenMargin - h * 2;
  renderer.fillRect(x - 16, y - 8, w + 32, h + 16, false);
  renderer.drawRect(x - 16, y - 8, w + 32, h + 16);
  renderer.drawText(fontId, x, y, text, true, EpdFontFamily::ITALIC);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  turnCueShown = true;
}

void HerneswayReaderActivity::arriveForward(const uint16_t fromDay, const std::string& fromTitle) {
  HwPageView p{};
  if (!page(p)) return;
  if (hwreadings::endOfDayBetween(fromDay, p.header.day)) {
    endOfDayTitle = fromTitle;
    showHost(HostScreen::EndOfDay);
    LOG_INF(TAG, "%s (before page %u)", fromTitle.c_str(), unsigned(p.pageIndex));
  }
}

void HerneswayReaderActivity::takeChoice(const uint32_t choiceId) {
  HwPageView p{};
  if (!page(p)) return;
  const uint32_t fromPage = p.pageIndex;
  const uint16_t fromDay = p.header.day;
  const std::string fromTitle = headerTitle(p.header);
  const bool real = availableChoices(p) >= 2;
  HwTurnResult tr{};
  const uint32_t t0 = millis();
  HwStatus st = HwStatus::ErrInternal;
  turnCueShown = false;
  onCoreWithCue([&] { st = choose(reading, choiceId, &tr); }, TURN_CUE_AFTER_MS);
  const uint32_t ms = millis() - t0;
  highlight = -1;
  inputGuard = true;
  if (st != HwStatus::Ok) {
    LOG_ERR(TAG, "choose(%u) on page %u failed: %d", unsigned(choiceId), unsigned(fromPage), int(st));
    char msg[96];
    std::snprintf(msg, sizeof(msg), "That choice could not be followed (Core %d, page %u). Your place is saved.",
                  int(st), unsigned(fromPage));
    turnNotice = msg;
    return;
  }
  turnNotice.clear();
  logTurn("Turn", fromPage, ms, tr.pagesPublished);
  if (tr.crossedHandOff) LOG_INF(TAG, "Hand-off to segment S%u", tr.newSegmentId);
  if (turnCueShown) LOG_INF(TAG, "Turning cue shown (%u ms turn)", unsigned(ms));
  // A turn that publishes several pages leaves Core on the last; show them in
  // order from the first (Addendum A4). Next steps through with turnForward.
  for (uint32_t i = 1; i < tr.pagesPublished; i++) {
    HwStatus bs = HwStatus::ErrInternal;
    onCore([&] { bs = turnBack(reading); });
    if (bs != HwStatus::Ok) {
      LOG_ERR(TAG, "Could not step back to the first page of the turn: %d", int(bs));
      break;
    }
  }
  if (real) fullRefreshNext = true;
  screenIndex = 0;
  laidOutPending = true;
  arriveForward(fromDay, fromTitle);
  saveProgress();
}

// ---------------------------------------------------------------------------
// Input

bool HerneswayReaderActivity::pageTurn(const bool isForward) {
  RenderLock lock(*this);
  // A page button first closes an open definition card.
  if (lexiconCard >= 0) {
    lexiconCard = -1;
    return true;
  }
  switch (host) {
    case HostScreen::None:
      break;
    case HostScreen::EndOfDay:
      if (isForward) {
        leaveEndOfDay();
        return true;
      }
      {
        HwPageView p{};
        HwStatus bs = HwStatus::ErrTurnBackLimit;
        if (page(p) && p.canTurnBack) onCore([&] { bs = turnBack(reading); });
        if (bs != HwStatus::Ok) return false;  // the morning page is as far back as the reader may turn
      }
      host = HostScreen::None;
      hostLaidOut = false;
      laidOutPending = true;
      screenToLastOnLayout = true;
      inputGuard = true;
      return true;
    case HostScreen::EndOfBook:
      if (isForward) return false;
      host = HostScreen::None;
      hostLaidOut = false;
      laidOutPending = true;
      screenToLastOnLayout = true;
      return true;
    case HostScreen::ConfirmNew:
      if (isForward) return false;
      showHost(HostScreen::Readings);
      return true;
    case HostScreen::Journal:
    case HostScreen::Pack:
    case HostScreen::Lexicon:
      if (isForward) {
        if (screenIndex + 1 >= static_cast<int>(screens.size())) return false;
        screenIndex++;
      } else {
        if (screenIndex == 0) return false;
        screenIndex--;
      }
      return true;
    case HostScreen::Recap:
      continueReading();
      return true;
    case HostScreen::Readings:
    case HostScreen::Menu:
    case HostScreen::Unopenable:
    case HostScreen::Land:
      return false;
  }

  HwPageView p{};
  if (!page(p)) return false;
  highlight = -1;
  if (isForward) {
    const uint16_t fromDay = p.header.day;
    const std::string fromTitle = headerTitle(p.header);
    if (!onLastScreen()) {
      screenIndex++;
    } else if (!p.atEdge) {
      HwStatus fs = HwStatus::ErrInternal;
      onCore([&] { fs = turnForward(reading); });
      if (fs != HwStatus::Ok) return false;
      screenIndex = 0;
      laidOutPending = true;
      inputGuard = true;
      arriveForward(fromDay, fromTitle);
    } else if (p.complete) {
      // Core marks the final page itself complete: End of Book follows its last screen.
      showHost(HostScreen::EndOfBook);
      if (hwreadings::Entry* e = readings.find(readingNumber)) {
        e->finished = true;
        saveProgress();
      }
    } else if (availableChoices(p) == 1) {
      for (uint32_t i = 0; i < p.choiceCount; i++) {
        if (p.choices[i].available) {
          takeChoice(p.choices[i].id);
          break;
        }
      }
    } else {
      return false;  // a real choice waits for the reader
    }
  } else {
    if (screenIndex > 0) {
      screenIndex--;
    } else if (p.canTurnBack) {
      const uint16_t toDay = p.header.day;
      HwStatus bs = HwStatus::ErrInternal;
      onCore([&] { bs = turnBack(reading); });
      if (bs != HwStatus::Ok) return false;
      inputGuard = true;
      // Turning back across a night shows its end-of-day screen first.
      HwPageView prev{};
      if (page(prev) && hwreadings::endOfDayBetween(prev.header.day, toDay)) {
        const std::string fromTitle = headerTitle(prev.header);
        HwStatus fs = HwStatus::ErrInternal;
        onCore([&] { fs = turnForward(reading); });
        if (fs == HwStatus::Ok) {
          endOfDayTitle = fromTitle;
          showHost(HostScreen::EndOfDay);
          laidOutPending = true;
          return true;
        }
      }
      laidOutPending = true;
      screenToLastOnLayout = true;
    } else {
      return false;  // as far back as the reader may turn
    }
  }
  return true;
}

bool HerneswayReaderActivity::inputActive() const {
  using Btn = MappedInputManager::Button;
  const auto front = ReaderUtils::getFrontPageTurnButtons(mappedInput);
  const Btn buttons[] = {Btn::PageForward, Btn::PageBack, Btn::Confirm, front.next, front.previous};
  for (const Btn b : buttons) {
    if (mappedInput.isPressed(b) || mappedInput.wasPressed(b) || mappedInput.wasReleased(b)) return true;
  }
  int x = 0;
  int y = 0;
  return mappedInput.isScreenTouchHeld(x, y) || mappedInput.wasScreenTapped(x, y) ||
         mappedInput.wasScreenTouchReleased();
}

bool HerneswayReaderActivity::handleFormatInput() {
  if (inputGuard) {
    if (inputActive()) {
      guardDiscards++;
      return true;
    }
    // Two frames are the hold and release of the press that made the turn; only more is worth a line.
    if (guardDiscards > 2) LOG_INF(TAG, "Discarded input for %u frame(s) after a turn", unsigned(guardDiscards));
    inputGuard = false;
    guardDiscards = 0;
  }
  if (!reading && host == HostScreen::None) return false;

  // An open definition card: any tap or button, or Back, closes it; nothing else acts meanwhile.
  // A Home key set to open the reader menu goes on to the menu, which closes the card.
  if (lexiconCard >= 0 && mappedInput.homeButtonAction() != HomeButtonAction::ReaderMenu) {
    using Btn = MappedInputManager::Button;
    int tx = 0;
    int ty = 0;
    const auto front = ReaderUtils::getFrontPageTurnButtons(mappedInput);
    const Btn buttons[] = {Btn::PageForward, Btn::PageBack, Btn::Confirm, front.next, front.previous};
    bool close = backPressed() || mappedInput.wasScreenTapped(tx, ty);
    for (const Btn b : buttons) close = close || mappedInput.wasReleased(b);
    if (close) {
      RenderLock lock(*this);
      lexiconCard = -1;
      requestUpdate();
      return true;
    }
    return inputActive();
  }

  // Back, or a Home key set to open the reader menu, goes one level up. With no reading open, Back leaves as usual.
  if (reading && (backPressed() || mappedInput.homeButtonAction() == HomeButtonAction::ReaderMenu)) {
    RenderLock lock(*this);
    switch (host) {
      case HostScreen::Menu:
      case HostScreen::Recap:
        continueReading();
        break;
      case HostScreen::ConfirmNew:
        showHost(HostScreen::Readings);
        break;
      case HostScreen::Land:
        if (landQuarter != hernesway_land::WHOLE) {
          landQuarter = hernesway_land::WHOLE;
          fullRefreshNext = true;
        } else {
          showHost(HostScreen::Menu);
          highlight = menuIndex(ROW_LAND);
        }
        break;
      case HostScreen::Journal:
      case HostScreen::Pack:
      case HostScreen::Lexicon:
      case HostScreen::Readings: {
        const RowAction from = host == HostScreen::Journal   ? ROW_JOURNAL
                               : host == HostScreen::Pack    ? ROW_PACK
                               : host == HostScreen::Lexicon ? ROW_LEXICON
                                                             : ROW_READINGS;
        showHost(HostScreen::Menu);
        highlight = menuIndex(from);
        break;
      }
      default:
        showHost(HostScreen::Menu);
        break;
    }
    requestUpdate();
    return true;
  }

  // Any press or tap leaves "Last time…" for the page.
  if (host == HostScreen::Recap && hostLaidOut) {
    using Btn = MappedInputManager::Button;
    int tx = 0;
    int ty = 0;
    const auto front = ReaderUtils::getFrontPageTurnButtons(mappedInput);
    const Btn buttons[] = {Btn::PageForward, Btn::PageBack, Btn::Confirm, front.next, front.previous};
    bool any = mappedInput.wasScreenTapped(tx, ty);
    for (const Btn b : buttons) any = any || mappedInput.wasReleased(b);
    if (any) {
      RenderLock lock(*this);
      continueReading();
      requestUpdate();
      return true;
    }
  }

  if (host == HostScreen::Land) return landInput();

  bool choiceScreen = false;
  if (host != HostScreen::None) {
    if (!hostLaidOut) return false;
    choiceScreen = true;
  } else {
    // Until the page is laid out, `screens` still holds the previous layout.
    if (laidOutPending || hostLaidOut) return false;
    HwPageView p{};
    if (!page(p)) return false;
    choiceScreen = p.atEdge;
  }
  int tx = 0;
  int ty = 0;
  const bool tapped = mappedInput.wasScreenTapped(tx, ty);
  // A tap on an underlined word shows its definition over the page.
  if (tapped && host == HostScreen::None) {
    const int term = lexiconWordAt(tx, ty);
    if (term >= 0) {
      RenderLock lock(*this);
      lexiconCard = term;
      requestUpdate();
      return true;
    }
  }
  const int row = tapped ? choiceRowAt(tx, ty) : -1;
  const auto activate = [&](const uint32_t id) {
    if (host != HostScreen::None) {
      hostAction(id);
    } else {
      takeChoice(id);
    }
  };

  // Tap on a row: a single row (Read on, Begin the next morning) follows at
  // once; with two or more, the first tap highlights and the second confirms.
  if (row >= 0 && choiceScreen) {
    RenderLock lock(*this);
    const uint32_t id = screens.back().choiceRows[row].choiceId;
    const bool several = host != HostScreen::None ? hostRowsSelectable() : realChoiceHere();
    if (!several || highlight == row) {
      activate(id);
    } else {
      highlight = row;
      highlightOnlyRefresh = true;
    }
    requestUpdate();
    return true;
  }

  const bool several = host != HostScreen::None ? hostRowsSelectable() : realChoiceHere();
  if (!several || !onLastScreen() || screens.empty()) return false;

  // Buttons on a real choice. A short press of Next or Prev moves the highlight
  // round the choices (wrapping both ways); a long press of either, or Confirm,
  // takes the highlighted choice. Buttons act on release so a hold can be told
  // from a tap; wasLongPressed() swallows the release that follows a hold.
  using Btn = MappedInputManager::Button;
  const auto front = ReaderUtils::getFrontPageTurnButtons(mappedInput);
  const Btn nextButtons[] = {Btn::PageForward, front.next};
  const Btn prevButtons[] = {Btn::PageBack, front.previous};
  const auto any = [&](const Btn(&buttons)[2], auto test) { return test(buttons[0]) || test(buttons[1]); };
  const auto held = [&](Btn b) { return mappedInput.wasLongPressed(b, ReaderUtils::SKIP_HOLD_MS); };
  const auto released = [&](Btn b) { return mappedInput.wasReleased(b); };
  const auto pressed = [&](Btn b) { return mappedInput.wasPressed(b); };
  const auto& rows = screens.back().choiceRows;
  const int count = static_cast<int>(rows.size());
  if (count == 0) return false;

  if (mappedInput.wasReleased(Btn::Confirm)) {
    RenderLock lock(*this);
    if (highlight >= 0 && highlight < count) {
      activate(rows[highlight].choiceId);
    } else {
      highlight = 0;
      highlightOnlyRefresh = true;
    }
    requestUpdate();
    return true;
  }
  if (highlight >= 0 && highlight < count && (any(nextButtons, held) || any(prevButtons, held))) {
    RenderLock lock(*this);
    activate(rows[highlight].choiceId);
    requestUpdate();
    return true;
  }
  if (any(nextButtons, released)) {
    RenderLock lock(*this);
    highlight = (highlight + 1) % count;
    highlightOnlyRefresh = true;
    requestUpdate();
    return true;
  }
  if (highlight >= 0 && any(prevButtons, released)) {
    RenderLock lock(*this);
    highlight = (highlight + count - 1) % count;
    highlightOnlyRefresh = true;
    requestUpdate();
    return true;
  }
  // Hold presses here so the reader's page turn does not act on them; with
  // nothing highlighted, Prev still turns back a screen.
  if (any(nextButtons, pressed) || (highlight >= 0 && any(prevButtons, pressed))) return true;
  return false;
}

// ---------------------------------------------------------------------------
// Drawing

void HerneswayReaderActivity::renderBook() {
  if (host == HostScreen::Land) {
    renderLand();
    return;
  }
  const bool hostShown = host != HostScreen::None;
  HwPageView p{};
  const bool paged = isPaged(host);
  if (hostShown) {
    if (!hostLaidOut || screens.empty()) layoutHost();
    if (screens.empty()) return;
    if (!paged) screenIndex = 0;
  } else {
    if (!page(p)) return;
    if (laidOutPending || laidOutPageIndex != p.pageIndex || laidOutAtEdge != p.atEdge || screens.empty() ||
        hostLaidOut) {
      layoutPage(p);
      hostLaidOut = false;
      laidOutPending = false;
      if (screenToLastOnLayout) {
        screenIndex = static_cast<int>(screens.size()) - 1;
        screenToLastOnLayout = false;
      }
    }
  }
  screenIndex = std::clamp(screenIndex, 0, static_cast<int>(screens.size()) - 1);
  const Screen& screen = screens[screenIndex];
  const int fontId = SETTINGS.getReaderFontId();
  const int lineHeight = renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression());

  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int margin = SETTINGS.screenMargin;
  const int x0 = left + margin;
  const int x1 = renderer.getScreenWidth() - right - margin;
  const int y0 = top + margin;

  renderer.clearScreen();

  // Everything on this screen. Drawn twice: first inside a prewarm scope, which
  // only records the glyphs used so an SD-card font loads them in one batch,
  // then for real. Without this, each glyph is read from SD one at a time.
  auto drawContents = [&]() {
    if ((!hostShown || paged) && screenIndex > 0) renderer.drawText(SMALL_FONT_ID, x0, y0, runningHead.c_str());
    renderer.drawLine(x0, screen.ruleY, x1, screen.ruleY);

    // Turn-back limit mark: a short bar at the left of the first screen of the
    // furthest-back page the reader may turn to.
    if (!hostShown && screenIndex == 0 && !p.canTurnBack && p.pageIndex > 0) {
      renderer.fillRect(left + 1, y0, 3, lineHeight * 2);
    }

    const int ascender = renderer.getFontAscenderSize(fontId);
    for (const auto& w : screen.words) {
      renderer.drawText(fontId, w.x, w.y, w.text.c_str(), true, w.style);
      // A first-time lexicon word: a dotted underline (2 x 2 px dots, 2 px apart) just below the baseline.
      if (!hostShown && w.underlineWidth > 0) {
        const int uy = w.y + ascender + 2;
        const int end = w.x + w.underlineX + w.underlineWidth;
        for (int ux = w.x + w.underlineX; ux < end; ux += 4) {
          renderer.fillRect(ux, uy, std::min(2, end - ux), 2);
        }
      }
    }

    if (!screen.choiceRows.empty()) {
      const int ornamentY = screen.choiceRows.front().top - lineHeight / 4;
      const int mid = (x0 + x1) / 2;
      renderer.drawLine(mid - 30, ornamentY, mid + 30, ornamentY);
      for (size_t i = 0; i < screen.choiceRows.size(); i++) {
        const auto& row = screen.choiceRows[i];
        const bool selected = static_cast<int>(i) == highlight;
        if (selected) renderer.fillRect(x0, row.top - 2, x1 - x0, row.height);
        for (const auto& w : row.words) {
          renderer.drawText(fontId, w.x, w.y, w.text.c_str(), !selected, w.style);
        }
      }
    }

    if (!hostShown && !turnNotice.empty()) {
      const int smallLine = renderer.getLineHeight(SMALL_FONT_ID);
      const int yFoot = renderer.getScreenHeight() - bottom - smallLine;
      const auto lines = renderer.wrappedText(SMALL_FONT_ID, turnNotice.c_str(), x1 - x0, 2);
      int yy = yFoot - static_cast<int>(lines.size() - 1) * smallLine;
      for (const auto& l : lines) {
        renderer.drawText(SMALL_FONT_ID, x0, yy, l.c_str());
        yy += smallLine;
      }
    }
    if (!hostShown && lexiconCard >= 0) drawLexiconCard();
  };
  if (auto* fcm = renderer.getFontCacheManager()) {
    auto scope = fcm->createPrewarmScope();
    drawContents();
    scope.endScanAndPrewarm();
  }
  drawContents();

  if (fullRefreshNext) {
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    fullRefreshNext = false;
  } else if (highlightOnlyRefresh) {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  } else {
    ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
  }
  highlightOnlyRefresh = false;
  // A book that failed to open is not remembered as the book to reopen.
  if (book) markPageRendered();
}

// ---------------------------------------------------------------------------
// The book's own images: the cover (S4.9) and The Land (S4.10)

namespace {
std::string hexOf(const uint8_t* bytes, const size_t n) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  out.reserve(n * 2);
  for (size_t i = 0; i < n; i++) {
    out += digits[bytes[i] >> 4];
    out += digits[bytes[i] & 15];
  }
  return out;
}
// The book's assets are at most 512 KB (the packer's limit).
constexpr uint32_t MAX_ASSET_BYTES = 512u * 1024u;
}  // namespace

// Called between Core calls, on this task (Core reads the book only inside Core calls).
uint8_t* HerneswayReaderActivity::readCheckedAsset(const HwAssetInfo& asset) {
  if (!asset.present || asset.length == 0 || asset.length > MAX_ASSET_BYTES) {
    LOG_ERR(TAG, "A book image (kind %d) is missing or too large (%u B)", int(asset.kind), unsigned(asset.length));
    return nullptr;
  }
  auto* buf = static_cast<uint8_t*>(heap_caps_malloc(asset.length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!buf) {
    LOG_ERR(TAG, "No memory for a book image of %u B", unsigned(asset.length));
    return nullptr;
  }
  uint8_t sha[32];
  const bool ok = readBytesCb(this, asset.offset, buf, asset.length) == asset.length &&
                  mbedtls_sha256(buf, asset.length, sha, 0) == 0 && std::memcmp(sha, asset.sha256, sizeof(sha)) == 0;
  if (!ok) {
    LOG_ERR(TAG, "A book image (kind %d) failed its check", int(asset.kind));
    heap_caps_free(buf);
    return nullptr;
  }
  return buf;
}

// The book's cover, copied into its cache folder once per change of cover, where
// Home makes its thumbnails. The bytes written are the bytes checked against the signed SHA-256.
void HerneswayReaderActivity::installCover() {
  HwAssetInfo a{};
  onCore([&] {
    if (bookAsset(book, HwAssetKind::Cover, &a) != HwStatus::Ok) a.present = false;
  });
  if (!a.present || (a.mime != HwAssetMime::ImageJpeg && a.mime != HwAssetMime::ImagePng)) {
    // No usable cover inside this edition: forget any earlier one, so Home falls back.
    hernesway_cover::store::forget(bookPath);
    return;
  }
  const std::string sha = hexOf(a.sha256, sizeof(a.sha256));
  if (hernesway_cover::embedded(bookPath).sha == sha) return;
  uint8_t* buf = readCheckedAsset(a);
  if (!buf) return;
  const bool ok = hernesway_cover::store::install(bookPath, buf, a.length, a.mime == HwAssetMime::ImagePng, sha);
  heap_caps_free(buf);
  if (ok) {
    LOG_INF(TAG, "Cover from the book: %ux%u, %u B, %s", a.width, a.height, unsigned(a.length),
            sha.substr(0, 12).c_str());
  }
}

bool HerneswayReaderActivity::landAvailable() const {
  if (!reading) return false;
  bool mara = false;
  bool silk = false;
  onCore([&] {
    if (assetAvailable(reading, HwAssetKind::MapSilk, &silk) != HwStatus::Ok) silk = false;
    if (assetAvailable(reading, HwAssetKind::MapMara, &mara) != HwStatus::Ok) mara = false;
  });
  return mara || silk;
}

// Opens The Land on the map the reading has: the zoomable map once the book says so, else the first map.
// The plates are made on first opening (and again only if the map changes).
void HerneswayReaderActivity::openLand() {
  bool first = false;
  bool zoomable = false;
  HwAssetInfo a{};
  onCore([&] {
    if (assetAvailable(reading, HwAssetKind::MapSilk, &zoomable) != HwStatus::Ok) zoomable = false;
    if (assetAvailable(reading, HwAssetKind::MapMara, &first) != HwStatus::Ok) first = false;
    if (bookAsset(book, zoomable ? HwAssetKind::MapSilk : HwAssetKind::MapMara, &a) != HwStatus::Ok) a.present = false;
  });
  landSilk = zoomable;
  landQuarter = hernesway_land::WHOLE;
  landReady = false;
  if ((zoomable || first) && a.present && a.mime == HwAssetMime::ImagePng) {
    landShaPrefix = hexOf(a.sha256, sizeof(a.sha256)).substr(0, 12);
    const char* name = zoomable ? "silk" : "mara";
    landReady = hernesway_land::platesExist(bookPath, name, landShaPrefix, zoomable);
    if (!landReady) {
      // Making the plates takes a second or two the first time: say so, and drop
      // presses made meanwhile.
      drawWaitCue("Unfolding the map\xE2\x80\xA6");
      uint8_t* buf = readCheckedAsset(a);
      if (buf) {
        landReady =
            hernesway_land::makePlates(bookPath, name, landShaPrefix, zoomable, buf, a.length, a.width, a.height);
        heap_caps_free(buf);
      }
      inputGuard = true;
    }
  }
  showHost(HostScreen::Land);
  hostLaidOut = true;
}

// The Land's input. Whole silk map: a tap on a quarter, or Confirm (the north-west), looks closer.
// A quarter: Next and Prev step round the quarters; a tap or Confirm shows the whole map. Back is
// handled with the other screens (a quarter goes back to the whole map, the whole map to the menu).
bool HerneswayReaderActivity::landInput() {
  using Btn = MappedInputManager::Button;
  const auto front = ReaderUtils::getFrontPageTurnButtons(mappedInput);
  const bool next = mappedInput.wasReleased(Btn::PageForward) || mappedInput.wasReleased(front.next);
  const bool prev = mappedInput.wasReleased(Btn::PageBack) || mappedInput.wasReleased(front.previous);
  const bool confirm = mappedInput.wasReleased(Btn::Confirm);
  int tx = 0;
  int ty = 0;
  const bool tapped = mappedInput.wasScreenTapped(tx, ty);
  if (!landReady || !landSilk) return inputActive();  // nothing to do here but go Back

  int to = landQuarter;
  if (landQuarter == hernesway_land::WHOLE) {
    if (tapped && tx >= landX && tx < landX + landW && ty >= landY && ty < landY + landH) {
      const bool east = tx >= landX + landW / 2;
      const bool south = ty >= landY + landH / 2;
      to = south ? (east ? hernesway_land::SOUTH_EAST : hernesway_land::SOUTH_WEST)
                 : (east ? hernesway_land::NORTH_EAST : hernesway_land::NORTH_WEST);
    } else if (confirm) {
      to = hernesway_land::NORTH_WEST;
    }
  } else if (tapped || confirm) {
    to = hernesway_land::WHOLE;
  } else if (next) {
    to = (landQuarter + 1) % 4;
  } else if (prev) {
    to = (landQuarter + 3) % 4;
  }
  if (to != landQuarter) {
    RenderLock lock(*this);
    landQuarter = to;
    fullRefreshNext = true;
    requestUpdate();
    return true;
  }
  return inputActive();
}

void HerneswayReaderActivity::renderLand() {
  const int fontId = SETTINGS.getReaderFontId();
  const int lineHeight = renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression());
  const int smallLine = renderer.getLineHeight(SMALL_FONT_ID);
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int margin = SETTINGS.screenMargin;
  const int x0 = left + margin;
  const int x1 = renderer.getScreenWidth() - right - margin;
  const int y0 = top + margin;
  const int yFoot = renderer.getScreenHeight() - bottom - smallLine;

  std::string heading = "The Land";
  if (landQuarter != hernesway_land::WHOLE)
    heading += std::string(" \xC2\xB7 ") + hernesway_land::quarterName(landQuarter);
  std::string foot;
  if (landReady && landSilk) {
    foot = landQuarter == hernesway_land::WHOLE ? "Tap a corner to look closer"
                                                : "Next and Prev move round \xC2\xB7 tap to see it whole";
  }
  if (renderer.isSdCardFont(fontId)) renderer.ensureSdCardFontReady(fontId, heading.c_str(), STYLE_MASK);

  renderer.clearScreen();
  renderer.drawText(fontId, x0, y0, heading.c_str(), true, EpdFontFamily::BOLD);
  const int ruleY = y0 + lineHeight + lineHeight / 4;
  renderer.drawLine(x0, ruleY, x1, ruleY);

  // The map fills the width between the viewable edges, below the rule and above the foot line.
  const int mapTop = ruleY + lineHeight / 2;
  const int maxW = renderer.getScreenWidth() - left - right;
  const int maxH = (foot.empty() ? renderer.getScreenHeight() - bottom : yFoot - smallLine / 2) - mapTop;
  bool drawn = false;
  if (landReady) {
    HalFile f;
    const std::string path =
        hernesway_land::platePath(bookPath, landSilk ? "silk" : "mara", landShaPrefix, landQuarter);
    if (Storage.openFileForRead(TAG, path, f)) {
      Bitmap bmp(f);
      if (bmp.parseHeaders() == BmpReaderError::Ok) {
        // Fit the plate to the space, keeping its shape, centred across.
        const int bw = std::max(1, bmp.getWidth());
        const int bh = std::max(1, bmp.getHeight());
        int w = std::min(maxW, bw);
        int h = bh * w / bw;
        if (h > maxH) {
          h = maxH;
          w = bw * h / bh;
        }
        const int x = left + (maxW - w) / 2;
        drawn = renderer.drawBitmap(bmp, x, mapTop, w, h);
        landX = static_cast<int16_t>(x);
        landY = static_cast<int16_t>(mapTop);
        landW = static_cast<int16_t>(w);
        landH = static_cast<int16_t>(h);
      }
      f.close();
    }
  }
  if (!drawn) {
    renderer.drawText(fontId, x0, mapTop + lineHeight, "The map can\xE2\x80\x99t be shown just now.", true,
                      EpdFontFamily::ITALIC);
    foot.clear();
  }
  if (!foot.empty()) renderer.drawCenteredText(SMALL_FONT_ID, yFoot, foot.c_str());

  // An image always gets a full refresh.
  renderer.displayBuffer(HalDisplay::FULL_REFRESH);
  fullRefreshNext = false;
  highlightOnlyRefresh = false;
}
