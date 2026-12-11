/**
 * @file hw_alloc.hpp
 * @brief Internal allocator & zero-alloc open-addressed tables routed strictly
 *        through HwPlatform::alloc / HwPlatform::free (-fno-exceptions -fno-rtti).
 */
#ifndef HERNESWAY_HW_ALLOC_HPP
#define HERNESWAY_HW_ALLOC_HPP

#include <hernesway/core.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <new>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hernesway::detail {

/**
 * Tracks all allocations made on behalf of a Book (and its Readings) via HwPlatform.
 * When platform.alloc is provided, zero global malloc/free calls occur.
 */
struct HwHeap {
  HwPlatform plat{};
  int64_t    liveBytes = 0;
  int64_t    peakBytes = 0;

  void* rawAlloc(size_t bytes, size_t align = alignof(std::max_align_t)) {
    if (bytes == 0) bytes = 1;
    if (align < 8) align = 8;
    void* p = plat.alloc ? plat.alloc(plat.userData, bytes, align) : std::malloc(bytes);
    if (p) {
      liveBytes += int64_t(bytes);
      if (liveBytes > peakBytes) peakBytes = liveBytes;
    }
    return p;
  }

  void rawFree(void* p, size_t bytes) noexcept {
    if (!p) return;
    liveBytes -= int64_t(bytes);
    if (plat.free) plat.free(plat.userData, p);
    else std::free(p);
  }
};

inline HwHeap* g_activeHeap = nullptr;

struct HeapScope {
  HwHeap* prev;
  explicit HeapScope(HwHeap* h) noexcept : prev(g_activeHeap) { g_activeHeap = h; }
  ~HeapScope() noexcept { g_activeHeap = prev; }
};

/**
 * Standard C++17 stateful allocator routing container memory through HwHeap.
 * Default-constructible: binds to g_activeHeap on construction and remembers
 * its own HwHeap* so deallocation always returns memory to the right heap.
 */
template <typename T>
class HwAllocator {
 public:
  using value_type = T;
  using propagate_on_container_copy_assignment = std::true_type;
  using propagate_on_container_move_assignment = std::true_type;
  using propagate_on_container_swap            = std::true_type;

  HwHeap* heap;

  HwAllocator() noexcept : heap(g_activeHeap) {}
  explicit HwAllocator(HwHeap* h) noexcept : heap(h) {}

  template <typename U>
  HwAllocator(const HwAllocator<U>& other) noexcept : heap(other.heap) {}

  T* allocate(size_t n) {
    if (n == 0) return nullptr;
    size_t bytes = n * sizeof(T);
    void* p = heap ? heap->rawAlloc(bytes, alignof(T)) : std::malloc(bytes);
    if (!p) std::abort();
    return static_cast<T*>(p);
  }

  void deallocate(T* p, size_t n) noexcept {
    if (!p) return;
    size_t bytes = n * sizeof(T);
    if (heap) heap->rawFree(p, bytes);
    else std::free(p);
  }

  template <typename U>
  bool operator==(const HwAllocator<U>& o) const noexcept { return heap == o.heap; }
  template <typename U>
  bool operator!=(const HwAllocator<U>& o) const noexcept { return heap != o.heap; }
};

template <typename T>
using HwVec = std::vector<T, HwAllocator<T>>;

using HwStr = std::basic_string<char, std::char_traits<char>, HwAllocator<char>>;

template <typename K, typename V>
using HwMap = std::unordered_map<
    K, V, std::hash<K>, std::equal_to<K>, HwAllocator<std::pair<const K, V>>>;

template <typename T, typename... Args>
T* hwNew(HwHeap* heap, Args&&... args) {
  HeapScope scope(heap);
  void* mem = heap ? heap->rawAlloc(sizeof(T), alignof(T)) : std::malloc(sizeof(T));
  if (!mem) std::abort();
  return ::new (mem) T(std::forward<Args>(args)...);
}

template <typename T>
void hwDelete(HwHeap* heap, T* ptr) noexcept {
  if (!ptr) return;
  HeapScope scope(heap);
  ptr->~T();
  if (heap) heap->rawFree(ptr, sizeof(T));
  else std::free(ptr);
}

/**
 * Fixed-capacity open-addressed hash table with O(1) generation-stamped invalidation.
 * Allocated ONCE via HwHeap; ZERO allocations during lookup, insert, or clear().
 */
