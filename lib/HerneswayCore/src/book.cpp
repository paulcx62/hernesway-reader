/**
 * @file book.cpp
 * @brief HWB2 v0.2 Book loader, Ed25519 + SHA-256 + per-block CRC-32 verifier,
 *        range-indexed Segment Index loader, and bounded LRU Block Cache.
 */
#include "book.hpp"
#include "crypto.hpp"

#include <algorithm>
#include <cstring>

namespace hernesway {

namespace {

static constexpr uint8_t HWB2_MAGIC[4] = {'H', 'W', 'B', '2'};
static constexpr uint8_t SIG_DOMAIN[17] = {
  'H','W','B','2','-','M','A','N','I','F','E','S','T','-','V','2','\0'
};

bool readExact(const HwPlatform& p, uint64_t offset, void* dst, size_t len) {
  if (!p.readBytes) return false;
  return p.readBytes(p.userData, offset, dst, len) == len;
}

template <typename T>
const T* bsearchRange(const detail::HwVec<detail::RangeEntry>& ranges, uint32_t id, uint16_t* outBlockId) {
  size_t lo = 0, hi = ranges.size();
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    const auto& r = ranges[mid];
    if (id < r.firstId) hi = mid;
    else if (id > r.lastId) lo = mid + 1;
    else {
      *outBlockId = r.blockId;
      return &r;
    }
  }
  return nullptr;
}

template <typename PairVec>
const typename PairVec::value_type::second_type* findSortedPair(const PairVec& vec, uint32_t id) {
  size_t lo = 0, hi = vec.size();
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (vec[mid].first < id) lo = mid + 1;
    else if (vec[mid].first > id) hi = mid;
    else return &vec[mid].second;
  }
  return nullptr;
}

// Load-time RPN -> short-circuit bytecode transform (pure function of .hwb block bytes;
// zero heap allocation; 100% bit-identical because every VM op is side-effect-free).
// Internal opcodes emitted: 19=AndJz(u16 skip), 20=OrJnz(u16 skip), 21=ToBool.
void compileShortCircuitProg(
    const uint8_t* raw,
    size_t rawLen,
    uint32_t instCnt,
    uint32_t persistentCount,
    Book::WorkScratch::ShortCircuit* sc,
    detail::HwVec<uint8_t>& out) {
  if (!sc || instCnt < 12u || instCnt > 512u || rawLen == 0) {
    out.insert(out.end(), raw, raw + rawLen);
    return;
  }
  using ScNode = Book::WorkScratch::ShortCircuit::ScNode;
  using Frame  = Book::WorkScratch::ShortCircuit::Frame;
  ScNode* nodes = sc->nodes;
  int16_t* st   = sc->st;
  uint32_t sp = 0;
  bool hasAndOr = false;

  detail::BinReader r{raw, rawLen, 0, false};
  for (uint32_t i = 0; i < instCnt; ++i) {
    size_t startPos = r.pos;
    uint8_t opByte = r.u8();
    detail::Op op = static_cast<detail::Op>(opByte);
    uint16_t selfCost = 1;
    if (op == detail::Op::Flag || op == detail::Op::Item) {
      r.varu();
    } else if (op == detail::Op::Counter) {
      uint32_t cid = r.varu();
      selfCost = (cid >= persistentCount) ? 40u : 2u;
    } else if (op == detail::Op::Constant) {
      r.vars();
    } else if (op == detail::Op::Once) {
      r.u8();
      r.varu();
    } else if (op == detail::Op::DayWindow || op == detail::Op::ClockWindow) {
      r.vars();
      r.vars();
    }
    if (r.err) { out.insert(out.end(), raw, raw + rawLen); return; }
    size_t endPos = r.pos;

    ScNode& nd = nodes[i];
    nd.byteOff = uint16_t(startPos);
    nd.byteLen = uint16_t(endPos - startPos);
    nd.op = opByte;
    nd.left = -1;
    nd.right = -1;
    nd.cost = selfCost;

    if (op == detail::Op::Not) {
      if (sp < 1) { out.insert(out.end(), raw, raw + rawLen); return; }
      nd.left = st[--sp];
      nd.cost = uint16_t(nodes[nd.left].cost + 1u);
      st[sp++] = int16_t(i);
    } else if (opByte >= uint8_t(detail::Op::Eq) && opByte <= uint8_t(detail::Op::Or)) {
      if (sp < 2) { out.insert(out.end(), raw, raw + rawLen); return; }
      if (op == detail::Op::And || op == detail::Op::Or) hasAndOr = true;
      nd.right = st[--sp];
      nd.left  = st[--sp];
      uint32_t c = uint32_t(nodes[nd.left].cost) + uint32_t(nodes[nd.right].cost) + 1u;
      nd.cost = uint16_t(c > 65000u ? 65000u : c);
      st[sp++] = int16_t(i);
    } else {
      if (sp >= 256u) { out.insert(out.end(), raw, raw + rawLen); return; }
      st[sp++] = int16_t(i);
    }
  }
  if (!hasAndOr || sp != 1 || r.pos != rawLen) {
    out.insert(out.end(), raw, raw + rawLen);
    return;
  }

  auto isAlreadyBool = [](uint8_t op) -> bool {
    return op == uint8_t(detail::Op::Flag) ||
           op == uint8_t(detail::Op::Once) ||
           (op >= uint8_t(detail::Op::Eq) && op <= uint8_t(detail::Op::ClockWindow));
  };

  size_t outStart = out.size();
  // Explicit iterative post-order / short-circuit emitter (no recursion stack risk!)
  // Opcodes: 19=AndJz8(u8), 20=OrJnz8(u8), 21=ToBool, 22=AndJz16(u16), 23=OrJnz16(u16)
  Frame* fstack = sc->fstack;
  uint32_t fsp = 0;
  fstack[fsp++] = {st[0], 0, 0, 0};

  while (fsp > 0) {
    Frame& f = fstack[fsp - 1];
    const ScNode& nd = nodes[f.idx];
    bool isAnd = (nd.op == uint8_t(detail::Op::And));
    bool isOr  = (nd.op == uint8_t(detail::Op::Or));

    if (isAnd || isOr) {
      int16_t first = nd.left;
      int16_t second = nd.right;
      if (nodes[second].cost < nodes[first].cost) { int16_t t = first; first = second; second = t; }
      if (f.phase == 0) {
        f.phase = 1;
        f.needBool = !isAlreadyBool(nodes[second].op) ? 1u : 0u;
        if (fsp >= 512u) { out.resize(outStart); out.insert(out.end(), raw, raw + rawLen); return; }
        fstack[fsp++] = {first, 0, 0, 0};
      } else if (f.phase == 1) {
        f.phase = 2;
        out.push_back(isAnd ? uint8_t(19) : uint8_t(20));
        f.patchOff = uint32_t(out.size());
        out.push_back(0);
        if (fsp >= 512u) { out.resize(outStart); out.insert(out.end(), raw, raw + rawLen); return; }
        fstack[fsp++] = {second, 0, 0, 0};
      } else {
        if (f.needBool) out.push_back(uint8_t(21)); // ToBool only when rhs isn't already 0/1
        size_t skip = out.size() - (size_t(f.patchOff) + 1u);
        if (skip <= 255u) {
          out[f.patchOff] = uint8_t(skip);
        } else if (skip <= 65535u) {
          // Upgrade 1-byte jump to 2-byte jump (rare: < 5% of branches)
          out[f.patchOff - 1u] = isAnd ? uint8_t(22) : uint8_t(23);
          out[f.patchOff] = uint8_t(skip & 0xffu);
          out.insert(out.begin() + ptrdiff_t(f.patchOff + 1u), uint8_t((skip >> 8) & 0xffu));
        } else {
          out.resize(outStart); out.insert(out.end(), raw, raw + rawLen); return;
        }
        --fsp;
      }
    } else if (nd.left >= 0 && nd.right >= 0) {
      if (f.phase == 0) {
        f.phase = 1;
        if (fsp >= 512u) { out.resize(outStart); out.insert(out.end(), raw, raw + rawLen); return; }
        fstack[fsp++] = {nd.left, 0, 0, 0};
      } else if (f.phase == 1) {
        f.phase = 2;
        if (fsp >= 512u) { out.resize(outStart); out.insert(out.end(), raw, raw + rawLen); return; }
        fstack[fsp++] = {nd.right, 0, 0, 0};
      } else {
        out.push_back(nd.op);
        --fsp;
      }
    } else if (nd.left >= 0) {
      if (f.phase == 0) {
        f.phase = 1;
        if (fsp >= 512u) { out.resize(outStart); out.insert(out.end(), raw, raw + rawLen); return; }
        fstack[fsp++] = {nd.left, 0, 0, 0};
      } else {
        out.push_back(nd.op);
        --fsp;
      }
    } else {
      out.insert(out.end(), raw + nd.byteOff, raw + nd.byteOff + nd.byteLen);
      --fsp;
    }
  }
}

}  // namespace

/* ========================================================================= *
 *  Book Lookup Helpers                                                      *
 * ========================================================================= */

Book::~Book() {
  clearBlockCache();
  if (workScratch) {
    detail::hwDelete(&heap, workScratch);
    workScratch = nullptr;
  }
}

void Book::clearDecodedNode() {
  detail::HeapScope scope(&heap);
  decodedNode = detail::NodeRecord{};
  decodedNodeBytes = 0;
  decodedNodeSeg = 0;
  decodedNodeId = detail::NO_ID_U32;
}

void Book::clearBlockCache() {
  detail::HeapScope scope(&heap);
  for (detail::CachedBlock* cb : blockCache) {
    detail::hwDelete(&heap, cb);
  }
  blockCache.clear();
  cacheBytesUsed = 0;
  pinnedKey = 0xffffffffu;
  pinnedCount = 0;
  lastEffBlk = nullptr;
  lastEffLo = 1u;
  lastEffHi = 0u;
  lastEffIdx = 0;
  clearDecodedNode();
  for (int16_t& slot : activeBlockSlot) slot = -1;
}

