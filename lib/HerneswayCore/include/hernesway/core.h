/**
 * @file core.h
 * @brief Hernesway Core v0 — Portable C++17 Public API (v0.1 Draft).
 *
 * Design rules:
 *  - Portable C++17 only; zero Arduino, ESP-IDF, POSIX, or OS dependencies.
 *  - Device builds compile with -fno-exceptions -fno-rtti. All errors are
 *    returned explicitly via HwStatus.
 *  - All Core heap allocations (STL containers, block cache, reading state,
 *    and per-reading scratch arenas) are routed exclusively through
 *    HwPlatform::alloc / HwPlatform::free — zero direct global malloc/new
 *    calls occur during openBook(), newReading(), restore(), choose(),
 *    readOn(), turnBack(), turnForward(), or saveBinary().
 *  - On warm turns (block cache hit), choose()/readOn()/turnBack()/turnForward()
 *    perform zero global heap allocations; platform allocations occur only for
 *    cold LRU block loads, segment transitions, and bounded page output buffers.
 *  - At the default 1 MB block cache, peak Core heap stays <= 2.0 MB across
 *    all segments and segment hand-offs.
 *  - Story-free: Core contains no story IDs, character/place names, or prose.
 *    All behaviour is driven strictly by HWB2 book data.
 *  - Host presentation (end-of-day interstitials, screen pagination, e-ink
 *    refresh, UI chrome) lives outside Core. Core reports the structured page
 *    facts the host needs (day, headerMode, endPlace, pages published in a turn).
 */

#ifndef HERNESWAY_CORE_H
#define HERNESWAY_CORE_H

#include <cstddef>
#include <cstdint>

namespace hernesway {

/* ========================================================================= *
 *  Version & Status Codes                                                   *
 * ========================================================================= */

inline constexpr uint16_t HW_CORE_VERSION_MAJOR = 0;
inline constexpr uint16_t HW_CORE_VERSION_MINOR = 5;
inline constexpr uint16_t HW_CONTRACT_VERSION   = 2;
inline constexpr uint32_t HW_TURN_BACK_CACHE_CAP = 16;
inline constexpr uint32_t HW_MAX_TRUSTED_KEYS    = 8;

/* Named Save v2 read/write structural caps (enforced symmetrically in save & restore) */
inline constexpr uint32_t HW_SAVE_MAX_RETURNS          = 1024;   /* Also bounded by book limitReturnDepth */
inline constexpr uint32_t HW_SAVE_MAX_HISTORY          = 65536;
inline constexpr uint32_t HW_SAVE_MAX_LOG              = 131072;
inline constexpr uint32_t HW_SAVE_MAX_SNAPSHOTS        = 256;
inline constexpr uint32_t HW_SAVE_MAX_TURN_BACK_CACHE  = 256;    /* Write side enforces HW_TURN_BACK_CACHE_CAP (16) */
inline constexpr uint32_t HW_SAVE_MAX_JOURNAL_HEADROOM = 64;     /* Max journal entries = book journals + headroom (<= 4096) */
inline constexpr uint32_t HW_SAVE_MAX_PAGE_LEX_MARKS   = 512;

enum class HwStatus : int32_t {
  Ok = 0,

  /* Book / container errors */
  ErrIo                    = -1,
  ErrBadMagic              = -2,
  ErrUnsupportedVersion    = -3,
  ErrCorruptHeader         = -4,
  ErrBadSignature          = -5,
  ErrBadChecksum           = -6,
  ErrDecompress            = -7,
  ErrBudgetExceeded        = -8,   /* Resident set > 256 KB, seg index > 256 KB, etc. */

  /* Save / state errors */
  ErrSaveFormat            = -20,
  ErrSaveDigestMismatch    = -21,
  ErrSaveCorrupt           = -22,
  ErrInvalidSeed           = -23,