template <typename KeyT, typename ValT>
class GenFlatMap {
 public:
  struct Slot {
    KeyT     key{};
    uint32_t gen = 0;
    ValT     val{};
  };

  GenFlatMap() = default;

  void init(HwHeap* h, uint32_t capacityPow2) {
    heap_ = h;
    HeapScope scope(h);
    slots_ = HwVec<Slot>(HwAllocator<Slot>(h));
    slots_.resize(capacityPow2);
    mask_ = capacityPow2 - 1u;
    curGen_ = 1u;
    count_ = 0;
  }

  /** O(1) logical clear: bumps generation counter, zero memory writes unless wrap-around. */
  void clear() noexcept {
    if (slots_.empty()) return;
    count_ = 0;
    if (++curGen_ == 0) {
      for (auto& s : slots_) s.gen = 0;
      curGen_ = 1u;
    }
  }

  bool find(KeyT k, ValT* out) const noexcept {
    if (slots_.empty()) return false;
    uint32_t idx = hashKey(k) & mask_;
    for (uint32_t probe = 0; probe < 32u; ++probe) {
      const Slot& s = slots_[(idx + probe) & mask_];
      if (s.gen != curGen_) return false;
      if (s.key == k) {
        *out = s.val;
        return true;
      }
    }
    return false;
  }

  bool findExact(KeyT k, ValT* out) const noexcept {
    if (slots_.empty()) return false;
    uint32_t idx = hashKey(k) & mask_;
    uint32_t cap = uint32_t(slots_.size());
    for (uint32_t probe = 0; probe < cap; ++probe) {
      const Slot& s = slots_[(idx + probe) & mask_];
      if (s.gen != curGen_) return false;
      if (s.key == k) {
        *out = s.val;
        return true;
      }
    }
    return false;
  }

  void put(KeyT k, ValT v) noexcept {
    if (slots_.empty()) return;
    uint32_t idx = hashKey(k) & mask_;
    for (uint32_t probe = 0; probe < 32u; ++probe) {
      Slot& s = slots_[(idx + probe) & mask_];
      if (s.gen != curGen_ || s.key == k) {
        s.key = k;
        s.gen = curGen_;
        s.val = v;
        return;
      }
    }
    Slot& home = slots_[idx];
    home.key = k;
    home.gen = curGen_;
    home.val = v;
  }

  /** Lossless insert for live execution state (e.g. scratch counters): never overwrites another key. */
  void putExact(KeyT k, ValT v) {
    if (slots_.empty()) return;
    if ((count_ + 1u) * 10u >= uint32_t(slots_.size()) * 7u) {
      grow();
    }
    uint32_t idx = hashKey(k) & mask_;
    uint32_t cap = uint32_t(slots_.size());
    for (uint32_t probe = 0; probe < cap; ++probe) {
      Slot& s = slots_[(idx + probe) & mask_];
      if (s.gen != curGen_) {
        s.key = k;
        s.gen = curGen_;
        s.val = v;
        ++count_;
        return;
      }
      if (s.key == k) {
        s.val = v;
        return;
      }
    }
  }

 private:
  void grow() {
    HeapScope scope(heap_);
    uint32_t newCap = uint32_t(slots_.size()) * 2u;
    if (newCap < 64u) newCap = 64u;
    HwVec<Slot> next{HwAllocator<Slot>(heap_)};
    next.resize(newCap);
    uint32_t newMask = newCap - 1u;
    for (const Slot& s : slots_) {
      if (s.gen != curGen_) continue;
      uint32_t idx = hashKey(s.key) & newMask;
      while (next[idx].gen == 1u) idx = (idx + 1u) & newMask;
      next[idx] = {s.key, 1u, s.val};
    }
    slots_ = std::move(next);
    mask_ = newMask;
    curGen_ = 1u;
  }

  static inline uint32_t hashKey(uint32_t x) noexcept {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
  }
  static inline uint32_t hashKey(uint64_t x) noexcept {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return uint32_t(x);
  }

  HwHeap*     heap_   = nullptr;
  HwVec<Slot> slots_;
  uint32_t    mask_   = 0;
  uint32_t    curGen_ = 1u;
  uint32_t    count_  = 0;
};

}  // namespace hernesway::detail

#endif  // HERNESWAY_HW_ALLOC_HPP
