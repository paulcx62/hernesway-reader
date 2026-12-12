#include "HerneswayReaderActivity.h"

#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <Logging.h>
#include <esp_heap_caps.h>
#include <esp_random.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "CrossPointSettings.h"
#include <hernesway/dev_pubkey.h>
#include "ReaderUtils.h"
#include "activities/RenderLock.h"
#include "components/UITheme.h"
#include "fontIds.h"

using namespace hernesway;

namespace {
constexpr const char* TAG = "HWB";
constexpr const char* READINGS_DIR = "/hernesway/readings";
// Story styles: REGULAR, BOLD and ITALIC.
constexpr uint8_t STYLE_MASK = 0x07;
// Core's block cache (S4 v2 ruling, 11 Dec 2026). Raise to 2 MB if hub turns feel slow.
constexpr uint32_t BLOCK_CACHE_BYTES = 1024u * 1024u;
// While a book is open, heap allocations above this size go to PSRAM, keeping
// internal RAM for the display, SD and USB drivers.
constexpr size_t EXTMEM_THRESHOLD_OPEN = 64;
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

// Splits text on blank lines into paragraphs.
std::vector<std::string> splitParagraphs(const std::string& text) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= text.size()) {
    size_t end = text.find("\n\n", start);
    if (end == std::string::npos) end = text.size();
    std::string para = text.substr(start, end - start);
    for (auto& c : para) {
      if (c == '\n') c = ' ';
    }
    if (!para.empty()) out.push_back(std::move(para));
    start = end + 2;
  }
  return out;
}

struct Token {
  std::string text;
  EpdFontFamily::Style style;
};

bool isWordChar(unsigned char c) { return std::isalnum(c) || c >= 0x80; }

