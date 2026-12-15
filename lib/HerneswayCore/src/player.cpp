/**
 * @file player.cpp
 * @brief Hernesway Core v0 — Reading state, Book IR v2 VM, native M1-M6,
 *        Addendum A4/A5.1/A5.4 guards, turn-back cache (16-page cap), and Save v2 (HWS2 + JSON).
 */
#include <hernesway/core.h>

#include "book.hpp"
#include "crypto.hpp"
#include "hw_alloc.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace hernesway {

namespace {

static constexpr uint8_t HWS2_MAGIC[4] = {'H', 'W', 'S', '2'};

using detail::HwMap;
using detail::HwStr;
using detail::HwVec;

inline bool bitHas(const HwVec<uint8_t>& bits, uint32_t idx) {
  size_t byteIdx = idx >> 3;
  if (byteIdx >= bits.size()) return false;
  return (bits[byteIdx] & (1u << (idx & 7u))) != 0;
}

/** Sets bit and returns true iff the bit actually changed value. */
inline bool bitSet(HwVec<uint8_t>& bits, uint32_t idx, bool val) {
  size_t byteIdx = idx >> 3;
  if (byteIdx >= bits.size()) return false;
  uint8_t mask = uint8_t(1u << (idx & 7u));
  bool oldVal = (bits[byteIdx] & mask) != 0;
  if (oldVal == val) return false;
  if (val) bits[byteIdx] |= mask;
  else bits[byteIdx] &= uint8_t(~mask);
  return true;
}

/* ========================================================================= *
 *  Internal Reading Data Structures (all routed through Book::heap)         *
 * ========================================================================= */

struct SavedChoice {
  uint32_t        id        = 0;
  HwStr           label;
  bool            available = true;
  detail::Target  target;
  HwVec<int32_t>  effects; // committed choice effects needed on choose()
};

struct CachedPage {
  uint32_t            pageIndex     = 0;
  uint16_t            segId         = 0;
  uint32_t            nodeId        = 0;
  uint32_t            sourceNid     = 0;
  uint8_t             headerMode    = 0;
  uint16_t            headerLabelId = 0;
  uint16_t            day           = 0;
  uint16_t            clockMinutes  = 0;
  uint16_t            placeId       = 0;
  uint16_t            endPlaceId    = detail::NO_ID_U16;
  HwStr               weather;
  HwStr               band;
  HwStr               title;
  HwStr               prose;
  HwVec<HwStr>        spanTexts;
  HwVec<HwStr>        cast;
  HwVec<SavedChoice>  choices;
  HwVec<HwLexiconMark> lexiconMarks;

  void preReserve() {
    weather.reserve(64);
    band.reserve(64);
    title.reserve(64);
    prose.reserve(4096);
    spanTexts.reserve(16);
    cast.reserve(8);
    choices.reserve(32);
    lexiconMarks.reserve(8);
  }

  void clearKeepCapacity() {
    weather.clear();
    band.clear();
    title.clear();
    prose.clear();
    spanTexts.clear();
    cast.clear();
    choices.clear();
    lexiconMarks.clear();
  }
};

struct HistoryMeta {
  uint32_t pageIndex     = 0;
  uint16_t segId         = 0;
  uint32_t nodeId        = 0;
  uint16_t day           = 0;
  uint16_t clockMinutes  = 0;
  uint16_t placeId       = 0;
  uint16_t endPlaceId    = detail::NO_ID_U16;
  uint8_t  headerMode    = 0;
  uint16_t headerLabelId = 0;
  int32_t  chosenId      = -1;
};

struct JournalRecord {
  uint16_t keyId = 0;
  uint16_t segId = 0;
  uint16_t day   = 0;
  HwStr    text;
};

struct ThresholdSnapshot {
  uint16_t handoffId     = 0;
  uint16_t fromSeg       = 0;
  uint16_t toSeg         = 0;
  uint32_t pageIndex     = 0;
  uint32_t revision      = 0;
  uint8_t  prevHash[32]  = {};
  uint8_t  stateHash[32] = {};
};

struct LogEntry {
  uint8_t  kind     = 0; // 0=choice, 1=system
  uint32_t revision = 0;
  uint32_t id       = 0;
};

struct ReadingState {
  uint32_t                      identitySeed = 0;
  uint32_t                      revision     = 0;
  uint16_t                      currentSeg   = 1;
  bool                          complete     = false;
  HwVec<uint8_t>                flags;
  HwVec<int32_t>                counters;
  HwVec<uint16_t>               items;
  HwVec<uint16_t>               itemOrder;   // S3.11: held item IDs in first-gained order
  HwVec<uint8_t>                lexiconSeen; // S3.11: bitset of seen lexicon term IDs
  HwVec<HwVec<uint8_t>>         once;
  HwVec<detail::Target>         returns;
  HwVec<uint16_t>               deadlines;
  bool                          hasPending   = false;
  detail::Target                pendingTarget;
  uint32_t                      pendingFromRev = 0;

  uint32_t                      cursorIndex   = 0;
  uint32_t                      furthestIndex = 0;
  uint32_t                      turnBackFloor = 0;

  HwVec<HistoryMeta>            history;
  HwVec<CachedPage>             turnBackCache; // capped at HW_TURN_BACK_CACHE_CAP (16)
  HwVec<JournalRecord>          journal;
  HwVec<ThresholdSnapshot>      snapshots;
  HwVec<LogEntry>               log;
};

struct EffChoice {
  uint32_t                       id                 = 0;
  uint32_t                       visible            = detail::NO_ID_U32;
  uint32_t                       available          = detail::NO_ID_U32;
  uint16_t                       source             = detail::NO_ID_U16;
  detail::Target                 target;
  detail::M4ChoiceMeta           m4;
  int32_t                        oldOrigCidOverride = -1;
  bool                           isM5               = false;
  const detail::Choice*          baseChoice         = nullptr;
  const detail::M5TemplateEntry* m5Tpl              = nullptr;
};

struct M4Cand {
  size_t  idx     = 0;
  int16_t kind    = 0;
  bool    walking = false;
};

/** Pre-allocated per-Reading scratch arena (allocated ONCE at open/restore; 0 allocs per turn). */
struct EvalScratch {
  // Per-turn memos with single-lookup clock generation (cleared on every turn boundary, never persisted):
  // clkGen == 0 means the entry did not read clock (survives clock ticks!); clkGen == curClkGen means valid for current clock.
  struct MemoVal { int32_t val; uint32_t clkGen; };
  detail::GenFlatMap<uint32_t, MemoVal> m2Memo;
  detail::GenFlatMap<uint32_t, MemoVal> progMemo;
  detail::GenFlatMap<uint32_t, int32_t> scratch;
  detail::GenFlatMap<uint64_t, uint8_t> m4ClauseMemo;
  detail::GenFlatMap<uint32_t, uint8_t> reachMemo;

  uint32_t m2ClkGen   = 1u;
  uint32_t progClkGen = 1u;

  static constexpr uint32_t READ_PERSIST_BITS = 8192u;
  uint64_t m2ReadPersist[READ_PERSIST_BITS / 64u] = {};
  uint64_t m2ReadFlagBits[32] = {};
  uint64_t m2ReadOnceBits[64] = {};
  bool     m2ReadPersistHi   = false;
  bool     m2ReadScratch     = false;
  bool     m2ReadFlagsHi     = false;
  bool     m2ReadItems       = false;
  bool     m2ReadOnceOther   = false;
  uint16_t m2Depth           = 0;
  bool     curM2ReadClock    = false;

  uint64_t progReadPersist[READ_PERSIST_BITS / 64u] = {};
  uint64_t progReadFlagBits[32] = {};
  uint64_t progReadOnceBits[64] = {};
  bool     progReadPersistHi   = false;
  bool     progReadScratch     = false;
  bool     progReadFlagsHi     = false;
  bool     progReadItems       = false;
  bool     progReadOnceOther   = false;
  bool     progReadM2          = false;
  uint16_t progDepth           = 0;
  bool     curProgReadClock    = false;
  bool     curProgReadScratch  = false;
  bool     curProgReadDirty    = false;
  uint64_t turnDirtyPersist[READ_PERSIST_BITS / 64u] = {};

  // Deferred value-guard for persistent counters that toggle transiently (e.g. 0->1->0)
  struct GuardEntry { uint32_t cid; int32_t oldVal; };
  static constexpr uint32_t MAX_GUARDS = 16u;
  GuardEntry m2Guards[MAX_GUARDS] = {};
  uint32_t   m2GuardCnt = 0;

  // S3.9: Reading-owned reusable VM operand stack (2 KB) + bounded expression recursion depth
  static constexpr uint32_t MAX_EVAL_DEPTH = 16u;
  static constexpr uint32_t VM_STACK_CAP   = 512u;
  int32_t  vmStack[VM_STACK_CAP] = {};
  uint32_t vmSp      = 0;
  uint32_t evalDepth = 0;

  void clearM2Memo() noexcept {
    m2Memo.clear();
    m2ClkGen = 1u;
    std::memset(m2ReadPersist, 0, sizeof(m2ReadPersist));
    std::memset(m2ReadFlagBits, 0, sizeof(m2ReadFlagBits));
    std::memset(m2ReadOnceBits, 0, sizeof(m2ReadOnceBits));
    m2ReadPersistHi = false;
    m2ReadScratch   = false;
    m2ReadFlagsHi   = false;
    m2ReadItems     = false;
    m2ReadOnceOther = false;
    m2GuardCnt      = 0;
    if (progReadM2) clearProgMemo();
  }

  void clearProgMemo() noexcept {
    progMemo.clear();
    progClkGen = 1u;
    std::memset(progReadPersist, 0, sizeof(progReadPersist));
    std::memset(progReadFlagBits, 0, sizeof(progReadFlagBits));
    std::memset(progReadOnceBits, 0, sizeof(progReadOnceBits));
    progReadPersistHi = false;
    progReadScratch   = false;
    progReadFlagsHi   = false;
    progReadItems     = false;
    progReadOnceOther = false;
    progReadM2        = false;
  }

  void clearAllMemos() noexcept {
    clearM2Memo();
    clearProgMemo();
    std::memset(turnDirtyPersist, 0, sizeof(turnDirtyPersist));
  }

  inline void validateM2Guards(const int32_t* counters) noexcept {
    if (m2GuardCnt == 0) return;
    for (uint32_t i = 0; i < m2GuardCnt; ++i) {
      if (counters[m2Guards[i].cid] != m2Guards[i].oldVal) {
        clearM2Memo();
        return;
      }
    }
    m2GuardCnt = 0;
  }

  inline void markCounterRead(uint32_t cid, uint32_t persistentCount) noexcept {
    if (m2Depth > 0) {
      if (cid < persistentCount) {
        if (cid < READ_PERSIST_BITS) m2ReadPersist[cid >> 6] |= (uint64_t(1) << (cid & 63u));
        else m2ReadPersistHi = true;
      } else {
        m2ReadScratch = true;
      }
    } else if (progDepth > 0) {
      if (cid < persistentCount) {
        if (cid < READ_PERSIST_BITS) progReadPersist[cid >> 6] |= (uint64_t(1) << (cid & 63u));
        else progReadPersistHi = true;
      } else {
        progReadScratch = true;
      }
    }
  }

  inline void markFlagRead(uint32_t fid) noexcept {
    if (m2Depth > 0) {
      if (fid < 2048u) m2ReadFlagBits[fid >> 6] |= (uint64_t(1) << (fid & 63u));
      else m2ReadFlagsHi = true;
    } else if (progDepth > 0) {
      if (fid < 2048u) progReadFlagBits[fid >> 6] |= (uint64_t(1) << (fid & 63u));
      else progReadFlagsHi = true;
    }
  }

  inline void markOnceRead(uint32_t bank, uint32_t oid) noexcept {
    if (m2Depth > 0) {
      if (bank == 0 && oid < 4096u) m2ReadOnceBits[oid >> 6] |= (uint64_t(1) << (oid & 63u));
      else m2ReadOnceOther = true;
    } else if (progDepth > 0) {
      if (bank == 0 && oid < 4096u) progReadOnceBits[oid >> 6] |= (uint64_t(1) << (oid & 63u));
      else progReadOnceOther = true;
    }
  }

  inline void onCounterWrite(uint32_t cid, uint32_t persistentCount, uint32_t clockId, int32_t oldVal) noexcept {
    if (cid == clockId) {
      if (++m2ClkGen == 0) clearM2Memo();
      if (++progClkGen == 0) clearProgMemo();
      return;
    }
    if (cid < persistentCount) {
      if (cid < READ_PERSIST_BITS) {
        uint64_t mask = uint64_t(1) << (cid & 63u);
        uint32_t word = cid >> 6;
        turnDirtyPersist[word] |= mask;
        if (m2ReadPersist[word] & mask) {
          bool found = false;
          for (uint32_t i = 0; i < m2GuardCnt; ++i) {
            if (m2Guards[i].cid == cid) { found = true; break; }
          }
          if (!found) {
            if (m2GuardCnt < MAX_GUARDS) m2Guards[m2GuardCnt++] = {cid, oldVal};
            else clearM2Memo();
          }
        }
        if (progReadPersist[word] & mask) clearProgMemo();
      } else {
        if (m2ReadPersistHi) clearM2Memo();
        if (progReadPersistHi) clearProgMemo();
      }
    } else {
      if (m2ReadScratch) clearM2Memo();
      if (progReadScratch) clearProgMemo();
    }
  }

  inline void onFlagWrite(uint32_t fid) noexcept {
    if (fid < 2048u) {
      uint64_t mask = uint64_t(1) << (fid & 63u);
      uint32_t word = fid >> 6;
      if (m2ReadFlagBits[word] & mask) clearM2Memo();
      if (progReadFlagBits[word] & mask) clearProgMemo();
    } else {
      if (m2ReadFlagsHi) clearM2Memo();
      if (progReadFlagsHi) clearProgMemo();
    }
  }
  inline void onItemWrite() noexcept {
    if (m2ReadItems) clearM2Memo();
    if (progReadItems) clearProgMemo();
  }
  inline void onOnceWrite(uint32_t bank, uint32_t oid) noexcept {
    if (bank == 0 && oid < 4096u) {
      uint64_t mask = uint64_t(1) << (oid & 63u);
      uint32_t word = oid >> 6;
      if (m2ReadOnceBits[word] & mask) clearM2Memo();
      if (progReadOnceBits[word] & mask) clearProgMemo();
    } else {
      if (m2ReadOnceOther) clearM2Memo();
      if (progReadOnceOther) clearProgMemo();
    }
  }
  inline void onScratchClear() noexcept {
    scratch.clear();
    if (m2ReadScratch) clearM2Memo();
    if (progReadScratch) clearProgMemo();
  }

  HwVec<int32_t>     effectCopyStack[8];
  HwVec<int32_t>     m6Before;
  HwVec<int32_t>     m6After;
  HwVec<EffChoice>   effChoices;
  HwVec<uint8_t>     filled;
  HwVec<int8_t>      existCache;
  HwVec<M4Cand>      cands;
  HwVec<size_t>      visibleIndices;
  HwVec<size_t>      reordered;
  HwVec<SavedChoice> frozenChoices;
  HwStr              tmpStr;
  HwStr              tmpPart;
  HwVec<int32_t>     chosenEffectsCopy;
  HwVec<CachedPage>  pagePool;

  // Transactional rollback buffer (reused in place, 0 allocs per turn)
  HwVec<uint8_t>        rbFlags;
  HwVec<int32_t>        rbCounters;
  HwVec<uint16_t>       rbItems;
  HwVec<uint16_t>       rbItemOrder;
  HwVec<uint8_t>        rbLexiconSeen;
  HwVec<HwVec<uint8_t>> rbOnce;
  HwVec<detail::Target> rbReturns;
  HwVec<uint16_t>       rbDeadlines;

  // Reusable saveBinary buffers (0 allocs per saveBinary)
  HwVec<uint8_t>                      saveBuf;
  HwVec<std::pair<uint16_t, int32_t>> saveDeltas;

  void init(detail::HwHeap* h, uint32_t /*scratchCount*/) {
    m2Memo.init(h, 512u);
    progMemo.init(h, 2048u);
    scratch.init(h, 1024u);
    m4ClauseMemo.init(h, 512u);
    reachMemo.init(h, 128u);
    for (int i = 0; i < 8; ++i) effectCopyStack[i].reserve(64);
    m6Before.reserve(32);
    m6After.reserve(32);
    effChoices.reserve(48);
    filled.reserve(48);
    existCache.reserve(48);
    cands.reserve(48);
    visibleIndices.reserve(48);
    reordered.reserve(48);
    frozenChoices.reserve(24);
    tmpStr.reserve(512);
    tmpPart.reserve(256);
    chosenEffectsCopy.reserve(32);
    pagePool.reserve(HW_TURN_BACK_CACHE_CAP + 4u);
    for (uint32_t i = 0; i < 2u; ++i) {
      CachedPage cp;
      cp.preReserve();
      pagePool.push_back(std::move(cp));
    }
    rbReturns.reserve(32);
    rbDeadlines.reserve(32);
  }
};

/* ========================================================================= *
 *  Binary Writer Helper (for Save v2 & Threshold Snapshot Hashing)          *
 * ========================================================================= */

struct BinBuf {
  HwVec<uint8_t>* out = nullptr;
  Book* book = nullptr;
  void ensure(size_t extra) {
    const size_t required = out->size() + extra;
    if (required <= out->capacity()) return;
    const size_t capacity = std::max(required, out->capacity() * 2u);
    // reserve allocates the new buffer before releasing the old one.
    if (book) book->reclaimForAllocation(uint32_t(capacity));
    out->reserve(capacity);
  }