void Book::rebuildActiveBlockSlots() {
  detail::HeapScope scope(&heap);
  activeBlockSlot.assign(activeSeg.blocks.size(), int16_t(-1));
  for (size_t i = 0; i < blockCache.size(); ++i) {
    if (blockCache[i]->segId == activeSeg.segId && blockCache[i]->blockId < activeBlockSlot.size()) {
      activeBlockSlot[blockCache[i]->blockId] = int16_t(i);
    }
  }
}

uint16_t Book::ownerSegment(uint8_t kind, uint32_t id) const {
  if (kind == 0) return (id < nodeSegMap.size()) ? uint16_t(nodeSegMap[id]) : 0;
  if (kind == 1) return (id < selectorSegMap.size()) ? uint16_t(selectorSegMap[id]) : 0;
  return 0;
}

const detail::HandoffEntry* Book::findHandoff(uint16_t fromSeg, uint16_t toSeg, uint8_t kind, uint32_t id) const {
  for (const auto& h : handoffs) {
    if (h.fromSeg == fromSeg && h.toSeg == toSeg && h.targetKind == kind && h.targetId == id) return &h;
  }
  return nullptr;
}

const detail::ApproachEntry* Book::findApproach(uint32_t nodeId) const {
  for (const auto& a : approaches) {
    if (a.nodeId == nodeId) return &a;
  }
  return nullptr;
}

const detail::SegmentDirEntry* Book::findSegDir(uint16_t segId) const {
  for (const auto& s : segments) {
    if (s.segId == segId) return &s;
  }
  return nullptr;
}

const detail::AssetDirEntry* Book::findAsset(HwAssetKind kind) const {
  for (const auto& a : assets) {
    if (a.kind == kind) return &a;
  }
  return nullptr;
}

/* ========================================================================= *
 *  Segment Index Loading & Preloading                                       *
 * ========================================================================= */

HwStatus Book::loadSegmentIndexInto(uint16_t segId, detail::SegmentIndex& dst) {
  const auto* dir = findSegDir(segId);
  if (!dir) return HwStatus::ErrInvalidArg;
  if (dir->indexRawLen > config.maxSegmentIndexBytes) return HwStatus::ErrBudgetExceeded;

  // Optional whole-segment SHA-256 verification on segment load
  if (config.verifySegmentChecksums) {
    detail::Sha256 sha;
    sha.init();
    uint8_t* chunk = workScratch->ioChunk;
    uint64_t rem = dir->packedLen;
    uint64_t off = dir->fileOffset;
    while (rem > 0) {
      size_t n = rem > sizeof(workScratch->ioChunk) ? sizeof(workScratch->ioChunk) : size_t(rem);
      if (!readExact(platform, off, chunk, n)) return HwStatus::ErrIo;
      sha.update(chunk, n);
      off += n;
      rem -= n;
    }
    uint8_t got[32];
    sha.finish(got);
    if (std::memcmp(got, dir->sha256, 32) != 0) return HwStatus::ErrBadChecksum;
  }

  // Read 48-byte segment header
  uint8_t shdr[48];
  if (!readExact(platform, dir->fileOffset, shdr, 48)) return HwStatus::ErrIo;
  detail::BinReader sr{shdr, 48, 0, false};
  uint16_t hdrSegId = sr.u16();
  sr.u16(); // flags
  sr.u32(); // nodeCount
  uint32_t blockCount = sr.u32();
  uint32_t blockDirOffset = sr.u32();
  uint32_t indexOffset = sr.u32();
  uint32_t indexPackedLen = sr.u32();
  uint32_t indexRawLen = sr.u32();
  uint32_t maxBlockRawBytes = sr.u32();
  uint32_t indexCrc = sr.u32();
  uint32_t baseChoiceCount = sr.u32();
  if (hdrSegId != segId || sr.err) return HwStatus::ErrCorruptHeader;
  if (48u + blockCount * 16u + indexRawLen > config.maxSegmentIndexBytes) return HwStatus::ErrBudgetExceeded;

  // Read Block Directory (16 bytes/block w/ CRC-32 per Amendment A2)
  detail::HeapScope scope(&heap);
  detail::HwVec<uint8_t> bdirBuf(size_t(blockCount) * 16u);
  if (!readExact(platform, dir->fileOffset + blockDirOffset, bdirBuf.data(), bdirBuf.size())) return HwStatus::ErrIo;

  dst.reset();
  dst.segId = segId;
  dst.baseChoiceCount = baseChoiceCount;
  dst.maxBlockRawBytes = maxBlockRawBytes;
  dst.indexRawBytes = 48u + blockCount * 16u + indexRawLen;
  dst.blocks.resize(blockCount);
  detail::BinReader br{bdirBuf.data(), bdirBuf.size(), 0, false};
  for (uint32_t i = 0; i < blockCount; ++i) {
    auto& b = dst.blocks[i];
    b.offset = br.u32();
    uint32_t pk = br.u32();
    b.packedLen = pk & 0x00ffffffu;
    uint8_t kb = uint8_t((pk >> 24) & 0xffu);
    b.isRaw = (kb & detail::BLOCK_FLAG_RAW) != 0;
    b.kind = kb & 0x7fu;
    b.rawLen = br.u32();
    b.packedCrc32 = br.u32();
  }

  // Read & verify compressed index payload
  detail::HwVec<uint8_t> idxPacked(indexPackedLen);
  if (!readExact(platform, dir->fileOffset + indexOffset, idxPacked.data(), indexPackedLen)) return HwStatus::ErrIo;
  if (detail::crc32(idxPacked.data(), indexPackedLen) != indexCrc) return HwStatus::ErrBadChecksum;

  detail::HwVec<uint8_t> idxRaw(indexRawLen);
  size_t written = 0;
  if (!detail::inflateRaw(idxPacked.data(), indexPackedLen, idxRaw.data(), indexRawLen, &written, &workScratch->inflate) || written != indexRawLen) {
    return HwStatus::ErrDecompress;
  }
  idxPacked.clear();
  idxPacked.shrink_to_fit();

  detail::BinReader ir{idxRaw.data(), idxRaw.size(), 0, false};
  uint32_t nNodes = ir.u32();
  if (!ir.checkCount(nNodes, 6u, 1048576u)) return HwStatus::ErrCorruptHeader;
  dst.nodeToBlock.resize(nNodes);
  for (uint32_t i = 0; i < nNodes && !ir.err; ++i) {
    dst.nodeToBlock[i].first = ir.u32();
    dst.nodeToBlock[i].second = ir.u16();
  }
  for (int r = 0; r < 7; ++r) {
    uint16_t cnt = ir.u16();
    if (!ir.checkCount(cnt, 10u, 65535u)) return HwStatus::ErrCorruptHeader;
    dst.ranges[r].resize(cnt);
    for (uint16_t i = 0; i < cnt && !ir.err; ++i) {
      dst.ranges[r][i].firstId = ir.u32();
      dst.ranges[r][i].lastId = ir.u32();
      dst.ranges[r][i].blockId = ir.u16();
    }
  }

  // (1) M1 observations (pre-compiled sourceId sets — zero regex!)
  uint16_t m1Count = ir.u16();
  if (!ir.checkCount(m1Count, 10u, 65535u)) return HwStatus::ErrCorruptHeader;
  dst.m1Obs.resize(m1Count);
  for (uint16_t i = 0; i < m1Count && !ir.err; ++i) {
    auto& o = dst.m1Obs[i];
    o.reg = ir.u32();
    o.prevReg = ir.u32();
    o.dayMode = ir.u8() != 0;
    o.contextProg = ir.u32();
    uint16_t ms = ir.u16();
    o.matchedSources.resize(ms);
    for (uint16_t k = 0; k < ms; ++k) o.matchedSources[k] = ir.u16();
  }

  // (2) M4 native tables
  dst.hasM4 = ir.u8() != 0;
  if (dst.hasM4) {
    dst.m4StagedReadyId = ir.u32();
    dst.m4StagedVisCountId = ir.u32();
    dst.m4StagedPullChoiceId = ir.u32();
    dst.m4StagedPullKindId = ir.u32();
    dst.m4FutureHereId = ir.u32();
    dst.m4HomePullLabelSpanId = ir.u32();
    dst.m4HomePullLabelSpan = detail::readSpan(ir);
    uint16_t duskCnt = ir.u16();
    dst.m4DuskBandTextIds.resize(duskCnt);
    for (uint16_t i = 0; i < duskCnt; ++i) dst.m4DuskBandTextIds[i] = ir.u32();
    uint16_t spCnt = ir.u16();
    dst.m4SharedPrefixEffects.resize(spCnt);
    for (uint16_t i = 0; i < spCnt; ++i) dst.m4SharedPrefixEffects[i] = ir.i32();
    uint16_t sfCnt = ir.u16();
    dst.m4SegFutureEffects.resize(sfCnt);
    for (uint16_t i = 0; i < sfCnt; ++i) dst.m4SegFutureEffects[i] = ir.i32();

    uint16_t scCnt = ir.u16();
    dst.m4Schedules.resize(scCnt);
    for (uint16_t i = 0; i < scCnt; ++i) {
      auto& s = dst.m4Schedules[i];
      s.placeId = ir.u16();
      s.kindMask = ir.u8();
      uint16_t clCnt = ir.u16();
      s.gateClauses.resize(clCnt);
      for (uint16_t k = 0; k < clCnt; ++k) s.gateClauses[k] = ir.u32();
      uint16_t ptCnt = ir.u16();
      s.points.resize(ptCnt);
      for (uint16_t k = 0; k < ptCnt; ++k) s.points[k] = ir.u16();
    }

    uint16_t legCnt = ir.u16();
    dst.m4Legs.resize(legCnt);
    for (uint16_t i = 0; i < legCnt; ++i) {
      dst.m4Legs[i].toPlace = ir.u16();
      dst.m4Legs[i].fromPlace = ir.u16();
      dst.m4Legs[i].nextPlace = ir.u16();
      dst.m4Legs[i].minutes = ir.u16();
    }

    uint16_t ucCnt = ir.u16();
    dst.m4UnseenClauses.resize(ucCnt);
    for (uint16_t i = 0; i < ucCnt; ++i) {
      uint16_t cLen = ir.u16();
      dst.m4UnseenClauses[i].resize(cLen);
      for (uint16_t k = 0; k < cLen; ++k) dst.m4UnseenClauses[i][k] = ir.u32();
    }

    uint16_t ndCnt = ir.u16();
    dst.m4S2Nudges.resize(ndCnt);
    for (uint16_t i = 0; i < ndCnt; ++i) {
      dst.m4S2Nudges[i].first = ir.u32();
      dst.m4S2Nudges[i].second = ir.u16();
    }

    uint16_t twCnt = ir.u16();
    for (uint16_t i = 0; i < twCnt; ++i) {
      uint16_t tp = ir.u16();
      uint16_t dp = ir.u16();
      uint32_t pid = ir.u32();
      dst.m4S2Toward[(uint32_t(tp) << 16) | dp] = pid;
    }
  }

  // (3) M5 templates
  uint16_t m5Cnt = ir.u16();
  for (uint16_t i = 0; i < m5Cnt && !ir.err; ++i) {
    detail::M5TemplateEntry t;
    t.tid = ir.u16();
    t.source = ir.u16();
    t.destination = ir.u16();
    t.group = ir.u16();
    t.order = ir.i16();
    t.available = ir.u32();
    t.target = detail::readTarget(ir);
    if (ir.u8() != 0) {
      t.m4.present = true;
      t.m4.oldOrigCid = ir.i32();
      t.m4.directKind = ir.i16();
      t.m4.soleKind = ir.i16();
      t.m4.flags = ir.u8();
      t.m4.destPlaceId = ir.i16();
      t.m4.unseenScopeId = ir.u16();
    }
    uint16_t lLen = ir.u16();
    t.labelSpans.reserve(lLen);
    for (uint16_t k = 0; k < lLen; ++k) {
      uint32_t spId = ir.u32();
      t.labelSpans.push_back({spId, detail::readSpan(ir)});
    }
    uint16_t eLen = ir.u16();
    t.effects.resize(eLen);
    for (uint16_t k = 0; k < eLen; ++k) t.effects[k] = ir.i32();
    dst.m5Templates[t.tid] = std::move(t);
  }

  // (4) Journal spans
  uint16_t jSpCnt = ir.u16();
  for (uint16_t i = 0; i < jSpCnt && !ir.err; ++i) {
    uint32_t spId = ir.u32();
    dst.journalSpans[spId] = detail::readSpan(ir);
  }

  if (ir.err) return HwStatus::ErrCorruptHeader;

  if (inflateScratch.size() < maxBlockRawBytes) inflateScratch.resize(maxBlockRawBytes);
  uint32_t maxPacked = 0;
  for (const auto& b : dst.blocks) if (b.packedLen > maxPacked) maxPacked = b.packedLen;
  if (blockReadScratch.size() < maxPacked) blockReadScratch.resize(maxPacked);
  return HwStatus::Ok;
}

