/**
 * @file book.hpp
 * @brief Internal Book representation: Manifest, Resident Set, Segment Index, and LRU Block Cache.
 *        All dynamic memory is routed through Book::heap (HwPlatform::alloc / free).
 */
#ifndef HERNESWAY_INTERNAL_BOOK_HPP
#define HERNESWAY_INTERNAL_BOOK_HPP

#include <hernesway/core.h>

#include "bin_reader.hpp"
#include "crypto.hpp"
#include "hw_alloc.hpp"

#include <cstdint>

namespace hernesway {

namespace detail {

struct TextLexMark {
  uint16_t termId    = 0;
  uint16_t startByte = 0;
  uint16_t byteLen   = 0;
};

struct ItemLabelDef {
  HwStr singular;
  HwStr plural;
};

struct CoinBandDef {
  int32_t minCoin = 0;
  HwStr   text;
};

struct LexiconEntryDef {
  HwStr headword;
  HwStr definition;
};

struct NodeLexEntry {
  uint32_t        nodeId = 0;
  HwVec<uint16_t> termIds;
};

struct CompatDigest {
  uint8_t bytes[32] = {};
};

struct AssetDirEntry {
  HwAssetKind        kind       = HwAssetKind::Cover;
  HwAssetMime        mime       = HwAssetMime::None;
  uint16_t           width      = 0;
  uint16_t           height     = 0;
  uint64_t           fileOffset = 0;
  uint32_t           length     = 0;
  uint8_t            sha256[32] = {};
  HwVec<Instruction> condOps; // empty => always available
};

struct SegmentDirEntry {
  uint16_t segId = 0;
  uint64_t fileOffset = 0;
  uint32_t packedLen = 0;
  uint32_t indexRawLen = 0;
  uint32_t maxBlockRawBytes = 0;
  uint32_t nodeCount = 0;
  uint32_t blockCount = 0;
  uint8_t  sha256[32] = {};
};

struct HandoffEntry {
  uint16_t fromSeg = 0;
  uint16_t toSeg = 0;
  uint8_t  targetKind = 0;
  uint8_t  flags = 0;
  uint16_t handoffId = 0;
  uint32_t targetId = 0;
};

struct ApproachEntry {
  uint32_t nodeId = 0;
  uint16_t currentSeg = 0;
  uint16_t preloadSeg = 0;
};

struct SlotDef {
  uint16_t person = 0;
  uint32_t known = 0;
  uint32_t name = 0;
  uint32_t descriptor = 0;
};

struct JournalDef {
  uint16_t        key = 0;
  uint32_t        when = NO_ID_U32;
  bool            hasOnce = false;
  uint16_t        onceBank = 0;
  uint32_t        onceId = 0;
  HwVec<uint32_t> spans;
};

struct DeadlineDef {
  uint32_t when = NO_ID_U32;
  uint32_t at = 0;
  int16_t  order = 0;
  Target   target;
};

struct M6Entry {
  uint32_t momId = 0;
  uint32_t valProg = 0;
  int32_t  incWhenProg = -1;
};

struct BlockDirEntry {
  uint32_t offset = 0;
  uint32_t packedLen = 0;
  uint8_t  kind = 0;
  bool     isRaw = false;
  uint32_t rawLen = 0;
  uint32_t packedCrc32 = 0;
};

struct RangeEntry {
  uint32_t firstId = 0;
  uint32_t lastId = 0;
  uint16_t blockId = 0;
};

struct M1ObsEntry {
  uint32_t        reg = 0;
  uint32_t        prevReg = 0;
  bool            dayMode = false;
  uint32_t        contextProg = 0;
  HwVec<uint16_t> matchedSources; // sorted!
};

struct M4ScheduleEntry {
  uint16_t        placeId = 0;
  uint8_t         kindMask = 0;
  HwVec<uint32_t> gateClauses;
  HwVec<uint16_t> points;
};

struct M4LegEntry {
  uint16_t toPlace = 0;
  uint16_t fromPlace = 0;
  uint16_t nextPlace = 0;
  uint16_t minutes = 0;
};

struct M5TemplateEntry {
  uint16_t                         tid = 0;
  uint16_t                         source = NO_ID_U16;
  uint16_t                         destination = NO_ID_U16;
  uint16_t                         group = 0;
  int16_t                          order = 0;
  uint32_t                         available = NO_ID_U32;
  Target                           target;
  M4ChoiceMeta                     m4;
  HwVec<std::pair<uint32_t, Span>> labelSpans;
  HwVec<int32_t>                   effects;
};

struct SegmentIndex {
  uint16_t segId = 0;
  uint32_t baseChoiceCount = 0;
  uint32_t maxBlockRawBytes = 0;
  uint32_t indexRawBytes = 0;