  void u8(uint8_t v) { ensure(1); out->push_back(v); }
  void u16(uint16_t v) { ensure(2); out->push_back(uint8_t(v & 0xffu)); out->push_back(uint8_t((v >> 8) & 0xffu)); }
  void u32(uint32_t v) {
    ensure(4);
    out->push_back(uint8_t(v & 0xffu)); out->push_back(uint8_t((v >> 8) & 0xffu));
    out->push_back(uint8_t((v >> 16) & 0xffu)); out->push_back(uint8_t((v >> 24) & 0xffu));
  }
  void i32(int32_t v) { u32(uint32_t(v)); }
  void bytes(const uint8_t* p, size_t n) { ensure(n); out->insert(out->end(), p, p + n); }
  void str16(const HwStr& s) { u16(uint16_t(s.size())); bytes(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
  void str32(const HwStr& s) { u32(uint32_t(s.size())); bytes(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
  void target(const detail::Target& t) { u8(t.kind); u8(t.resumeKind); u16(t.segId); u32(t.id); }
};

void computeThresholdStateHash(
    const ReadingState& st,
    uint16_t            handoffId,
    const uint8_t       prevHash[32],
    uint8_t             outHash[32]) {
  detail::Sha256 sha;
  sha.init();
  sha.update(prevHash, 32);
  uint8_t meta[13];
  meta[0]  = uint8_t(handoffId & 0xffu);
  meta[1]  = uint8_t((handoffId >> 8) & 0xffu);
  meta[2]  = uint8_t(st.revision & 0xffu);
  meta[3]  = uint8_t((st.revision >> 8) & 0xffu);
  meta[4]  = uint8_t((st.revision >> 16) & 0xffu);
  meta[5]  = uint8_t((st.revision >> 24) & 0xffu);
  meta[6]  = uint8_t(st.identitySeed & 0xffu);
  meta[7]  = uint8_t((st.identitySeed >> 8) & 0xffu);
  meta[8]  = uint8_t((st.identitySeed >> 16) & 0xffu);
  meta[9]  = uint8_t((st.identitySeed >> 24) & 0xffu);
  meta[10] = uint8_t(st.currentSeg & 0xffu);
  meta[11] = uint8_t((st.currentSeg >> 8) & 0xffu);
  meta[12] = st.complete ? 1 : 0;
  sha.update(meta, sizeof(meta));
  if (!st.flags.empty()) sha.update(st.flags.data(), st.flags.size());
  for (int32_t c : st.counters) {
    uint8_t b[4] = {uint8_t(c & 0xff), uint8_t((c >> 8) & 0xff), uint8_t((c >> 16) & 0xff), uint8_t((c >> 24) & 0xff)};
    sha.update(b, 4);
  }
  for (uint16_t it : st.items) {
    uint8_t b[2] = {uint8_t(it & 0xff), uint8_t((it >> 8) & 0xff)};
    sha.update(b, 2);
  }
  for (const auto& bank : st.once) {
    if (!bank.empty()) sha.update(bank.data(), bank.size());
  }
  sha.finish(outHash);
}

/* ========================================================================= *
 *  VM Evaluation Context (uses pre-allocated EvalScratch — 0 allocs!)       *
 * ========================================================================= */

struct EvalCtx {
  Book*                     book    = nullptr;
  ReadingState*             st      = nullptr;
  EvalScratch*              sc      = nullptr;
  const detail::NodeRecord* curNode = nullptr;
  uint32_t                  effDepth = 0;

  const detail::Program* findNodePrivProg(uint32_t pid) const {
    if (!curNode) return nullptr;
    const auto& v = curNode->privateProgs;
    size_t lo = 0, hi = v.size();
    while (lo < hi) {
      size_t m = lo + (hi - lo) / 2;
      if (v[m].first < pid) lo = m + 1;
      else if (v[m].first > pid) hi = m;
      else return &v[m].second;
    }
    return nullptr;
  }

  const detail::Effect* findNodePrivEffect(uint32_t eid) const {
    if (!curNode) return nullptr;
    const auto& v = curNode->privateEffects;
    size_t lo = 0, hi = v.size();
    while (lo < hi) {
      size_t m = lo + (hi - lo) / 2;
      if (v[m].first < eid) lo = m + 1;
      else if (v[m].first > eid) hi = m;
      else return &v[m].second;
    }
    return nullptr;
  }

  const detail::Span* findNodePrivSpan(uint32_t spId) const {
    if (!curNode) return nullptr;
    const auto& v = curNode->privateSpans;
    size_t lo = 0, hi = v.size();
    while (lo < hi) {
      size_t m = lo + (hi - lo) / 2;
      if (v[m].first < spId) lo = m + 1;
      else if (v[m].first > spId) hi = m;
      else return &v[m].second;
    }
    return nullptr;
  }

  HwStatus readCounter(uint32_t cid, int32_t* outVal) {
    if (cid < book->persistentCount) {
      if (cid == book->layoutClock) {
        if (sc->m2Depth > 0) sc->curM2ReadClock = true;
        else if (sc->progDepth > 0) sc->curProgReadClock = true;
      } else if (sc->m2Depth > 0 || sc->progDepth > 0) {
        sc->markCounterRead(cid, book->persistentCount);
      }
      *outVal = st->counters[cid];
      return HwStatus::Ok;
    }
    if (sc->m2GuardCnt > 0) sc->validateM2Guards(st->counters.data());
    EvalScratch::MemoVal mv{};
    if (sc->m2Memo.find(cid, &mv) && (mv.clkGen == 0 || mv.clkGen == sc->m2ClkGen)) {
      if (mv.clkGen != 0) {
        if (sc->m2Depth > 0) sc->curM2ReadClock = true;
        else if (sc->progDepth > 0) sc->curProgReadClock = true;
      }
      if (sc->progDepth > 0) sc->progReadM2 = true;
      *outVal = mv.val;
      return HwStatus::Ok;
    }
    detail::RawProgView fprog{};
    uint32_t blkKey = 0;
    HwStatus res = book->getM2Formula(cid, &fprog, &blkKey);
    if (res != HwStatus::Ok) return res;
    if (fprog.data) {
      if (sc->progDepth > 0) sc->progReadM2 = true;
      int32_t val = 0;
      bool parentClk = sc->curM2ReadClock;
      sc->curM2ReadClock = false;
      sc->m2Depth++;
      book->pinBlockKey(blkKey);
      res = evalRawBytecode(fprog, false, 0, &val);
      book->unpinBlockKey();
      sc->m2Depth--;
      bool thisClk = sc->curM2ReadClock;
      sc->curM2ReadClock = parentClk || thisClk;
      if (res != HwStatus::Ok) return res;
      if (thisClk && sc->progDepth > 0 && sc->m2Depth == 0) sc->curProgReadClock = true;
      sc->m2Memo.put(cid, {val, thisClk ? sc->m2ClkGen : 0u});
      *outVal = val;
      return HwStatus::Ok;
    }
    if (sc->m2Depth > 0) sc->markCounterRead(cid, book->persistentCount);
    else if (sc->progDepth > 0) sc->curProgReadScratch = true;
    int32_t sv = 0;
    *outVal = sc->scratch.findExact(cid, &sv) ? sv : 0;
    return HwStatus::Ok;
  }

  void writeCounter(uint32_t cid, int32_t val) {
    if (cid < book->persistentCount) {
      int32_t oldVal = st->counters[cid];
      if (oldVal != val) {
        st->counters[cid] = val;
        sc->onCounterWrite(cid, book->persistentCount, book->layoutClock, oldVal);
      }
    } else {
      int32_t prev = 0;
      bool had = sc->scratch.findExact(cid, &prev);
      if (!had || prev != val) {
        sc->scratch.putExact(cid, val);
        sc->onCounterWrite(cid, book->persistentCount, book->layoutClock, prev);
      }
    }
  }

  struct EvalScope {
    EvalScratch* sc;
    uint32_t savedSp;
    EvalScope(EvalScratch* s, uint32_t base) noexcept : sc(s), savedSp(base) { sc->evalDepth++; }
    ~EvalScope() noexcept { sc->vmSp = savedSp; sc->evalDepth--; }
  };

  HwStatus evalProgramPtr(detail::ProgView code, bool hasClockOverride, int32_t clockOverride, int32_t* outVal) {
    if (code.len > book->limitProgLen) return HwStatus::ErrProgramLimit;
    if (sc->evalDepth >= EvalScratch::MAX_EVAL_DEPTH) return HwStatus::ErrStackError;
    const uint32_t baseSp = sc->vmSp;
    if (baseSp >= EvalScratch::VM_STACK_CAP) return HwStatus::ErrStackError;
    EvalScope guard(sc, baseSp);
    int32_t* const stack = sc->vmStack + baseSp;
    uint32_t sp = 0;
    const uint32_t avail = EvalScratch::VM_STACK_CAP - baseSp;
    const uint32_t lim = book->limitStack < 128u ? book->limitStack : 128u;
    const uint32_t maxStack = lim < avail ? lim : avail;

    for (uint32_t pc = 0; pc < code.len; ++pc) {
      const detail::Instruction& ins = code.data[pc];
      switch (ins.op) {
        case detail::Op::Flag:
          if (sp >= maxStack) return HwStatus::ErrStackError;
          stack[sp++] = bitHas(st->flags, uint32_t(ins.a)) ? 1 : 0;
          break;
        case detail::Op::Counter: {
          if (sp >= maxStack) return HwStatus::ErrStackError;
          uint32_t cid = uint32_t(ins.a);
          if (hasClockOverride && cid == book->layoutClock) {
            stack[sp++] = clockOverride;
          } else {
            int32_t v = 0;
            sc->vmSp = baseSp + sp;
            HwStatus res = readCounter(cid, &v);
            if (res != HwStatus::Ok) return res;
            stack[sp++] = v;
          }
          break;
        }
        case detail::Op::Item:
          if (sp >= maxStack) return HwStatus::ErrStackError;
          stack[sp++] = (uint32_t(ins.a) < st->items.size()) ? st->items[uint32_t(ins.a)] : 0;
          break;
        case detail::Op::Constant:
          if (sp >= maxStack) return HwStatus::ErrStackError;
          stack[sp++] = ins.a;
          break;
        case detail::Op::Day:
          if (sp >= maxStack) return HwStatus::ErrStackError;
          stack[sp++] = st->counters[book->layoutDay];
          break;
        case detail::Op::Clock:
          if (sp >= maxStack) return HwStatus::ErrStackError;
          stack[sp++] = hasClockOverride ? clockOverride : st->counters[book->layoutClock];
          break;
        case detail::Op::Place:
          if (sp >= maxStack) return HwStatus::ErrStackError;
          stack[sp++] = st->counters[book->layoutPlace];
          break;
        case detail::Op::Once:
          if (sp >= maxStack) return HwStatus::ErrStackError;
          stack[sp++] = (uint32_t(ins.a) < st->once.size() && bitHas(st->once[uint32_t(ins.a)], uint32_t(ins.b))) ? 1 : 0;
          break;
        case detail::Op::Not:
          if (sp < 1) return HwStatus::ErrStackError;
          stack[sp - 1] = (stack[sp - 1] == 0) ? 1 : 0;
          break;
        case detail::Op::DayWindow: {
          if (sp >= maxStack) return HwStatus::ErrStackError;
          int32_t v = st->counters[book->layoutDay];
          stack[sp++] = (v >= ins.a && v < ins.b) ? 1 : 0;
          break;
        }
        case detail::Op::ClockWindow: {
          if (sp >= maxStack) return HwStatus::ErrStackError;
          int32_t v = hasClockOverride ? clockOverride : st->counters[book->layoutClock];
          stack[sp++] = (v >= ins.a && v < ins.b) ? 1 : 0;
          break;
        }
        default: {
          if (sp < 2) return HwStatus::ErrStackError;
          int32_t r = stack[--sp];
          int32_t l = stack[--sp];
          int32_t res = 0;
          switch (ins.op) {
            case detail::Op::Eq: res = (l == r) ? 1 : 0; break;
            case detail::Op::Ne: res = (l != r) ? 1 : 0; break;
            case detail::Op::Lt: res = (l < r) ? 1 : 0; break;
            case detail::Op::Le: res = (l <= r) ? 1 : 0; break;
            case detail::Op::Gt: res = (l > r) ? 1 : 0; break;
            case detail::Op::Ge: res = (l >= r) ? 1 : 0; break;
            case detail::Op::And: res = (l != 0 && r != 0) ? 1 : 0; break;
            case detail::Op::Or:  res = (l != 0 || r != 0) ? 1 : 0; break;
            default: return HwStatus::ErrInternal;
          }
          stack[sp++] = res;
          break;
        }
      }
    }
    if (sp != 1) return HwStatus::ErrStackError;
    *outVal = stack[0];
    return HwStatus::Ok;
  }

  static inline uint32_t readVaruSlow(const uint8_t*& p, const uint8_t* end, uint32_t first) noexcept {
    uint32_t v = first & 0x7fu;
    unsigned shift = 7;
    while (p < end) {
      uint32_t b = *p++;
      v |= (b & 0x7fu) << shift;
      if ((b & 0x80u) == 0) break;
      shift += 7;
    }
    return v;
  }

  HwStatus evalRawBytecode(detail::RawProgView code, bool hasClockOverride, int32_t clockOverride, int32_t* outVal) {
    if (code.instCnt > book->limitProgLen) return HwStatus::ErrProgramLimit;
    if (sc->evalDepth >= EvalScratch::MAX_EVAL_DEPTH) return HwStatus::ErrStackError;
    struct DepthGuard {
      EvalScratch* s;
      explicit DepthGuard(EvalScratch* x) noexcept : s(x) { s->evalDepth++; }
      ~DepthGuard() noexcept { s->evalDepth--; }
    } depthGuard(sc);
    int32_t stack[128];
    int32_t* sp = stack;
    const uint32_t maxStack = book->limitStack < 128u ? book->limitStack : 128u;
    const int32_t* const spEnd = stack + maxStack;

    const uint8_t* p = code.data;
    const uint8_t* const end = code.data + code.byteLen;
    const int32_t* const counters = st->counters.data();
    const uint32_t persistCnt = book->persistentCount;
    const uint32_t clockId = book->layoutClock;
    const uint32_t dayId = book->layoutDay;
    const uint32_t placeId = book->layoutPlace;
    const uint8_t* const flagsPtr = st->flags.data();
    const size_t flagsBytes = st->flags.size();
    const uint16_t* const itemsPtr = st->items.data();
    const size_t itemsCnt = st->items.size();

    const bool m2Active = (sc->m2Depth > 0);
    const bool progActive = (sc->progDepth > 0);
    uint64_t* const readBits = m2Active ? sc->m2ReadPersist : (progActive ? sc->progReadPersist : nullptr);

    auto readVaru = [&]() -> uint32_t {
      uint32_t b = *p++;
      return (b < 0x80u) ? b : readVaruSlow(p, end, b);
    };
    auto readVars = [&]() -> int32_t {
      uint32_t u = readVaru();
      return int32_t((u >> 1) ^ (~(u & 1u) + 1u));
    };

#if defined(__GNUC__) || defined(__clang__)
    static const void* const dispatch[24] = {
      &&L_Flag, &&L_Counter, &&L_Item, &&L_Constant,
      &&L_Day, &&L_Clock, &&L_Place, &&L_Once,
      &&L_Eq, &&L_Ne, &&L_Lt, &&L_Le, &&L_Gt, &&L_Ge,
      &&L_And, &&L_Or, &&L_Not,
      &&L_DayWindow, &&L_ClockWindow,
      &&L_AndJz8, &&L_OrJnz8, &&L_ToBool, &&L_AndJz16, &&L_OrJnz16
    };
    #define HW_NEXT() do { if (p >= end) goto L_Done; uint8_t _op = *p++; if (_op >= 24u) return HwStatus::ErrInternal; goto *dispatch[_op]; } while (0)
    HW_NEXT();

    L_Flag: {
      if (sp >= spEnd) return HwStatus::ErrStackError;
      uint32_t fid = readVaru();
      if (readBits) sc->markFlagRead(fid);
      uint32_t byteIdx = fid >> 3;
      *sp++ = (byteIdx < flagsBytes && (flagsPtr[byteIdx] & (1u << (fid & 7u)))) ? 1 : 0;
      HW_NEXT();
    }
    L_Counter: {
      if (sp >= spEnd) return HwStatus::ErrStackError;
      uint32_t cid = readVaru();
      if (cid < persistCnt) {
        if (cid == clockId) {
          if (hasClockOverride) {
            *sp++ = clockOverride;
          } else {
            if (m2Active) sc->curM2ReadClock = true;
            else if (progActive) sc->curProgReadClock = true;
            *sp++ = counters[clockId];
          }
        } else {
          if (readBits) {
            if (cid < EvalScratch::READ_PERSIST_BITS) {
              uint64_t bit = uint64_t(1) << (cid & 63u);
              uint32_t w = cid >> 6;
              if (!m2Active && (sc->turnDirtyPersist[w] & bit)) sc->curProgReadDirty = true;
              else readBits[w] |= bit;
            }
            else if (m2Active) sc->m2ReadPersistHi = true;
            else sc->progReadPersistHi = true;
          }
          *sp++ = counters[cid];
        }
      } else {
        if (sc->m2GuardCnt > 0) sc->validateM2Guards(counters);
        EvalScratch::MemoVal mv{};
        if (sc->m2Memo.find(cid, &mv) && (mv.clkGen == 0 || mv.clkGen == sc->m2ClkGen)) {
          if (mv.clkGen != 0) {
            if (m2Active) sc->curM2ReadClock = true;
            else if (progActive) sc->curProgReadClock = true;
          }
          if (progActive) sc->progReadM2 = true;
          *sp++ = mv.val;
        } else {
          int32_t v = 0;
          HwStatus res = readCounter(cid, &v);
          if (res != HwStatus::Ok) return res;
          *sp++ = v;
        }
      }
      HW_NEXT();
    }
    L_Item: {
      if (sp >= spEnd) return HwStatus::ErrStackError;
      uint32_t iid = readVaru();
      if (readBits) {
        if (m2Active) sc->m2ReadItems = true;
        else sc->progReadItems = true;
      }
      *sp++ = (iid < itemsCnt) ? int32_t(itemsPtr[iid]) : 0;
      HW_NEXT();
    }
    L_Constant:
      if (sp >= spEnd) return HwStatus::ErrStackError;
      *sp++ = readVars();
      HW_NEXT();
    L_Day:
      if (sp >= spEnd) return HwStatus::ErrStackError;
      if (readBits) readBits[dayId >> 6] |= (uint64_t(1) << (dayId & 63u));
      *sp++ = counters[dayId];
      HW_NEXT();
    L_Clock:
      if (sp >= spEnd) return HwStatus::ErrStackError;
      if (hasClockOverride) {
        *sp++ = clockOverride;
      } else {
        if (m2Active) sc->curM2ReadClock = true;
        else if (progActive) sc->curProgReadClock = true;
        *sp++ = counters[clockId];
      }
      HW_NEXT();
    L_Place:
      if (sp >= spEnd) return HwStatus::ErrStackError;
      if (readBits) readBits[placeId >> 6] |= (uint64_t(1) << (placeId & 63u));
      *sp++ = counters[placeId];
      HW_NEXT();
    L_Once: {
      if (sp >= spEnd) return HwStatus::ErrStackError;
      uint32_t bank = *p++;
      uint32_t oid = readVaru();
      if (readBits) sc->markOnceRead(bank, oid);
      *sp++ = (bank < st->once.size() && bitHas(st->once[bank], oid)) ? 1 : 0;
      HW_NEXT();
    }
    L_Not:
      if (sp <= stack) return HwStatus::ErrStackError;
      sp[-1] = (sp[-1] == 0);
      HW_NEXT();
    L_Eq:
      if (sp - stack < 2) return HwStatus::ErrStackError;
      sp[-2] = (sp[-2] == sp[-1]); --sp;
      HW_NEXT();
    L_Ne:
      if (sp - stack < 2) return HwStatus::ErrStackError;
      sp[-2] = (sp[-2] != sp[-1]); --sp;
      HW_NEXT();
    L_Lt:
      if (sp - stack < 2) return HwStatus::ErrStackError;
      sp[-2] = (sp[-2] < sp[-1]); --sp;
      HW_NEXT();
    L_Le:
      if (sp - stack < 2) return HwStatus::ErrStackError;
      sp[-2] = (sp[-2] <= sp[-1]); --sp;
      HW_NEXT();
    L_Gt:
      if (sp - stack < 2) return HwStatus::ErrStackError;
      sp[-2] = (sp[-2] > sp[-1]); --sp;
      HW_NEXT();
    L_Ge:
      if (sp - stack < 2) return HwStatus::ErrStackError;
      sp[-2] = (sp[-2] >= sp[-1]); --sp;
      HW_NEXT();
    L_And:
      if (sp - stack < 2) return HwStatus::ErrStackError;
      sp[-2] = (sp[-2] != 0) & (sp[-1] != 0); --sp;
      HW_NEXT();
    L_Or:
      if (sp - stack < 2) return HwStatus::ErrStackError;
      sp[-2] = (sp[-2] != 0) | (sp[-1] != 0); --sp;
      HW_NEXT();
    L_DayWindow: {
      if (sp >= spEnd) return HwStatus::ErrStackError;
      int32_t lo = readVars();
      int32_t hi = readVars();
      if (readBits) readBits[dayId >> 6] |= (uint64_t(1) << (dayId & 63u));
      int32_t v = counters[dayId];
      *sp++ = (v >= lo) & (v < hi);
      HW_NEXT();
    }
    L_ClockWindow: {
      if (sp >= spEnd) return HwStatus::ErrStackError;
      int32_t lo = readVars();
      int32_t hi = readVars();
      int32_t v;
      if (hasClockOverride) {
        v = clockOverride;
      } else {
        if (m2Active) sc->curM2ReadClock = true;
        else if (progActive) sc->curProgReadClock = true;
        v = counters[clockId];
      }
      *sp++ = (v >= lo) & (v < hi);
      HW_NEXT();
    }
    L_AndJz8: {
      if (sp <= stack) return HwStatus::ErrStackError;
      uint32_t skip = *p++;
      if (sp[-1] == 0) p += skip;
      else --sp;
      HW_NEXT();
    }
    L_OrJnz8: {
      if (sp <= stack) return HwStatus::ErrStackError;
      uint32_t skip = *p++;
      if (sp[-1] != 0) { sp[-1] = 1; p += skip; }
      else --sp;
      HW_NEXT();
    }
    L_AndJz16: {
      if (sp <= stack) return HwStatus::ErrStackError;
      uint32_t skip = uint32_t(p[0]) | (uint32_t(p[1]) << 8);
      p += 2;
      if (sp[-1] == 0) p += skip;
      else --sp;
      HW_NEXT();
    }
    L_OrJnz16: {
      if (sp <= stack) return HwStatus::ErrStackError;
      uint32_t skip = uint32_t(p[0]) | (uint32_t(p[1]) << 8);
      p += 2;
      if (sp[-1] != 0) { sp[-1] = 1; p += skip; }
      else --sp;
      HW_NEXT();
    }
    L_ToBool:
      if (sp <= stack) return HwStatus::ErrStackError;
      sp[-1] = (sp[-1] != 0);
      HW_NEXT();
    #undef HW_NEXT
    L_Done:
    if (sp != stack + 1) return HwStatus::ErrStackError;
    *outVal = stack[0];
    return HwStatus::Ok;
#else
    while (p < end) {
      uint8_t opByte = *p++;
      if (opByte == 19u) {
        if (sp <= stack) return HwStatus::ErrStackError;
        uint32_t skip = *p++;
        if (sp[-1] == 0) p += skip; else --sp;
        continue;
      }
      if (opByte == 20u) {
        if (sp <= stack) return HwStatus::ErrStackError;
        uint32_t skip = *p++;
        if (sp[-1] != 0) { sp[-1] = 1; p += skip; } else --sp;
        continue;
      }
      if (opByte == 21u) {
        if (sp <= stack) return HwStatus::ErrStackError;
        sp[-1] = (sp[-1] != 0);
        continue;
      }
      if (opByte == 22u) {
        if (sp <= stack) return HwStatus::ErrStackError;
        uint32_t skip = uint32_t(p[0]) | (uint32_t(p[1]) << 8);
        p += 2;
        if (sp[-1] == 0) p += skip; else --sp;
        continue;
      }
      if (opByte == 23u) {
        if (sp <= stack) return HwStatus::ErrStackError;
        uint32_t skip = uint32_t(p[0]) | (uint32_t(p[1]) << 8);
        p += 2;
        if (sp[-1] != 0) { sp[-1] = 1; p += skip; } else --sp;
        continue;
      }
      detail::Op op = static_cast<detail::Op>(opByte);
      switch (op) {
        case detail::Op::Flag: {
          if (sp >= spEnd) return HwStatus::ErrStackError;
          uint32_t fid = readVaru();
          if (readBits) sc->markFlagRead(fid);
          uint32_t byteIdx = fid >> 3;
          *sp++ = (byteIdx < flagsBytes && (flagsPtr[byteIdx] & (1u << (fid & 7u)))) ? 1 : 0;
          break;
        }
        case detail::Op::Counter: {
          if (sp >= spEnd) return HwStatus::ErrStackError;
          uint32_t cid = readVaru();
          if (cid < persistCnt) {
            if (hasClockOverride && cid == clockId) *sp++ = clockOverride;
            else {
              if (readBits) {
                if (cid < EvalScratch::READ_PERSIST_BITS) readBits[cid >> 6] |= (uint64_t(1) << (cid & 63u));
                else if (m2Active) sc->m2ReadPersistHi = true;
                else sc->progReadPersistHi = true;
              }
              *sp++ = counters[cid];
            }
          } else {
            if (sc->m2GuardCnt > 0) sc->validateM2Guards(counters);
            EvalScratch::MemoVal mv{};
            if (sc->m2Memo.find(cid, &mv) && (mv.clkGen == 0 || mv.clkGen == sc->m2ClkGen)) {
              if (mv.clkGen != 0) {
                if (m2Active) sc->curM2ReadClock = true;
                else if (progActive) sc->curProgReadClock = true;
              }
              if (progActive) sc->progReadM2 = true;
              *sp++ = mv.val;
            } else {
              int32_t v = 0;
              HwStatus res = readCounter(cid, &v);
              if (res != HwStatus::Ok) return res;
              *sp++ = v;
            }
          }
          break;
        }
        case detail::Op::Item: {
          if (sp >= spEnd) return HwStatus::ErrStackError;
          uint32_t iid = readVaru();
          if (readBits) { if (m2Active) sc->m2ReadItems = true; else sc->progReadItems = true; }
          *sp++ = (iid < itemsCnt) ? int32_t(itemsPtr[iid]) : 0;
          break;
        }
        case detail::Op::Constant:
          if (sp >= spEnd) return HwStatus::ErrStackError;
          *sp++ = readVars();
          break;
        case detail::Op::Day:
          if (sp >= spEnd) return HwStatus::ErrStackError;
          if (readBits) readBits[dayId >> 6] |= (uint64_t(1) << (dayId & 63u));
          *sp++ = counters[dayId];
          break;
        case detail::Op::Clock:
          if (sp >= spEnd) return HwStatus::ErrStackError;
          if (hasClockOverride) *sp++ = clockOverride;
          else { if (readBits) readBits[clockId >> 6] |= (uint64_t(1) << (clockId & 63u)); *sp++ = counters[clockId]; }
          break;
        case detail::Op::Place:
          if (sp >= spEnd) return HwStatus::ErrStackError;
          if (readBits) readBits[placeId >> 6] |= (uint64_t(1) << (placeId & 63u));
          *sp++ = counters[placeId];
          break;
        case detail::Op::Once: {
          if (sp >= spEnd) return HwStatus::ErrStackError;
          uint32_t bank = *p++;
          uint32_t oid = readVaru();
          if (readBits) sc->markOnceRead(bank, oid);
          *sp++ = (bank < st->once.size() && bitHas(st->once[bank], oid)) ? 1 : 0;
          break;
        }
        case detail::Op::Not: if (sp <= stack) return HwStatus::ErrStackError; sp[-1] = (sp[-1] == 0); break;
        case detail::Op::Eq:  if (sp - stack < 2) return HwStatus::ErrStackError; sp[-2] = (sp[-2] == sp[-1]); --sp; break;
        case detail::Op::Ne:  if (sp - stack < 2) return HwStatus::ErrStackError; sp[-2] = (sp[-2] != sp[-1]); --sp; break;
        case detail::Op::Lt:  if (sp - stack < 2) return HwStatus::ErrStackError; sp[-2] = (sp[-2] <  sp[-1]); --sp; break;
        case detail::Op::Le:  if (sp - stack < 2) return HwStatus::ErrStackError; sp[-2] = (sp[-2] <= sp[-1]); --sp; break;
        case detail::Op::Gt:  if (sp - stack < 2) return HwStatus::ErrStackError; sp[-2] = (sp[-2] >  sp[-1]); --sp; break;
        case detail::Op::Ge:  if (sp - stack < 2) return HwStatus::ErrStackError; sp[-2] = (sp[-2] >= sp[-1]); --sp; break;
        case detail::Op::And: if (sp - stack < 2) return HwStatus::ErrStackError; sp[-2] = (sp[-2] != 0) & (sp[-1] != 0); --sp; break;
        case detail::Op::Or:  if (sp - stack < 2) return HwStatus::ErrStackError; sp[-2] = (sp[-2] != 0) | (sp[-1] != 0); --sp; break;
        case detail::Op::DayWindow: {
          if (sp >= spEnd) return HwStatus::ErrStackError;
          int32_t lo = readVars(); int32_t hi = readVars();
          if (readBits) readBits[dayId >> 6] |= (uint64_t(1) << (dayId & 63u));
          int32_t v = counters[dayId];
          *sp++ = (v >= lo) & (v < hi);
          break;
        }
        case detail::Op::ClockWindow: {
          if (sp >= spEnd) return HwStatus::ErrStackError;
          int32_t lo = readVars(); int32_t hi = readVars();
          int32_t v = hasClockOverride ? clockOverride : (readBits ? (readBits[clockId >> 6] |= (uint64_t(1) << (clockId & 63u)), counters[clockId]) : counters[clockId]);
          *sp++ = (v >= lo) & (v < hi);
          break;
        }
        default: return HwStatus::ErrInternal;
      }
    }
    if (sp != stack + 1) return HwStatus::ErrStackError;
    *outVal = stack[0];
    return HwStatus::Ok;
#endif
  }

  HwStatus evalProg(uint32_t pid, bool hasClockOverride, int32_t clockOverride, int32_t* outVal) {
    if (const auto* priv = findNodePrivProg(pid)) {
      return evalProgramPtr({priv->data(), uint32_t(priv->size())}, hasClockOverride, clockOverride, outVal);
    }
    if (!hasClockOverride) {
      EvalScratch::MemoVal pm{};
      if (sc->progMemo.find(pid, &pm) && (pm.clkGen == 0 || pm.clkGen == sc->progClkGen)) {
        if (sc->m2GuardCnt == 0 || !sc->progReadM2) {
          *outVal = pm.val;
          return HwStatus::Ok;
        }
        sc->validateM2Guards(st->counters.data());
        if (sc->progMemo.find(pid, &pm) && (pm.clkGen == 0 || pm.clkGen == sc->progClkGen)) {
          *outVal = pm.val;
          return HwStatus::Ok;
        }
      }
      detail::RawProgView shared{};
      uint32_t blkKey = 0;
      HwStatus stLoad = book->getSharedProg(pid, &shared, &blkKey);
      if (stLoad != HwStatus::Ok) return stLoad;
      int32_t val = 0;
      bool parentClk = sc->curProgReadClock;
      bool parentScr = sc->curProgReadScratch;
      bool parentDir = sc->curProgReadDirty;
      sc->curProgReadClock = false;
      sc->curProgReadScratch = false;
      sc->curProgReadDirty = false;
      sc->progDepth++;
      book->pinBlockKey(blkKey);
      HwStatus res = evalRawBytecode(shared, false, 0, &val);
      book->unpinBlockKey();
      sc->progDepth--;
      bool thisClk = sc->curProgReadClock;
      bool thisScr = sc->curProgReadScratch;
      bool thisDir = sc->curProgReadDirty;
      sc->curProgReadClock = parentClk || thisClk;
      sc->curProgReadScratch = parentScr || thisScr;
      sc->curProgReadDirty = parentDir || thisDir;
      if (res != HwStatus::Ok) return res;
      if (!thisScr && !thisDir) {
        sc->progMemo.put(pid, {val, thisClk ? sc->progClkGen : 0u});
      }
      *outVal = val;
      return HwStatus::Ok;
    }
    detail::RawProgView shared{};
    HwStatus stLoad = book->getSharedProg(pid, &shared);
    if (stLoad != HwStatus::Ok) return stLoad;
    return evalRawBytecode(shared, true, clockOverride, outVal);
  }

  HwStatus eligible(uint32_t pid, bool hasClockOverride, int32_t clockOverride, bool* outBool) {
    if (pid == detail::NO_ID_U32) { *outBool = true; return HwStatus::Ok; }
    int32_t v = 0;
    HwStatus res = evalProg(pid, hasClockOverride, clockOverride, &v);
    if (res != HwStatus::Ok) return res;
    *outBool = (v != 0);
    return HwStatus::Ok;
  }

  HwStatus resolveSpan(uint32_t spId, const detail::Span** outSpan) {
    if (const auto* p = findNodePrivSpan(spId)) { *outSpan = p; return HwStatus::Ok; }
    auto itJ = book->activeSeg.journalSpans.find(spId);
    if (itJ != book->activeSeg.journalSpans.end()) { *outSpan = &itJ->second; return HwStatus::Ok; }
    return book->getSharedSpan(spId, outSpan);
  }

  /** Lazy text fetch: evaluates span.when & slot.known BEFORE fetching text blocks! */
  HwStatus renderSpanList(
      const HwVec<uint32_t>& spanIds,
      bool                   hasClockOverride,
      int32_t                clockOverride,
      HwStr*                 outConcat,
      HwVec<HwStr>*          outParts,
      HwVec<HwLexiconMark>*  outMarks = nullptr) {
    outConcat->clear();
    if (outParts) outParts->clear();
    for (uint32_t spId : spanIds) {
      const detail::Span* spPtr = nullptr;
      HwStatus res = resolveSpan(spId, &spPtr);
      if (res != HwStatus::Ok) return res;
      // Copy Span by value so eligible() loading SharedProg/M2 blocks cannot evict spPtr
      detail::Span sp = *spPtr;
      bool ok = true;
      res = eligible(sp.when, hasClockOverride, clockOverride, &ok);
      if (res != HwStatus::Ok) return res;
      if (!ok) continue;

      uint32_t tid = 0;
      if (!sp.isSlot) {
        tid = sp.ref;
      } else {
        if (sp.ref >= book->slots.size()) return HwStatus::ErrInvalidArg;
        const auto& sl = book->slots[sp.ref];
        bool known = false;
        res = eligible(sl.known, hasClockOverride, clockOverride, &known);
        if (res != HwStatus::Ok) return res;
        tid = known ? sl.name : sl.descriptor;
      }
      const HwStr* txt = nullptr;
      const detail::TextLexMark* tMarks = nullptr;
      uint16_t tMarkCnt = 0;
      if (outMarks) {
        res = book->getTextWithMarks(tid, &txt, &tMarks, &tMarkCnt);
      } else {
        res = book->getText(tid, &txt);
      }
      if (res != HwStatus::Ok) return res;
      if (outConcat->size() + txt->size() > book->limitOutputBytes) return HwStatus::ErrOutputLimit;
      uint32_t baseOff = uint32_t(outConcat->size());
      outConcat->append(*txt);
      if (outParts) outParts->push_back(*txt);
      if (outMarks && tMarks && tMarkCnt > 0) {
        for (uint16_t m = 0; m < tMarkCnt; ++m) {
          if (outMarks->size() < HW_SAVE_MAX_PAGE_LEX_MARKS) {
            outMarks->push_back({tMarks[m].termId, baseOff + tMarks[m].startByte, tMarks[m].byteLen, false});
          }
        }
      }
    }
    return HwStatus::Ok;
  }

  HwStatus renderInlineSpan(
      const detail::Span& sp,
      bool                hasClockOverride,
      int32_t             clockOverride,
      HwStr*              outConcat) {
    outConcat->clear();
    bool ok = true;
    HwStatus res = eligible(sp.when, hasClockOverride, clockOverride, &ok);
    if (res != HwStatus::Ok) return res;
    if (!ok) return HwStatus::Ok;
    uint32_t tid = 0;
    if (!sp.isSlot) {
      tid = sp.ref;
    } else {
      if (sp.ref >= book->slots.size()) return HwStatus::ErrInvalidArg;
      const auto& sl = book->slots[sp.ref];
      bool known = false;
      res = eligible(sl.known, hasClockOverride, clockOverride, &known);
      if (res != HwStatus::Ok) return res;
      tid = known ? sl.name : sl.descriptor;
    }
    const HwStr* txt = nullptr;
    res = book->getText(tid, &txt);
    if (res != HwStatus::Ok) return res;
    *outConcat = *txt;
    return HwStatus::Ok;
  }

  HwStatus applyEffects(const HwVec<int32_t>& ids) {
    for (int32_t rawId : ids) {
      if (rawId < 0) {
        uint32_t ebId = uint32_t(-1 - rawId);
        detail::IntSlice blk{};
        HwStatus res = book->getEffectBlock(ebId, &blk);
        if (res != HwStatus::Ok) return res;
        // Reuse pre-allocated effect copy stack (0 allocs!)
        if (effDepth < 8u) {
          HwVec<int32_t>& copy = sc->effectCopyStack[effDepth++];
          copy.assign(blk.data, blk.data + blk.len);
          res = applyEffects(copy);
          --effDepth;
        } else {
          HwVec<int32_t> copy(blk.data, blk.data + blk.len);
          res = applyEffects(copy);
        }
        if (res != HwStatus::Ok) return res;
        continue;
      }
      const detail::Effect* ef = findNodePrivEffect(uint32_t(rawId));
      detail::Effect localEf;
      HwStatus res = HwStatus::Ok;
      if (ef) {
        localEf = *ef;
        if (localEf.when != detail::NO_ID_U32) {
          bool ok = true;
          res = eligible(localEf.when, false, 0, &ok);
          if (res != HwStatus::Ok) return res;
          if (!ok) continue;
        }
      } else {
        uint32_t whenId = detail::NO_ID_U32;
        res = book->getSharedEffectWhen(uint32_t(rawId), &whenId);
        if (res != HwStatus::Ok) return res;
        if (whenId != detail::NO_ID_U32) {
          bool ok = true;
          res = eligible(whenId, false, 0, &ok);
          if (res != HwStatus::Ok) return res;
          if (!ok) continue;
          // Note: eligible() may have evicted lastEffBlk, so use getSharedEffect() if needed;
          // fast-path: if whenId == NO_ID_U32 we decode directly via O(1) getDecodedLastEffect()!
          res = book->getSharedEffect(uint32_t(rawId), &ef);
        } else {
          res = book->getDecodedLastEffect(&ef);
        }
        if (res != HwStatus::Ok) return res;
        localEf = *ef;
      }

      switch (localEf.op) {
        case detail::EffectOp::Flag:
          if (bitSet(st->flags, localEf.id, localEf.flagV)) sc->onFlagWrite(localEf.id);
          break;
        case detail::EffectOp::AddCounter: {
          int32_t cur = 0, delta = 0;
          res = readCounter(localEf.id, &cur);
          if (res != HwStatus::Ok) return res;
          res = evalProg(localEf.value, false, 0, &delta);
          if (res != HwStatus::Ok) return res;
          int64_t next = int64_t(cur) + int64_t(delta);
          if (next < localEf.minV) next = localEf.minV;
          if (next > localEf.maxV) next = localEf.maxV;
          writeCounter(localEf.id, int32_t(next));
          break;
        }
        case detail::EffectOp::Register: {
          int32_t val = 0;
          res = evalProg(localEf.value, false, 0, &val);
          if (res != HwStatus::Ok) return res;
          writeCounter(localEf.id, val);
          break;
        }
        case detail::EffectOp::Give: {
          if (localEf.id >= st->items.size()) return HwStatus::ErrInvalidArg;
          uint16_t prevCnt = st->items[localEf.id];
          uint32_t cnt = uint32_t(prevCnt) + uint32_t(localEf.minV);
          if (cnt > book->itemMax[localEf.id]) return HwStatus::ErrInternal;
          if (prevCnt != uint16_t(cnt)) {
            st->items[localEf.id] = uint16_t(cnt);
            if (prevCnt == 0 && cnt > 0) {
              bool already = false;
              for (uint16_t x : st->itemOrder) if (x == localEf.id) { already = true; break; }
              if (!already) st->itemOrder.push_back(uint16_t(localEf.id));
            }
            sc->onItemWrite();
          }
          break;
        }
        case detail::EffectOp::TakeOne:
          if (localEf.id >= st->items.size() || st->items[localEf.id] == 0) return HwStatus::ErrInternal;
          st->items[localEf.id]--;
          if (st->items[localEf.id] == 0) {
            for (auto it = st->itemOrder.begin(); it != st->itemOrder.end(); ++it) {
              if (*it == localEf.id) { st->itemOrder.erase(it); break; }
            }
          }
          sc->onItemWrite();
          break;
        case detail::EffectOp::TakeAll:
          if (localEf.id >= st->items.size()) return HwStatus::ErrInvalidArg;
          if (st->items[localEf.id] != 0) {
            st->items[localEf.id] = 0;
            for (auto it = st->itemOrder.begin(); it != st->itemOrder.end(); ++it) {
              if (*it == localEf.id) { st->itemOrder.erase(it); break; }
            }
            sc->onItemWrite();
          }
          break;
        case detail::EffectOp::Once:
          if (localEf.bank < st->once.size()) {
            if (bitSet(st->once[localEf.bank], localEf.id, localEf.flagV)) sc->onOnceWrite(localEf.bank, localEf.id);
          }
          break;
        case detail::EffectOp::Advance: {
          int32_t delta = 0;
          res = evalProg(localEf.value, false, 0, &delta);
          if (res != HwStatus::Ok) return res;
          int32_t from = st->counters[book->layoutClock];
          int32_t time = from + delta;
          if (localEf.flagV) {
            for (uint16_t did : st->deadlines) {
              const auto& dl = book->deadlines[did];
              bool dlOk = true;
              res = eligible(dl.when, false, 0, &dlOk);
              if (res != HwStatus::Ok) return res;
              int32_t at = 0;
              res = evalProg(dl.at, false, 0, &at);
              if (res != HwStatus::Ok) return res;
              if (dlOk && at >= from && at <= time) time = at;
            }
          }
          writeCounter(book->layoutClock, time);
          break;
        }
        case detail::EffectOp::Time: {
          int32_t v = 0;
          res = evalProg(localEf.value, false, 0, &v);
          if (res != HwStatus::Ok) return res;
          writeCounter(book->layoutClock, v);
          break;
        }
        case detail::EffectOp::Day: {
          int32_t v = 0;
          res = evalProg(localEf.value, false, 0, &v);
          if (res != HwStatus::Ok) return res;
          writeCounter(book->layoutDay, v);
          break;
        }
        case detail::EffectOp::Place: {
          int32_t v = 0;
          res = evalProg(localEf.value, false, 0, &v);
          if (res != HwStatus::Ok) return res;
          writeCounter(book->layoutPlace, v);
          break;
        }
        case detail::EffectOp::Weather:
          writeCounter(book->layoutWeather, int32_t(localEf.id));
          break;
        case detail::EffectOp::StartDeadline:
          if (std::find(st->deadlines.begin(), st->deadlines.end(), uint16_t(localEf.id)) == st->deadlines.end()) {
            st->deadlines.push_back(uint16_t(localEf.id));
          }
          break;
        case detail::EffectOp::StopDeadline:
          st->deadlines.erase(std::remove(st->deadlines.begin(), st->deadlines.end(), uint16_t(localEf.id)), st->deadlines.end());
          break;
        case detail::EffectOp::PushReturn:
          if (st->returns.size() >= book->limitReturnDepth) return HwStatus::ErrTransitionLimit;
          st->returns.push_back(localEf.target);
          break;
        case detail::EffectOp::PopReturn:
          if (st->returns.empty()) return HwStatus::ErrTransitionLimit;
          st->returns.pop_back();
          break;
        case detail::EffectOp::Journal: {
          if (localEf.id >= book->journals.size()) return HwStatus::ErrInvalidArg;
          const auto& j = book->journals[localEf.id];
          bool jOk = true;
          res = eligible(j.when, false, 0, &jOk);
          if (res != HwStatus::Ok) return res;
          if (!jOk || (j.hasOnce && bitHas(st->once[j.onceBank], j.onceId))) break;
          sc->tmpStr.clear();
          res = renderSpanList(j.spans, false, 0, &sc->tmpStr, nullptr);
          if (res != HwStatus::Ok) return res;
          st->journal.push_back({j.key, st->currentSeg, uint16_t(st->counters[book->layoutDay]), sc->tmpStr});
          if (j.hasOnce) {
            if (bitSet(st->once[j.onceBank], j.onceId, true)) sc->onOnceWrite(j.onceBank, j.onceId);
          }
          break;
        }
        case detail::EffectOp::Complete:
          st->complete = true;
          break;
      }
    }
    return HwStatus::Ok;
  }

  /** Cross-segment guard (Addendum A4) & threshold snapshot (A5.4). */
  HwStatus checkCrossSegment(uint8_t kind, uint32_t id, HwTurnResult* tr) {
    uint16_t targetSeg = book->ownerSegment(kind, id);
    if (targetSeg == 0 || targetSeg == st->currentSeg) {
      return book->ensureSegmentActive(st->currentSeg);
    }
    const auto* ho = book->findHandoff(st->currentSeg, targetSeg, kind, id);
    if (!ho) return HwStatus::ErrUndeclaredCrossSeg;

    // Write hash-chained threshold snapshot (A5.4)
    ThresholdSnapshot snap;
    snap.handoffId = ho->handoffId;
    snap.fromSeg = st->currentSeg;
    snap.toSeg = targetSeg;
    snap.pageIndex = uint32_t(st->history.size());
    snap.revision = st->revision;
    if (st->snapshots.empty()) std::memcpy(snap.prevHash, book->editionDigest, 32);
    else std::memcpy(snap.prevHash, st->snapshots.back().stateHash, 32);
    computeThresholdStateHash(*st, snap.handoffId, snap.prevHash, snap.stateHash);
    st->snapshots.push_back(snap);

    st->currentSeg = targetSeg;
    HwStatus res = book->ensureSegmentActive(targetSeg);
    if (res != HwStatus::Ok) return res;
    if (tr) {
      tr->crossedHandOff = true;
      tr->newSegmentId = targetSeg;
    }
    return HwStatus::Ok;
  }

  HwStatus present(detail::Target target, HwTurnResult* tr) {
    sc->onScratchClear();

    for (uint32_t step = 0; step < book->limitTransitions; ++step) {
      if (target.kind == 3) {
        if (st->hasPending) return HwStatus::ErrInternal;
        st->hasPending = true;
        st->pendingTarget = {target.resumeKind, 0, target.segId, target.id};
        st->pendingFromRev = st->revision;
        return HwStatus::Ok;
      }
      if (target.kind == 2) {
        if (st->returns.empty()) return HwStatus::ErrTransitionLimit;
        target = st->returns.back();
        st->returns.pop_back();
        continue;
      }
      if (target.kind == 1) {
        HwStatus res = checkCrossSegment(1, target.id, tr);
        if (res != HwStatus::Ok) return res;
        const detail::Selector* selPtr = nullptr;
        res = book->getSelector(target.id, &selPtr);
        if (res != HwStatus::Ok) return res;
        detail::Selector sel = *selPtr;
        const detail::SelectorRule* picked = nullptr;

        if (sel.preferUnseenFirst) {
          uint16_t start = sel.unseenStartIdx;
          for (size_t i = 0; i < start && i < sel.rules.size(); ++i) {
            bool ok = false;
            res = eligible(sel.rules[i].when, false, 0, &ok);
            if (res != HwStatus::Ok) return res;
            if (ok) { picked = &sel.rules[i]; break; }
          }
          if (!picked) {
            for (size_t i = start; i < sel.rules.size(); ++i) {
              const auto& r = sel.rules[i];
              if (r.unseenOnceKey != detail::NO_ID_U32 && !bitHas(st->once[0], r.unseenOnceKey)) {
                bool ok = false;
                res = eligible(r.when, false, 0, &ok);
                if (res != HwStatus::Ok) return res;
                if (ok) { picked = &r; break; }
              }
            }
          }
          if (!picked) {
            for (size_t i = start; i < sel.rules.size(); ++i) {
              bool ok = false;
              res = eligible(sel.rules[i].when, false, 0, &ok);
              if (res != HwStatus::Ok) return res;
              if (ok) { picked = &sel.rules[i]; break; }
            }
          }
        } else {
          for (const auto& r : sel.rules) {
            bool ok = false;
            res = eligible(r.when, false, 0, &ok);
            if (res != HwStatus::Ok) return res;
            if (ok) { picked = &r; break; }
          }
        }
        if (!picked) return HwStatus::ErrTransitionLimit;
        target = picked->target;
        continue;
      }

      // Node execution
      HwStatus res = checkCrossSegment(0, target.id, tr);
      if (res != HwStatus::Ok) return res;
      const detail::NodeRecord* nodePtr = nullptr;
      res = book->getNode(target.id, &nodePtr);
      if (res != HwStatus::Ok) return res;
      curNode = nodePtr;

      // M1 native staged sync on first node entered after admission/publication
      if (book->hasM1) {
        int32_t dirty = 0;
        res = readCounter(book->m1DirtyId, &dirty);
        if (res != HwStatus::Ok) return res;
        if (dirty == 0) {
          for (const auto& [origId, stagedId] : book->m1StagedPairs) {
            int32_t v = 0;
            res = readCounter(origId, &v);
            if (res != HwStatus::Ok) return res;
            writeCounter(stagedId, v);
          }
          writeCounter(book->m1DirtyId, 1);
        }
      }

      // Entry effects (with M6 moment-cap allocation if present)
      if (nodePtr->hasM6 && book->hasM6) {
        sc->m6Before.assign(nodePtr->entry.begin(), nodePtr->entry.begin() + nodePtr->m6At);
        sc->m6After.assign(nodePtr->entry.begin() + nodePtr->m6At, nodePtr->entry.end());
        res = applyEffects(sc->m6Before);
        if (res != HwStatus::Ok) return res;
        writeCounter(book->m6RankCounterId, 0);
        for (const auto& me : book->m6Blocks[nodePtr->m6BlockId]) {
          int32_t val = 0;
          res = evalProg(me.valProg, false, 0, &val);
          if (res != HwStatus::Ok) return res;
          writeCounter(me.momId, val);
          bool inc = true;
          if (me.incWhenProg >= 0) {
            res = eligible(uint32_t(me.incWhenProg), false, 0, &inc);
            if (res != HwStatus::Ok) return res;
          }
          if (inc) {
            int32_t cur = 0;
            res = readCounter(book->m6RankCounterId, &cur);
            if (res != HwStatus::Ok) return res;
            writeCounter(book->m6RankCounterId, cur < INT32_MAX ? cur + 1 : INT32_MAX);
          }
        }
        res = applyEffects(sc->m6After);
        if (res != HwStatus::Ok) return res;
      } else {
        res = applyEffects(nodePtr->entry);
        if (res != HwStatus::Ok) return res;
      }

      // Deadlines
      const detail::DeadlineDef* due = nullptr;
      for (uint16_t did : st->deadlines) {
        const auto& dl = book->deadlines[did];
        bool ok = false;
        res = eligible(dl.when, false, 0, &ok);
        if (res != HwStatus::Ok) return res;
        int32_t at = 0;
        res = evalProg(dl.at, false, 0, &at);
        if (res != HwStatus::Ok) return res;
        if (ok && at <= st->counters[book->layoutClock]) {
          if (!due || dl.order < due->order) due = &dl;
        }
      }
      if (due) { target = due->target; continue; }
      if (nodePtr->hasNext) { target = nodePtr->next; continue; }

      // Choice clock override
      bool hasClkOv = false;
      int32_t clkOv = 0;
      if (nodePtr->hasChoiceClock) {
        bool ok = false;
        res = eligible(nodePtr->choiceClockWhen, false, 0, &ok);
        if (res != HwStatus::Ok) return res;
        if (ok) {
          res = evalProg(nodePtr->choiceClockVal, false, 0, &clkOv);
          if (res != HwStatus::Ok) return res;
          hasClkOv = true;
        }
      }

      // Build effective choice list (expanding M5 Linger/Sit bindings in exact positions, reusing sc->effChoices)
      HwVec<EffChoice>& effChoices = sc->effChoices;
      effChoices.clear();
      if (!nodePtr->m5.empty()) {
        size_t totalLen = nodePtr->choices.size() + nodePtr->m5.size();
        effChoices.resize(totalLen);
        sc->filled.assign(totalLen, 0);
        for (const auto& b : nodePtr->m5) {
          auto it = book->activeSeg.m5Templates.find(b.tid);
          if (it == book->activeSeg.m5Templates.end()) return HwStatus::ErrInternal;
          const auto& tpl = it->second;
          EffChoice ec;
          ec.id = book->activeSeg.baseChoiceCount + b.tid;
          ec.visible = (b.visProg >= 0) ? uint32_t(b.visProg) : detail::NO_ID_U32;
          ec.available = tpl.available;
          ec.source = tpl.source;
          ec.target = tpl.target;
          ec.m4 = tpl.m4;
          ec.oldOrigCidOverride = b.oldOrigCid;
          ec.isM5 = true;
          ec.m5Tpl = &tpl;
          effChoices[b.pos] = ec;
          sc->filled[b.pos] = 1;
        }
        size_t ci = 0;
        for (size_t pos = 0; pos < totalLen; ++pos) {
          if (!sc->filled[pos]) {
            const auto& c = nodePtr->choices[ci++];
            EffChoice ec;
            ec.id = c.cid;
            ec.visible = c.visible;
            ec.available = c.available;
            ec.source = c.source;
            ec.target = c.target;
            ec.m4 = c.m4;
            ec.baseChoice = &c;
            effChoices[pos] = ec;
          }
        }
      } else {
        effChoices.reserve(nodePtr->choices.size());
        for (const auto& c : nodePtr->choices) {
          EffChoice ec;
          ec.id = c.cid;
          ec.visible = c.visible;
          ec.available = c.available;
          ec.source = c.source;
          ec.target = c.target;
          ec.m4 = c.m4;
          ec.baseChoice = &c;
          effChoices.push_back(ec);
        }
      }

      // M4 native 6-tier pull selection (complete, zero priority-expression formulas)
      int32_t m4PromotedIdx = -1;
      int32_t m4PromotedKind = -1;
      const auto& segIdx = book->activeSeg;
      if (segIdx.hasM4 && nodePtr->m4Segment != 0) {
        if (!segIdx.m4SharedPrefixEffects.empty()) {
          res = applyEffects(segIdx.m4SharedPrefixEffects);
          if (res != HwStatus::Ok) return res;
        }
        if (!segIdx.m4SegFutureEffects.empty()) {
          res = applyEffects(segIdx.m4SegFutureEffects);
          if (res != HwStatus::Ok) return res;
        }

        int32_t visCount = 0;
        for (const auto& ec : effChoices) {
          bool vis = false;
          res = eligible(ec.visible, hasClkOv, clkOv, &vis);
          if (res != HwStatus::Ok) return res;
          if (vis && ++visCount >= 2) break;
        }
        writeCounter(segIdx.m4StagedVisCountId, visCount);

        int32_t readyVal = 0;
        res = readCounter(segIdx.m4StagedReadyId, &readyVal);
        if (res != HwStatus::Ok) return res;
        bool ready = (readyVal != 0);

        uint32_t bandVal = uint32_t(st->counters[book->layoutBand]);
        bool isDusk = std::find(segIdx.m4DuskBandTextIds.begin(), segIdx.m4DuskBandTextIds.end(), bandVal) != segIdx.m4DuskBandTextIds.end();

        uint16_t curPlace = uint16_t(st->counters[book->layoutPlace]);
        int32_t curClock = st->counters[book->layoutClock];

        sc->m4ClauseMemo.clear();
        auto evalAtClock = [&](const HwVec<uint32_t>& gateClauses, bool hasClk, int32_t clk, bool* out) -> HwStatus {
          uint16_t clkKey = hasClk ? uint16_t(clk & 0xffff) : uint16_t(0xffffu);
          for (uint32_t clausePid : gateClauses) {
            uint64_t mk = (uint64_t(clausePid) << 16) | clkKey;
            uint8_t mv = 0;
            bool ok = false;
            if (sc->m4ClauseMemo.find(mk, &mv)) {
              ok = (mv != 0);
            } else {
              int32_t v = 0;
              HwStatus s = evalProg(clausePid, hasClk, clk, &v);
              if (s != HwStatus::Ok) return s;
              ok = (v != 0);
              sc->m4ClauseMemo.put(mk, ok ? 1 : 0);
            }
            if (!ok) { *out = false; return HwStatus::Ok; }
          }
          *out = true;
          return HwStatus::Ok;
        };
        auto evalFuture = [&](const HwVec<uint32_t>& gateClauses, const HwVec<uint16_t>& points, int32_t minutes, bool* out) -> HwStatus {
          *out = false;
          for (size_t i = 0; i < points.size(); ++i) {
            int32_t a = points[i];
            if (a >= 1440) continue;
            bool hasZ = (i + 1 < points.size());
            int32_t z = hasZ ? int32_t(points[i + 1]) : INT32_MAX;
            if (hasZ && z - minutes <= 0) continue;
            if (curClock < z) {
              bool hit = false;
              HwStatus s = evalAtClock(gateClauses, true, a, &hit);
              if (s != HwStatus::Ok) return s;
              if (hit) { *out = true; return HwStatus::Ok; }
            }
          }
          return HwStatus::Ok;
        };

        bool futureHere = false;
        bool homeAtCur = false;
        for (const auto& scEnt : segIdx.m4Schedules) {
          if (scEnt.placeId != curPlace) continue;
          if (!futureHere && (scEnt.kindMask & 1u) != 0) {
            res = evalFuture(scEnt.gateClauses, scEnt.points, 0, &futureHere);
            if (res != HwStatus::Ok) return res;
          }
          if (!homeAtCur && (scEnt.kindMask & 4u) != 0) {
            res = evalFuture(scEnt.gateClauses, scEnt.points, 0, &homeAtCur);
            if (res != HwStatus::Ok) return res;
          }
          if (futureHere && homeAtCur) break;
        }

        if (ready) {
          sc->existCache.assign(effChoices.size(), -1);
          auto isExisting = [&](size_t idx, bool* out) -> HwStatus {
            if (sc->existCache[idx] >= 0) { *out = (sc->existCache[idx] != 0); return HwStatus::Ok; }
            bool v1 = false, v2 = false;
            HwStatus s = eligible(effChoices[idx].visible, hasClkOv, clkOv, &v1);
            if (s != HwStatus::Ok) return s;
            if (v1) {
              s = eligible(effChoices[idx].available, hasClkOv, clkOv, &v2);
              if (s != HwStatus::Ok) return s;
            }
            sc->existCache[idx] = (v1 && v2) ? 1 : 0;
            *out = (sc->existCache[idx] != 0);
            return HwStatus::Ok;
          };

          HwVec<M4Cand>& cands = sc->cands;
          cands.clear();

          for (size_t idx = 0; idx < effChoices.size(); ++idx) {
            bool ex = false;
            res = isExisting(idx, &ex);
            if (res != HwStatus::Ok) return res;
            if (!ex || !effChoices[idx].m4.present) continue;
            const auto& m4 = effChoices[idx].m4;
            bool isHome = (m4.flags & 2u) != 0;
            bool isWalk = (m4.flags & 4u) != 0;
            if (m4.directKind >= 0) {
              if (m4.directKind != 4 || !futureHere) cands.push_back({idx, m4.directKind, isWalk});
            }
            if (visCount == 1 && (!isHome || !futureHere)) {
              cands.push_back({idx, m4.soleKind, isWalk});
            }
          }

          if (nodePtr->m4Segment == 2 && !segIdx.m4S2Nudges.empty() && (!isDusk || !futureHere)) {
            for (const auto& [regId, targetPlaceId] : segIdx.m4S2Nudges) {
              int32_t nv = 0;
              res = readCounter(regId, &nv);
              if (res != HwStatus::Ok) return res;
              if (nv == 0) continue;
              for (size_t idx = 0; idx < effChoices.size(); ++idx) {
                const auto& m4 = effChoices[idx].m4;
                if (!m4.present || (m4.flags & 8u) == 0 || m4.destPlaceId < 0) continue;
                bool ex = false;
                res = isExisting(idx, &ex);
                if (res != HwStatus::Ok) return res;
                if (!ex) continue;
                auto it = segIdx.m4S2Toward.find((uint32_t(targetPlaceId) << 16) | uint16_t(m4.destPlaceId));
                if (it != segIdx.m4S2Toward.end()) {
                  bool ok = false;
                  res = eligible(it->second, false, 0, &ok);
                  if (res != HwStatus::Ok) return res;
                  if (ok) cands.push_back({idx, 0, (m4.flags & 4u) != 0});
                }
              }
            }
          }

          struct ReachRes { bool ev = false, rest = false, home = false; };
          sc->reachMemo.clear();
          auto getReach = [&](int16_t destPlaceId, ReachRes* out) -> HwStatus {
            uint8_t bits = 0;
            if (sc->reachMemo.find(uint32_t(uint16_t(destPlaceId)), &bits)) {
              out->ev = (bits & 1u) != 0;
              out->rest = (bits & 2u) != 0;
              out->home = (bits & 4u) != 0;
              return HwStatus::Ok;
            }
            ReachRes r;
            for (const auto& leg : segIdx.m4Legs) {
              if (leg.fromPlace != curPlace || leg.nextPlace != uint16_t(destPlaceId)) continue;
              for (const auto& scEnt : segIdx.m4Schedules) {
                if (scEnt.placeId != leg.toPlace) continue;
                if (!r.ev && (scEnt.kindMask & 1u) != 0) {
                  if (!isDusk) {
                    bool a = false, b = false;
                    HwStatus s = evalAtClock(scEnt.gateClauses, false, 0, &a);
                    if (s != HwStatus::Ok) return s;
                    if (a) {
                      s = evalAtClock(scEnt.gateClauses, true, curClock + leg.minutes, &b);
                      if (s != HwStatus::Ok) return s;
                    }
                    if (a && b) r.ev = true;
                  } else {
                    HwStatus s = evalFuture(scEnt.gateClauses, scEnt.points, leg.minutes, &r.ev);
                    if (s != HwStatus::Ok) return s;
                  }
                }
                if (!r.rest && (scEnt.kindMask & 2u) != 0) {
                  bool a = false, b = false;
                  HwStatus s = evalAtClock(scEnt.gateClauses, false, 0, &a);
                  if (s != HwStatus::Ok) return s;
                  if (a) {
                    s = evalAtClock(scEnt.gateClauses, true, curClock + leg.minutes, &b);
                    if (s != HwStatus::Ok) return s;
                  }
                  if (a && b) r.rest = true;
                }
                if (!r.home && !homeAtCur && (scEnt.kindMask & 8u) != 0) {
                  HwStatus s = evalFuture(scEnt.gateClauses, scEnt.points, 0, &r.home);
                  if (s != HwStatus::Ok) return s;
                }
                if (r.ev && r.rest && (r.home || homeAtCur)) break;
              }
              if (r.ev && r.rest && (r.home || homeAtCur)) break;
            }
            bits = uint8_t((r.ev ? 1u : 0u) | (r.rest ? 2u : 0u) | (r.home ? 4u : 0u));
            sc->reachMemo.put(uint32_t(uint16_t(destPlaceId)), bits);
            *out = r;
            return HwStatus::Ok;
          };

          for (size_t idx = 0; idx < effChoices.size(); ++idx) {
            bool ex = false;
            res = isExisting(idx, &ex);
            if (res != HwStatus::Ok) return res;
            if (!ex || !effChoices[idx].m4.present) continue;
            const auto& m4 = effChoices[idx].m4;
            if ((m4.flags & 16u) != 0) {
              cands.push_back({idx, 5, false});
              if (isDusk && futureHere) cands.push_back({idx, 0, false});
              if (isDusk && homeAtCur && !futureHere) cands.push_back({idx, 4, false});
            }
            if ((m4.flags & 4u) == 0) continue;
            if (m4.unseenScopeId != detail::NO_ID_U16 && m4.unseenScopeId < segIdx.m4UnseenClauses.size()) {
              for (uint32_t pid : segIdx.m4UnseenClauses[m4.unseenScopeId]) {
                int32_t v = 0;
                res = evalProg(pid, false, 0, &v);
                if (res != HwStatus::Ok) return res;
                if (v != 0) { cands.push_back({idx, 2, true}); break; }
              }
            }
            if (m4.destPlaceId >= 0) {
              ReachRes rr;
              res = getReach(m4.destPlaceId, &rr);
              if (res != HwStatus::Ok) return res;
              if (rr.ev && (!isDusk || !futureHere)) cands.push_back({idx, 0, true});
              if (rr.rest) cands.push_back({idx, 3, true});
              if (rr.home && !futureHere) cands.push_back({idx, 4, true});
            }
          }

          static constexpr int16_t ORDER_DAY[6]  = {0, 1, 2, 3, 4, 5};
          static constexpr int16_t ORDER_DUSK[6] = {0, 4, 1, 2, 3, 5};
          const int16_t* order = isDusk ? ORDER_DUSK : ORDER_DAY;
          for (int k = 0; k < 6 && m4PromotedIdx < 0; ++k) {
            int16_t want = order[k];
            for (const auto& c : cands) {
              if (c.kind == want && !(c.walking && isDusk && want != 0 && want != 4)) {
                m4PromotedIdx = int32_t(c.idx);
                m4PromotedKind = c.kind;
                break;
              }
            }
          }
        }

        int32_t promotedOrigCid = -1;
        if (m4PromotedIdx >= 0) {
          const auto& ec = effChoices[size_t(m4PromotedIdx)];
          promotedOrigCid = ec.oldOrigCidOverride >= 0 ? ec.oldOrigCidOverride
                            : (ec.m4.present ? ec.m4.oldOrigCid : int32_t(ec.id));
        }
        writeCounter(segIdx.m4StagedPullChoiceId, promotedOrigCid);
        writeCounter(segIdx.m4StagedPullKindId, m4PromotedKind);
      }

      // Freeze visible choices BEFORE M1 observations mutate observation registers
      HwVec<size_t>& visibleIndices = sc->visibleIndices;
      visibleIndices.clear();
      for (size_t idx = 0; idx < effChoices.size(); ++idx) {
        bool vis = false;
        res = eligible(effChoices[idx].visible, hasClkOv, clkOv, &vis);
        if (res != HwStatus::Ok) return res;
        if (vis) visibleIndices.push_back(idx);
      }
      if (m4PromotedIdx >= 0) {
        sc->reordered.clear();
        sc->reordered.push_back(size_t(m4PromotedIdx));
        for (size_t i : visibleIndices) if (int32_t(i) != m4PromotedIdx) sc->reordered.push_back(i);
        visibleIndices.swap(sc->reordered);
      }

      HwVec<SavedChoice>& frozenChoices = sc->frozenChoices;
      frozenChoices.resize(visibleIndices.size());
      for (size_t fi = 0; fi < visibleIndices.size(); ++fi) {
        size_t idx = visibleIndices[fi];
        const auto& ec = effChoices[idx];
        SavedChoice& dstCh = frozenChoices[fi];
        dstCh.id = ec.id;
        bool avail = true;
        res = eligible(ec.available, hasClkOv, clkOv, &avail);
        if (res != HwStatus::Ok) return res;
        dstCh.available = avail;
        dstCh.target = ec.target;
        const auto& srcEffs = ec.isM5 ? ec.m5Tpl->effects : ec.baseChoice->effects;
        dstCh.effects.assign(srcEffs.begin(), srcEffs.end());
        dstCh.label.clear();

        bool isHome0 = ec.m4.present && ((ec.m4.flags & 1u) != 0);
        bool useHomePull = segIdx.hasM4 && int32_t(idx) == m4PromotedIdx && m4PromotedKind == 4 && isHome0;
        if (useHomePull) {
          res = renderInlineSpan(segIdx.m4HomePullLabelSpan, hasClkOv, clkOv, &dstCh.label);
          if (res != HwStatus::Ok) return res;
        } else if (ec.isM5) {
          for (const auto& [spId, sp] : ec.m5Tpl->labelSpans) {
            (void)spId;
            sc->tmpPart.clear();
            res = renderInlineSpan(sp, hasClkOv, clkOv, &sc->tmpPart);
            if (res != HwStatus::Ok) return res;
            dstCh.label.append(sc->tmpPart);
          }
        } else {
          res = renderSpanList(ec.baseChoice->label, hasClkOv, clkOv, &dstCh.label, nullptr);
          if (res != HwStatus::Ok) return res;
        }
      }

      // M1 native final-menu observations (pre-compiled sourceId binary search — ZERO regex!)
      if (book->hasM1 && nodePtr->m1Segment != 0) {
        if (!segIdx.m1Obs.empty()) {
          int32_t dayVal = st->counters[book->layoutDay];
          for (const auto& o : segIdx.m1Obs) {
            int32_t curVal = 0;
            res = readCounter(o.reg, &curVal);
            if (res != HwStatus::Ok) return res;
            writeCounter(o.prevReg, curVal);
            bool cmdMatched = false;
            for (size_t idx : visibleIndices) {
              uint16_t src = effChoices[idx].source;
              if (src != detail::NO_ID_U16 &&
                  std::binary_search(o.matchedSources.begin(), o.matchedSources.end(), src)) {
                cmdMatched = true;
                break;
              }
            }
            if (cmdMatched) {
              bool ctxOk = false;
              res = eligible(o.contextProg, false, 0, &ctxOk);
              if (res != HwStatus::Ok) return res;
              if (ctxOk) writeCounter(o.reg, o.dayMode ? dayVal : 1);
            }
          }
        }
        writeCounter(book->m1VisibleCountId, int32_t(visibleIndices.size() < 2 ? visibleIndices.size() : 2));
        if (segIdx.hasM4 && nodePtr->m4Segment != 0) {
          int32_t promotedOrigCid = -1;
          if (m4PromotedIdx >= 0) {
            const auto& ec = effChoices[size_t(m4PromotedIdx)];
            promotedOrigCid = ec.oldOrigCidOverride >= 0 ? ec.oldOrigCidOverride
                              : (ec.m4.present ? ec.m4.oldOrigCid : int32_t(ec.id));
          }
          writeCounter(book->m1PullChoiceId, promotedOrigCid);
          writeCounter(book->m1PullKindId, m4PromotedKind);
        } else {
          writeCounter(book->m1PullChoiceId, -1);
          writeCounter(book->m1PullKindId, -1);
          for (size_t idx : visibleIndices) {
            auto it = book->m1PromotedChoices.find(effChoices[idx].id);
            if (it != book->m1PromotedChoices.end()) {
              writeCounter(book->m1PullChoiceId, it->second.first);
              writeCounter(book->m1PullKindId, it->second.second);
            }
          }
        }
        for (const auto& [origId, stagedId] : book->m1CommitPairs) {
          int32_t v = 0;
          res = readCounter(stagedId, &v);
          if (res != HwStatus::Ok) return res;
          writeCounter(origId, v);
        }
        writeCounter(book->m1DirtyId, 0);
        if (!book->m1PostRefreshEffects.empty()) {
          res = applyEffects(book->m1PostRefreshEffects);
          if (res != HwStatus::Ok) return res;
        }
      }

      // Render published page (recycle pre-allocated CachedPage from pagePool — 0 allocs!)
      CachedPage cp;
      if (!sc->pagePool.empty()) {
        cp = std::move(sc->pagePool.back());
        sc->pagePool.pop_back();
        cp.clearKeepCapacity();
      } else {
        cp.preReserve();
      }
      cp.pageIndex = uint32_t(st->history.size());
      cp.segId = st->currentSeg;
      cp.nodeId = (nodePtr->origin != detail::NO_ID_U32) ? nodePtr->origin : nodePtr->nid;
      cp.sourceNid = nodePtr->nid;
      cp.headerMode = nodePtr->headerMode;
      cp.headerLabelId = nodePtr->headerLabelId;
      cp.endPlaceId = nodePtr->endPlaceId;

      int32_t hDay = 0, hClk = 0, hPl = 0, hWth = 0, hBnd = 0;
      res = evalProg(nodePtr->hdrDay, false, 0, &hDay); if (res != HwStatus::Ok) return res;
      res = evalProg(nodePtr->hdrClock, false, 0, &hClk); if (res != HwStatus::Ok) return res;
      res = evalProg(nodePtr->hdrPlace, false, 0, &hPl); if (res != HwStatus::Ok) return res;
      res = evalProg(nodePtr->hdrWeather, false, 0, &hWth); if (res != HwStatus::Ok) return res;
      res = evalProg(nodePtr->hdrBand, false, 0, &hBnd); if (res != HwStatus::Ok) return res;

      cp.day = uint16_t(hDay);
      cp.clockMinutes = uint16_t(hClk);
      cp.placeId = uint16_t(hPl);

      const HwStr* txtPtr = nullptr;
      if (book->getText(uint32_t(hWth), &txtPtr) == HwStatus::Ok && txtPtr) cp.weather = *txtPtr;
      if (book->getText(uint32_t(hBnd), &txtPtr) == HwStatus::Ok && txtPtr) cp.band = *txtPtr;
      if (book->getText(nodePtr->hdrTitle, &txtPtr) == HwStatus::Ok && txtPtr) cp.title = *txtPtr;

      res = renderSpanList(nodePtr->presentation, false, 0, &cp.prose, &cp.spanTexts, &cp.lexiconMarks);
      if (res != HwStatus::Ok) return res;
      // Mark first exposures in the reading's lexicon seen-set (strictly additive)
      if (!book->lexicon.empty() && !cp.lexiconMarks.empty()) {
        for (auto& lm : cp.lexiconMarks) {
          if (lm.lexiconId < book->lexicon.size() && !bitHas(st->lexiconSeen, lm.lexiconId)) {
            bitSet(st->lexiconSeen, lm.lexiconId, true);
            lm.firstExposure = true;
          } else {
            lm.firstExposure = false;
          }
        }
      }

      for (const auto& cm : nodePtr->cast) {
        bool ok = false;
        res = eligible(cm.when, false, 0, &ok);
        if (res != HwStatus::Ok) return res;
        if (ok && cm.person < book->people.size()) cp.cast.push_back(book->people[cm.person]);
      }
      // Copy into cp.choices reusing capacity so frozenChoices keeps its own pre-allocated capacity
      cp.choices.resize(frozenChoices.size());
      for (size_t i = 0; i < frozenChoices.size(); ++i) {
        cp.choices[i].id = frozenChoices[i].id;
        cp.choices[i].label = frozenChoices[i].label;
        cp.choices[i].available = frozenChoices[i].available;
        cp.choices[i].target = frozenChoices[i].target;
        cp.choices[i].effects.assign(frozenChoices[i].effects.begin(), frozenChoices[i].effects.end());
      }

      HistoryMeta hm;
      hm.pageIndex = cp.pageIndex;
      hm.segId = cp.segId;
      hm.nodeId = cp.nodeId;
      hm.day = cp.day;
      hm.clockMinutes = cp.clockMinutes;
      hm.placeId = cp.placeId;
      hm.endPlaceId = cp.endPlaceId;
      hm.headerMode = cp.headerMode;
      hm.headerLabelId = cp.headerLabelId;
      st->history.push_back(hm);
      st->turnBackCache.push_back(std::move(cp));
      st->furthestIndex = uint32_t(st->history.size() - 1);
      if (tr) tr->pagesPublished++;

      if (nodePtr->hasRecord && nodePtr->recordBank < st->once.size()) {
        if (bitSet(st->once[nodePtr->recordBank], nodePtr->recordId, true)) sc->onOnceWrite(nodePtr->recordBank, nodePtr->recordId);
      }

      // Approach-node 1-hop index preloading (Gap 4 ruling)
      if (const auto* app = book->findApproach(nodePtr->nid)) {
        if (book->preloadSegment(app->preloadSeg) == HwStatus::Ok && tr) {
          tr->preloadedNextIndex = true;
        }
      }

      if (nodePtr->hasAfterPub) {
        bool ok = false;
        res = eligible(nodePtr->afterPubWhen, false, 0, &ok);
        if (res != HwStatus::Ok) return res;
        if (ok) {
          target = nodePtr->afterPub;
          continue;
        }
      }
      return HwStatus::Ok;
    }
    return HwStatus::ErrTransitionLimit;
  }
};

void trimTurnBackCache(ReadingState& st, EvalScratch& sc) {
  while (!st.turnBackCache.empty() &&
         (st.turnBackCache.front().pageIndex < st.turnBackFloor ||
          st.turnBackCache.size() > HW_TURN_BACK_CACHE_CAP)) {
    sc.pagePool.push_back(std::move(st.turnBackCache.front()));
    st.turnBackCache.erase(st.turnBackCache.begin());
  }
}

HwStatus settlePending(Book* book, ReadingState& st, EvalScratch& sc, HwTurnResult* tr) {
  uint32_t count = 0;
  while (st.hasPending) {
    if (++count > book->limitTransitions) return HwStatus::ErrTransitionLimit;
    detail::Target t = st.pendingTarget;
    st.hasPending = false;
    st.revision++;
    st.log.push_back({1, st.revision, t.id});
    sc.onScratchClear();
    EvalCtx ctx{book, &st, &sc, nullptr, 0};
    HwStatus res = ctx.present(t, tr);
    if (res != HwStatus::Ok) return res;
  }
  return HwStatus::Ok;
}

void preReserveReadingState(ReadingState& st) {
  st.returns.reserve(32);
  st.deadlines.reserve(32);
  st.history.reserve(1280);
  st.log.reserve(1280);
  st.journal.reserve(96);
  st.snapshots.reserve(16);
  st.turnBackCache.reserve(HW_TURN_BACK_CACHE_CAP + 4u);
}

}  // namespace

/* ========================================================================= *
 *  Reading Handle                                                           *
 * ========================================================================= */

class Reading {
 public:
  Book*        book = nullptr;
  ReadingState st;
  mutable EvalScratch sc;

  // Scratch view buffers kept alive across currentPage() calls (pre-reserved)
  mutable HwVec<HwTextSpan>   viewSpans;
  mutable HwVec<HwStrView>    viewCast;
  mutable HwVec<HwChoiceView> viewChoices;
};

/* ========================================================================= *
 *  Public Reading Lifecycle & Interaction                                   *
 * ========================================================================= */

HwStatus newReading(Book* book, uint32_t identitySeed, Reading** outReading) {
  if (!book || !outReading) return HwStatus::ErrInvalidArg;
  *outReading = nullptr;
  detail::HeapScope scope(&book->heap);

  Reading* r = detail::hwNew<Reading>(&book->heap);
  r->book = book;
  r->sc.init(&book->heap, book->scratchCount);
  r->viewSpans.reserve(32);
  r->viewCast.reserve(16);
  r->viewChoices.reserve(32);
  preReserveReadingState(r->st);

  r->st.identitySeed = identitySeed;
  r->st.currentSeg = book->ownerSegment(book->startTarget.kind, book->startTarget.id);
  if (r->st.currentSeg == 0) r->st.currentSeg = 1;

  r->st.flags.assign((book->flagCount + 7u) / 8u, 0);
  for (uint16_t fid : book->initialFlags) bitSet(r->st.flags, fid, true);

  r->st.counters = book->defaults;
  if (book->hasIdentitySeed) {
    r->st.counters[book->identitySeedLow] = int32_t(identitySeed & 0xffffu);
    r->st.counters[book->identitySeedHigh] = int32_t((identitySeed >> 16) & 0xffffu);
  }

  r->st.items.assign(book->itemCount, 0);
  r->st.itemOrder.reserve(book->itemCount);
  for (const auto& [id, cnt] : book->initialItems) {
    if (id < r->st.items.size()) {
      r->st.items[id] = cnt;
      if (cnt > 0) r->st.itemOrder.push_back(id);
    }
  }
  r->st.lexiconSeen.assign((book->lexicon.size() + 7u) / 8u, 0);

  r->st.once.resize(book->onceBankCount);
  for (uint16_t b = 0; b < book->onceBankCount; ++b) {
    r->st.once[b].assign((book->onceBankLengths[b] + 7u) / 8u, 0);
  }

  // Pre-size rollback buffers to match fixed state arrays
  r->sc.rbFlags = r->st.flags;
  r->sc.rbCounters = r->st.counters;
  r->sc.rbItems = r->st.items;
  r->sc.rbItemOrder.reserve(book->itemCount);
  r->sc.rbItemOrder = r->st.itemOrder;
  r->sc.rbLexiconSeen = r->st.lexiconSeen;
  r->sc.rbOnce = r->st.once;

  if (book->config.enableDiagnostics) {
    book->diag.lastTurnBlockReads = 0;
    book->diag.lastTurnBytesRead = 0;
  }

  HwTurnResult tr{};
  HwStatus st = book->ensureSegmentActive(r->st.currentSeg);
  if (st != HwStatus::Ok) { detail::hwDelete(&book->heap, r); return st; }

  r->sc.scratch.clear();
  r->sc.clearAllMemos();
  EvalCtx ctx{book, &r->st, &r->sc, nullptr, 0};
  st = ctx.present(book->startTarget, &tr);
  if (st != HwStatus::Ok) { detail::hwDelete(&book->heap, r); return st; }
  st = settlePending(book, r->st, r->sc, &tr);
  if (st != HwStatus::Ok) { detail::hwDelete(&book->heap, r); return st; }

  // Clear all per-turn memos on exit — nothing cached crosses turn boundary!
  r->sc.clearAllMemos();
  r->sc.scratch.clear();
  r->sc.m4ClauseMemo.clear();

  r->st.cursorIndex = r->st.furthestIndex;
  r->st.turnBackFloor = 0;
  trimTurnBackCache(r->st, r->sc);

  *outReading = r;
  return HwStatus::Ok;
}

void closeReading(Reading* reading) {
  if (!reading) return;
  Book* b = reading->book;
  detail::hwDelete(&b->heap, reading);
}

HwStatus currentPage(const Reading* reading, HwPageView* outPage) {
  if (!reading || !outPage) return HwStatus::ErrInvalidArg;
  detail::HeapScope scope(&reading->book->heap);
  const auto& st = reading->st;
  const CachedPage* cp = nullptr;
  for (const auto& p : st.turnBackCache) {
    if (p.pageIndex == st.cursorIndex) { cp = &p; break; }
  }
  if (!cp) return HwStatus::ErrInternal;

  const Book* b = reading->book;
  *outPage = HwPageView{};
  outPage->kind = HwPageKind::Story;
  outPage->pageIndex = cp->pageIndex;
  outPage->segmentId = cp->segId;
  outPage->nodeId = cp->nodeId;
  outPage->header.mode = static_cast<HwHeaderMode>(cp->headerMode);
  outPage->header.day = cp->day;
  outPage->header.clockMinutes = cp->clockMinutes;

  if (cp->placeId < b->places.size()) {
    const auto& pl = b->places[cp->placeId];
    outPage->header.place = {pl.data(), uint32_t(pl.size())};
  }
  uint16_t ep = (cp->endPlaceId != detail::NO_ID_U16) ? cp->endPlaceId : cp->placeId;
  if (ep < b->places.size()) {
    const auto& epl = b->places[ep];
    outPage->header.endPlace = {epl.data(), uint32_t(epl.size())};
  }
  outPage->header.weather = {cp->weather.data(), uint32_t(cp->weather.size())};
  outPage->header.band = {cp->band.data(), uint32_t(cp->band.size())};
  outPage->header.title = {cp->title.data(), uint32_t(cp->title.size())};
  if (cp->headerLabelId < b->headerLabels.size()) {
    const auto& hl = b->headerLabels[cp->headerLabelId];
    outPage->header.headerLabel = {hl.data(), uint32_t(hl.size())};
  }

  outPage->prose = {cp->prose.data(), uint32_t(cp->prose.size())};
  reading->viewSpans.resize(cp->spanTexts.size());
  for (size_t i = 0; i < cp->spanTexts.size(); ++i) {
    reading->viewSpans[i] = {{cp->spanTexts[i].data(), uint32_t(cp->spanTexts[i].size())}, nullptr, 0};
  }
  outPage->spans = reading->viewSpans.data();
  outPage->spanCount = uint32_t(reading->viewSpans.size());

  reading->viewCast.resize(cp->cast.size());
  for (size_t i = 0; i < cp->cast.size(); ++i) {
    reading->viewCast[i] = {cp->cast[i].data(), uint32_t(cp->cast[i].size())};
  }
  outPage->cast = reading->viewCast.data();
  outPage->castCount = uint32_t(reading->viewCast.size());
  outPage->lexiconMarks = cp->lexiconMarks.empty() ? nullptr : cp->lexiconMarks.data();
  outPage->lexiconMarkCount = uint32_t(cp->lexiconMarks.size());

  bool atEdge = (st.cursorIndex == st.furthestIndex);
  outPage->atEdge = atEdge;
  uint32_t effFloor = st.turnBackFloor;
  if (!st.turnBackCache.empty() && st.turnBackCache.front().pageIndex > effFloor) {
    effFloor = st.turnBackCache.front().pageIndex;
  }
  outPage->canTurnBack = (st.cursorIndex > effFloor);
  outPage->canTurnFwd = (st.cursorIndex < st.furthestIndex);
  outPage->complete = st.complete && atEdge;

  if (atEdge) {
    reading->viewChoices.resize(cp->choices.size());
    for (size_t i = 0; i < cp->choices.size(); ++i) {
      reading->viewChoices[i] = {
        cp->choices[i].id,
        {cp->choices[i].label.data(), uint32_t(cp->choices[i].label.size())},
        cp->choices[i].available,
      };
    }
    outPage->choices = reading->viewChoices.data();
    outPage->choiceCount = uint32_t(reading->viewChoices.size());
  } else {
    outPage->choices = nullptr;
    outPage->choiceCount = 0;
  }
  return HwStatus::Ok;
}

HwStatus choose(Reading* reading, uint32_t choiceId, HwTurnResult* outResult) {
  if (!reading) return HwStatus::ErrInvalidArg;
  if (reading->st.cursorIndex != reading->st.furthestIndex) return HwStatus::ErrNotAtEdge;
  if (reading->st.turnBackCache.empty()) return HwStatus::ErrInternal;

  detail::HeapScope scope(&reading->book->heap);
  ReadingState& cur = reading->st;
  EvalScratch& sc = reading->sc;
  if (sc.saveBuf.capacity() > 32768u) {
    HwVec<uint8_t> emptyBuf(detail::HwAllocator<uint8_t>(&reading->book->heap));
    sc.saveBuf.swap(emptyBuf);
  }
  reading->book->reclaimForAllocation(0);

  const CachedPage& edge = cur.turnBackCache.back();
  const SavedChoice* chosen = nullptr;
  uint32_t availableCount = 0;
  for (const auto& c : edge.choices) {
    if (c.available) availableCount++;
    if (c.id == choiceId) chosen = &c;
  }
  if (!chosen || !chosen->available) return HwStatus::ErrInvalidChoice;

  // Copy chosen metadata before cur.turnBackCache grows (0 allocs via pre-reserved chosenEffectsCopy!)
  const uint32_t edgeSourceNid = edge.sourceNid;
  const detail::Target chosenTarget = chosen->target;
  sc.chosenEffectsCopy.assign(chosen->effects.begin(), chosen->effects.end());

  // Zero-allocation transactional rollback snapshot (small fixed arrays + append-only lengths)
  const uint32_t savedRev           = cur.revision;
  const uint16_t savedSeg           = cur.currentSeg;
  const bool     savedComplete      = cur.complete;
  const bool     savedHasPending    = cur.hasPending;
  const detail::Target savedPending = cur.pendingTarget;
  const uint32_t savedPendingRev    = cur.pendingFromRev;
  const uint32_t savedCursor        = cur.cursorIndex;
  const uint32_t savedFurthest      = cur.furthestIndex;
  const uint32_t savedFloor         = cur.turnBackFloor;
  const size_t   savedHistLen       = cur.history.size();
  const int32_t  savedPrevChosen    = savedHistLen ? cur.history.back().chosenId : -1;
  const size_t   savedLogLen        = cur.log.size();
  const size_t   savedJournalLen    = cur.journal.size();
  const size_t   savedSnapLen       = cur.snapshots.size();
  const size_t   savedTbLen         = cur.turnBackCache.size();

  sc.rbFlags.assign(cur.flags.begin(), cur.flags.end());
  sc.rbCounters.assign(cur.counters.begin(), cur.counters.end());
  sc.rbItems.assign(cur.items.begin(), cur.items.end());
  sc.rbItemOrder.assign(cur.itemOrder.begin(), cur.itemOrder.end());
  sc.rbLexiconSeen.assign(cur.lexiconSeen.begin(), cur.lexiconSeen.end());
  if (sc.rbOnce.size() != cur.once.size()) sc.rbOnce.resize(cur.once.size());
  for (size_t b = 0; b < cur.once.size(); ++b) sc.rbOnce[b].assign(cur.once[b].begin(), cur.once[b].end());
  sc.rbReturns.assign(cur.returns.begin(), cur.returns.end());
  sc.rbDeadlines.assign(cur.deadlines.begin(), cur.deadlines.end());

  auto rollback = [&]() {
    cur.revision = savedRev;
    cur.currentSeg = savedSeg;
    cur.complete = savedComplete;
    cur.hasPending = savedHasPending;
    cur.pendingTarget = savedPending;
    cur.pendingFromRev = savedPendingRev;
    cur.cursorIndex = savedCursor;
    cur.furthestIndex = savedFurthest;
    cur.turnBackFloor = savedFloor;
    cur.flags.assign(sc.rbFlags.begin(), sc.rbFlags.end());
    cur.counters.assign(sc.rbCounters.begin(), sc.rbCounters.end());
    cur.items.assign(sc.rbItems.begin(), sc.rbItems.end());
    cur.itemOrder.assign(sc.rbItemOrder.begin(), sc.rbItemOrder.end());
    cur.lexiconSeen.assign(sc.rbLexiconSeen.begin(), sc.rbLexiconSeen.end());
    for (size_t b = 0; b < sc.rbOnce.size(); ++b) cur.once[b].assign(sc.rbOnce[b].begin(), sc.rbOnce[b].end());
    cur.returns.assign(sc.rbReturns.begin(), sc.rbReturns.end());
    cur.deadlines.assign(sc.rbDeadlines.begin(), sc.rbDeadlines.end());
    cur.history.resize(savedHistLen);
    if (savedHistLen) cur.history.back().chosenId = savedPrevChosen;
    cur.log.resize(savedLogLen);
    cur.journal.resize(savedJournalLen);
    cur.snapshots.resize(savedSnapLen);
    while (cur.turnBackCache.size() > savedTbLen) {
      sc.pagePool.push_back(std::move(cur.turnBackCache.back()));
      cur.turnBackCache.pop_back();
    }
    sc.clearAllMemos();
    sc.scratch.clear();
    sc.m4ClauseMemo.clear();
  };

  uint32_t firstNewIdx = uint32_t(cur.history.size());
  bool isRealChoice = (availableCount >= 2);
  if (!cur.history.empty()) cur.history.back().chosenId = int32_t(choiceId);
  cur.revision++;
  cur.log.push_back({0, cur.revision, choiceId});

  if (reading->book->config.enableDiagnostics) {
    reading->book->diag.lastTurnBlockReads = 0;
    reading->book->diag.lastTurnBytesRead = 0;
  }

  HwTurnResult tr{};
  tr.firstNewPageIndex = firstNewIdx;
  tr.newSegmentId = cur.currentSeg;

  HwStatus st = reading->book->ensureSegmentActive(cur.currentSeg);
  if (st != HwStatus::Ok) { rollback(); return st; }

  // Clear all per-turn memos on entry!
  sc.scratch.clear();
  sc.clearAllMemos();
  sc.m4ClauseMemo.clear();

  EvalCtx ctx{reading->book, &cur, &sc, nullptr, 0};
  if (!sc.chosenEffectsCopy.empty()) {
    const detail::NodeRecord* srcNode = nullptr;
    if (reading->book->getNode(edgeSourceNid, &srcNode) == HwStatus::Ok) {
      ctx.curNode = srcNode;
    }
    st = ctx.applyEffects(sc.chosenEffectsCopy);
    if (st != HwStatus::Ok) { rollback(); return st; }
  }
  ctx.curNode = nullptr;
  st = ctx.present(chosenTarget, &tr);
  if (st != HwStatus::Ok) { rollback(); return st; }
  st = settlePending(reading->book, cur, sc, &tr);
  if (st != HwStatus::Ok) { rollback(); return st; }

  // Clear all per-turn memos on exit — nothing cached crosses turn boundary!
  sc.clearAllMemos();
  sc.scratch.clear();
  sc.m4ClauseMemo.clear();
  reading->book->clearDecodedNode();

  if (isRealChoice) {
    cur.turnBackFloor = firstNewIdx;
  }
  cur.cursorIndex = cur.furthestIndex;
  trimTurnBackCache(cur, sc);

  if (outResult) *outResult = tr;
  return HwStatus::Ok;
}

HwStatus readOn(Reading* reading, HwTurnResult* outResult) {
  if (!reading) return HwStatus::ErrInvalidArg;
  if (reading->st.cursorIndex != reading->st.furthestIndex) return HwStatus::ErrNotAtEdge;
  if (reading->st.turnBackCache.empty()) return HwStatus::ErrInternal;
  const CachedPage& edge = reading->st.turnBackCache.back();
  uint32_t availCount = 0;
  uint32_t soleId = 0;
  for (const auto& c : edge.choices) {
    if (c.available) { availCount++; soleId = c.id; }
  }
  if (availCount != 1) return HwStatus::ErrInvalidChoice;
  return choose(reading, soleId, outResult);
}

HwStatus turnBack(Reading* reading) {
  if (!reading) return HwStatus::ErrInvalidArg;
  uint32_t effFloor = reading->st.turnBackFloor;
  if (!reading->st.turnBackCache.empty() && reading->st.turnBackCache.front().pageIndex > effFloor) {
    effFloor = reading->st.turnBackCache.front().pageIndex;
  }
  if (reading->st.cursorIndex <= effFloor) return HwStatus::ErrTurnBackLimit;
  reading->st.cursorIndex--;
  return HwStatus::Ok;
}

HwStatus turnForward(Reading* reading) {
  if (!reading) return HwStatus::ErrInvalidArg;
  if (reading->st.cursorIndex >= reading->st.furthestIndex) return HwStatus::ErrTurnForwardLimit;
  reading->st.cursorIndex++;
  return HwStatus::Ok;
}

HwStatus journalCount(const Reading* reading, uint32_t* outCount) {
  if (!reading || !outCount) return HwStatus::ErrInvalidArg;
  *outCount = uint32_t(reading->st.journal.size());
  return HwStatus::Ok;
}

HwStatus journalEntry(const Reading* reading, uint32_t index, HwJournalEntryView* outEntry) {
  if (!reading || !outEntry || index >= reading->st.journal.size()) return HwStatus::ErrInvalidArg;
  const auto& j = reading->st.journal[index];
  outEntry->keyId = j.keyId;
  outEntry->segmentId = j.segId;
  outEntry->day = j.day;
  outEntry->text = {j.text.data(), uint32_t(j.text.size())};
  return HwStatus::Ok;
}

/* ========================================================================= *
 *  Pack & Lexicon Public API (S3.11)                                        *
 * ========================================================================= */

HwStatus packView(const Reading* reading, HwPackView* outPack) {
  if (!reading || !outPack) return HwStatus::ErrInvalidArg;
  *outPack = HwPackView{};
  const Book* b = reading->book;
  const auto& st = reading->st;
  if (b->packAvailFlag != detail::NO_ID_U16 && !bitHas(st.flags, b->packAvailFlag)) {
    outPack->available = false;
    return HwStatus::Ok;
  }
  outPack->available = true;
  if (b->coinCounterId != detail::NO_ID_U16 && b->coinCounterId < st.counters.size() && !b->coinBands.empty()) {
    int32_t coins = st.counters[b->coinCounterId];
    const detail::CoinBandDef* best = &b->coinBands[0];
    for (const auto& cb : b->coinBands) {
      if (coins >= cb.minCoin) best = &cb;
    }
    outPack->coinBand = {best->text.data(), uint32_t(best->text.size())};
  }
  uint32_t cnt = 0;
  for (uint16_t id : st.itemOrder) {
    if (id < st.items.size() && st.items[id] > 0) cnt++;
  }
  outPack->itemCount = cnt;
  return HwStatus::Ok;
}

HwStatus packItem(const Reading* reading, uint32_t index, HwStrView* outLabel) {
  if (!reading || !outLabel) return HwStatus::ErrInvalidArg;
  const Book* b = reading->book;
  const auto& st = reading->st;
  if (b->packAvailFlag != detail::NO_ID_U16 && !bitHas(st.flags, b->packAvailFlag)) {
    return HwStatus::ErrInvalidArg;
  }
  uint32_t seen = 0;
  for (uint16_t id : st.itemOrder) {
    if (id >= st.items.size() || st.items[id] == 0) continue;
    if (seen == index) {
      if (id < b->itemLabels.size()) {
        const auto& lbl = b->itemLabels[id];
        const HwStr& s = (st.items[id] > 1u && !lbl.plural.empty()) ? lbl.plural : lbl.singular;
        *outLabel = {s.data(), uint32_t(s.size())};
      } else if (id < b->items.size()) {
        *outLabel = {b->items[id].data(), uint32_t(b->items[id].size())};
      } else {
        *outLabel = {nullptr, 0};
      }
      return HwStatus::Ok;
    }
    seen++;
  }
  return HwStatus::ErrInvalidArg;
}

HwStatus lexiconSeenCount(const Reading* reading, uint32_t* outCount) {
  if (!reading || !outCount) return HwStatus::ErrInvalidArg;
  const Book* b = reading->book;
  const auto& st = reading->st;
  uint32_t cnt = 0;
  for (size_t i = 0; i < b->lexicon.size(); ++i) {
    if (bitHas(st.lexiconSeen, i)) cnt++;
  }
  *outCount = cnt;
  return HwStatus::Ok;
}

HwStatus lexiconSeenEntry(const Reading* reading, uint32_t index, HwLexiconEntryView* outEntry) {
  if (!reading || !outEntry) return HwStatus::ErrInvalidArg;
  const Book* b = reading->book;
  const auto& st = reading->st;
  uint32_t seen = 0;
  // Book::lexicon is stored sorted alphabetically by headword, so linear scan yields alphabetical order!
  for (size_t i = 0; i < b->lexicon.size(); ++i) {
    if (!bitHas(st.lexiconSeen, i)) continue;
    if (seen == index) {
      const auto& lx = b->lexicon[i];
      outEntry->termId = uint16_t(i);
      outEntry->headword = {lx.headword.data(), uint32_t(lx.headword.size())};
      outEntry->definition = {lx.definition.data(), uint32_t(lx.definition.size())};
      return HwStatus::Ok;
    }
    seen++;
  }
  return HwStatus::ErrInvalidArg;
}

HwStatus lexiconEntry(const Book* book, uint16_t termId, HwLexiconEntryView* outEntry) {
  if (!book || !outEntry || termId >= book->lexicon.size()) return HwStatus::ErrInvalidArg;
  const auto& lx = book->lexicon[termId];
  outEntry->termId = termId;
  outEntry->headword = {lx.headword.data(), uint32_t(lx.headword.size())};
  outEntry->definition = {lx.definition.data(), uint32_t(lx.definition.size())};
  return HwStatus::Ok;
}

/* ========================================================================= *
 *  Embedded Book Asset Availability API (S3.13, zero heap allocation)       *
 * ========================================================================= */

HwStatus assetAvailable(const Reading* reading, HwAssetKind kind, bool* outAvailable) {
  if (!reading || !outAvailable) return HwStatus::ErrInvalidArg;
  *outAvailable = false;
  const Book* b = reading->book;
  const detail::AssetDirEntry* a = b->findAsset(kind);
  if (!a) return HwStatus::Ok;
  if (a->condOps.empty()) {
    *outAvailable = true;
    return HwStatus::Ok;
  }

  // Evaluate inline RPN condition bytecode against the reading's furthest state (`reading->st`),
  // unaffected by turnBack(), using a fixed 32-slot stack (128 B, zero heap allocations).
  const auto& st = reading->st;
  int32_t stk[32];
  uint32_t sp = 0;
  for (const auto& ins : a->condOps) {
    switch (ins.op) {
      case detail::Op::Flag:
        if (sp >= 32u) return HwStatus::ErrStackError;
        stk[sp++] = bitHas(st.flags, uint32_t(ins.a)) ? 1 : 0;
        break;
      case detail::Op::Counter:
        if (sp >= 32u) return HwStatus::ErrStackError;
        stk[sp++] = (uint32_t(ins.a) < st.counters.size()) ? st.counters[uint32_t(ins.a)] : 0;
        break;
      case detail::Op::Item:
        if (sp >= 32u) return HwStatus::ErrStackError;
        stk[sp++] = (uint32_t(ins.a) < st.items.size()) ? int32_t(st.items[uint32_t(ins.a)]) : 0;
        break;
      case detail::Op::Constant:
        if (sp >= 32u) return HwStatus::ErrStackError;
        stk[sp++] = ins.a;
        break;
      case detail::Op::Day:
        if (sp >= 32u) return HwStatus::ErrStackError;
        stk[sp++] = (b->layoutDay < st.counters.size()) ? st.counters[b->layoutDay] : 0;
        break;
      case detail::Op::Clock:
        if (sp >= 32u) return HwStatus::ErrStackError;
        stk[sp++] = (b->layoutClock < st.counters.size()) ? st.counters[b->layoutClock] : 0;
        break;
      case detail::Op::Place:
        if (sp >= 32u) return HwStatus::ErrStackError;
        stk[sp++] = (b->layoutPlace < st.counters.size()) ? st.counters[b->layoutPlace] : 0;
        break;
      case detail::Op::Once:
        if (sp >= 32u) return HwStatus::ErrStackError;
        stk[sp++] = (uint32_t(ins.a) < st.once.size() && bitHas(st.once[uint32_t(ins.a)], uint32_t(ins.b))) ? 1 : 0;
        break;
      case detail::Op::Not:
        if (sp < 1u) return HwStatus::ErrStackError;
        stk[sp - 1u] = (stk[sp - 1u] == 0) ? 1 : 0;
        break;
      case detail::Op::DayWindow: {
        if (sp >= 32u) return HwStatus::ErrStackError;
        int32_t v = (b->layoutDay < st.counters.size()) ? st.counters[b->layoutDay] : 0;
        stk[sp++] = (v >= ins.a && v < ins.b) ? 1 : 0;
        break;
      }
      case detail::Op::ClockWindow: {
        if (sp >= 32u) return HwStatus::ErrStackError;
        int32_t v = (b->layoutClock < st.counters.size()) ? st.counters[b->layoutClock] : 0;
        stk[sp++] = (v >= ins.a && v < ins.b) ? 1 : 0;
        break;
      }
      default: {
        if (sp < 2u) return HwStatus::ErrStackError;
        int32_t r = stk[--sp];
        int32_t l = stk[--sp];
        int32_t res = 0;
        switch (ins.op) {
          case detail::Op::Eq:  res = (l == r) ? 1 : 0; break;
          case detail::Op::Ne:  res = (l != r) ? 1 : 0; break;
          case detail::Op::Lt:  res = (l < r) ? 1 : 0; break;
          case detail::Op::Le:  res = (l <= r) ? 1 : 0; break;
          case detail::Op::Gt:  res = (l > r) ? 1 : 0; break;
          case detail::Op::Ge:  res = (l >= r) ? 1 : 0; break;
          case detail::Op::And: res = (l != 0 && r != 0) ? 1 : 0; break;
          case detail::Op::Or:  res = (l != 0 || r != 0) ? 1 : 0; break;
          default: return HwStatus::ErrInternal;
        }
        stk[sp++] = res;
        break;
      }
    }
  }
  if (sp != 1u) return HwStatus::ErrStackError;
  *outAvailable = (stk[0] != 0);
  return HwStatus::Ok;
}

/* ========================================================================= *
 *  Save v2 Binary (HWS2)                                                    *
 * ========================================================================= */

HwStatus saveBinary(const Reading* reading, uint8_t* dst, size_t cap, size_t* outWritten) {
  if (!reading || !outWritten) return HwStatus::ErrInvalidArg;
  detail::HeapScope scope(&reading->book->heap);
  const auto& st = reading->st;
  const Book* b = reading->book;

  // S3.11 §5.1 Write-side enforcement of named Save caps so Core can never write a save it won't read back
  const uint32_t maxRet = (b->limitReturnDepth > 0 && b->limitReturnDepth < HW_SAVE_MAX_RETURNS)
                              ? b->limitReturnDepth
                              : HW_SAVE_MAX_RETURNS;
  const size_t maxJournal = b->journals.size() + HW_SAVE_MAX_JOURNAL_HEADROOM;
  const size_t effMaxJournal = maxJournal > 4096u ? 4096u : maxJournal;
  if (st.returns.size() > maxRet ||
      st.history.size() > HW_SAVE_MAX_HISTORY ||
      st.turnBackCache.size() > HW_TURN_BACK_CACHE_CAP ||
      st.journal.size() > effMaxJournal ||
      st.snapshots.size() > HW_SAVE_MAX_SNAPSHOTS ||
      st.log.size() > HW_SAVE_MAX_LOG) {
    return HwStatus::ErrOutputLimit;
  }

  // Single-pass zero-alloc serialization into pre-reserved reading->sc.saveBuf (56-byte header reserved at front!)
  HwVec<uint8_t>& buf = reading->sc.saveBuf;
  buf.clear();
  buf.resize(56, 0);
  BinBuf payload{&buf, reading->book};

  // Persistent state
  payload.u16(uint16_t(st.flags.size()));
  if (!st.flags.empty()) payload.bytes(st.flags.data(), st.flags.size());
  payload.u16(uint16_t(st.items.size()));
  for (uint16_t it : st.items) payload.u16(it);
  payload.u16(uint16_t(st.once.size()));
  for (const auto& bank : st.once) {
    payload.u16(uint16_t(bank.size()));
    if (!bank.empty()) payload.bytes(bank.data(), bank.size());
  }

  // Sparse delta-from-default counters (mode 1) when smaller than raw (mode 0)
  auto& deltas = reading->sc.saveDeltas;
  deltas.clear();
  for (uint32_t i = 0; i < st.counters.size(); ++i) {
    if (st.counters[i] != b->defaults[i]) deltas.push_back({uint16_t(i), st.counters[i]});
  }
  if (deltas.size() * 6u < st.counters.size() * 4u) {
    payload.u8(1);
    payload.u16(uint16_t(deltas.size()));
    for (const auto& [id, val] : deltas) { payload.u16(id); payload.i32(val); }
  } else {
    payload.u8(0);
    payload.u32(uint32_t(st.counters.size()));
    for (int32_t val : st.counters) payload.i32(val);
  }

  payload.u16(uint16_t(st.returns.size()));
  for (const auto& t : st.returns) payload.target(t);
  payload.u16(uint16_t(st.deadlines.size()));
  for (uint16_t d : st.deadlines) payload.u16(d);
  payload.u8(st.hasPending ? 1 : 0);
  if (st.hasPending) { payload.target(st.pendingTarget); payload.u32(st.pendingFromRev); }

  // Cursor & history
  payload.u32(uint32_t(st.history.size()));
  payload.u32(st.cursorIndex);
  payload.u32(st.furthestIndex);
  payload.u32(st.turnBackFloor);
  for (const auto& h : st.history) {
    payload.u32(h.pageIndex);
    payload.u16(h.segId);
    payload.u32(h.nodeId);
    payload.u16(h.day);
    payload.u16(h.clockMinutes);
    payload.u16(h.placeId);
    payload.u16(h.endPlaceId);
    payload.u8(h.headerMode);
    payload.u16(h.headerLabelId);
    payload.i32(h.chosenId);
  }

  // Turn-back text cache (A5.1)
  payload.u16(uint16_t(st.turnBackCache.size()));
  for (const auto& p : st.turnBackCache) {
    payload.u32(p.pageIndex);
    payload.u16(p.segId);
    payload.u32(p.nodeId);
    payload.u32(p.sourceNid);
    payload.u8(p.headerMode);
    payload.u16(p.headerLabelId);
    payload.u16(p.day);
    payload.u16(p.clockMinutes);
    payload.u16(p.placeId);
    payload.u16(p.endPlaceId);
    payload.str16(p.weather);
    payload.str16(p.band);
    payload.str16(p.title);
    payload.str32(p.prose);
    payload.u16(uint16_t(p.spanTexts.size()));
    for (const auto& s : p.spanTexts) payload.str32(s);
    payload.u16(uint16_t(p.cast.size()));
    for (const auto& c : p.cast) payload.str16(c);
    payload.u16(uint16_t(p.choices.size()));
    for (const auto& ch : p.choices) {
      payload.u32(ch.id);
      payload.str16(ch.label);
      payload.u8(ch.available ? 1 : 0);
      payload.target(ch.target);
      payload.u16(uint16_t(ch.effects.size()));
      for (int32_t eid : ch.effects) payload.i32(eid);
    }
  }

  // Journal (rendered text)
  payload.u16(uint16_t(st.journal.size()));
  for (const auto& j : st.journal) {
    payload.u16(j.keyId);
    payload.u16(j.segId);
    payload.u16(j.day);
    payload.str16(j.text);
  }

  // Threshold snapshots (A5.4)
  payload.u16(uint16_t(st.snapshots.size()));
  for (const auto& s : st.snapshots) {
    payload.u16(s.handoffId);
    payload.u16(s.fromSeg);
    payload.u16(s.toSeg);
    payload.u32(s.pageIndex);
    payload.u32(s.revision);
    payload.bytes(s.prevHash, 32);
    payload.bytes(s.stateHash, 32);
  }

  // Log
  payload.u32(uint32_t(st.log.size()));
  for (const auto& l : st.log) {
    payload.u8(l.kind);
    payload.u32(l.revision);
    payload.u32(l.id);
  }

  // S3.11 (HWS2 version 2): itemOrder, lexiconSeen bitset, and per-cached-page lexicon marks
  payload.u16(uint16_t(st.itemOrder.size()));
  for (uint16_t id : st.itemOrder) payload.u16(id);
  payload.u16(uint16_t(st.lexiconSeen.size()));
  if (!st.lexiconSeen.empty()) payload.bytes(st.lexiconSeen.data(), st.lexiconSeen.size());
  for (const auto& p : st.turnBackCache) {
    uint16_t mCnt = uint16_t(p.lexiconMarks.size() > HW_SAVE_MAX_PAGE_LEX_MARKS ? HW_SAVE_MAX_PAGE_LEX_MARKS : p.lexiconMarks.size());
    payload.u16(mCnt);
    for (uint16_t i = 0; i < mCnt; ++i) {
      const auto& m = p.lexiconMarks[i];
      payload.u16(m.lexiconId);
      payload.u32(m.startByte);
      payload.u32(m.byteLen);
      payload.u8(m.firstExposure ? 1 : 0);
    }
  }

  // Fill 56-byte HWS2 Header in-place (zero copy!)
  uint8_t* hdr = buf.data();
  std::memcpy(hdr + 0, HWS2_MAGIC, 4);
  hdr[4] = 2; hdr[5] = 0; // version 2 (S3.11: Pack itemOrder + Lexicon seen-set & marks)
  hdr[6] = 0; hdr[7] = 0; // flags 0
  std::memcpy(hdr + 8, b->editionDigest, 32);
  auto putU32 = [](uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v & 0xffu); p[1] = uint8_t((v >> 8) & 0xffu);
    p[2] = uint8_t((v >> 16) & 0xffu); p[3] = uint8_t((v >> 24) & 0xffu);
  };
  putU32(hdr + 40, st.identitySeed);
  putU32(hdr + 44, st.revision);
  hdr[48] = uint8_t(st.currentSeg & 0xffu);
  hdr[49] = uint8_t((st.currentSeg >> 8) & 0xffu);
  hdr[50] = st.complete ? 1 : 0;
  hdr[51] = 0;
  uint32_t crc = detail::crc32(buf.data() + 56, buf.size() - 56);
  putU32(hdr + 52, crc);

  *outWritten = buf.size();
  if (!dst || cap == 0) return HwStatus::Ok;
  if (cap < buf.size()) return HwStatus::ErrOutputLimit;
  std::memcpy(dst, buf.data(), buf.size());
  return HwStatus::Ok;
}

HwStatus restoreBinary(Book* book, const uint8_t* data, size_t len, Reading** outReading) {
  if (!book || !data || !outReading || len < 56) return HwStatus::ErrSaveFormat;
  *outReading = nullptr;
  if (std::memcmp(data, HWS2_MAGIC, 4) != 0) return HwStatus::ErrSaveFormat;

  detail::BinReader r{data, len, 4, false};
  uint16_t ver = r.u16();
  uint16_t hdrFlags = r.u16();
  (void)hdrFlags;
  uint8_t digest[32];
  r.copyBytes(digest, 32);
  if (r.err) return HwStatus::ErrSaveFormat;
  if (ver != 1 && ver != 2) return HwStatus::ErrUnsupportedVersion;
  if (std::memcmp(digest, book->editionDigest, 32) != 0 && !book->isCompatDigest(digest)) {
    return HwStatus::ErrSaveDigestMismatch;
  }

  uint32_t identitySeed = r.u32();
  uint32_t revision = r.u32();
  uint16_t currentSeg = r.u16();
  uint8_t completeByte = r.u8();
  r.u8(); // pad
  uint32_t expectedCrc = r.u32();
  if (r.err) return HwStatus::ErrSaveFormat;
  if (detail::crc32(data + 56, len - 56) != expectedCrc) return HwStatus::ErrSaveCorrupt;
  if (completeByte > 1u) return HwStatus::ErrSaveCorrupt;
  if (!book->findSegDir(currentSeg)) return HwStatus::ErrSaveCorrupt;

  detail::HeapScope scope(&book->heap);
  Reading* rd = detail::hwNew<Reading>(&book->heap);
  if (!rd) return HwStatus::ErrOutOfMemory;
  auto failRd = [&](HwStatus s) -> HwStatus {
    detail::hwDelete(&book->heap, rd);
    return s;
  };
  rd->book = book;
  rd->sc.init(&book->heap, book->scratchCount);
  rd->viewSpans.reserve(32);
  rd->viewCast.reserve(16);
  rd->viewChoices.reserve(32);
  preReserveReadingState(rd->st);

  auto& st = rd->st;
  st.identitySeed = identitySeed;
  st.revision = revision;
  st.currentSeg = currentSeg;
  st.complete = completeByte != 0;

  const uint32_t expectedFlagBytes = (book->flagCount + 7u) / 8u;
  uint16_t flagBytes = r.u16();
  if (r.err || flagBytes != expectedFlagBytes || !r.checkCount(flagBytes, 1u, expectedFlagBytes)) {
    return failRd(HwStatus::ErrSaveCorrupt);
  }
  st.flags.resize(flagBytes);
  if (flagBytes) r.copyBytes(st.flags.data(), flagBytes);

  uint16_t itemCnt = r.u16();
  if (r.err || itemCnt != book->itemCount || !r.checkCount(itemCnt, 2u, book->itemCount)) {
    return failRd(HwStatus::ErrSaveCorrupt);
  }
  st.items.resize(itemCnt);
  for (uint16_t i = 0; i < itemCnt; ++i) st.items[i] = r.u16();

  uint16_t onceCnt = r.u16();
  if (r.err || onceCnt != book->onceBankCount || !r.checkCount(onceCnt, 2u, book->onceBankCount)) {
    return failRd(HwStatus::ErrSaveCorrupt);
  }
  st.once.resize(onceCnt);
  for (uint16_t b = 0; b < onceCnt; ++b) {
    uint32_t expectedBlen = (book->onceBankLengths[b] + 7u) / 8u;
    uint16_t blen = r.u16();
    if (r.err || blen != expectedBlen || !r.checkCount(blen, 1u, expectedBlen)) {
      return failRd(HwStatus::ErrSaveCorrupt);
    }
    st.once[b].resize(blen);
    if (blen) r.copyBytes(st.once[b].data(), blen);
  }

  uint8_t cMode = r.u8();
  if (r.err || (cMode != 0u && cMode != 1u)) return failRd(HwStatus::ErrSaveCorrupt);
  st.counters = book->defaults;
  if (cMode == 1) {
    uint16_t dCnt = r.u16();
    if (!r.checkCount(dCnt, 6u, book->persistentCount)) return failRd(HwStatus::ErrSaveCorrupt);
    for (uint16_t i = 0; i < dCnt; ++i) {
      uint16_t id = r.u16();
      int32_t val = r.i32();
      if (r.err || id >= st.counters.size()) return failRd(HwStatus::ErrSaveCorrupt);
      st.counters[id] = val;
    }
  } else {
    uint32_t cCnt = r.u32();
    if (r.err || cCnt != book->persistentCount || !r.checkCount(cCnt, 4u, book->persistentCount)) {
      return failRd(HwStatus::ErrSaveCorrupt);
    }
    for (uint32_t i = 0; i < cCnt; ++i) st.counters[i] = r.i32();
  }

  if (book->hasIdentitySeed) {
    if (book->identitySeedLow >= st.counters.size() || book->identitySeedHigh >= st.counters.size() ||
        st.counters[book->identitySeedLow] != int32_t(st.identitySeed & 0xffffu) ||
        st.counters[book->identitySeedHigh] != int32_t((st.identitySeed >> 16) & 0xffffu)) {
      return failRd(HwStatus::ErrSaveCorrupt);
    }
  }

  const uint32_t maxRet = (book->limitReturnDepth > 0 && book->limitReturnDepth < HW_SAVE_MAX_RETURNS)
                              ? book->limitReturnDepth
                              : HW_SAVE_MAX_RETURNS;
  uint16_t retCnt = r.u16();
  if (!r.checkCount(retCnt, 8u, maxRet)) return failRd(HwStatus::ErrSaveCorrupt);
  st.returns.resize(retCnt);
  for (uint16_t i = 0; i < retCnt; ++i) st.returns[i] = detail::readTargetFixed(r);

  uint16_t dlCnt = r.u16();
  if (!r.checkCount(dlCnt, 2u, book->deadlines.size())) return failRd(HwStatus::ErrSaveCorrupt);
  st.deadlines.resize(dlCnt);
  for (uint16_t i = 0; i < dlCnt; ++i) {
    uint16_t did = r.u16();
    if (r.err || did >= book->deadlines.size()) return failRd(HwStatus::ErrSaveCorrupt);
    st.deadlines[i] = did;
  }

  uint8_t hasPendingByte = r.u8();
  if (r.err || hasPendingByte > 1u) return failRd(HwStatus::ErrSaveCorrupt);
  st.hasPending = hasPendingByte != 0;
  if (st.hasPending) {
    if (!r.checkCount(1u, 12u, 1u)) return failRd(HwStatus::ErrSaveCorrupt);
    st.pendingTarget = detail::readTargetFixed(r);
    st.pendingFromRev = r.u32();
  }

  uint32_t histCnt = r.u32();
  st.cursorIndex = r.u32();
  st.furthestIndex = r.u32();
  st.turnBackFloor = r.u32();
  if (!r.checkCount(histCnt, 25u, HW_SAVE_MAX_HISTORY)) return failRd(HwStatus::ErrSaveCorrupt);
  if (histCnt == 0) {
    if (st.cursorIndex != 0 || st.furthestIndex != 0 || st.turnBackFloor != 0) {
      return failRd(HwStatus::ErrSaveCorrupt);
    }
  } else {
    if (st.cursorIndex >= histCnt || st.furthestIndex >= histCnt || st.turnBackFloor > st.furthestIndex) {
      return failRd(HwStatus::ErrSaveCorrupt);
    }
  }
  st.history.resize(histCnt);
  for (uint32_t i = 0; i < histCnt && !r.err; ++i) {
    auto& h = st.history[i];
    h.pageIndex = r.u32();
    h.segId = r.u16();
    h.nodeId = r.u32();
    h.day = r.u16();
    h.clockMinutes = r.u16();
    h.placeId = r.u16();
    h.endPlaceId = r.u16();
    h.headerMode = r.u8();
    h.headerLabelId = r.u16();
    h.chosenId = r.i32();
  }

  uint16_t tbCnt = r.u16();
  if (!r.checkCount(tbCnt, 43u, HW_SAVE_MAX_TURN_BACK_CACHE)) return failRd(HwStatus::ErrSaveCorrupt);
  st.turnBackCache.resize(tbCnt);
  for (uint16_t i = 0; i < tbCnt && !r.err; ++i) {
    auto& p = st.turnBackCache[i];
    p.pageIndex = r.u32();
    p.segId = r.u16();
    p.nodeId = r.u32();
    p.sourceNid = r.u32();
    p.headerMode = r.u8();
    p.headerLabelId = r.u16();
    p.day = r.u16();
    p.clockMinutes = r.u16();
    p.placeId = r.u16();
    p.endPlaceId = r.u16();
    p.weather = r.str16();
    p.band = r.str16();
    p.title = r.str16();
    p.prose = r.str32();
    if (r.err) return failRd(HwStatus::ErrSaveCorrupt);

    uint16_t spCnt = r.u16();
    if (!r.checkCount(spCnt, 4u, 256u)) return failRd(HwStatus::ErrSaveCorrupt);
    p.spanTexts.resize(spCnt);
    for (uint16_t k = 0; k < spCnt && !r.err; ++k) p.spanTexts[k] = r.str32();

    uint16_t cCnt = r.u16();
    if (!r.checkCount(cCnt, 2u, 256u)) return failRd(HwStatus::ErrSaveCorrupt);
    p.cast.resize(cCnt);
    for (uint16_t k = 0; k < cCnt && !r.err; ++k) p.cast[k] = r.str16();

    uint16_t chCnt = r.u16();
    if (!r.checkCount(chCnt, 17u, 256u)) return failRd(HwStatus::ErrSaveCorrupt);
    p.choices.resize(chCnt);
    for (uint16_t k = 0; k < chCnt && !r.err; ++k) {
      auto& ch = p.choices[k];
      ch.id = r.u32();
      ch.label = r.str16();
      uint8_t av = r.u8();
      if (r.err || av > 1u) return failRd(HwStatus::ErrSaveCorrupt);
      ch.available = av != 0;
      ch.target = detail::readTargetFixed(r);
      uint16_t eCnt = r.u16();
      if (!r.checkCount(eCnt, 4u, 4096u)) return failRd(HwStatus::ErrSaveCorrupt);
      ch.effects.resize(eCnt);
      for (uint16_t e = 0; e < eCnt && !r.err; ++e) ch.effects[e] = r.i32();
    }
  }

  uint16_t jCnt = r.u16();
  const size_t maxJournal = book->journals.size() + HW_SAVE_MAX_JOURNAL_HEADROOM;
  if (!r.checkCount(jCnt, 8u, maxJournal > 4096u ? 4096u : maxJournal)) {
    return failRd(HwStatus::ErrSaveCorrupt);
  }
  st.journal.resize(jCnt);
  for (uint16_t i = 0; i < jCnt && !r.err; ++i) {
    st.journal[i].keyId = r.u16();
    st.journal[i].segId = r.u16();
    st.journal[i].day = r.u16();
    st.journal[i].text = r.str16();
  }

  uint16_t snCnt = r.u16();
  if (!r.checkCount(snCnt, 78u, HW_SAVE_MAX_SNAPSHOTS)) return failRd(HwStatus::ErrSaveCorrupt);
  st.snapshots.resize(snCnt);
  for (uint16_t i = 0; i < snCnt && !r.err; ++i) {
    auto& s = st.snapshots[i];
    s.handoffId = r.u16();
    s.fromSeg = r.u16();
    s.toSeg = r.u16();
    s.pageIndex = r.u32();
    s.revision = r.u32();
    r.copyBytes(s.prevHash, 32);
    r.copyBytes(s.stateHash, 32);
  }

  uint32_t logCnt = r.u32();
  if (!r.checkCount(logCnt, 9u, HW_SAVE_MAX_LOG)) return failRd(HwStatus::ErrSaveCorrupt);
  st.log.resize(logCnt);
  for (uint32_t i = 0; i < logCnt && !r.err; ++i) {
    st.log[i].kind = r.u8();
    st.log[i].revision = r.u32();
    st.log[i].id = r.u32();
  }

  const size_t expectedLexBytes = (book->lexicon.size() + 7u) / 8u;
  if (ver >= 2) {
    uint16_t ioCnt = r.u16();
    if (!r.checkCount(ioCnt, 2u, book->itemCount)) return failRd(HwStatus::ErrSaveCorrupt);
    st.itemOrder.resize(ioCnt);
    for (uint16_t i = 0; i < ioCnt && !r.err; ++i) {
      uint16_t id = r.u16();
      if (id >= book->itemCount) return failRd(HwStatus::ErrSaveCorrupt);
      st.itemOrder[i] = id;
    }
    uint16_t lxBytes = r.u16();
    if (r.err || lxBytes != expectedLexBytes || !r.checkCount(lxBytes, 1u, expectedLexBytes)) {
      return failRd(HwStatus::ErrSaveCorrupt);
    }
    st.lexiconSeen.resize(lxBytes);
    if (lxBytes) r.copyBytes(st.lexiconSeen.data(), lxBytes);
    for (uint16_t i = 0; i < tbCnt && !r.err; ++i) {
      uint16_t mCnt = r.u16();
      if (!r.checkCount(mCnt, 11u, HW_SAVE_MAX_PAGE_LEX_MARKS)) return failRd(HwStatus::ErrSaveCorrupt);
      auto& marks = st.turnBackCache[i].lexiconMarks;
      marks.resize(mCnt);
      for (uint16_t k = 0; k < mCnt && !r.err; ++k) {
        marks[k].lexiconId = r.u16();
        marks[k].startByte = r.u32();
        marks[k].byteLen = r.u32();
        uint8_t fe = r.u8();
        if (fe > 1u || marks[k].lexiconId >= book->lexicon.size()) return failRd(HwStatus::ErrSaveCorrupt);
        marks[k].firstExposure = fe != 0;
      }
    }
  } else {
    // S3.11 §6 v1 -> v2 migration:
    //  1) Rebuild itemOrder deterministically from held items.
    //  2) Rebuild lexiconSeen from already-published history pages (O(history) via book->nodeLexTerms).
    //  3) Leave pre-update turnBackCache pages with empty lexiconMarks (no underlines on pre-update pages).
    st.itemOrder.reserve(book->itemCount);
    for (uint16_t i = 0; i < st.items.size(); ++i) {
      if (st.items[i] > 0) st.itemOrder.push_back(i);
    }
    st.lexiconSeen.assign(expectedLexBytes, 0);
    if (!book->lexicon.empty() && !book->nodeLexTerms.empty()) {
      for (const auto& h : st.history) {
        if (const auto* nl = book->findNodeLexTerms(h.nodeId)) {
          for (uint16_t tid : nl->termIds) {
            if (tid < book->lexicon.size()) bitSet(st.lexiconSeen, tid, true);
          }
        }
      }
    }
  }

  if (r.err || r.pos != len) return failRd(HwStatus::ErrSaveCorrupt);
  rd->sc.rbFlags = st.flags;
  rd->sc.rbCounters = st.counters;
  rd->sc.rbItems = st.items;
  rd->sc.rbItemOrder.reserve(book->itemCount);
  rd->sc.rbItemOrder = st.itemOrder;
  rd->sc.rbLexiconSeen = st.lexiconSeen;
  rd->sc.rbOnce = st.once;

  // S3.11 §5.5: call ensureSegmentActive ONLY after every validation check has passed!
  HwStatus aseg = book->ensureSegmentActive(st.currentSeg);
  if (aseg != HwStatus::Ok) return failRd(aseg);

  *outReading = rd;
  return HwStatus::Ok;
}

/* ========================================================================= *
 *  Save v2 JSON (Lossless Identical-Content Envelope + Hex Binary Mirror)   *
 * ========================================================================= */

namespace {

bool fromHex(const char* s, size_t len, HwVec<uint8_t>& out) {
  if ((len & 1u) != 0) return false;
  out.resize(len / 2);
  auto hv = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < out.size(); ++i) {
    int hi = hv(s[i * 2]), lo = hv(s[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = uint8_t((hi << 4) | lo);
  }
  return true;
}

struct JsonSink {
  char*  dst = nullptr;
  size_t cap = 0;
  size_t pos = 0;
  bool   overflow = false;

  inline void putChar(char c) noexcept {
    if (dst) {
      if (pos < cap) dst[pos] = c;
      else overflow = true;
    }
    ++pos;
  }
  inline void putStr(const char* s, size_t n) noexcept {
    if (dst) {
      if (pos + n <= cap) std::memcpy(dst + pos, s, n);
      else overflow = true;
    }
    pos += n;
  }
  inline void putLit(const char* s) noexcept { putStr(s, std::strlen(s)); }
  inline void putU32(uint32_t v) noexcept {
    char buf[16];
    int len = 0;
    do { buf[len++] = char('0' + (v % 10u)); v /= 10u; } while (v > 0);
    while (len > 0) putChar(buf[--len]);
  }
  inline void putHex(const uint8_t* p, size_t n) noexcept {
    static constexpr char HEX[] = "0123456789abcdef";
    if (dst) {
      if (pos + n * 2 <= cap) {
        char* out = dst + pos;
        for (size_t i = 0; i < n; ++i) {
          out[i * 2]     = HEX[p[i] >> 4];
          out[i * 2 + 1] = HEX[p[i] & 0x0fu];
        }
      } else {
        overflow = true;
      }
    }
    pos += n * 2;
  }
  inline void putEscaped(const HwStr& s) noexcept {
    static constexpr char HEX[] = "0123456789abcdef";
    putChar('"');
    for (unsigned char c : s) {
      if (c == '"') putStr("\\\"", 2);
      else if (c == '\\') putStr("\\\\", 2);
      else if (c == '\n') putStr("\\n", 2);
      else if (c == '\r') putStr("\\r", 2);
      else if (c == '\t') putStr("\\t", 2);
      else if (c < 0x20) {
        char buf[6] = {'\\', 'u', '0', '0', HEX[c >> 4], HEX[c & 0xf]};
        putStr(buf, 6);
      } else putChar(char(c));
    }
    putChar('"');
  }
};

}  // namespace

HwStatus saveJson(const Reading* reading, char* dst, size_t cap, size_t* outWritten) {
  if (!reading || !outWritten) return HwStatus::ErrInvalidArg;
  detail::HeapScope scope(&reading->book->heap);
  size_t binLen = 0;
  HwStatus st = saveBinary(reading, nullptr, 0, &binLen);
  if (st != HwStatus::Ok) return st;
  const HwVec<uint8_t>& bin = reading->sc.saveBuf;

  const auto& r = reading->st;
  JsonSink js{(dst && cap > 0) ? dst : nullptr, cap, 0, false};
  js.putLit("{\"format\":\"hws2\",\"version\":1,\"editionDigest\":\"");
  js.putHex(reading->book->editionDigest, 32);
  js.putLit("\",\"identitySeed\":"); js.putU32(r.identitySeed);
  js.putLit(",\"revision\":"); js.putU32(r.revision);
  js.putLit(",\"currentSegment\":"); js.putU32(r.currentSeg);
  js.putLit(",\"complete\":");
  js.putLit(r.complete ? "true" : "false");
  js.putLit(",\"cursor\":{\"position\":"); js.putU32(r.cursorIndex);
  js.putLit(",\"furthest\":"); js.putU32(r.furthestIndex);
  js.putLit(",\"turnBackFloor\":"); js.putU32(r.turnBackFloor);
  js.putLit("},\"journal\":[");
  for (size_t i = 0; i < r.journal.size(); ++i) {
    if (i) js.putChar(',');
    js.putLit("{\"keyId\":"); js.putU32(r.journal[i].keyId);
    js.putLit(",\"segment\":"); js.putU32(r.journal[i].segId);
    js.putLit(",\"day\":"); js.putU32(r.journal[i].day);
    js.putLit(",\"text\":");
    js.putEscaped(r.journal[i].text);
    js.putChar('}');
  }
  js.putLit("],\"thresholdSnapshots\":[");
  for (size_t i = 0; i < r.snapshots.size(); ++i) {
    if (i) js.putChar(',');
    const auto& s = r.snapshots[i];
    js.putLit("{\"handoffId\":"); js.putU32(s.handoffId);
    js.putLit(",\"fromSeg\":"); js.putU32(s.fromSeg);
    js.putLit(",\"toSeg\":"); js.putU32(s.toSeg);
    js.putLit(",\"pageIndex\":"); js.putU32(s.pageIndex);
    js.putLit(",\"revision\":"); js.putU32(s.revision);
    js.putLit(",\"prevHash\":\""); js.putHex(s.prevHash, 32);
    js.putLit("\",\"stateHash\":\""); js.putHex(s.stateHash, 32);
    js.putLit("\"}");
  }
  js.putLit("],\"hws2Hex\":\"");
  js.putHex(bin.data(), bin.size());
  js.putLit("\"}");

  *outWritten = js.pos;
  if (!dst || cap == 0) return HwStatus::Ok;
  if (js.overflow) return HwStatus::ErrOutputLimit;
  return HwStatus::Ok;
}

HwStatus restoreJson(Book* book, const char* jsonUtf8, size_t len, Reading** outReading) {
  if (!book || !jsonUtf8 || !outReading) return HwStatus::ErrSaveFormat;
  *outReading = nullptr;
  static constexpr size_t MAX_JSON_LEN = 16u * 1024u * 1024u;
  static constexpr size_t MAX_HEX_LEN  = 8u * 1024u * 1024u;
  if (len == 0 || len > MAX_JSON_LEN) return HwStatus::ErrSaveFormat;
  detail::HeapScope scope(&book->heap);
  const char* key = "\"hws2Hex\":\"";
  const size_t keyLen = 11;
  const char* found = nullptr;
  if (len >= keyLen) {
    for (size_t i = 0; i + keyLen <= len; ++i) {
      if (std::memcmp(jsonUtf8 + i, key, keyLen) == 0) { found = jsonUtf8 + i + keyLen; break; }
    }
  }
  if (!found) return HwStatus::ErrSaveFormat;
  size_t pos = size_t(found - jsonUtf8);
  size_t end = pos;
  while (end < len && jsonUtf8[end] != '"') ++end;
  if (end >= len) return HwStatus::ErrSaveFormat;
  size_t hexLen = end - pos;
  if (hexLen < 112u || hexLen > MAX_HEX_LEN) return HwStatus::ErrSaveCorrupt;
  HwVec<uint8_t> bin;
  if (!fromHex(jsonUtf8 + pos, hexLen, bin)) return HwStatus::ErrSaveCorrupt;
  return restoreBinary(book, bin.data(), bin.size(), outReading);
}

/* ========================================================================= *
 *  Language-Neutral Identity Seed Helper (docs/ir-spec-addendum-identity-seed.md)
 * ========================================================================= */

uint32_t computeIdentitySeedUtf8(const char* readingIdUtf8, size_t len) {
  uint32_t h = 0;
  size_t i = 0;
  while (i < len) {
    uint8_t b0 = uint8_t(readingIdUtf8[i]);
    uint32_t cp = 0;
    if (b0 < 0x80u) {
      cp = b0;
      i += 1;
    } else if ((b0 & 0xe0u) == 0xc0u && i + 1 < len) {
      cp = ((b0 & 0x1fu) << 6) | (uint8_t(readingIdUtf8[i + 1]) & 0x3fu);
      i += 2;
    } else if ((b0 & 0xf0u) == 0xe0u && i + 2 < len) {
      cp = ((b0 & 0x0fu) << 12) | ((uint8_t(readingIdUtf8[i + 1]) & 0x3fu) << 6) |
           (uint8_t(readingIdUtf8[i + 2]) & 0x3fu);
      i += 3;
    } else if ((b0 & 0xf8u) == 0xf0u && i + 3 < len) {
      cp = ((b0 & 0x07u) << 18) | ((uint8_t(readingIdUtf8[i + 1]) & 0x3fu) << 12) |
           ((uint8_t(readingIdUtf8[i + 2]) & 0x3fu) << 6) | (uint8_t(readingIdUtf8[i + 3]) & 0x3fu);
      i += 4;
    } else {
      cp = b0;
      i += 1;
    }
    // Step 4 of addendum: for supplementary code points (> 0xFFFF), hash ONLY the high surrogate!
    uint16_t u = (cp <= 0xffffu) ? uint16_t(cp) : uint16_t(0xd800u + ((cp - 0x10000u) >> 10));
    h = uint32_t(31u * h + u);
  }
  // Trailing colon (ASCII 58)
  h = uint32_t(31u * h + 58u);
  return h;
}

}  // namespace hernesway