  /* Runtime / turn errors */
  ErrNotAtEdge             = -40,  /* choose() called while viewing a turned-back page */
  ErrInvalidChoice         = -41,  /* Choice not offered or not available */
  ErrTurnBackLimit         = -42,  /* Already at turnBackFloor */
  ErrTurnForwardLimit      = -43,  /* Already at furthest page */
  ErrTransitionLimit       = -44,
  ErrProgramLimit          = -45,
  ErrStackError            = -46,
  ErrOutputLimit           = -47,
  ErrUndeclaredCrossSeg    = -48,  /* Addendum A4: target outside active segment not in handoff table */
  ErrOutOfMemory           = -49,
  ErrInvalidArg            = -50,
  ErrInternal              = -99,
};

/* ========================================================================= *
 *  Platform Abstraction Interface (supplied by host)                        *
 * ========================================================================= */

enum class HwLogLevel : uint8_t {
  Error = 0,
  Warn  = 1,
  Info  = 2,
  Debug = 3,
};

/**
 * Minimal platform callbacks supplied by the host (ESP32-S3, WASM, or native).
 * Core never calls malloc/free, stdio, or OS clocks directly.
 */
struct HwPlatform {
  void* userData = nullptr;

  /**
   * Read exactly `len` bytes from the .hwb file starting at `offset` into `dst`.
   * Returns number of bytes read (must equal `len` on success; < `len` signals ErrIo).
   */
  size_t (*readBytes)(void* userData, uint64_t offset, void* dst, size_t len) = nullptr;

  /**
   * Platform allocator used for all Core heap allocations (book/segment state,
   * LRU block cache, per-reading scratch arenas, and bounded page output).
   * Core never calls global malloc/free/new/delete directly.
   */
  void* (*alloc)(void* userData, size_t bytes, size_t alignment) = nullptr;
  void  (*free)(void* userData, void* ptr) = nullptr;

  /** Optional log sink (may be nullptr on device). Clock is host-internal for log timestamps only. */
  void (*log)(void* userData, HwLogLevel level, const char* msg) = nullptr;
};

/**
 * Memory & security configuration for openBook().
 * Defaults enforce the ESP32-S3 device profile budgets.
 */
struct HwOpenConfig {
  /**
   * Host-supplied list of trusted 32-byte Ed25519 public keys (up to HW_MAX_TRUSTED_KEYS).
   * A book opens if its manifest signature verifies against ANY key in this list.
   * The matching 0-based slot index is reported in HwBookInfo::verifiedKeySlot.
   *
   * Legacy single-key convenience: if trustedKeyCount == 0 and publicKey32 != nullptr,
   * publicKey32 is treated as a single trusted key at slot 0.
   * If trustedKeyCount == 0 and publicKey32 == nullptr (empty list), all books are refused.
   */
  const uint8_t* trustedKeys[HW_MAX_TRUSTED_KEYS] = {};
  uint32_t       trustedKeyCount                  = 0;

  /** Legacy single-key convenience (used only when trustedKeyCount == 0). */
  const uint8_t* publicKey32 = nullptr;

  /** If true, accept DEV_SIGNED books (allowed in S3 dev/WASM; false in release firmware). */
  bool allowDevSigned = false;

  /** Maximum decompressed block cache size in bytes (e.g. 256*1024, 512*1024, 1024*1024). */
  uint32_t blockCacheBytes = 1024u * 1024u;

  /** Hard budget caps enforced by Core (device profile defaults). */
  uint32_t maxResidentBytes     = 256u * 1024u;
  uint32_t maxSegmentIndexBytes = 256u * 1024u;

  /** Verify segment SHA-256 on each segment load (recommended true). */
  bool verifySegmentChecksums = true;

