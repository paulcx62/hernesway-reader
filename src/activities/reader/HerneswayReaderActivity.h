#pragma once

#include <EpdFontFamily.h>
#include <HalStorage.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <hernesway/core.h>

#include <string>
#include <type_traits>
#include <vector>

#include "HerneswayReadings.h"
#include "ReaderActivity.h"

// Hernesway reader (S4): reads an HWB2 interactive book through Hernesway
// Core. Core owns the story state; this activity lays each page out with the
// reader font and turns button presses into Core calls. A page is one or more
// screens; its choices sit on the last screen. One choice is a "Read on" (one
// press); two or more need a highlight and a confirm. The reader can turn back
// as far as the first page after their last real choice, re-reading only.
// Host screens (end of day, end of book, the menu, Journal, Readings, the
// recap) are drawn by the activity and never reach Core; each book keeps any
// number of readings.
class HerneswayReaderActivity final : public ReaderActivity {
  struct Word {
    int16_t x;
    int16_t y;
    EpdFontFamily::Style style;
    std::string text;
    // A lexicon word met for the first time: its term, and the dotted underline
    // (from x + underlineX, underlineWidth wide). Tapping it shows the definition.
    int16_t lexTerm = -1;
    int16_t underlineX = 0;
    int16_t underlineWidth = 0;
  };
  struct ChoiceRow {
    int16_t top;
    int16_t height;
    uint32_t choiceId;
    std::vector<Word> words;
  };
  struct Screen {
    std::vector<Word> words;
    int16_t ruleY = 0;                  // rule under the header block or running head
    std::vector<ChoiceRow> choiceRows;  // only on the last screen
  };

  // Core and the open book file.
  HalFile bookFile;
  hernesway::HwPlatform platform{};
  hernesway::Book* book = nullptr;
  hernesway::Reading* reading = nullptr;
  std::string bookId;
  std::string title;

  // Core runs on its own task with its stack in PSRAM, keeping internal RAM for
  // the drivers. Core's measured peak is about 5 KB per turn (S3.9); 128 KB is
  // margin. Code on this task (Core and its platform callbacks) must not write
  // flash (NVS, partitions, OTA), because its stack is in PSRAM. Every Core call
  // goes through onCore().
  static constexpr uint32_t CORE_STACK_BYTES = 128u * 1024u;
  mutable TaskHandle_t coreTask = nullptr;
  StaticTask_t* coreTcb = nullptr;
  StackType_t* coreStack = nullptr;
  mutable SemaphoreHandle_t coreMutex = nullptr;
  mutable SemaphoreHandle_t coreStart = nullptr;
  mutable SemaphoreHandle_t coreDone = nullptr;
  mutable void (*coreJobFn)(void*) = nullptr;
  mutable void* coreJobArg = nullptr;
  mutable bool coreQuit = false;
  static void coreTaskMain(void* self);
  bool startCoreTask();
  void stopCoreTask();
  template <typename F>
  static void coreTrampoline(void* f) {
    (*static_cast<F*>(f))();
  }
  // Runs f on the Core task and waits for it (runs inline if the task is not up).
  template <typename F>
  void onCore(F&& f) const {
    onCoreWithCue(f, 0);
  }
  // As onCore; if the job takes longer than cueAfterMs (non-zero), draws the
  // "turning" cue on this task while Core carries on. The caller holds the render lock.
  template <typename F>
  void onCoreWithCue(F&& f, uint32_t cueAfterMs) const {
    if (!coreTask) {
      f();
      return;
    }
    xSemaphoreTake(coreMutex, portMAX_DELAY);
    using Fn = std::remove_reference_t<F>;
    coreJobFn = &HerneswayReaderActivity::coreTrampoline<Fn>;
    coreJobArg = const_cast<void*>(static_cast<const void*>(&f));
    xSemaphoreGive(coreStart);
    if (cueAfterMs == 0 || xSemaphoreTake(coreDone, pdMS_TO_TICKS(cueAfterMs)) != pdTRUE) {
      if (cueAfterMs != 0) drawTurningCue();
      xSemaphoreTake(coreDone, portMAX_DELAY);
    }
    xSemaphoreGive(coreMutex);
  }