HwStatus Book::ensureSegmentActive(uint16_t segId) {
  if (hasActiveSeg && activeSeg.segId == segId) return HwStatus::Ok;
  detail::HeapScope scope(&heap);
  // Drop old segment's cached blocks before activating new segment so old & new never stack in RAM!
  clearBlockCache();
  if (hasPreloadedSeg && preloadedSeg.segId == segId) {
    activeSeg.reset();
    activeSeg = std::move(preloadedSeg);
    preloadedSeg.reset();
    hasPreloadedSeg = false;
    hasActiveSeg = true;
  } else {
    activeSeg.reset();
    HwStatus st = loadSegmentIndexInto(segId, activeSeg);
    if (st != HwStatus::Ok) return st;
    hasActiveSeg = true;
  }
  clearDecodedNode();
  rebuildActiveBlockSlots();
  if (config.enableDiagnostics) {
    diag.activeSegIndexBytes = activeSeg.indexRawBytes;
    diag.cacheBytesUsed = cacheBytesUsed;
    uint32_t peakNow = heap.peakBytes > 0 ? uint32_t(heap.peakBytes) : 0u;
    if (peakNow > diag.peakArenaBytes) diag.peakArenaBytes = peakNow;
  }
  return HwStatus::Ok;
}

HwStatus Book::preloadSegment(uint16_t segId) {
  if (hasActiveSeg && activeSeg.segId == segId) return HwStatus::Ok;
  if (hasPreloadedSeg && preloadedSeg.segId == segId) return HwStatus::Ok;
  detail::HeapScope scope(&heap);
  preloadedSeg.reset();
  hasPreloadedSeg = false;
  // Evict only enough older cached blocks to make headroom for the preloaded segment index
  // (without wiping the entire block cache to 0 or clearing decodedNode).
  // The 2x multiplier accounts for decoded STL vector/map overhead relative to raw index bytes.
  static constexpr uint32_t PRELOAD_INDEX_HEADROOM_MULT = 2u;
  const auto* dir = findSegDir(segId);
  uint32_t needBytes = dir ? (dir->indexRawLen * PRELOAD_INDEX_HEADROOM_MULT) : config.blockCacheBytes;
  if (needBytes > config.blockCacheBytes) needBytes = config.blockCacheBytes;
  evictIfNeeded(needBytes);
  HwStatus st = loadSegmentIndexInto(segId, preloadedSeg);
  if (st != HwStatus::Ok) return st;
  hasPreloadedSeg = true;
  if (config.enableDiagnostics) {
    diag.cacheBytesUsed = cacheBytesUsed;
    uint32_t peakNow = heap.peakBytes > 0 ? uint32_t(heap.peakBytes) : 0u;
    if (peakNow > diag.peakArenaBytes) diag.peakArenaBytes = peakNow;
  }
  return HwStatus::Ok;
}

/* ========================================================================= *
 *  LRU Block Cache (with Per-Block CRC-32 Check per Amendment A2)           *
 * ========================================================================= */

void Book::evictIfNeeded(uint32_t incomingBytes) {
  detail::HeapScope scope(&heap);
  // Keep total Core heap strictly <= blockCacheBytes + 1 MB (2.00 MB at 1 MB cache),
  // reserving 180 KB headroom for transient Reading / turnBackCache / restore / WorkScratch allocations.
  const int64_t totalHeapCap = int64_t(config.blockCacheBytes) + (1024LL * 1024LL) - 184320LL;
  while ((cacheBytesUsed + incomingBytes + decodedNodeBytes > config.blockCacheBytes ||
          heap.liveBytes + int64_t(incomingBytes) > totalHeapCap) &&
         !blockCache.empty()) {
    size_t victim = SIZE_MAX;
    uint64_t bestScore = UINT64_MAX;
    for (size_t i = 0; i < blockCache.size(); ++i) {
      const detail::CachedBlock* cb = blockCache[i];
      uint32_t key = (uint32_t(cb->segId) << 16) | cb->blockId;
      if (isPinnedKey(key)) continue;
      // Gentle bias: prefer evicting older Node/Text blocks before hot SharedProg/M2Formula blocks
      bool isProg = (cb->kind == detail::BlockKind::SharedProg ||
                     cb->kind == detail::BlockKind::M2Formula);
      uint64_t score = cb->lruTick + (isProg ? 256ULL : 0ULL);
      if (score < bestScore) {
        bestScore = score;
        victim = i;
      }
    }
    if (victim == SIZE_MAX) break;
    detail::CachedBlock* vic = blockCache[victim];
    if (vic == lastEffBlk) { lastEffBlk = nullptr; lastEffLo = 1u; lastEffHi = 0u; }
    if (vic->segId == activeSeg.segId && vic->blockId < activeBlockSlot.size()) {
      activeBlockSlot[vic->blockId] = -1;
    }
    cacheBytesUsed = (cacheBytesUsed >= vic->heapBytes) ? (cacheBytesUsed - vic->heapBytes) : 0;
    detail::hwDelete(&heap, vic);
    size_t lastIdx = blockCache.size() - 1;
    if (victim != lastIdx) {
      detail::CachedBlock* moved = blockCache[lastIdx];
      blockCache[victim] = moved;
      if (moved->segId == activeSeg.segId && moved->blockId < activeBlockSlot.size()) {
        activeBlockSlot[moved->blockId] = int16_t(victim);
      }
    }
    blockCache.pop_back();
  }
}