  HwVec<BlockDirEntry>               blocks;
  HwVec<std::pair<uint32_t, uint16_t>> nodeToBlock; // sorted by nodeId
  HwVec<RangeEntry>                  ranges[7];     // 0=SharedProg, 1=SharedEffect, 2=EffectBlock, 3=M2Formula, 4=Selector, 5=Text, 6=SharedSpan

  HwVec<M1ObsEntry>                  m1Obs;
  bool                               hasM4 = false;
  uint32_t                           m4StagedReadyId = 0;
  uint32_t                           m4StagedVisCountId = 0;
  uint32_t                           m4StagedPullChoiceId = 0;
  uint32_t                           m4StagedPullKindId = 0;
  uint32_t                           m4FutureHereId = 0;
  uint32_t                           m4HomePullLabelSpanId = 0;
  Span                               m4HomePullLabelSpan;
  HwVec<uint32_t>                    m4DuskBandTextIds;
  HwVec<int32_t>                     m4SharedPrefixEffects;
  HwVec<int32_t>                     m4SegFutureEffects;
  HwVec<M4ScheduleEntry>             m4Schedules;
  HwVec<M4LegEntry>                  m4Legs;
  HwVec<HwVec<uint32_t>>             m4UnseenClauses;
  HwVec<std::pair<uint32_t, uint16_t>> m4S2Nudges;
  HwMap<uint32_t, uint32_t>          m4S2Toward; // (targetPlace<<16)|destPlace -> progId

  HwMap<uint16_t, M5TemplateEntry>   m5Templates;
  HwMap<uint32_t, Span>              journalSpans;

  void reset() {
    segId = 0;
    baseChoiceCount = 0;
    maxBlockRawBytes = 0;
    indexRawBytes = 0;
    blocks.clear(); blocks.shrink_to_fit();
    nodeToBlock.clear(); nodeToBlock.shrink_to_fit();
    for (int i = 0; i < 7; ++i) { ranges[i].clear(); ranges[i].shrink_to_fit(); }
    m1Obs.clear(); m1Obs.shrink_to_fit();
    hasM4 = false;
    m4StagedReadyId = 0;
    m4StagedVisCountId = 0;
    m4StagedPullChoiceId = 0;
    m4StagedPullKindId = 0;
    m4FutureHereId = 0;
    m4HomePullLabelSpanId = 0;
    m4HomePullLabelSpan = Span{};
    m4DuskBandTextIds.clear(); m4DuskBandTextIds.shrink_to_fit();
    m4SharedPrefixEffects.clear(); m4SharedPrefixEffects.shrink_to_fit();
    m4SegFutureEffects.clear(); m4SegFutureEffects.shrink_to_fit();
    m4Schedules.clear(); m4Schedules.shrink_to_fit();
    m4Legs.clear(); m4Legs.shrink_to_fit();
    m4UnseenClauses.clear(); m4UnseenClauses.shrink_to_fit();
    m4S2Nudges.clear(); m4S2Nudges.shrink_to_fit();
    m4S2Toward.clear();
    m5Templates.clear();
    journalSpans.clear();
  }
};

struct ProgView {
  const Instruction* data = nullptr;
  uint32_t           len  = 0;
};

struct RawProgView {
  const uint8_t* data    = nullptr;
  uint32_t       byteLen = 0;
  uint32_t       instCnt = 0;
};

struct IntSlice {
  const int32_t* data = nullptr;
  uint32_t       len  = 0;
};

/** Decoded cached block payload in the LRU cache (1x raw bytecode for progs/M2, flat storage for effectBlocks). */
struct CachedBlock {
  uint16_t segId = 0;
  uint16_t blockId = 0;
  BlockKind kind = BlockKind::Node;
  uint32_t rawBytes = 0;
  uint32_t heapBytes = 0;  // Actual measured C++ heap bytes allocated for this block
  uint64_t lruTick = 0;