  /** Enable diagnostic counters/tracing (always false on device builds). */
  bool enableDiagnostics = false;
};

/* ========================================================================= *
 *  Non-Owning String & Page Views                                           *
 * ========================================================================= */

struct HwStrView {
  const char* data = nullptr;
  uint32_t    len  = 0;
};

/**
 * Optional Lexicon mark attached to a published page's UTF-8 prose
 * (byte offset and length into HwPageView::prose).
 */
struct HwLexiconMark {
  uint16_t lexiconId     = 0;
  uint32_t startByte     = 0;
  uint32_t byteLen       = 0;
  bool     firstExposure = false;
};

struct HwTextSpan {
  HwStrView            text;
  const HwLexiconMark* marks     = nullptr;
  uint16_t             markCount = 0;
};

/**
 * Story-free header mode encoded per node in HWB2 (Amendment A3).
 * All visible header labels (including Epilogue / EndOfChapter / DayOnly /
 * CustomText) come strictly from book text in `headerLabel` — neither Core
 * nor the host embeds English strings.
 */
enum class HwHeaderMode : uint8_t {
  Standard     = 0,  /* "{dayPrefix} {day} · {place} · {HH:MM} · {weather}" */
  Epilogue     = 1,  /* Render headerLabel directly (from book text) */
  EndOfChapter = 2,  /* Render headerLabel directly (from book text) */
  DayOnly      = 3,  /* "{headerLabel} {day}" (headerLabel from book text) */
  CustomText   = 4,  /* Render headerLabel directly (from book text) */
};

enum class HwPageKind : uint8_t {
  Story = 0,
};

struct HwPageHeader {
  HwHeaderMode mode = HwHeaderMode::Standard;
  uint16_t     day  = 0;
  uint16_t     clockMinutes = 0;   /* Minutes since midnight (0..1439+) */
  HwStrView    place;              /* Display place name */
  HwStrView    endPlace;           /* Locality for host end-of-day screen (equals place unless overridden) */
  HwStrView    weather;            /* Weather text */
  HwStrView    band;               /* Time-of-day band text */
  HwStrView    title;              /* Optional page title */
  HwStrView    headerLabel;        /* Book-declared label for all modes (Standard day prefix or Epilogue/EndOfChapter/DayOnly/CustomText) */
};

struct HwChoiceView {
  uint32_t  id        = 0;
  HwStrView label;
  bool      available = true;
};

/**
 * Complete view of the currently visible page.
 * Views remain valid until the next mutating call on the same Reading.
 */
struct HwPageView {
  HwPageKind          kind         = HwPageKind::Story;
  uint32_t            pageIndex    = 0;    /* 0-based global publication index */
  uint16_t            segmentId    = 0;    /* 1-based segment owning this page */
  uint32_t            nodeId       = 0;    /* Origin node ID (for parity/diagnostics) */
  HwPageHeader        header;
  HwStrView           prose;               /* Full concatenated UTF-8 prose */
  const HwTextSpan*   spans        = nullptr;
  uint32_t            spanCount    = 0;
  const HwStrView*    cast         = nullptr;
  uint32_t            castCount    = 0;
  const HwChoiceView*  choices          = nullptr;  /* Empty when viewing a turned-back page (re-read only) */
  uint32_t             choiceCount      = 0;
  const HwLexiconMark* lexiconMarks     = nullptr;  /* Compile-time lexicon marks in `prose` */
  uint32_t             lexiconMarkCount = 0;
  bool                 atEdge           = true;     /* True iff cursor == furthest */
  bool                canTurnBack  = false;    /* True iff cursor > turnBackFloor */
  bool                canTurnFwd   = false;    /* True iff cursor < furthest */
  bool                complete     = false;    /* True iff book reached Complete and atEdge */
};

/**
 * Facts reported after a choose() or readOn() turn so the host can present
 * multi-page turns and Day-boundary end-of-day screens without story logic.
 */
struct HwTurnResult {
  uint32_t firstNewPageIndex  = 0;   /* First page index published by this turn */
  uint32_t pagesPublished     = 0;   /* Count of story pages published by this turn (may be > 1) */
  bool     crossedHandOff     = false;
  uint16_t newSegmentId       = 0;
  bool     preloadedNextIndex = false; /* True if current page is an approach node and next index was preloaded */
};

struct HwJournalEntryView {
  uint16_t  keyId     = 0;
  uint16_t  segmentId = 0;
  uint16_t  day       = 0;
  HwStrView text;
};

struct HwPackView {
  bool      available = false; /* True once the book-declared pack condition is met */
  HwStrView coinBand;          /* Coin amount in words only (book-declared band text) */
  uint32_t  itemCount = 0;     /* Number of distinct held items in first-gained order */
};

struct HwLexiconEntryView {
  uint16_t  termId = 0;
  HwStrView headword;
  HwStrView definition;
};

struct HwBookInfo {
  HwStrView bookId;
  HwStrView editionLabel;
  uint8_t   editionDigest[32] = {};
  uint16_t  segmentCount      = 0;
  uint16_t  handoffCount      = 0;
  uint32_t  residentBytes     = 0;
  bool      devSigned         = false;
  int8_t    verifiedKeySlot   = -1; /* 0-based index into trustedKeys that verified the manifest */
};

/** Embedded book asset kinds (HWB2 signed manifest asset directory). */
enum class HwAssetKind : uint8_t {
  Cover   = 1,
  MapMara = 2,
  MapSilk = 3,
};

/** Embedded book asset MIME types. */
enum class HwAssetMime : uint8_t {
  None      = 0,
  ImageJpeg = 1,
  ImagePng  = 2,
};

/**
 * Metadata for an embedded book asset (signed in the HWB2 manifest).
 * Core does not read or decode image bytes; the host reads [offset, offset+length)
 * from the .hwb file and may verify integrity via verifyAssetSha256().
 */
struct HwAssetInfo {
  bool        present    = false;
  HwAssetKind kind       = HwAssetKind::Cover;
  HwAssetMime mime       = HwAssetMime::None;
  uint16_t    width      = 0;
  uint16_t    height     = 0;
  uint64_t    offset     = 0;
  uint32_t    length     = 0;
  uint8_t     sha256[32] = {};
};

/**
 * Diagnostics snapshot (populated only when HwOpenConfig::enableDiagnostics == true;
 * all zeros in device builds).
 */
struct HwDiagnostics {
  uint64_t totalBlockReads     = 0;
  uint64_t totalBytesRead      = 0;
  uint64_t cacheHits           = 0;
  uint64_t cacheMisses         = 0;
  uint32_t lastTurnBlockReads  = 0;
  uint32_t lastTurnBytesRead   = 0;
  uint32_t cacheBytesUsed      = 0;
  uint32_t activeSegIndexBytes = 0;
  uint32_t peakArenaBytes      = 0;
};

/* ========================================================================= *
 *  Opaque Handles                                                           *
 * ========================================================================= */

class Book;
class Reading;

/* ========================================================================= *
 *  Book Lifecycle                                                           *
 * ========================================================================= */

/**
 * Open an HWB2 book via the supplied platform callbacks:
 *  1. Reads and validates the 64-byte header + Manifest.
 *  2. Verifies the Ed25519 signature over the Manifest.
 *  3. Loads and SHA-256-verifies the Resident Set (<= maxResidentBytes).
 *  4. Allocates the LRU block cache and fixed evaluation arenas.
 */
HwStatus openBook(
    const HwPlatform&   platform,
    const HwOpenConfig& config,
    Book**              outBook);

/** Close a book and release all arenas via platform.free(). */
void closeBook(Book* book);

/** Return immutable metadata from the opened book's Manifest. */
HwStatus bookInfo(const Book* book, HwBookInfo* outInfo);

/**
 * Query an embedded asset directory entry by kind.
 * If the book has no asset of `kind`, sets outInfo->present = false and returns Ok.
 * Core does not read or decode the asset bytes.
 */
HwStatus bookAsset(const Book* book, HwAssetKind kind, HwAssetInfo* outInfo);

/**
 * Stream-verify an embedded asset's file bytes against its signed manifest SHA-256.
 * Uses Book's pre-allocated I/O scratch buffer (zero heap allocations).
 * Returns ErrInvalidArg if the asset is absent, ErrIo on read failure,
 * or ErrBadChecksum if any byte does not match the signed digest.
 */
HwStatus verifyAssetSha256(const Book* book, HwAssetKind kind);

/**
 * Evaluate an asset's optional availability condition against the reading's
 * furthest state (unaffected by turning back). Zero heap allocations.
 * Sets *outAvailable = false if the asset is absent.
 */
HwStatus assetAvailable(const Reading* reading, HwAssetKind kind, bool* outAvailable);

/* ========================================================================= *
 *  Reading Lifecycle                                                        *
 * ========================================================================= */

/**
 * Start a fresh reading with a host-supplied immutable uint32 identity seed
 * (see docs/ir-spec-addendum-identity-seed.md). Settles through initial
 * pending continuations to the first published page.
 */
HwStatus newReading(
    Book*     book,
    uint32_t  identitySeed,
    Reading** outReading);

/**
 * Restore a reading from Save v2 compact binary bytes (`HWS2`).
 * Verifies editionDigest, checksum, and state invariants before returning.
 */
HwStatus restoreBinary(
    Book*          book,
    const uint8_t* data,
    size_t         len,
    Reading**      outReading);

/**
 * Restore a reading from Save v2 UTF-8 JSON (identical content to binary).
 */
HwStatus restoreJson(
    Book*       book,
    const char* jsonUtf8,
    size_t      len,
    Reading**   outReading);

/** Destroy a reading and release its memory via platform.free(). */
void closeReading(Reading* reading);

/* ========================================================================= *
 *  Reading Interaction (Zero-Alloc Turn Loop)                               *
 * ========================================================================= */

/** Inspect the currently visible page (at cursor). */
HwStatus currentPage(const Reading* reading, HwPageView* outPage);

/**
 * Commit an offered choice ID on the current edge page and settle through any
 * declared pending/post-publication continuations. Fails atomically (rolls
 * back state) on any error, including ErrUndeclaredCrossSeg (Addendum A4).
 */
HwStatus choose(
    Reading*      reading,
    uint32_t      choiceId,
    HwTurnResult* outResult /* may be nullptr */);

/**
 * Convenience for single-choice "Read On" / continuation pages: if the current
 * edge page has exactly one available choice, commits it; otherwise returns
 * ErrInvalidChoice. (When a turn published multiple pages, host advances
 * through them with turnForward() before calling readOn()/choose().)
 */
HwStatus readOn(
    Reading*      reading,
    HwTurnResult* outResult /* may be nullptr */);

/**
 * Turn back one page for re-reading only, bounded by turnBackFloor (the first
 * page published after the last real choice, where a real choice is a page
 * with >= 2 available options; Read On / single-option pages do not advance
 * turnBackFloor) and the 16-page safety cap (HW_TURN_BACK_CACHE_CAP).
 * When turning back across a segment hand-off, renders from the save's
 * turn-back text cache (A5.1).
 */
HwStatus turnBack(Reading* reading);

/** Turn forward one already-published page toward the reading edge. */
HwStatus turnForward(Reading* reading);

/** Inspect rendered journal entries accumulated so far. */
HwStatus journalCount(const Reading* reading, uint32_t* outCount);
HwStatus journalEntry(const Reading* reading, uint32_t index, HwJournalEntryView* outEntry);

/** Inspect what the explorer carries at the reading's furthest point (Pack). */
HwStatus packView(const Reading* reading, HwPackView* outPack);
HwStatus packItem(const Reading* reading, uint32_t index, HwStrView* outLabel);

/** Inspect Lexicon terms seen in this reading (alphabetical by headword) and by term ID. */
HwStatus lexiconSeenCount(const Reading* reading, uint32_t* outCount);
HwStatus lexiconSeenEntry(const Reading* reading, uint32_t index, HwLexiconEntryView* outEntry);
HwStatus lexiconEntry(const Book* book, uint16_t termId, HwLexiconEntryView* outEntry);

/* ========================================================================= *
 *  Save v2 Serialization (Binary & Lossless JSON)                           *
 * ========================================================================= */

/**
 * Serialize Save v2 compact binary (`HWS2`) into a caller-supplied buffer.
 * Pass dst == nullptr (or cap == 0) to query the exact required byte length
 * in *outWritten without writing.
 */
HwStatus saveBinary(
    const Reading* reading,
    uint8_t*       dst,
    size_t         cap,
    size_t*        outWritten);

/**
 * Serialize Save v2 identical-content UTF-8 JSON into a caller-supplied buffer.
 * Pass dst == nullptr (or cap == 0) to query exact required byte length.
 */
HwStatus saveJson(
    const Reading* reading,
    char*          dst,
    size_t         cap,
    size_t*        outWritten);

/* ========================================================================= *
 *  Diagnostics (Off on Device)                                              *
 * ========================================================================= */

/** Copy current diagnostics counters (zeros if enableDiagnostics == false). */
HwStatus getDiagnostics(const Book* book, HwDiagnostics* outDiag);

/**
 * Language-neutral identity-seed helper (UTF-16 polynomial hash of
 * `readingId + ":"`, per docs/ir-spec-addendum-identity-seed.md).
 * Pure utility; no allocation.
 */
uint32_t computeIdentitySeedUtf8(const char* readingIdUtf8, size_t len);

}  // namespace hernesway

#endif  // HERNESWAY_CORE_H