  // Core heap accounting (all Core allocations go through the platform hooks).
  size_t coreLiveBytes = 0;
  size_t corePeakBytes = 0;
  size_t savedExtmemThreshold = 0;

  // Reading position within the current page.
  int screenIndex = 0;
  int highlight = -1;

  // A screen drawn by the host in place of the current page. EndOfDay and
  // EndOfBook belong to the reading's place; the others are drawn over it.
  enum class HostScreen : uint8_t {
    None,
    EndOfDay,
    EndOfBook,
    Readings,
    ConfirmNew,
    Menu,
    Journal,
    Pack,
    Lexicon,
    Land,
    Recap,
    Unopenable
  };
  enum RowAction : uint32_t {
    ROW_MORNING = 1,
    ROW_NEW_READING,
    ROW_HOME,
    ROW_OPEN,
    ROW_CONFIRM_NEW,
    ROW_CANCEL_NEW,
    ROW_CONTINUE,
    ROW_JOURNAL,
    ROW_READINGS,
    ROW_SETTINGS,
    ROW_PACK,
    ROW_LEXICON,
    ROW_LAND,
  };
  static uint32_t rowCode(RowAction action, uint16_t arg = 0) { return (uint32_t(action) << 16) | arg; }
  static bool isOverlay(HostScreen s) {
    return s != HostScreen::None && s != HostScreen::EndOfDay && s != HostScreen::EndOfBook;
  }
  // Host screens read like a story page: several screens, turned with the page buttons.
  static bool isPaged(HostScreen s) {
    return s == HostScreen::Journal || s == HostScreen::Pack || s == HostScreen::Lexicon;
  }
  HostScreen host = HostScreen::None;
  bool hostLaidOut = false;
  std::string endOfDayTitle;
  // Under an overlay: the reading's own host screen and screen, restored on Continue.
  HostScreen underHost = HostScreen::None;
  int underScreen = 0;
  std::string recapHead;
  std::vector<hwreadings::JournalLine> recapJournal;
  std::string unopenableText;
  // A lexicon definition shown over the page after a tap on its word; -1 when none.
  int lexiconCard = -1;

  // The Land (S4.10): which map is shown, and the quarter being looked at
  // (hernesway_land::WHOLE for the whole map). Only the silk map zooms.
  bool landSilk = false;
  bool landReady = false;
  int landQuarter = -1;
  std::string landShaPrefix;
  // Where the map was drawn, for taps on a quarter.
  int16_t landX = 0;
  int16_t landY = 0;
  int16_t landW = 0;
  int16_t landH = 0;
  bool landAvailable() const;
  void openLand();
  bool landInput();
  void renderLand();
  // Reads an asset into a PSRAM buffer (heap_caps_free it) and checks it against its
  // signed SHA-256; nullptr if it can't be read or doesn't match.
  uint8_t* readCheckedAsset(const hernesway::HwAssetInfo& asset);
  // Copies the book's own cover into its cache folder for Home (S4.9).
  void installCover();

  // The book's readings; the open one is readingNumber (0 while choosing).
  hwreadings::Index readings;
  uint16_t readingNumber = 0;

  // Presses are discarded from the end of a turn until the page buttons and
  // touch are idle, so a press made during a slow turn can't skip a screen.
  bool inputGuard = false;
  uint16_t guardDiscards = 0;
  mutable bool turnCueShown = false;

  // Layout of the page on screen, rebuilt when the page changes.
  uint32_t laidOutPageIndex = UINT32_MAX;
  bool laidOutAtEdge = true;
  std::string runningHead;
  std::vector<Screen> screens;
  bool laidOutPending = true;
  bool screenToLastOnLayout = false;
  bool fullRefreshNext = true;
  bool highlightOnlyRefresh = false;
  // Shown at the foot of the screen when Core rejects a turn (dev builds).
  std::string turnNotice;