HwStatus Book::loadBlock(uint16_t segId, uint16_t blockId, const detail::CachedBlock** outBlock) {
  // O(1) cache hit check via activeBlockSlot
  if (hasActiveSeg && activeSeg.segId == segId && blockId < activeBlockSlot.size()) {
    int16_t slot = activeBlockSlot[blockId];
    if (slot >= 0) {
      detail::CachedBlock* cb = blockCache[size_t(slot)];
      cb->lruTick = ++lruClock;
      if (config.enableDiagnostics) diag.cacheHits++;
      *outBlock = cb;
      return HwStatus::Ok;
    }
  }

  if (config.enableDiagnostics) diag.cacheMisses++;

  const auto* dir = findSegDir(segId);
  if (!dir || !hasActiveSeg || activeSeg.segId != segId || blockId >= activeSeg.blocks.size()) {
    return HwStatus::ErrInvalidArg;
  }
  const auto& bdir = activeSeg.blocks[blockId];

  detail::HeapScope scope(&heap);

  // Read packed bytes into reusable scratch buffer (0 allocs!)
  if (blockReadScratch.size() < bdir.packedLen) blockReadScratch.resize(bdir.packedLen);
  if (!readExact(platform, dir->fileOffset + bdir.offset, blockReadScratch.data(), bdir.packedLen)) {
    return HwStatus::ErrIo;
  }
  if (config.enableDiagnostics) {
    diag.totalBlockReads++;
    diag.totalBytesRead += bdir.packedLen;
    diag.lastTurnBlockReads++;
    diag.lastTurnBytesRead += bdir.packedLen;
  }

  // Amendment A2: verify per-block CRC-32 on EVERY block read!
  if (detail::crc32(blockReadScratch.data(), bdir.packedLen) != bdir.packedCrc32) {
    return HwStatus::ErrBadChecksum;
  }

  // Inflate (or read directly if raw)
  const uint8_t* rawPtr = nullptr;
  if (bdir.isRaw) {
    if (bdir.packedLen != bdir.rawLen) return HwStatus::ErrDecompress;
    rawPtr = blockReadScratch.data();
  } else {
    if (inflateScratch.size() < bdir.rawLen) inflateScratch.resize(bdir.rawLen);
    size_t written = 0;
    if (!detail::inflateRaw(blockReadScratch.data(), bdir.packedLen, inflateScratch.data(), bdir.rawLen, &written, &workScratch->inflate) ||
        written != bdir.rawLen) {
      return HwStatus::ErrDecompress;
    }
    rawPtr = inflateScratch.data();
  }

  // Pre-evict estimated decoded block size before decoding so transient peak stays strictly bounded
  uint32_t estDecoded = (bdir.kind == uint8_t(detail::BlockKind::Selector) ||
                         bdir.kind == uint8_t(detail::BlockKind::SharedSpan))
                            ? (bdir.rawLen * 2u)
                            : (bdir.rawLen + (bdir.rawLen >> 2));
  if (estDecoded > config.blockCacheBytes) estDecoded = config.blockCacheBytes;
  evictIfNeeded(estDecoded);

  // Decode block payload and measure EXACT actual heapBytes allocated!
  int64_t heapBefore = heap.liveBytes;
  detail::CachedBlock* cb = detail::hwNew<detail::CachedBlock>(&heap);
  cb->segId = segId;
  cb->blockId = blockId;
  cb->kind = static_cast<detail::BlockKind>(bdir.kind);
  cb->rawBytes = bdir.rawLen;
  cb->lruTick = ++lruClock;

  detail::BinReader r{rawPtr, bdir.rawLen, 0, false};
  uint16_t count = r.u16();
  if (!r.checkCount(count, 1u, 65535u)) {
    detail::hwDelete(&heap, cb);
    return HwStatus::ErrCorruptHeader;
  }
  switch (cb->kind) {
    case detail::BlockKind::Node: {
      cb->progIds.reserve(count);
      cb->progOffsets.reserve(size_t(count) + 1u);
      size_t payloadStart = r.pos;
      cb->rawProgBytes.assign(rawPtr + payloadStart, rawPtr + bdir.rawLen);
      cb->progOffsets.push_back(0);
      for (uint16_t i = 0; i < count && !r.err; ++i) {
        uint32_t nid = detail::skipNodeRecord(r);
        cb->progIds.push_back(nid);
        cb->progOffsets.push_back(uint32_t(r.pos - payloadStart));
      }
      break;
    }
    case detail::BlockKind::SharedProg: {
      cb->progIds.reserve(count);
      cb->progOffsets.reserve(size_t(count) + 1u);
      cb->progInstCounts.reserve(count);
      cb->rawProgBytes.reserve(bdir.rawLen + (bdir.rawLen >> 2));
      cb->progOffsets.push_back(0);
      for (uint16_t i = 0; i < count && !r.err; ++i) {
        cb->progIds.push_back(r.varu());
        uint32_t instCnt = r.varu();
        size_t startPos = r.pos;
        for (uint32_t k = 0; k < instCnt && !r.err; ++k) {
          detail::Op op = static_cast<detail::Op>(r.u8());
          if (op == detail::Op::Flag || op == detail::Op::Counter || op == detail::Op::Item) {
            r.varu();
          } else if (op == detail::Op::Constant) {
            r.vars();
          } else if (op == detail::Op::Once) {
            r.u8();
            r.varu();
          } else if (op == detail::Op::DayWindow || op == detail::Op::ClockWindow) {
            r.vars();
            r.vars();
          }
        }
        size_t endPos = r.pos;
        compileShortCircuitProg(rawPtr + startPos, endPos - startPos, instCnt, persistentCount, &workScratch->sc, cb->rawProgBytes);
        cb->progInstCounts.push_back(uint16_t(instCnt));
        cb->progOffsets.push_back(uint32_t(cb->rawProgBytes.size()));
      }
      break;
    }
    case detail::BlockKind::SharedEffect: {
      cb->progIds.reserve(count);
      cb->progOffsets.reserve(size_t(count) + 1u);
      cb->effWhens.reserve(count);
      size_t payloadStart = r.pos;
      cb->rawProgBytes.assign(rawPtr + payloadStart, rawPtr + bdir.rawLen);
      cb->progOffsets.push_back(0);
      for (uint16_t i = 0; i < count && !r.err; ++i) {
        uint32_t eid = r.varu();
        size_t effStart = r.pos - payloadStart;
        detail::Effect ef = detail::readEffect(r);
        cb->progIds.push_back(eid);
        cb->effWhens.push_back(ef.when);
        cb->progOffsets.back() = uint32_t(effStart);
        cb->progOffsets.push_back(uint32_t(r.pos - payloadStart));
      }
      break;
    }
    case detail::BlockKind::EffectBlock:
      cb->ebIds.reserve(count);
      cb->ebOffsets.reserve(size_t(count) + 1u);
      cb->flatEffIds.reserve(bdir.rawLen / 4u);
      cb->ebOffsets.push_back(0);
      for (uint16_t i = 0; i < count && !r.err; ++i) {
        cb->ebIds.push_back(r.varu());
        uint32_t n = r.varu();
        size_t base = cb->flatEffIds.size();
        cb->flatEffIds.resize(base + n);
        for (uint32_t k = 0; k < n; ++k) cb->flatEffIds[base + k] = r.vars();
        cb->ebOffsets.push_back(uint32_t(cb->flatEffIds.size()));
      }
      break;
    case detail::BlockKind::M2Formula: {
      cb->progIds.reserve(count);
      cb->progOffsets.reserve(size_t(count) + 1u);
      cb->progInstCounts.reserve(count);
      cb->rawProgBytes.reserve(bdir.rawLen);
      cb->progOffsets.push_back(0);
      for (uint16_t i = 0; i < count && !r.err; ++i) {
        cb->progIds.push_back(r.varu());
        r.varu(); // fpid (unused at runtime; keyed by fcid)
        uint32_t instCnt = r.varu();
        size_t startPos = r.pos;
        for (uint32_t k = 0; k < instCnt && !r.err; ++k) {
          detail::Op op = static_cast<detail::Op>(r.u8());
          if (op == detail::Op::Flag || op == detail::Op::Counter || op == detail::Op::Item) {
            r.varu();
          } else if (op == detail::Op::Constant) {
            r.vars();
          } else if (op == detail::Op::Once) {
            r.u8();
            r.varu();
          } else if (op == detail::Op::DayWindow || op == detail::Op::ClockWindow) {
            r.vars();
            r.vars();
          }
        }
        size_t endPos = r.pos;
        compileShortCircuitProg(rawPtr + startPos, endPos - startPos, instCnt, persistentCount, &workScratch->sc, cb->rawProgBytes);
        cb->progInstCounts.push_back(uint16_t(instCnt));
        cb->progOffsets.push_back(uint32_t(cb->rawProgBytes.size()));
      }
      break;
    }
    case detail::BlockKind::Selector:
      cb->selectors.reserve(count);
      for (uint16_t i = 0; i < count && !r.err; ++i) cb->selectors.push_back(detail::readSelector(r));
      break;
    case detail::BlockKind::Text:
      cb->texts.reserve(count);
      if (formatMinor >= 3) {
        cb->textMarkOffsets.reserve(size_t(count) + 1u);
        cb->textMarkOffsets.push_back(0);
      }
      for (uint16_t i = 0; i < count && !r.err; ++i) {
        uint32_t tid = r.varu();
        cb->texts.push_back({tid, r.str32()});
        if (formatMinor >= 3) {
          uint16_t mCnt = r.u16();
          if (!r.checkCount(mCnt, 6u, HW_SAVE_MAX_PAGE_LEX_MARKS)) break;
          for (uint16_t m = 0; m < mCnt && !r.err; ++m) {
            detail::TextLexMark tm;
            tm.termId = r.u16();
            tm.startByte = r.u16();
            tm.byteLen = r.u16();
            cb->flatTextMarks.push_back(tm);
          }
          cb->textMarkOffsets.push_back(uint32_t(cb->flatTextMarks.size()));
        }
      }
      break;
    case detail::BlockKind::SharedSpan:
      cb->spans.reserve(count);
      for (uint16_t i = 0; i < count && !r.err; ++i) {
        uint32_t spId = r.varu();
        cb->spans.push_back({spId, detail::readSpan(r)});
      }
      break;
  }
  if (r.err) {
    detail::hwDelete(&heap, cb);
    return HwStatus::ErrCorruptHeader;
  }

  int64_t heapDelta = heap.liveBytes - heapBefore;
  cb->heapBytes = heapDelta > 0 ? uint32_t(heapDelta) : cb->rawBytes;

  evictIfNeeded(cb->heapBytes);
  cacheBytesUsed += cb->heapBytes;
  size_t newSlot = blockCache.size();
  blockCache.push_back(cb);
  if (blockId < activeBlockSlot.size()) activeBlockSlot[blockId] = int16_t(newSlot);

  if (config.enableDiagnostics) {
    diag.cacheBytesUsed = cacheBytesUsed;
    uint32_t peakNow = heap.peakBytes > 0 ? uint32_t(heap.peakBytes) : 0u;
    if (peakNow > diag.peakArenaBytes) diag.peakArenaBytes = peakNow;
  }
  *outBlock = cb;
  return HwStatus::Ok;
}

/* ========================================================================= *
 *  Typed Demand-Paged Lookups                                               *
 * ========================================================================= */