  // Compact raw storage for Node (0), SharedProg (1), SharedEffect (2), and M2Formula (4)
  HwVec<uint32_t>                         progIds;
  HwVec<uint32_t>                         progOffsets;    // byte offset in rawProgBytes (size = count + 1)
  HwVec<uint16_t>                         progInstCounts; // instruction count per program (kinds 1 & 4)
  HwVec<uint32_t>                         effWhens;       // pre-extracted Effect::when for SharedEffect (kind 2)
  HwVec<uint8_t>                          rawProgBytes;
  // Flat storage for EffectBlock (kind 3)
  HwVec<uint32_t>                         ebIds;
  HwVec<uint32_t>                         ebOffsets;      // size = ebIds.size() + 1
  HwVec<int32_t>                          flatEffIds;
  HwVec<Selector>                                  selectors;
  HwVec<std::pair<uint32_t, HwStr>>                texts;
  HwVec<uint32_t>                                  textMarkOffsets; // size = texts.size() + 1 (0 if no marks)
  HwVec<TextLexMark>                               flatTextMarks;
  HwVec<std::pair<uint32_t, Span>>                 spans;
};

}  // namespace detail

struct BookHeapHolder {
  detail::HwHeap heap{};
  explicit BookHeapHolder(const HwPlatform& p) noexcept {
    heap.plat = p;
    detail::g_activeHeap = &heap;
  }
};

class Book : public BookHeapHolder {
 public:
  explicit Book(const HwPlatform& p) : BookHeapHolder(p), platform(p) {}

  HwPlatform     platform{};
  HwOpenConfig   config{};

  // Header + Manifest
  uint16_t      formatMinor = 2;
  detail::HwStr bookId;
  detail::HwStr editionLabel;
  uint8_t       editionDigest[32] = {};
  detail::HwVec<detail::CompatDigest> compatDigests;
  bool          devSigned = false;
  int8_t        verifiedKeySlot = -1;
  uint32_t      limitProgLen = 0, limitStack = 0, limitTransitions = 0, limitReturnDepth = 0, limitOutputBytes = 0;
  detail::Target startTarget;
  uint32_t      residentRawBytes = 0;

  detail::HwVec<detail::SegmentDirEntry> segments;
  detail::HwVec<detail::HandoffEntry>    handoffs;
  detail::HwVec<detail::ApproachEntry>   approaches;
  detail::HwVec<detail::AssetDirEntry>   assets;

  // Resident Set
  uint32_t persistentCount = 0;
  uint32_t scratchCount = 0;
  uint16_t flagCount = 0;
  uint16_t itemCount = 0;
  uint16_t onceBankCount = 0;
  uint16_t layoutDay = 0, layoutClock = 0, layoutPlace = 0, layoutWeather = 0, layoutBand = 0;
  bool     hasIdentitySeed = false;
  uint16_t identitySeedLow = 0, identitySeedHigh = 0;