  static size_t readBytesCb(void* ud, uint64_t offset, void* dst, size_t len);
  static void* allocCb(void* ud, size_t bytes, size_t alignment);
  static void freeCb(void* ud, void* ptr);
  static void logCb(void* ud, hernesway::HwLogLevel level, const char* msg);

  std::string readingsDir() const;
  std::string savePath(uint16_t number) const;
  hernesway::HwStatus openStatus = hernesway::HwStatus::Ok;
  bool bookFileMissing = false;
  bool restoreFailed = false;
  bool restoreMayRetry = false;  // the save was left in place: the failure was not the save's
  const char* restoreMessage() const {
    return restoreMayRetry ? "This reading can\xE2\x80\x99t be opened just now. Try again after restarting the reader."
                           : "This reading can\xE2\x80\x99t be opened. Its save has been kept on the card.";
  }
  bool openCore();
  void closeCore();
  bool loadReadingsIndex();
  void saveReadingsIndex();
  bool openReading(uint16_t number);
  bool startNewReading();
  void closeCurrentReading();
  void saveProgress();
  void drawTurningCue() const;
  void drawWaitCue(const char* text) const;
  bool inputActive() const;
  void showHost(HostScreen screen);
  void toggleMenu();
  void continueReading();
  HostScreen readingHost() const { return isOverlay(host) ? underHost : host; }
  int readingScreen() const { return isOverlay(host) ? underScreen : screenIndex; }
  void showUnopenable(std::string text);
  bool backPressed() const;
  void openTextSettings();
  void buildRecap();
  struct PagedPara {
    std::string text;
    EpdFontFamily::Style style;
    int gapAfter;       // in sixths of a line
    bool keepWithNext;  // a heading: not left alone at the foot of a screen
  };
  void layoutPaged(const char* heading, const std::vector<PagedPara>& paras);
  void layoutJournal();
  void layoutPack();
  void layoutLexicon();
  std::vector<RowAction> menuRows() const;
  int menuIndex(RowAction action) const;
  int lexiconWordAt(int x, int y) const;
  void drawLexiconCard() const;
  void setSleepCard();
  std::vector<hwreadings::JournalLine> readJournal(uint32_t last) const;
  void leaveEndOfDay();
  void hostAction(uint32_t code);
  void layoutHost();
  int hostRowCount() const;
  bool hostRowsSelectable() const;
  bool page(hernesway::HwPageView& out) const;
  int availableChoices(const hernesway::HwPageView& p) const;
  bool onLastScreen() const { return screenIndex >= static_cast<int>(screens.size()) - 1; }
  bool realChoiceHere() const;
  void layoutPage(const hernesway::HwPageView& page);
  void takeChoice(uint32_t choiceId);
  void arriveForward(uint16_t fromDay, const std::string& fromTitle);
  int choiceRowAt(int x, int y) const;
  void logTurn(const char* what, uint32_t fromPage, uint32_t ms, uint32_t pages);

  bool loadBook() override;
  bool handleLoadFailure() override;
  bool inputOverPage() const override;
  std::string getBookTitle() const override { return title; }
  std::string getBookThumbBmpPath() const override;
  bool handleFormatInput() override;
  void renderBook() override;
  void applyInitialOrientation() override;

 public:
  explicit HerneswayReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                                   bool allowFastInitialRefresh)
      : ReaderActivity("HerneswayReader", renderer, mappedInput, std::move(bookPath), allowFastInitialRefresh) {}
  ~HerneswayReaderActivity() override;

  void onExit() override;
  void prepareForSleep() override;
  bool handleHomeGesture() override;
  bool remoteShortcut(bool readerMenu) override;
  bool pageTurn(bool isForward) override;
  bool skipPages(int amount) override { return pageTurn(amount > 0); }
  // End of Book is a Hernesway host screen, so CrossPoint's end-of-book menu is never used.
  bool isAtEndOfBook() const override { return false; }
};