HwStatus Book::getNode(uint32_t nid, const detail::NodeRecord** outNode) {
  if (hasActiveSeg && decodedNodeSeg == activeSeg.segId && decodedNodeId == nid) {
    *outNode = &decodedNode;
    return HwStatus::Ok;
  }
  const uint16_t* bidPtr = findSortedPair(activeSeg.nodeToBlock, nid);
  if (!bidPtr) return HwStatus::ErrInvalidArg;
  const detail::CachedBlock* blk = nullptr;
  HwStatus st = loadBlock(activeSeg.segId, *bidPtr, &blk);
  if (st != HwStatus::Ok) return st;
  const auto& ids = blk->progIds;
  size_t idx = ids.size();
  for (size_t i = 0; i < ids.size(); ++i) {
    if (ids[i] == nid) { idx = i; break; }
  }
  if (idx == ids.size()) return HwStatus::ErrInternal;
  uint32_t off0 = blk->progOffsets[idx];
  uint32_t off1 = blk->progOffsets[idx + 1u];
  // Copy raw node bytes to local vector BEFORE pre-evicting so blk can safely be evicted if needed
  detail::HeapScope scope(&heap);
  decodedNode = detail::NodeRecord{};
  decodedNodeBytes = 0;
  uint32_t rawNodeLen = off1 - off0;
  uint32_t estNodeHeap = rawNodeLen * 5u;
  if (estNodeHeap > config.blockCacheBytes) estNodeHeap = config.blockCacheBytes;
  pinnedKey = (uint32_t(activeSeg.segId) << 16) | *bidPtr;
  evictIfNeeded(estNodeHeap);
  int64_t hb0 = heap.liveBytes;
  detail::BinReader nr{blk->rawProgBytes.data() + off0, rawNodeLen, 0, false};
  decodedNode = detail::readNodeRecord(nr);
  pinnedKey = 0xffffffffu;
  int64_t hb1 = heap.liveBytes;
  decodedNodeBytes = (hb1 > hb0) ? uint32_t(hb1 - hb0) : 0u;
  if (nr.err) return HwStatus::ErrCorruptHeader;
  evictIfNeeded(0);
  decodedNodeSeg = activeSeg.segId;
  decodedNodeId = nid;
  *outNode = &decodedNode;
  return HwStatus::Ok;
}

HwStatus Book::getSharedProg(uint32_t pid, detail::RawProgView* outProg, uint32_t* outBlockKey) {
  uint16_t bid = 0;
  if (!bsearchRange<detail::RangeEntry>(activeSeg.ranges[0], pid, &bid)) return HwStatus::ErrInvalidArg;
  const detail::CachedBlock* blk = nullptr;
  HwStatus st = loadBlock(activeSeg.segId, bid, &blk);
  if (st != HwStatus::Ok) return st;
  auto it = std::lower_bound(blk->progIds.begin(), blk->progIds.end(), pid);
  if (it == blk->progIds.end() || *it != pid) return HwStatus::ErrInternal;
  size_t idx = size_t(it - blk->progIds.begin());
  uint32_t off = blk->progOffsets[idx];
  uint32_t end = blk->progOffsets[idx + 1];
  outProg->data = blk->rawProgBytes.data() + off;
  outProg->byteLen = end - off;
  outProg->instCnt = blk->progInstCounts[idx];
  if (outBlockKey) *outBlockKey = (uint32_t(activeSeg.segId) << 16) | bid;
  return HwStatus::Ok;
}

HwStatus Book::getSharedEffectWhen(uint32_t eid, uint32_t* outWhen) {
  if (lastEffBlk && eid >= lastEffLo && eid <= lastEffHi) {
    const auto& ids = lastEffBlk->progIds;
    if (lastEffIdx + 1 < ids.size() && ids[lastEffIdx + 1] == eid) {
      lastEffIdx++;
      *outWhen = lastEffBlk->effWhens[lastEffIdx];
      return HwStatus::Ok;
    }
    if (lastEffIdx < ids.size() && ids[lastEffIdx] == eid) {
      *outWhen = lastEffBlk->effWhens[lastEffIdx];
      return HwStatus::Ok;
    }
    auto it = std::lower_bound(ids.begin(), ids.end(), eid);
    if (it != ids.end() && *it == eid) {
      lastEffIdx = size_t(it - ids.begin());
      *outWhen = lastEffBlk->effWhens[lastEffIdx];
      return HwStatus::Ok;
    }
    return HwStatus::ErrInternal;
  }
  uint16_t bid = 0;
  if (!bsearchRange<detail::RangeEntry>(activeSeg.ranges[1], eid, &bid)) return HwStatus::ErrInvalidArg;
  const detail::CachedBlock* blk = nullptr;
  HwStatus st = loadBlock(activeSeg.segId, bid, &blk);
  if (st != HwStatus::Ok) return st;
  const auto& ids = blk->progIds;
  if (!ids.empty()) {
    lastEffBlk = blk;
    lastEffLo = ids.front();
    lastEffHi = ids.back();
  }
  auto it = std::lower_bound(ids.begin(), ids.end(), eid);
  if (it == ids.end() || *it != eid) return HwStatus::ErrInternal;
  lastEffIdx = size_t(it - ids.begin());
  *outWhen = blk->effWhens[lastEffIdx];
  return HwStatus::Ok;
}

HwStatus Book::getDecodedLastEffect(const detail::Effect** outEffect) {
  if (!lastEffBlk || lastEffIdx >= lastEffBlk->progIds.size()) return HwStatus::ErrInternal;
  uint32_t off0 = lastEffBlk->progOffsets[lastEffIdx];
  uint32_t off1 = lastEffBlk->progOffsets[lastEffIdx + 1u];
  detail::BinReader er{lastEffBlk->rawProgBytes.data() + off0, off1 - off0, 0, false};
  decodedEffect = detail::readEffect(er);
  if (er.err) return HwStatus::ErrCorruptHeader;
  *outEffect = &decodedEffect;
  return HwStatus::Ok;
}

HwStatus Book::getSharedEffect(uint32_t eid, const detail::Effect** outEffect) {
  uint32_t dummyWhen = 0;
  HwStatus st = getSharedEffectWhen(eid, &dummyWhen);
  if (st != HwStatus::Ok) return st;
  return getDecodedLastEffect(outEffect);
}

HwStatus Book::getEffectBlock(uint32_t ebId, detail::IntSlice* outList) {
  uint16_t bid = 0;
  if (!bsearchRange<detail::RangeEntry>(activeSeg.ranges[2], ebId, &bid)) return HwStatus::ErrInvalidArg;
  const detail::CachedBlock* blk = nullptr;
  HwStatus st = loadBlock(activeSeg.segId, bid, &blk);
  if (st != HwStatus::Ok) return st;
  auto it = std::lower_bound(blk->ebIds.begin(), blk->ebIds.end(), ebId);
  if (it == blk->ebIds.end() || *it != ebId) return HwStatus::ErrInternal;
  size_t idx = size_t(it - blk->ebIds.begin());
  uint32_t off = blk->ebOffsets[idx];
  uint32_t end = blk->ebOffsets[idx + 1];
  outList->data = blk->flatEffIds.data() + off;
  outList->len = end - off;
  return HwStatus::Ok;
}

HwStatus Book::getM2Formula(uint32_t fcid, detail::RawProgView* outProg, uint32_t* outBlockKey) {
  uint16_t bid = 0;
  if (!bsearchRange<detail::RangeEntry>(activeSeg.ranges[3], fcid, &bid)) {
    outProg->data = nullptr;
    outProg->byteLen = 0;
    outProg->instCnt = 0;
    return HwStatus::Ok; // Not an M2 formula; ordinary scratch register
  }
  const detail::CachedBlock* blk = nullptr;
  HwStatus st = loadBlock(activeSeg.segId, bid, &blk);
  if (st != HwStatus::Ok) return st;
  auto it = std::lower_bound(blk->progIds.begin(), blk->progIds.end(), fcid);
  if (it == blk->progIds.end() || *it != fcid) {
    outProg->data = nullptr;
    outProg->byteLen = 0;
    outProg->instCnt = 0;
    return HwStatus::Ok;
  }
  size_t idx = size_t(it - blk->progIds.begin());
  uint32_t off = blk->progOffsets[idx];
  uint32_t end = blk->progOffsets[idx + 1];
  outProg->data = blk->rawProgBytes.data() + off;
  outProg->byteLen = end - off;
  outProg->instCnt = blk->progInstCounts[idx];
  if (outBlockKey) *outBlockKey = (uint32_t(activeSeg.segId) << 16) | bid;
  return HwStatus::Ok;
}

HwStatus Book::getSelector(uint32_t sid, const detail::Selector** outSel) {
  uint16_t bid = 0;
  if (!bsearchRange<detail::RangeEntry>(activeSeg.ranges[4], sid, &bid)) return HwStatus::ErrInvalidArg;
  const detail::CachedBlock* blk = nullptr;
  HwStatus st = loadBlock(activeSeg.segId, bid, &blk);
  if (st != HwStatus::Ok) return st;
  for (const auto& s : blk->selectors) {
    if (s.sid == sid) { *outSel = &s; return HwStatus::Ok; }
  }
  return HwStatus::ErrInternal;
}

HwStatus Book::getText(uint32_t tid, const detail::HwStr** outText) {
  return getTextWithMarks(tid, outText, nullptr, nullptr);
}

HwStatus Book::getTextWithMarks(uint32_t tid, const detail::HwStr** outText,
                                const detail::TextLexMark** outMarks, uint16_t* outMarkCount) {
  uint16_t bid = 0;
  if (!bsearchRange<detail::RangeEntry>(activeSeg.ranges[5], tid, &bid)) return HwStatus::ErrInvalidArg;
  const detail::CachedBlock* blk = nullptr;
  HwStatus st = loadBlock(activeSeg.segId, bid, &blk);
  if (st != HwStatus::Ok) return st;
  size_t lo = 0, hi = blk->texts.size();
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (blk->texts[mid].first < tid) lo = mid + 1;
    else hi = mid;
  }
  if (lo >= blk->texts.size() || blk->texts[lo].first != tid) return HwStatus::ErrInternal;
  *outText = &blk->texts[lo].second;
  if (outMarks && outMarkCount) {
    if (lo + 1u < blk->textMarkOffsets.size()) {
      uint32_t m0 = blk->textMarkOffsets[lo];
      uint32_t m1 = blk->textMarkOffsets[lo + 1u];
      *outMarks = (m1 > m0) ? (blk->flatTextMarks.data() + m0) : nullptr;
      *outMarkCount = uint16_t(m1 - m0);
    } else {
      *outMarks = nullptr;
      *outMarkCount = 0;
    }
  }
  return HwStatus::Ok;
}