// Splits a paragraph into words; *text* marks italic runs. A star may sit
// behind opening punctuation ("*Next) or before closing punctuation (*good*,).
std::vector<Token> tokenize(const std::string& para, EpdFontFamily::Style base) {
  std::vector<Token> out;
  bool italic = false;
  size_t i = 0;
  while (i < para.size()) {
    while (i < para.size() && para[i] == ' ') i++;
    size_t j = i;
    while (j < para.size() && para[j] != ' ') j++;
    if (j > i) {
      std::string w = para.substr(i, j - i);
      size_t firstWord = 0;
      while (firstWord < w.size() && !isWordChar(w[firstWord])) firstWord++;
      size_t lastWord = w.size();
      while (lastWord > 0 && !isWordChar(w[lastWord - 1])) lastWord--;
      bool startsItalic = false;
      bool endsItalic = false;
      if (firstWord < w.size()) {
        const size_t open = w.find('*');
        if (open != std::string::npos && open < firstWord) {
          startsItalic = true;
          w.erase(open, 1);
          if (lastWord > open) lastWord--;
        }
        const size_t close = w.rfind('*');
        if (close != std::string::npos && close >= lastWord) {
          endsItalic = true;
          w.erase(close, 1);
        }
      } else {
        // Punctuation only, e.g. a lone dash; drop stray stars.
        w.erase(std::remove(w.begin(), w.end(), '*'), w.end());
      }
      if (startsItalic) italic = true;
      const auto style = italic ? EpdFontFamily::ITALIC : base;
      if (!w.empty()) out.push_back({std::move(w), style});
      if (endsItalic) italic = false;
    }
    i = j;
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
// Book and reading lifecycle

std::string HerneswayReaderActivity::savePath() const { return std::string(READINGS_DIR) + "/" + bookId + ".hws2"; }

bool HerneswayReaderActivity::openCore() {
  if (!Storage.openFileForRead(TAG, bookPath, bookFile)) {
    LOG_ERR(TAG, "Cannot open %s", bookPath.c_str());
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
  cfg.publicKey32 = HW_DEV_ED25519_PUBKEY;
  cfg.allowDevSigned = true;  // development firmware: the production key is held by the owner
  cfg.blockCacheBytes = BLOCK_CACHE_BYTES;
  cfg.verifySegmentChecksums = true;
  cfg.enableDiagnostics = true;  // block counts for the per-turn log

  const uint32_t t0 = millis();
  HwStatus st = HwStatus::ErrInternal;
  onCore([&] { st = openBook(platform, cfg, &book); });
  if (st != HwStatus::Ok) {
    LOG_ERR(TAG, "openBook failed: %d", int(st));
    book = nullptr;
    return false;
  }
  HwBookInfo info{};
  onCore([&] { bookInfo(book, &info); });
  bookId = view(info.bookId);
  title = "Hernesway";
  LOG_INF(TAG, "Opened %s (%s), %u segments, resident %u B, %s, in %u ms", bookId.c_str(),
          view(info.editionLabel).c_str(), info.segmentCount, unsigned(info.residentBytes),
          info.devSigned ? "dev-signed" : "signed", unsigned(millis() - t0));
  return !bookId.empty();
}

void HerneswayReaderActivity::closeCore() {
  if (reading) {
    onCore([&] { closeReading(reading); });
    reading = nullptr;
  }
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

void HerneswayReaderActivity::restoreOrStart() {
  const std::string path = savePath();
  if (Storage.exists(path.c_str())) {
    HalFile f;
    if (Storage.openFileForRead(TAG, path, f)) {
      const size_t len = f.fileSize();
      auto* buf = static_cast<uint8_t*>(heap_caps_malloc(len ? len : 1, MALLOC_CAP_SPIRAM));
      size_t got = 0;
      if (buf) {
        while (got < len) {
          const int n = f.read(buf + got, len - got);
          if (n <= 0) break;
          got += static_cast<size_t>(n);
        }
      }
      f.close();
      HwStatus st = HwStatus::ErrIo;
      if (buf && got == len) onCore([&] { st = restoreBinary(book, buf, len, &reading); });
      heap_caps_free(buf);
      if (st == HwStatus::Ok) {
        HwPageView p{};
        onCore([&] { currentPage(reading, &p); });
        LOG_INF(TAG, "Restored reading at page %u (day %u)", unsigned(p.pageIndex), p.header.day);
        return;
      }
      reading = nullptr;
      // Keep the unreadable save beside the new one rather than losing it.
      const std::string old = path + ".old";
      Storage.remove(old.c_str());
      Storage.rename(path.c_str(), old.c_str());
      LOG_ERR(TAG, "Save could not be restored (%d); kept as %s, starting a new reading", int(st), old.c_str());
    }
  }
  char readingId[24];
  std::snprintf(readingId, sizeof(readingId), "x4-%08lx", static_cast<unsigned long>(esp_random()));
  HwStatus st = HwStatus::ErrInternal;
  onCore([&] { st = newReading(book, computeIdentitySeedUtf8(readingId, std::strlen(readingId)), &reading); });
  if (st != HwStatus::Ok) {
    LOG_ERR(TAG, "newReading failed: %d", int(st));
    reading = nullptr;
    return;
  }
  LOG_INF(TAG, "New reading %s", readingId);
  saveProgress();
}

void HerneswayReaderActivity::saveProgress() {
  if (!reading) return;
  size_t need = 0;
  HwStatus sizeSt = HwStatus::ErrInternal;
  onCore([&] { sizeSt = saveBinary(reading, nullptr, 0, &need); });
  if (sizeSt != HwStatus::Ok || need == 0) {
    LOG_ERR(TAG, "Could not size the save");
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
    Storage.mkdir(READINGS_DIR);
    const std::string path = savePath();
    const std::string tmp = path + ".tmp";
    HalFile f;
    ok = Storage.openFileForWrite(TAG, tmp, f) && f.write(buf, written) == written;
    if (f.isOpen()) f.close();
    ok = ok && Storage.replaceFile(tmp.c_str(), path.c_str());
  }
  heap_caps_free(buf);
  if (!ok) LOG_ERR(TAG, "Could not save progress");
}

bool HerneswayReaderActivity::loadBook() {
  if (!openCore()) {
    closeCore();
    return false;
  }
  restoreOrStart();
  if (!reading) {
    closeCore();
    return false;
  }
  // Core's `complete` marks the final page itself, so the reader still has that
  // page to read: End of Book comes from pageTurn, on the next press after its
  // last screen. (Owner's first full device read: setting it here, and after
  // the final turn, skipped the Epilogue's last page.)
  atEnd = false;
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
        target.push_back({static_cast<int16_t>(x), static_cast<int16_t>(yRef), tokens[k].style, tokens[k].text});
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

  // Body.
  for (const auto& para : splitParagraphs(prose)) {
    layoutTokens(tokenize(para, EpdFontFamily::REGULAR), screen.words, 0, true, y, true);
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
  LOG_INF(TAG, "%s from page %u: %u ms, %u page(s), %u blocks/%u B read | core %u KB (peak %u KB), cache %u KB",
          what, unsigned(fromPage), unsigned(ms), unsigned(pages), unsigned(d.lastTurnBlockReads),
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

void HerneswayReaderActivity::takeChoice(const uint32_t choiceId) {
  HwPageView p{};
  if (!page(p)) return;
  const uint32_t fromPage = p.pageIndex;
  const bool real = availableChoices(p) >= 2;
  HwTurnResult tr{};
  const uint32_t t0 = millis();
  HwStatus st = HwStatus::ErrInternal;
  onCore([&] { st = choose(reading, choiceId, &tr); });
  const uint32_t ms = millis() - t0;
  highlight = -1;
  if (st != HwStatus::Ok) {
    LOG_ERR(TAG, "choose(%u) on page %u failed: %d", unsigned(choiceId), unsigned(fromPage), int(st));
    char msg[96];
    std::snprintf(msg, sizeof(msg), "That choice could not be followed (Core %d, page %u). Your place is saved.", int(st),
                  unsigned(fromPage));
    turnNotice = msg;
    return;
  }
  turnNotice.clear();
  logTurn("Turn", fromPage, ms, tr.pagesPublished);
  if (tr.crossedHandOff) LOG_INF(TAG, "Hand-off to segment S%u", tr.newSegmentId);
  if (real) fullRefreshNext = true;
  screenIndex = 0;
  laidOutPending = true;
  saveProgress();
}

// ---------------------------------------------------------------------------
// Input

bool HerneswayReaderActivity::pageTurn(const bool isForward) {
  RenderLock lock(*this);
  HwPageView p{};
  if (!page(p)) return false;
  highlight = -1;
  if (isForward) {
    if (!onLastScreen()) {
      screenIndex++;
    } else if (!p.atEdge) {
      HwStatus fs = HwStatus::ErrInternal;
      onCore([&] { fs = turnForward(reading); });
      if (fs != HwStatus::Ok) return false;
      screenIndex = 0;
      laidOutPending = true;
    } else if (p.complete) {
      atEnd = true;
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
    } else if (p.canTurnBack && [&] {
                 HwStatus bs = HwStatus::ErrInternal;
                 onCore([&] { bs = turnBack(reading); });
                 return bs == HwStatus::Ok;
               }()) {
      laidOutPending = true;
      screenToLastOnLayout = true;
    } else {
      return false;  // as far back as the reader may turn
    }
  }
  return true;
}

void HerneswayReaderActivity::onReturnFromEndOfBook() {
  RenderLock lock(*this);
  atEnd = false;
}

bool HerneswayReaderActivity::handleFormatInput() {
  if (atEnd || !reading) return false;
  int tx = 0;
  int ty = 0;
  const bool tapped = mappedInput.wasScreenTapped(tx, ty);
  const int row = tapped ? choiceRowAt(tx, ty) : -1;

  HwPageView p{};
  if (!page(p)) return false;

  // Tap on a choice row: a Read on follows at once; a real choice highlights, then confirms.
  if (row >= 0 && p.atEdge) {
    RenderLock lock(*this);
    const uint32_t id = screens.back().choiceRows[row].choiceId;
    if (!realChoiceHere() || highlight == row) {
      takeChoice(id);
    } else {
      highlight = row;
      highlightOnlyRefresh = true;
    }
    requestUpdate();
    return true;
  }

  if (!realChoiceHere() || !onLastScreen() || screens.empty()) return false;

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
      takeChoice(rows[highlight].choiceId);
    } else {
      highlight = 0;
      highlightOnlyRefresh = true;
    }
    requestUpdate();
    return true;
  }
  if (highlight >= 0 && highlight < count && (any(nextButtons, held) || any(prevButtons, held))) {
    RenderLock lock(*this);
    takeChoice(rows[highlight].choiceId);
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
  HwPageView p{};
  if (!page(p)) return;
  if (laidOutPending || laidOutPageIndex != p.pageIndex || laidOutAtEdge != p.atEdge || screens.empty()) {
    layoutPage(p);
    laidOutPending = false;
    if (screenToLastOnLayout) {
      screenIndex = static_cast<int>(screens.size()) - 1;
      screenToLastOnLayout = false;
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
    if (screenIndex > 0) renderer.drawText(SMALL_FONT_ID, x0, y0, runningHead.c_str());
    renderer.drawLine(x0, screen.ruleY, x1, screen.ruleY);

    // Turn-back limit mark: a short bar at the left of the first screen of the
    // furthest-back page the reader may turn to.
    if (screenIndex == 0 && !p.canTurnBack && p.pageIndex > 0) {
      renderer.fillRect(left + 1, y0, 3, lineHeight * 2);
    }

    for (const auto& w : screen.words) {
      renderer.drawText(fontId, w.x, w.y, w.text.c_str(), true, w.style);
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

    if (!turnNotice.empty()) {
      const int smallLine = renderer.getLineHeight(SMALL_FONT_ID);
      const int yFoot = renderer.getScreenHeight() - bottom - smallLine;
      const auto lines = renderer.wrappedText(SMALL_FONT_ID, turnNotice.c_str(), x1 - x0, 2);
      int yy = yFoot - static_cast<int>(lines.size() - 1) * smallLine;
      for (const auto& l : lines) {
        renderer.drawText(SMALL_FONT_ID, x0, yy, l.c_str());
        yy += smallLine;
      }
    }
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
  markPageRendered();
}