  detail::HwVec<int32_t>                  defaults;
  detail::HwVec<uint16_t>                 itemMax;
  detail::HwVec<uint16_t>                 initialFlags;
  detail::HwVec<std::pair<uint16_t, uint16_t>> initialItems;
  detail::HwVec<uint16_t>                 onceBankLengths;

  detail::HwVec<detail::HwStr> places;
  detail::HwVec<detail::HwStr> people;
  detail::HwVec<detail::HwStr> items;
  detail::HwVec<detail::HwStr> journalKeys;
  detail::HwVec<detail::HwStr> headerLabels; // Amendment A3: book-declared labels

  detail::HwVec<detail::SlotDef>     slots;
  detail::HwVec<detail::JournalDef>  journals;
  detail::HwVec<detail::DeadlineDef> deadlines;

  bool                                             hasM1 = false;
  uint32_t                                         m1DirtyId = 0, m1VisibleCountId = 0, m1PullChoiceId = 0, m1PullKindId = 0;
  detail::HwVec<std::pair<uint32_t, uint32_t>>     m1StagedPairs;
  detail::HwVec<std::pair<uint32_t, uint32_t>>     m1CommitPairs;
  detail::HwVec<int32_t>                           m1PostRefreshEffects;
  detail::HwMap<uint32_t, std::pair<int32_t, int16_t>> m1PromotedChoices;

  bool                                             hasM6 = false;
  uint32_t                                         m6RankCounterId = 0;
  detail::HwVec<detail::HwVec<detail::M6Entry>>    m6Blocks;

  detail::HwVec<uint8_t> nodeSegMap;
  detail::HwVec<uint8_t> selectorSegMap;

  // S3.11 Pack & Lexicon Resident Tables (formatMinor >= 3)
  uint16_t                             packAvailFlag = detail::NO_ID_U16;
  uint16_t                             coinCounterId = detail::NO_ID_U16;
  detail::HwVec<detail::CoinBandDef>   coinBands;
  detail::HwVec<detail::ItemLabelDef>  itemLabels;
  detail::HwVec<detail::LexiconEntryDef> lexicon;
  detail::HwVec<detail::NodeLexEntry>  nodeLexTerms; // sorted by nodeId for v1 migration

  // Active & Preloaded Segment Index
  detail::SegmentIndex activeSeg;
  detail::SegmentIndex preloadedSeg;
  bool                 hasActiveSeg = false;
  bool                 hasPreloadedSeg = false;

  // LRU Block Cache (raw pointers owned by Book::heap; O(1) activeBlockSlot lookup)
  detail::HwVec<detail::CachedBlock*> blockCache;
  detail::HwVec<int16_t>              activeBlockSlot; // activeSeg blockId -> index in blockCache (-1 = miss)
  uint32_t                            cacheBytesUsed = 0; // Actual heapBytes in blockCache
  uint64_t                            lruClock = 0;
  uint32_t                            pinnedKey = 0xffffffffu;
  // 1-entry fast-path cache for sequential SharedEffect lookups & on-demand Node/Effect decoding
  const detail::CachedBlock*          lastEffBlk = nullptr;
  uint32_t                            lastEffLo  = 1u;
  uint32_t                            lastEffHi  = 0u;
  size_t                              lastEffIdx = 0;
  detail::Effect                      decodedEffect;
  detail::NodeRecord                  decodedNode;
  uint32_t                            decodedNodeBytes = 0;
  uint16_t                            decodedNodeSeg = 0;
  uint32_t                            decodedNodeId  = detail::NO_ID_U32;
  detail::HwVec<uint8_t>              inflateScratch;
  detail::HwVec<uint8_t>              blockReadScratch;
  static constexpr uint8_t            MAX_PINNED     = 16u;
  uint32_t                            pinnedKeys[MAX_PINNED] = {};
  uint8_t                             pinnedCount    = 0;