bool Book::isCompatDigest(const uint8_t d[32]) const noexcept {
  for (const auto& cd : compatDigests) {
    if (std::memcmp(cd.bytes, d, 32) == 0) return true;
  }
  return false;
}

const detail::NodeLexEntry* Book::findNodeLexTerms(uint32_t originNodeId) const noexcept {
  size_t lo = 0, hi = nodeLexTerms.size();
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (nodeLexTerms[mid].nodeId < originNodeId) lo = mid + 1;
    else hi = mid;
  }
  if (lo < nodeLexTerms.size() && nodeLexTerms[lo].nodeId == originNodeId) {
    return &nodeLexTerms[lo];
  }
  return nullptr;
}

HwStatus Book::getSharedSpan(uint32_t spId, const detail::Span** outSpan) {
  uint16_t bid = 0;
  if (!bsearchRange<detail::RangeEntry>(activeSeg.ranges[6], spId, &bid)) return HwStatus::ErrInvalidArg;
  const detail::CachedBlock* blk = nullptr;
  HwStatus st = loadBlock(activeSeg.segId, bid, &blk);
  if (st != HwStatus::Ok) return st;
  const auto* sp = findSortedPair(blk->spans, spId);
  if (!sp) return HwStatus::ErrInternal;
  *outSpan = sp;
  return HwStatus::Ok;
}

/* ========================================================================= *
 *  Public Book Lifecycle API                                                *
 * ========================================================================= */

