#pragma once

#include <EpdFontFamily.h>
#include <HalStorage.h>
#include <hernesway/core.h>

#include <string>
#include <vector>

#include "ReaderActivity.h"

// Hernesway reader (S4): reads an HWB2 interactive book through Hernesway
// Core. Core owns the story state; this activity lays each page out with the
// reader font and turns button presses into Core calls. A page is one or more
// screens; its choices sit on the last screen. One choice is a "Read on" (one
// press); two or more need a highlight and a confirm. The reader can turn back
// as far as the first page after their last real choice, re-reading only.
class HerneswayReaderActivity final : public ReaderActivity {
  struct Word {
    int16_t x;
    int16_t y;
    EpdFontFamily::Style style;
    std::string text;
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

  // Core heap accounting (all Core allocations go through the platform hooks).
  size_t coreLiveBytes = 0;
  size_t corePeakBytes = 0;
  size_t savedExtmemThreshold = 0;

  // Reading position within the current page.
  int screenIndex = 0;
  int highlight = -1;
  bool atEnd = false;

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

  std::string savePath() const;
  bool openCore();
  void closeCore();
  void restoreOrStart();
  void saveProgress();
  bool page(hernesway::HwPageView& out) const;
  int availableChoices(const hernesway::HwPageView& p) const;
  bool onLastScreen() const { return screenIndex >= static_cast<int>(screens.size()) - 1; }
  bool realChoiceHere() const;
  void layoutPage(const hernesway::HwPageView& page);
  void takeChoice(uint32_t choiceId);
  int choiceRowAt(int x, int y) const;
  void logTurn(const char* what, uint32_t fromPage, uint32_t ms, uint32_t pages);

  bool loadBook() override;
  std::string getBookTitle() const override { return title; }
  bool handleFormatInput() override;
  void renderBook() override;
  void applyInitialOrientation() override;

 public:
  explicit HerneswayReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                                   bool allowFastInitialRefresh)
      : ReaderActivity("HerneswayReader", renderer, mappedInput, std::move(bookPath), allowFastInitialRefresh) {}
  ~HerneswayReaderActivity() override;

  void onExit() override;
  bool pageTurn(bool isForward) override;
  bool skipPages(int amount) override { return pageTurn(amount > 0); }
  bool isAtEndOfBook() const override { return atEnd; }
  void onReturnFromEndOfBook() override;
};