  // Single reusable non-overlapping scratch union (~10.5 KB, allocated once via Book::heap)
  // so ed25519Verify, inflateRaw, loadSegmentIndexInto, and compileShortCircuitProg stay < 1 KB stack.
  union WorkScratch {
    detail::Ed25519Scratch ed25519;
    detail::InflateScratch inflate;
    uint8_t                ioChunk[4096];
    struct ShortCircuit {
      struct ScNode {
        uint16_t byteOff;
        uint16_t byteLen;
        uint8_t  op;
        int16_t  left;
        int16_t  right;
        uint16_t cost;
      };
      struct Frame {
        int16_t  idx;
        uint8_t  phase;
        uint8_t  needBool;
        uint32_t patchOff;
      };
      ScNode  nodes[512];
      int16_t st[256];
      Frame   fstack[512];
    } sc;
  };
  WorkScratch*                        workScratch = nullptr;

  // Diagnostics
  HwDiagnostics diag{};

  ~Book();

  // Helpers
  uint16_t ownerSegment(uint8_t kind, uint32_t id) const;
  const detail::HandoffEntry* findHandoff(uint16_t fromSeg, uint16_t toSeg, uint8_t kind, uint32_t id) const;
  const detail::ApproachEntry* findApproach(uint32_t nodeId) const;
  const detail::SegmentDirEntry* findSegDir(uint16_t segId) const;
  const detail::AssetDirEntry* findAsset(HwAssetKind kind) const;

  HwStatus ensureSegmentActive(uint16_t segId);
  HwStatus preloadSegment(uint16_t segId);
  HwStatus loadBlock(uint16_t segId, uint16_t blockId, const detail::CachedBlock** outBlock);
  void     clearBlockCache();
  // For allocation boundaries that hold no cache-backed references (e.g. saves).
  void     reclaimForAllocation(uint32_t bytes) { evictIfNeeded(bytes); }

  HwStatus getNode(uint32_t nid, const detail::NodeRecord** outNode);
  HwStatus getSharedProg(uint32_t pid, detail::RawProgView* outProg, uint32_t* outBlockKey = nullptr);
  HwStatus getSharedEffect(uint32_t eid, const detail::Effect** outEffect);
  HwStatus getSharedEffectWhen(uint32_t eid, uint32_t* outWhen);
  HwStatus getDecodedLastEffect(const detail::Effect** outEffect);
  HwStatus getEffectBlock(uint32_t ebId, detail::IntSlice* outList);
  void     clearDecodedNode();
  HwStatus getM2Formula(uint32_t fcid, detail::RawProgView* outProg, uint32_t* outBlockKey = nullptr);
  void     pinBlockKey(uint32_t key) noexcept {
    if (pinnedCount < MAX_PINNED) pinnedKeys[pinnedCount++] = key;
  }
  void     unpinBlockKey() noexcept {
    if (pinnedCount > 0) --pinnedCount;
  }
  bool     isPinnedKey(uint32_t key) const noexcept {
    if (key == pinnedKey) return true;
    for (uint8_t i = 0; i < pinnedCount; ++i) {
      if (pinnedKeys[i] == key) return true;
    }
    return false;
  }
  HwStatus getSelector(uint32_t sid, const detail::Selector** outSel);
  HwStatus getText(uint32_t tid, const detail::HwStr** outText);
  HwStatus getTextWithMarks(uint32_t tid, const detail::HwStr** outText,
                            const detail::TextLexMark** outMarks, uint16_t* outMarkCount);
  HwStatus getSharedSpan(uint32_t spId, const detail::Span** outSpan);
  bool     isCompatDigest(const uint8_t d[32]) const noexcept;
  const detail::NodeLexEntry* findNodeLexTerms(uint32_t originNodeId) const noexcept;

 private:
  HwStatus loadSegmentIndexInto(uint16_t segId, detail::SegmentIndex& dst);
  void     evictIfNeeded(uint32_t incomingBytes);
  void     rebuildActiveBlockSlots();
};

}  // namespace hernesway

#endif  // HERNESWAY_INTERNAL_BOOK_HPP