HwStatus openBook(const HwPlatform& platform, const HwOpenConfig& config, Book** outBook) {
  if (!outBook || !platform.readBytes) return HwStatus::ErrInvalidArg;
  *outBook = nullptr;

  // Resolve host-supplied trusted Ed25519 key list (S3.14)
  if (config.trustedKeyCount > HW_MAX_TRUSTED_KEYS) return HwStatus::ErrInvalidArg;
  const uint8_t* keys[HW_MAX_TRUSTED_KEYS] = {};
  uint32_t keyCount = 0;
  if (config.trustedKeyCount > 0) {
    for (uint32_t i = 0; i < config.trustedKeyCount; ++i) {
      if (!config.trustedKeys[i]) return HwStatus::ErrInvalidArg;
      keys[i] = config.trustedKeys[i];
    }
    keyCount = config.trustedKeyCount;
  } else if (config.publicKey32 != nullptr) {
    keys[0] = config.publicKey32;
    keyCount = 1;
  } else {
    // Empty trusted-key list refuses every book cleanly
    return HwStatus::ErrBadSignature;
  }

  uint8_t header64[64];
  if (!readExact(platform, 0, header64, 64)) return HwStatus::ErrIo;
  if (std::memcmp(header64, HWB2_MAGIC, 4) != 0) return HwStatus::ErrBadMagic;

  detail::BinReader hr{header64, 64, 4, false};
  uint16_t fmtMajor = hr.u16();
  uint16_t fmtMinor = hr.u16();
  uint16_t contractVer = hr.u16();
  uint16_t minCoreMajor = hr.u16();
  uint16_t minCoreMinor = hr.u16();
  uint16_t flags = hr.u16();
  uint32_t manifestOffset = hr.u32();
  uint32_t manifestLen = hr.u32();
  uint32_t sigOffset = hr.u32();
  uint32_t headerCrc = hr.u32();

  if (fmtMajor != 0 || (fmtMinor != 2 && fmtMinor != 3) || contractVer != HW_CONTRACT_VERSION ||
      minCoreMajor > HW_CORE_VERSION_MAJOR ||
      (minCoreMajor == HW_CORE_VERSION_MAJOR && minCoreMinor > HW_CORE_VERSION_MINOR)) {
    return HwStatus::ErrUnsupportedVersion;
  }
  if (detail::crc32(header64, 28) != headerCrc) return HwStatus::ErrCorruptHeader;
  if (manifestOffset != 64 || sigOffset != 64 + manifestLen || manifestLen > 65536) return HwStatus::ErrCorruptHeader;

  bool isDevSigned = (flags & 1u) != 0;
  if (isDevSigned && !config.allowDevSigned) return HwStatus::ErrBadSignature;

  // Allocate Book itself through platform.alloc so zero global malloc occurs!
  void* bookMem = platform.alloc ? platform.alloc(platform.userData, sizeof(Book), alignof(Book)) : std::malloc(sizeof(Book));
  if (!bookMem) return HwStatus::ErrOutOfMemory;
  detail::HwHeap* prevHeap = detail::g_activeHeap;
  Book* book = ::new (bookMem) Book(platform);
  detail::g_activeHeap = prevHeap;
  book->heap.liveBytes += int64_t(sizeof(Book));
  if (book->heap.liveBytes > book->heap.peakBytes) book->heap.peakBytes = book->heap.liveBytes;
  book->config = config;
  book->devSigned = isDevSigned;
  std::memcpy(book->editionDigest, header64 + 32, 32);

  auto loadBody = [&]() -> HwStatus {
    detail::HeapScope scope(&book->heap);

    book->workScratch = detail::hwNew<Book::WorkScratch>(&book->heap);
    if (!book->workScratch) return HwStatus::ErrOutOfMemory;

    // Read Manifest + Ed25519 signature (using book->heap!)
    detail::HwVec<uint8_t> manifestBuf(manifestLen);
    uint8_t sig64[64];
    if (!readExact(platform, manifestOffset, manifestBuf.data(), manifestLen) ||
        !readExact(platform, sigOffset, sig64, 64)) {
      return HwStatus::ErrIo;
    }

    // Verify Ed25519 signature over domain || header64 || manifest against any trusted key
    {
      detail::HwVec<uint8_t> sigMsg(17 + 64 + manifestLen);
      std::memcpy(sigMsg.data(), SIG_DOMAIN, 17);
      std::memcpy(sigMsg.data() + 17, header64, 64);
      std::memcpy(sigMsg.data() + 17 + 64, manifestBuf.data(), manifestLen);
      int8_t matchedSlot = -1;
      for (uint32_t slot = 0; slot < keyCount; ++slot) {
        if (detail::ed25519Verify(sigMsg.data(), sigMsg.size(), sig64, keys[slot], &book->workScratch->ed25519)) {
          matchedSlot = int8_t(slot);
          break;
        }
      }
      if (matchedSlot < 0) return HwStatus::ErrBadSignature;
      book->verifiedKeySlot = matchedSlot;
    }

    auto failBook = [](HwStatus s) -> HwStatus { return s; };

  // Parse Manifest
  detail::BinReader mr{manifestBuf.data(), manifestBuf.size(), 0, false};
  book->bookId = mr.str16();
  book->editionLabel = mr.str16();
  book->limitProgLen = mr.u32();
  book->limitStack = mr.u32();
  book->limitTransitions = mr.u32();
  book->limitReturnDepth = mr.u32();
  book->limitOutputBytes = mr.u32();
  book->startTarget = detail::readTargetFixed(mr);
  uint8_t segMapBits = mr.u8();
  mr.skip(3);
  if (segMapBits != 8) return failBook(HwStatus::ErrUnsupportedVersion);

  uint64_t residentOffset = mr.u64();
  uint32_t residentPackedLen = mr.u32();
  uint32_t residentRawLen = mr.u32();
  uint8_t residentSha[32];
  mr.copyBytes(residentSha, 32);
  if (residentRawLen > config.maxResidentBytes) return failBook(HwStatus::ErrBudgetExceeded);
  book->residentRawBytes = residentRawLen;

  uint16_t segCount = mr.u16();
  if (!mr.checkCount(segCount, 64u, 256u)) return failBook(HwStatus::ErrCorruptHeader);
  book->segments.resize(segCount);
  for (uint16_t i = 0; i < segCount && !mr.err; ++i) {
    auto& s = book->segments[i];
    s.segId = mr.u16();
    mr.u16(); // flags
    s.fileOffset = mr.u64();
    s.packedLen = mr.u32();
    s.indexRawLen = mr.u32();
    s.maxBlockRawBytes = mr.u32();
    s.nodeCount = mr.u32();
    s.blockCount = mr.u32();
    mr.copyBytes(s.sha256, 32);
  }

  uint16_t hoCount = mr.u16();
  if (!mr.checkCount(hoCount, 16u, 4096u)) return failBook(HwStatus::ErrCorruptHeader);
  book->handoffs.resize(hoCount);
  for (uint16_t i = 0; i < hoCount && !mr.err; ++i) {
    auto& h = book->handoffs[i];
    h.fromSeg = mr.u16();
    h.toSeg = mr.u16();
    h.targetKind = mr.u8();
    h.flags = mr.u8();
    h.handoffId = mr.u16();
    h.targetId = mr.u32();
    mr.u32(); // reserved
  }

  uint16_t appCount = mr.u16();
  if (!mr.checkCount(appCount, 8u, 4096u)) return failBook(HwStatus::ErrCorruptHeader);
  book->approaches.resize(appCount);
  for (uint16_t i = 0; i < appCount && !mr.err; ++i) {
    book->approaches[i].nodeId = mr.u32();
    book->approaches[i].currentSeg = mr.u16();
    book->approaches[i].preloadSeg = mr.u16();
  }
  mr.skip(8 + 4 + 32); // diagOffset, diagLen, diagSha256
  book->formatMinor = fmtMinor;
  if (fmtMinor >= 3) {
    uint16_t compatCnt = mr.u16();
    if (!mr.checkCount(compatCnt, 32u, 64u)) return failBook(HwStatus::ErrCorruptHeader);
    book->compatDigests.resize(compatCnt);
    for (uint16_t i = 0; i < compatCnt && !mr.err; ++i) {
      mr.copyBytes(book->compatDigests[i].bytes, 32);
    }
  }

  // S3.12 + S3.13: Optional signed Asset Directory (backwards-compatible with Core 0.3)
  static constexpr uint16_t HWB2_FLAG_HAS_ASSETS = 1u << 2;
  static constexpr uint32_t HWB2_MAX_ASSET_BYTES = 512u * 1024u;
  if ((flags & HWB2_FLAG_HAS_ASSETS) != 0) {
    uint16_t assetCnt = mr.u16();
    if (!mr.checkCount(assetCnt, 51u, 32u)) return failBook(HwStatus::ErrCorruptHeader);
    uint32_t seenKinds = 0;
    book->assets.resize(assetCnt);
    for (uint16_t i = 0; i < assetCnt && !mr.err; ++i) {
      auto& a = book->assets[i];
      uint8_t kindByte = mr.u8();
      if (kindByte < uint8_t(HwAssetKind::Cover) || kindByte > uint8_t(HwAssetKind::MapSilk)) {
        return failBook(HwStatus::ErrCorruptHeader);
      }
      uint32_t kindBit = 1u << kindByte;
      if ((seenKinds & kindBit) != 0) return failBook(HwStatus::ErrCorruptHeader);
      seenKinds |= kindBit;
      a.kind = static_cast<HwAssetKind>(kindByte);

      uint8_t mimeByte = mr.u8();
      if (mimeByte != uint8_t(HwAssetMime::ImageJpeg) && mimeByte != uint8_t(HwAssetMime::ImagePng)) {
        return failBook(HwStatus::ErrCorruptHeader);
      }
      a.mime = static_cast<HwAssetMime>(mimeByte);

      a.width = mr.u16();
      a.height = mr.u16();
      if (a.width == 0 || a.height == 0 || a.width > 1200u || a.height > 1600u) {
        return failBook(HwStatus::ErrCorruptHeader);
      }

      a.fileOffset = mr.u64();
      a.length = mr.u32();
      mr.copyBytes(a.sha256, 32);
      if (mr.err) return failBook(HwStatus::ErrCorruptHeader);

      if (a.length == 0 || a.length > HWB2_MAX_ASSET_BYTES ||
          a.fileOffset < residentOffset + uint64_t(residentPackedLen) ||
          a.fileOffset > UINT64_MAX - uint64_t(a.length)) {
        return failBook(HwStatus::ErrCorruptHeader);
      }
      uint64_t aEnd = a.fileOffset + uint64_t(a.length);
      for (const auto& s : book->segments) {
        if (a.fileOffset < s.fileOffset + uint64_t(s.packedLen) && aEnd > s.fileOffset) {
          return failBook(HwStatus::ErrCorruptHeader);
        }
      }
      // Verify end-of-asset is within EOF without reading or decoding the image
      uint8_t eofProbe = 0;
      if (!readExact(platform, aEnd - 1u, &eofProbe, 1u)) {
        return failBook(HwStatus::ErrCorruptHeader);
      }

      // S3.13: optional inline availability condition (outside story digest)
      uint8_t condMode = mr.u8();
      if (condMode == 0) {
        // Always available
      } else if (condMode == 1) {
        uint16_t instCnt = mr.u16();
        uint16_t byteLen = mr.u16();
        if (mr.err || instCnt == 0 || instCnt > 64u || instCnt > book->limitProgLen ||
            byteLen == 0 || byteLen > 1024u || byteLen > mr.rem()) {
          return failBook(HwStatus::ErrCorruptHeader);
        }
        detail::BinReader cr{manifestBuf.data() + mr.pos, byteLen, 0, false};
        mr.skip(byteLen);
        a.condOps.resize(instCnt);
        int32_t sp = 0;
        for (uint16_t k = 0; k < instCnt && !cr.err; ++k) {
          uint8_t opByte = cr.u8();
          if (opByte > uint8_t(detail::Op::ClockWindow)) {
            return failBook(HwStatus::ErrCorruptHeader);
          }
          detail::Instruction ins{};
          ins.op = static_cast<detail::Op>(opByte);
          switch (ins.op) {
            case detail::Op::Flag:
            case detail::Op::Counter:
            case detail::Op::Item:
              ins.a = int32_t(cr.varu());
              sp += 1;
              break;
            case detail::Op::Constant:
              ins.a = cr.vars();
              sp += 1;
              break;
            case detail::Op::Day:
            case detail::Op::Clock:
            case detail::Op::Place:
              sp += 1;
              break;
            case detail::Op::Once:
              ins.a = int32_t(cr.u8());
              ins.b = int32_t(cr.varu());
              sp += 1;
              break;
            case detail::Op::Not:
              if (sp < 1) return failBook(HwStatus::ErrCorruptHeader);
              break;
            case detail::Op::DayWindow:
            case detail::Op::ClockWindow:
              ins.a = cr.vars();
              ins.b = cr.vars();
              sp += 1;
              break;
            default:
              if (sp < 2) return failBook(HwStatus::ErrCorruptHeader);
              sp -= 1;
              break;
          }
          if (sp <= 0 || sp > 32) return failBook(HwStatus::ErrCorruptHeader);
          a.condOps[k] = ins;
        }
        if (cr.err || cr.pos != cr.len || sp != 1) {
          return failBook(HwStatus::ErrCorruptHeader);
        }
      } else {
        return failBook(HwStatus::ErrCorruptHeader);
      }
    }
    if (mr.pos != mr.len) return failBook(HwStatus::ErrCorruptHeader);
  }
  if (mr.err) return failBook(HwStatus::ErrCorruptHeader);
  manifestBuf.clear();
  manifestBuf.shrink_to_fit();

  // Read, SHA-256-verify, and inflate Resident Set
  detail::HwVec<uint8_t> resPacked(residentPackedLen);
  if (!readExact(platform, residentOffset, resPacked.data(), residentPackedLen)) return failBook(HwStatus::ErrIo);
  uint8_t gotResSha[32];
  detail::sha256(resPacked.data(), resPacked.size(), gotResSha);
  if (std::memcmp(gotResSha, residentSha, 32) != 0) return failBook(HwStatus::ErrBadChecksum);

  detail::HwVec<uint8_t> resRaw(residentRawLen);
  size_t written = 0;
  if (!detail::inflateRaw(resPacked.data(), resPacked.size(), resRaw.data(), residentRawLen, &written, &book->workScratch->inflate) ||
      written != residentRawLen) {
    return failBook(HwStatus::ErrDecompress);
  }
  resPacked.clear();
  resPacked.shrink_to_fit();

  // Parse Resident Set
  detail::BinReader rr{resRaw.data(), resRaw.size(), 0, false};
  book->persistentCount = rr.u32();
  book->scratchCount = rr.u32();
  book->flagCount = rr.u16();
  book->itemCount = rr.u16();
  book->onceBankCount = rr.u16();
  book->layoutDay = rr.u16();
  book->layoutClock = rr.u16();
  book->layoutPlace = rr.u16();
  book->layoutWeather = rr.u16();
  book->layoutBand = rr.u16();
  book->hasIdentitySeed = rr.u8() != 0;
  book->identitySeedLow = rr.u16();
  book->identitySeedHigh = rr.u16();

  book->defaults.assign(book->persistentCount, 0);
  uint16_t nzCount = rr.u16();
  for (uint16_t i = 0; i < nzCount && !rr.err; ++i) {
    uint16_t cid = rr.u16();
    int32_t val = rr.i32();
    if (cid < book->persistentCount) book->defaults[cid] = val;
  }

  // Skip counter bound classes (packer validated bounds; AddCounter carries explicit min/max)
  uint16_t bcCount = rr.u16();
  rr.skip(size_t(bcCount) * 9u);
  rr.skip(book->persistentCount);

  book->itemMax.resize(book->itemCount);
  for (uint16_t i = 0; i < book->itemCount; ++i) book->itemMax[i] = rr.u16();

  uint16_t initFlagCnt = rr.u16();
  book->initialFlags.resize(initFlagCnt);
  for (uint16_t i = 0; i < initFlagCnt; ++i) book->initialFlags[i] = rr.u16();

  uint16_t initItemCnt = rr.u16();
  book->initialItems.resize(initItemCnt);
  for (uint16_t i = 0; i < initItemCnt; ++i) {
    book->initialItems[i].first = rr.u16();
    book->initialItems[i].second = rr.u16();
  }

  book->onceBankLengths.resize(book->onceBankCount);
  for (uint16_t i = 0; i < book->onceBankCount; ++i) book->onceBankLengths[i] = rr.u16();

  auto readStrVec = [&](detail::HwVec<detail::HwStr>& out) {
    uint16_t n = rr.u16();
    out.resize(n);
    for (uint16_t i = 0; i < n && !rr.err; ++i) out[i] = rr.str16();
  };
  readStrVec(book->places);
  readStrVec(book->people);
  readStrVec(book->items);
  readStrVec(book->journalKeys);
  detail::HwVec<detail::HwStr> unused;
  readStrVec(unused); // regions
  readStrVec(unused); // threads
  readStrVec(unused); // actions
  readStrVec(book->headerLabels); // Amendment A3

  // Skip world tables (already lowered into IR/M4)
  uint16_t edgeLen = rr.u16(); rr.skip(size_t(edgeLen) * 10u);
  uint16_t distLen = rr.u16(); rr.skip(size_t(distLen) * 12u);
  uint16_t acLen = rr.u16(); rr.skip(size_t(acLen) * 8u);
  uint16_t winLen = rr.u16(); rr.skip(size_t(winLen) * 11u);
  uint16_t wtLen = rr.u16(); rr.skip(size_t(wtLen) * 8u);

  // Slots
  uint16_t slotLen = rr.u16();
  book->slots.resize(slotLen);
  for (uint16_t i = 0; i < slotLen && !rr.err; ++i) {
    book->slots[i].person = rr.u16();
    book->slots[i].known = rr.u32();
    book->slots[i].name = rr.u32();
    book->slots[i].descriptor = rr.u32();
  }

  // Journals
  uint16_t jLen = rr.u16();
  book->journals.resize(jLen);
  for (uint16_t i = 0; i < jLen && !rr.err; ++i) {
    auto& j = book->journals[i];
    j.key = rr.u16();
    j.when = rr.u32();
    j.hasOnce = rr.u8() != 0;
    if (j.hasOnce) { j.onceBank = rr.u16(); j.onceId = rr.u32(); }
    uint16_t spLen = rr.u16();
    j.spans.resize(spLen);
    for (uint16_t k = 0; k < spLen; ++k) j.spans[k] = rr.u32();
  }

  // Deadlines
  uint16_t dlLen = rr.u16();
  book->deadlines.resize(dlLen);
  for (uint16_t i = 0; i < dlLen && !rr.err; ++i) {
    book->deadlines[i].when = rr.u32();
    book->deadlines[i].at = rr.u32();
    book->deadlines[i].order = rr.i16();
    book->deadlines[i].target = detail::readTargetFixed(rr);
  }

  // M1 global scalars
  book->hasM1 = rr.u8() != 0;
  if (book->hasM1) {
    book->m1DirtyId = rr.u32();
    book->m1VisibleCountId = rr.u32();
    book->m1PullChoiceId = rr.u32();
    book->m1PullKindId = rr.u32();
    uint16_t sp = rr.u16();
    book->m1StagedPairs.resize(sp);
    for (uint16_t i = 0; i < sp; ++i) { book->m1StagedPairs[i].first = rr.u32(); book->m1StagedPairs[i].second = rr.u32(); }
    uint16_t cp = rr.u16();
    book->m1CommitPairs.resize(cp);
    for (uint16_t i = 0; i < cp; ++i) { book->m1CommitPairs[i].first = rr.u32(); book->m1CommitPairs[i].second = rr.u32(); }
    uint16_t pr = rr.u16();
    book->m1PostRefreshEffects.resize(pr);
    for (uint16_t i = 0; i < pr; ++i) book->m1PostRefreshEffects[i] = rr.i32();
    uint16_t pm = rr.u16();
    for (uint16_t i = 0; i < pm; ++i) {
      uint32_t cid = rr.u32();
      int32_t ch = rr.i32();
      int16_t k = rr.i16();
      book->m1PromotedChoices[cid] = {ch, k};
    }
  }

  // M6 moment-cap blocks
  book->hasM6 = rr.u8() != 0;
  if (book->hasM6) {
    book->m6RankCounterId = rr.u32();
    uint16_t blks = rr.u16();
    book->m6Blocks.resize(blks);
    for (uint16_t i = 0; i < blks; ++i) {
      uint16_t n = rr.u16();
      book->m6Blocks[i].resize(n);
      for (uint16_t k = 0; k < n; ++k) {
        book->m6Blocks[i][k].momId = rr.u32();
        book->m6Blocks[i][k].valProg = rr.u32();
        book->m6Blocks[i][k].incWhenProg = rr.i32();
      }
    }
  }

  // 8-bit Segment Ownership Maps (Amendment A1)
  uint32_t nMapLen = rr.u32();
  if (!rr.checkCount(nMapLen, 1u, 1048576u)) return failBook(HwStatus::ErrCorruptHeader);
  book->nodeSegMap.resize(nMapLen);
  rr.copyBytes(book->nodeSegMap.data(), nMapLen);
  uint32_t sMapLen = rr.u32();
  if (!rr.checkCount(sMapLen, 1u, 1048576u)) return failBook(HwStatus::ErrCorruptHeader);
  book->selectorSegMap.resize(sMapLen);
  rr.copyBytes(book->selectorSegMap.data(), sMapLen);

  // S3.11 Pack & Lexicon Resident Tables (formatMinor >= 3)
  if (fmtMinor >= 3) {
    book->packAvailFlag = rr.u16();
    book->coinCounterId = rr.u16();
    uint16_t cbCnt = rr.u16();
    if (!rr.checkCount(cbCnt, 6u, 64u)) return failBook(HwStatus::ErrCorruptHeader);
    book->coinBands.resize(cbCnt);
    for (uint16_t i = 0; i < cbCnt && !rr.err; ++i) {
      book->coinBands[i].minCoin = rr.i32();
      book->coinBands[i].text = rr.str16();
    }
    uint16_t ilCnt = rr.u16();
    if (!rr.checkCount(ilCnt, 4u, 1024u)) return failBook(HwStatus::ErrCorruptHeader);
    book->itemLabels.resize(ilCnt);
    for (uint16_t i = 0; i < ilCnt && !rr.err; ++i) {
      book->itemLabels[i].singular = rr.str16();
      book->itemLabels[i].plural = rr.str16();
    }
    uint16_t lxCnt = rr.u16();
    if (!rr.checkCount(lxCnt, 4u, 1024u)) return failBook(HwStatus::ErrCorruptHeader);
    book->lexicon.resize(lxCnt);
    for (uint16_t i = 0; i < lxCnt && !rr.err; ++i) {
      book->lexicon[i].headword = rr.str16();
      book->lexicon[i].definition = rr.str16();
    }
    uint32_t nlCnt = rr.u32();
    if (!rr.checkCount(nlCnt, 6u, 65536u)) return failBook(HwStatus::ErrCorruptHeader);
    book->nodeLexTerms.resize(nlCnt);
    for (uint32_t i = 0; i < nlCnt && !rr.err; ++i) {
      book->nodeLexTerms[i].nodeId = rr.u32();
      uint16_t tCnt = rr.u16();
      if (!rr.checkCount(tCnt, 2u, 1024u)) return failBook(HwStatus::ErrCorruptHeader);
      book->nodeLexTerms[i].termIds.resize(tCnt);
      for (uint16_t k = 0; k < tCnt && !rr.err; ++k) {
        book->nodeLexTerms[i].termIds[k] = rr.u16();
      }
    }
  }

  if (rr.err) return failBook(HwStatus::ErrCorruptHeader);

  // S3.13: Validate asset condition operand IDs against loaded Resident Set bounds
  for (const auto& a : book->assets) {
    for (const auto& ins : a.condOps) {
      if (ins.op == detail::Op::Flag) {
        if (ins.a < 0 || uint32_t(ins.a) >= book->flagCount) return failBook(HwStatus::ErrCorruptHeader);
      } else if (ins.op == detail::Op::Counter) {
        if (ins.a < 0 || uint32_t(ins.a) >= book->persistentCount) return failBook(HwStatus::ErrCorruptHeader);
      } else if (ins.op == detail::Op::Item) {
        if (ins.a < 0 || uint32_t(ins.a) >= book->itemCount) return failBook(HwStatus::ErrCorruptHeader);
      } else if (ins.op == detail::Op::Once) {
        if (ins.a < 0 || uint32_t(ins.a) >= book->onceBankCount ||
            ins.b < 0 || uint32_t(ins.b) >= book->onceBankLengths[uint32_t(ins.a)]) {
          return failBook(HwStatus::ErrCorruptHeader);
        }
      }
    }
  }

  if (config.enableDiagnostics) {
    book->diag.peakArenaBytes = book->heap.peakBytes > 0 ? uint32_t(book->heap.peakBytes) : residentRawLen;
  }

    return HwStatus::Ok;
  };

  HwStatus loadSt = loadBody();
  if (loadSt != HwStatus::Ok) {
    closeBook(book);
    return loadSt;
  }

  *outBook = book;
  return HwStatus::Ok;
}

void closeBook(Book* book) {
  if (!book) return;
  HwPlatform plat = book->platform;
  {
    detail::HeapScope scope(&book->heap);
    book->~Book();
  }
  if (plat.free) plat.free(plat.userData, book);
  else std::free(book);
}

HwStatus bookInfo(const Book* book, HwBookInfo* outInfo) {
  if (!book || !outInfo) return HwStatus::ErrInvalidArg;
  outInfo->bookId = {book->bookId.data(), uint32_t(book->bookId.size())};
  outInfo->editionLabel = {book->editionLabel.data(), uint32_t(book->editionLabel.size())};
  std::memcpy(outInfo->editionDigest, book->editionDigest, 32);
  outInfo->segmentCount = uint16_t(book->segments.size());
  outInfo->handoffCount = uint16_t(book->handoffs.size());
  outInfo->residentBytes = book->residentRawBytes;
  outInfo->devSigned = book->devSigned;
  outInfo->verifiedKeySlot = book->verifiedKeySlot;
  return HwStatus::Ok;
}

HwStatus bookAsset(const Book* book, HwAssetKind kind, HwAssetInfo* outInfo) {
  if (!book || !outInfo) return HwStatus::ErrInvalidArg;
  *outInfo = HwAssetInfo{};
  outInfo->kind = kind;
  const auto* a = book->findAsset(kind);
  if (!a) {
    outInfo->present = false;
    return HwStatus::Ok;
  }
  outInfo->present = true;
  outInfo->kind = a->kind;
  outInfo->mime = a->mime;
  outInfo->width = a->width;
  outInfo->height = a->height;
  outInfo->offset = a->fileOffset;
  outInfo->length = a->length;
  std::memcpy(outInfo->sha256, a->sha256, 32);
  return HwStatus::Ok;
}

HwStatus verifyAssetSha256(const Book* book, HwAssetKind kind) {
  if (!book || !book->workScratch) return HwStatus::ErrInvalidArg;
  const auto* a = book->findAsset(kind);
  if (!a) return HwStatus::ErrInvalidArg;
  detail::Sha256 sha;
  sha.init();
  uint8_t* chunk = book->workScratch->ioChunk;
  uint64_t rem = a->length;
  uint64_t off = a->fileOffset;
  while (rem > 0) {
    size_t n = rem > sizeof(book->workScratch->ioChunk) ? sizeof(book->workScratch->ioChunk) : size_t(rem);
    if (!readExact(book->platform, off, chunk, n)) return HwStatus::ErrIo;
    sha.update(chunk, n);
    off += n;
    rem -= n;
  }
  uint8_t got[32];
  sha.finish(got);
  if (std::memcmp(got, a->sha256, 32) != 0) return HwStatus::ErrBadChecksum;
  return HwStatus::Ok;
}

HwStatus getDiagnostics(const Book* book, HwDiagnostics* outDiag) {
  if (!book || !outDiag) return HwStatus::ErrInvalidArg;
  if (!book->config.enableDiagnostics) {
    *outDiag = HwDiagnostics{};
    return HwStatus::Ok;
  }
  *outDiag = book->diag;
  return HwStatus::Ok;
}

}  // namespace hernesway
