#pragma once

// Faster order books with the same interface and behaviour as OrderBook.
//
// FlatBook<Alloc, Index> changes one thing at a time so each change can be
// measured on its own:
//  * Levels: each side is a sorted std::vector of price levels with the best
//    price at the back, instead of a std::map. Most activity is near the
//    best price, so inserts and erases move few elements, and the levels sit
//    next to each other in memory.
//  * Alloc: StdAlloc uses new/delete for list and index nodes. PoolAlloc takes
//    them from a fixed-size free-list pool.
//  * Index: StdIndex is std::unordered_map. FlatIndex is an open-addressing
//    table that stores entries inline, with no node per order.
//
// Every variant is checked against the naive book in the differential tests
// and against OrderBook on a full day of real data (lob_bench fingerprints).

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "minilob/order_book.hpp"
#include "minilob/types.hpp"

namespace minilob {

// --- Memory pool -------------------------------------------------------------

// Hands out fixed-size blocks from large slabs and keeps freed blocks on a
// free list. Memory goes back to the system only when the program exits.
// Not thread-safe: one pool per block type, shared by every book in the
// process, which suits a single-threaded feed handler.
class FixedPool {
 public:
  FixedPool(std::size_t size, std::size_t align)
      : size_(round_up(std::max(size, sizeof(void*)), align)), align_(align) {}
  FixedPool(const FixedPool&) = delete;
  FixedPool& operator=(const FixedPool&) = delete;
  ~FixedPool() {
    for (void* s : slabs_) ::operator delete(s, std::align_val_t{align_});
  }

  void* get() {
    if (free_ == nullptr) grow();
    void* p = free_;
    free_ = *static_cast<void**>(free_);
    return p;
  }
  void put(void* p) noexcept {
    *static_cast<void**>(p) = free_;
    free_ = p;
  }

 private:
  static std::size_t round_up(std::size_t n, std::size_t a) { return (n + a - 1) / a * a; }

  void grow() {
    constexpr std::size_t kBlocks = 4096;
    auto* slab = static_cast<std::byte*>(::operator new(size_ * kBlocks, std::align_val_t{align_}));
    slabs_.push_back(slab);
    for (std::size_t i = kBlocks; i-- > 0;) put(slab + i * size_);
  }

  std::size_t size_;
  std::size_t align_;
  void* free_ = nullptr;
  std::vector<void*> slabs_;
};

template <class T>
struct PoolAllocator {
  using value_type = T;
  using propagate_on_container_move_assignment = std::true_type;
  using is_always_equal = std::true_type;

  PoolAllocator() noexcept = default;
  template <class U>
  PoolAllocator(const PoolAllocator<U>&) noexcept {}

  // Single objects (list and hash nodes) come from the pool. Arrays, such as
  // a hash table's bucket array, use the normal allocator.
  T* allocate(std::size_t n) {
    if (n != 1) return std::allocator<T>{}.allocate(n);
    return static_cast<T*>(pool().get());
  }
  void deallocate(T* p, std::size_t n) noexcept {
    if (n != 1) {
      std::allocator<T>{}.deallocate(p, n);
    } else {
      pool().put(p);
    }
  }

  static FixedPool& pool() {
    static FixedPool p(sizeof(T), alignof(T));
    return p;
  }

  template <class U>
  friend bool operator==(const PoolAllocator&, const PoolAllocator<U>&) noexcept {
    return true;
  }
};

struct StdAlloc {
  template <class T>
  using type = std::allocator<T>;
  static constexpr const char* name = "std";
};

struct PoolAlloc {
  template <class T>
  using type = PoolAllocator<T>;
  static constexpr const char* name = "pool";
};

// --- Order id index ----------------------------------------------------------

// Thin wrapper so both index types share one small interface.
template <class V, class Alloc>
class StdIndexMap {
 public:
  V* find(OrderId id) {
    auto it = map_.find(id);
    return it == map_.end() ? nullptr : &it->second;
  }
  const V* find(OrderId id) const {
    auto it = map_.find(id);
    return it == map_.end() ? nullptr : &it->second;
  }
  bool contains(OrderId id) const { return map_.contains(id); }
  void insert(OrderId id, const V& v) { map_.emplace(id, v); }
  void erase(OrderId id) { map_.erase(id); }
  std::size_t size() const noexcept { return map_.size(); }

 private:
  using A = typename Alloc::template type<std::pair<const OrderId, V>>;
  std::unordered_map<OrderId, V, std::hash<OrderId>, std::equal_to<OrderId>, A> map_;
};

// Open addressing with linear probing and backward-shift deletion, so there
// are no tombstones. Key 0 marks an empty slot; a real id 0 is kept aside.
template <class V>
class FlatIndexMap {
 public:
  FlatIndexMap() { slots_.resize(kMinCapacity); }

  V* find(OrderId id) {
    if (id == 0) return has_zero_ ? &zero_ : nullptr;
    for (std::size_t i = home(id);; i = next(i)) {
      Slot& s = slots_[i];
      if (s.key == id) return &s.value;
      if (s.key == 0) return nullptr;
    }
  }
  const V* find(OrderId id) const { return const_cast<FlatIndexMap*>(this)->find(id); }
  bool contains(OrderId id) const { return find(id) != nullptr; }

  void insert(OrderId id, const V& v) {
    if (id == 0) {
      has_zero_ = true;
      zero_ = v;
      return;
    }
    if ((count_ + 1) * 2 > slots_.size()) rehash(slots_.size() * 2);
    std::size_t i = home(id);
    while (slots_[i].key != 0) i = next(i);
    slots_[i] = Slot{id, v};
    ++count_;
  }

  void erase(OrderId id) {
    if (id == 0) {
      has_zero_ = false;
      return;
    }
    std::size_t i = home(id);
    while (slots_[i].key != id) {
      if (slots_[i].key == 0) return;
      i = next(i);
    }
    // Shift later entries of the same probe run back into the hole.
    for (std::size_t j = next(i);; j = next(j)) {
      const OrderId k = slots_[j].key;
      if (k == 0) break;
      const std::size_t h = home(k);
      // Move slot j into hole i if j's home is not cyclically in (i, j].
      const bool stays = i <= j ? (i < h && h <= j) : (i < h || h <= j);
      if (!stays) {
        slots_[i] = slots_[j];
        i = j;
      }
    }
    slots_[i].key = 0;
    --count_;
  }

  std::size_t size() const noexcept { return count_ + (has_zero_ ? 1 : 0); }

 private:
  struct Slot {
    OrderId key = 0;
    V value{};
  };
  static constexpr std::size_t kMinCapacity = 1024;

  std::size_t home(OrderId id) const noexcept {
    // Fibonacci hashing: ITCH ids are sequential, so spread them out.
    return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> shift_);
  }
  std::size_t next(std::size_t i) const noexcept { return (i + 1) & (slots_.size() - 1); }

  void rehash(std::size_t capacity) {
    std::vector<Slot> old(capacity);
    old.swap(slots_);
    shift_ = 64 - static_cast<unsigned>(std::countr_zero(capacity));
    for (const Slot& s : old) {
      if (s.key == 0) continue;
      std::size_t i = home(s.key);
      while (slots_[i].key != 0) i = next(i);
      slots_[i] = s;
    }
  }

  std::vector<Slot> slots_;
  unsigned shift_ = 64 - 10;  // log2(kMinCapacity) bits of hash
  std::size_t count_ = 0;
  bool has_zero_ = false;
  V zero_{};
};

struct StdIndex {
  template <class V, class Alloc>
  using type = StdIndexMap<V, Alloc>;
  static constexpr const char* name = "unordered_map";
};

struct FlatIndex {
  template <class V, class Alloc>
  using type = FlatIndexMap<V>;
  static constexpr const char* name = "flat";
};

// --- Book --------------------------------------------------------------------

template <class Alloc = PoolAlloc, class Index = FlatIndex>
class FlatBook {
 public:
  using OrderView = OrderBook::OrderView;
  using LevelView = OrderBook::LevelView;
  using Snapshot = OrderBook::Snapshot;

  Status limit(OrderId id, Side side, Price price, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    if (index_.contains(id)) return Status::DuplicateId;
    qty = match(id, side, price, qty, trades);
    if (qty > 0) rest(id, side, price, qty);
    return Status::Ok;
  }

  Status market(OrderId id, Side side, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    match(id, side, std::nullopt, qty, trades);
    return Status::Ok;
  }

  Status cancel(OrderId id) {
    Locator* loc = index_.find(id);
    if (loc == nullptr) return Status::UnknownId;
    erase(id, *loc);
    return Status::Ok;
  }

  Status modify(OrderId id, Price price, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    Locator* loc = index_.find(id);
    if (loc == nullptr) return Status::UnknownId;
    if (price == loc->price && qty <= loc->it->qty) {
      level_of(*loc).total -= loc->it->qty - qty;
      loc->it->qty = qty;
      return Status::Ok;
    }
    const Side side = loc->side;
    erase(id, *loc);
    return limit(id, side, price, qty, trades);
  }

  Status add_resting(OrderId id, Side side, Price price, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    if (index_.contains(id)) return Status::DuplicateId;
    rest(id, side, price, qty);
    return Status::Ok;
  }

  Status reduce(OrderId id, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    Locator* loc = index_.find(id);
    if (loc == nullptr) return Status::UnknownId;
    if (qty > loc->it->qty) return Status::Overfill;
    if (qty == loc->it->qty) {
      erase(id, *loc);
    } else {
      loc->it->qty -= qty;
      level_of(*loc).total -= qty;
    }
    return Status::Ok;
  }

  Status replace(OrderId old_id, OrderId new_id, Price price, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    Locator* loc = index_.find(old_id);
    if (loc == nullptr) return Status::UnknownId;
    if (new_id != old_id && index_.contains(new_id)) return Status::DuplicateId;
    const Side side = loc->side;
    erase(old_id, *loc);
    rest(new_id, side, price, qty);
    return Status::Ok;
  }

  std::optional<Price> best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.back().price;
  }
  std::optional<Price> best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.back().price;
  }

  std::optional<OrderView> find(OrderId id) const {
    const Locator* loc = index_.find(id);
    if (loc == nullptr) return std::nullopt;
    return OrderView{id, loc->side, loc->price, loc->it->qty};
  }

  Qty volume_at(Side side, Price price) const {
    const Levels& v = levels(side);
    auto pos = position(v, side, price);
    return pos != v.end() && pos->price == price ? pos->total : 0;
  }

  std::size_t order_count() const noexcept { return index_.size(); }
  std::size_t level_count(Side side) const noexcept { return levels(side).size(); }

  std::vector<LevelView> depth(Side side, std::size_t max_levels) const {
    std::vector<LevelView> out;
    const Levels& v = levels(side);
    for (auto it = v.rbegin(); it != v.rend() && out.size() < max_levels; ++it) {
      out.push_back({it->price, it->total, it->queue.size()});
    }
    return out;
  }

  Snapshot snapshot() const {
    Snapshot s;
    for (Side side : {Side::Buy, Side::Sell}) {
      auto& out = side == Side::Buy ? s.bids : s.asks;
      const Levels& v = levels(side);
      for (auto it = v.rbegin(); it != v.rend(); ++it) {
        auto& dst = out.emplace_back();
        dst.price = it->price;
        for (const auto& o : it->queue) dst.queue.emplace_back(o.id, o.qty);
      }
    }
    return s;
  }

  bool check_invariants(std::string* why = nullptr) const {
    std::ostringstream err;
    std::size_t orders = 0;
    for (Side side : {Side::Buy, Side::Sell}) {
      const Levels& v = levels(side);
      for (std::size_t i = 0; i < v.size(); ++i) {
        const Level& lvl = v[i];
        if (i > 0 && !worse(side, v[i - 1].price, lvl.price)) {
          err << "levels out of order at " << lvl.price << "; ";
        }
        if (lvl.queue.empty()) err << "empty level at " << lvl.price << "; ";
        Qty total = 0;
        for (auto it = lvl.queue.begin(); it != lvl.queue.end(); ++it) {
          ++orders;
          if (it->qty <= 0) err << "order " << it->id << " has qty " << it->qty << "; ";
          total += it->qty;
          const Locator* loc = index_.find(it->id);
          if (loc == nullptr) {
            err << "order " << it->id << " missing from index; ";
          } else if (loc->side != side || loc->price != lvl.price || loc->it != it) {
            err << "order " << it->id << " has a stale locator; ";
          }
        }
        if (total != lvl.total) {
          err << "level " << lvl.price << " total " << lvl.total << " != " << total << "; ";
        }
      }
    }
    if (orders != index_.size()) {
      err << "index has " << index_.size() << " entries but book has " << orders << "; ";
    }
    const std::string msg = err.str();
    if (why) *why = msg;
    return msg.empty();
  }

 private:
  struct Order {
    OrderId id;
    Qty qty;
  };
  using Queue = std::list<Order, typename Alloc::template type<Order>>;
  struct Level {
    Price price;
    Qty total;
    Queue queue;
  };
  // Vector growth must move levels, never copy them, or list iterators held
  // in the index would dangle.
  static_assert(std::is_nothrow_move_constructible_v<Level>);
  using Levels = std::vector<Level>;

  struct Locator {
    Side side;
    Price price;
    typename Queue::iterator it;
  };

  // True when price a ranks below price b on this side.
  static bool worse(Side side, Price a, Price b) noexcept {
    return side == Side::Buy ? a < b : a > b;
  }

  Levels& levels(Side side) noexcept { return side == Side::Buy ? bids_ : asks_; }
  const Levels& levels(Side side) const noexcept { return side == Side::Buy ? bids_ : asks_; }

  // First level that is not worse than `price` (the level itself if present).
  template <class V>
  static auto position(V& v, Side side, Price price) {
    return std::lower_bound(v.begin(), v.end(), price,
                            [side](const Level& l, Price p) { return worse(side, l.price, p); });
  }

  Level& level_of(const Locator& loc) { return *position(levels(loc.side), loc.side, loc.price); }

  void rest(OrderId id, Side side, Price price, Qty qty) {
    Levels& v = levels(side);
    auto pos = position(v, side, price);
    if (pos == v.end() || pos->price != price) pos = v.insert(pos, Level{price, 0, Queue{}});
    pos->queue.push_back(Order{id, qty});
    pos->total += qty;
    index_.insert(id, Locator{side, price, std::prev(pos->queue.end())});
  }

  void erase(OrderId id, const Locator& loc) {
    Levels& v = levels(loc.side);
    auto pos = position(v, loc.side, loc.price);
    pos->total -= loc.it->qty;
    pos->queue.erase(loc.it);
    if (pos->queue.empty()) v.erase(pos);
    index_.erase(id);
  }

  Qty match(OrderId taker, Side side, std::optional<Price> limit, Qty qty,
            std::vector<Trade>& trades) {
    const Side book_side = opposite(side);
    Levels& v = levels(book_side);
    while (qty > 0 && !v.empty()) {
      Level& level = v.back();
      // A buyer takes asks at or below its limit; a seller takes bids at or above.
      if (limit && (side == Side::Buy ? level.price > *limit : level.price < *limit)) break;
      while (qty > 0 && !level.queue.empty()) {
        Order& maker = level.queue.front();
        const Qty fill = maker.qty < qty ? maker.qty : qty;
        trades.push_back(Trade{maker.id, taker, level.price, fill});
        maker.qty -= fill;
        level.total -= fill;
        qty -= fill;
        if (maker.qty == 0) {
          index_.erase(maker.id);
          level.queue.pop_front();
        }
      }
      if (level.queue.empty()) v.pop_back();
    }
    return qty;
  }

  Levels bids_;  // ascending: best (highest) at the back
  Levels asks_;  // descending: best (lowest) at the back
  typename Index::template type<Locator, Alloc> index_;
};

// --- Book with pooled orders and compact levels --------------------------------

// Same sorted-vector levels as FlatBook, but orders live in one pooled array
// and link to each other by index. A level is then a plain 32-byte struct
// (price, total, first and last order), so inserting or erasing a level deep
// in the book is a memmove instead of moving std::list objects one by one.
// Freed order slots are reused through a free list: the pool.
template <class Index = FlatIndex>
class PoolBook {
 public:
  using OrderView = OrderBook::OrderView;
  using LevelView = OrderBook::LevelView;
  using Snapshot = OrderBook::Snapshot;

  Status limit(OrderId id, Side side, Price price, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    if (index_.contains(id)) return Status::DuplicateId;
    qty = match(id, side, price, qty, trades);
    if (qty > 0) rest(id, side, price, qty);
    return Status::Ok;
  }

  Status market(OrderId id, Side side, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    match(id, side, std::nullopt, qty, trades);
    return Status::Ok;
  }

  Status cancel(OrderId id) {
    const std::uint32_t* n = index_.find(id);
    if (n == nullptr) return Status::UnknownId;
    remove(*n);
    return Status::Ok;
  }

  Status modify(OrderId id, Price price, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    const std::uint32_t* n = index_.find(id);
    if (n == nullptr) return Status::UnknownId;
    Node& node = nodes_[*n];
    if (price == node.price && qty <= node.qty) {
      level_of(node).total -= node.qty - qty;
      node.qty = qty;
      return Status::Ok;
    }
    const Side side = node.side;
    remove(*n);
    return limit(id, side, price, qty, trades);
  }

  Status add_resting(OrderId id, Side side, Price price, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    if (index_.contains(id)) return Status::DuplicateId;
    rest(id, side, price, qty);
    return Status::Ok;
  }

  Status reduce(OrderId id, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    const std::uint32_t* n = index_.find(id);
    if (n == nullptr) return Status::UnknownId;
    Node& node = nodes_[*n];
    if (qty > node.qty) return Status::Overfill;
    if (qty == node.qty) {
      remove(*n);
    } else {
      node.qty -= qty;
      level_of(node).total -= qty;
    }
    return Status::Ok;
  }

  Status replace(OrderId old_id, OrderId new_id, Price price, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    const std::uint32_t* n = index_.find(old_id);
    if (n == nullptr) return Status::UnknownId;
    if (new_id != old_id && index_.contains(new_id)) return Status::DuplicateId;
    const Side side = nodes_[*n].side;
    remove(*n);
    rest(new_id, side, price, qty);
    return Status::Ok;
  }

  std::optional<Price> best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.back().price;
  }
  std::optional<Price> best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.back().price;
  }

  std::optional<OrderView> find(OrderId id) const {
    const std::uint32_t* n = index_.find(id);
    if (n == nullptr) return std::nullopt;
    const Node& node = nodes_[*n];
    return OrderView{id, node.side, node.price, node.qty};
  }

  Qty volume_at(Side side, Price price) const {
    const Levels& v = levels(side);
    const std::size_t i = position(v, side, price);
    return i < v.size() && v[i].price == price ? v[i].total : 0;
  }

  std::size_t order_count() const noexcept { return index_.size(); }
  std::size_t level_count(Side side) const noexcept { return levels(side).size(); }

  std::vector<LevelView> depth(Side side, std::size_t max_levels) const {
    std::vector<LevelView> out;
    const Levels& v = levels(side);
    for (auto it = v.rbegin(); it != v.rend() && out.size() < max_levels; ++it) {
      out.push_back({it->price, it->total, it->count});
    }
    return out;
  }

  Snapshot snapshot() const {
    Snapshot s;
    for (Side side : {Side::Buy, Side::Sell}) {
      auto& out = side == Side::Buy ? s.bids : s.asks;
      const Levels& v = levels(side);
      for (auto it = v.rbegin(); it != v.rend(); ++it) {
        auto& dst = out.emplace_back();
        dst.price = it->price;
        for (std::uint32_t n = it->head; n != kNil; n = nodes_[n].next) {
          dst.queue.emplace_back(nodes_[n].id, nodes_[n].qty);
        }
      }
    }
    return s;
  }

  bool check_invariants(std::string* why = nullptr) const {
    std::ostringstream err;
    std::size_t orders = 0;
    for (Side side : {Side::Buy, Side::Sell}) {
      const Levels& v = levels(side);
      for (std::size_t i = 0; i < v.size(); ++i) {
        const Level& lvl = v[i];
        if (i > 0 && !worse(side, v[i - 1].price, lvl.price)) {
          err << "levels out of order at " << lvl.price << "; ";
        }
        if (lvl.count == 0 || lvl.head == kNil) err << "empty level at " << lvl.price << "; ";
        Qty total = 0;
        std::uint32_t count = 0, prev = kNil;
        for (std::uint32_t n = lvl.head; n != kNil; prev = n, n = nodes_[n].next) {
          const Node& node = nodes_[n];
          ++orders;
          ++count;
          total += node.qty;
          if (node.qty <= 0) err << "order " << node.id << " has qty " << node.qty << "; ";
          if (node.prev != prev) err << "order " << node.id << " has a bad back link; ";
          if (node.side != side || node.price != lvl.price) {
            err << "order " << node.id << " is filed under the wrong level; ";
          }
          const std::uint32_t* at = index_.find(node.id);
          if (at == nullptr || *at != n) err << "order " << node.id << " has a stale index; ";
        }
        if (prev != lvl.tail) err << "level " << lvl.price << " tail is wrong; ";
        if (count != lvl.count) err << "level " << lvl.price << " count is wrong; ";
        if (total != lvl.total) {
          err << "level " << lvl.price << " total " << lvl.total << " != " << total << "; ";
        }
      }
    }
    if (orders != index_.size()) {
      err << "index has " << index_.size() << " entries but book has " << orders << "; ";
    }
    const std::string msg = err.str();
    if (why) *why = msg;
    return msg.empty();
  }

 private:
  static constexpr std::uint32_t kNil = 0xFFFFFFFF;

  struct Node {
    OrderId id;
    Qty qty;
    Price price;
    std::uint32_t prev;
    std::uint32_t next;  // also links the free list
    Side side;
  };
  struct Level {
    Price price;
    Qty total;
    std::uint32_t head;
    std::uint32_t tail;
    std::uint32_t count;
  };
  static_assert(std::is_trivially_copyable_v<Level>);
  using Levels = std::vector<Level>;

  static bool worse(Side side, Price a, Price b) noexcept {
    return side == Side::Buy ? a < b : a > b;
  }
  Levels& levels(Side side) noexcept { return side == Side::Buy ? bids_ : asks_; }
  const Levels& levels(Side side) const noexcept { return side == Side::Buy ? bids_ : asks_; }

  // Index of the first level that is not worse than `price`. Most activity is
  // within a few levels of the best price, at the back, so look there first.
  static std::size_t position(const Levels& v, Side side, Price price) noexcept {
    const std::size_t n = v.size();
    const std::size_t near = n < 8 ? n : 8;
    for (std::size_t k = 1; k <= near; ++k) {
      if (worse(side, v[n - k].price, price)) return n - k + 1;
    }
    if (near == n) return 0;
    const auto it =
        std::lower_bound(v.begin(), v.end() - static_cast<std::ptrdiff_t>(near), price,
                         [side](const Level& l, Price p) { return worse(side, l.price, p); });
    return static_cast<std::size_t>(it - v.begin());
  }

  Level& level_of(const Node& node) {
    Levels& v = levels(node.side);
    return v[position(v, node.side, node.price)];
  }

  std::uint32_t alloc() {
    if (free_ != kNil) {
      const std::uint32_t n = free_;
      free_ = nodes_[n].next;
      return n;
    }
    nodes_.emplace_back();
    return static_cast<std::uint32_t>(nodes_.size() - 1);
  }

  void release(std::uint32_t n) noexcept {
    nodes_[n].next = free_;
    free_ = n;
  }

  void rest(OrderId id, Side side, Price price, Qty qty) {
    Levels& v = levels(side);
    std::size_t i = position(v, side, price);
    if (i == v.size() || v[i].price != price) {
      v.insert(v.begin() + static_cast<std::ptrdiff_t>(i), Level{price, 0, kNil, kNil, 0});
    }
    const std::uint32_t n = alloc();
    Level& lvl = v[i];
    nodes_[n] = Node{id, qty, price, lvl.tail, kNil, side};
    if (lvl.tail != kNil) {
      nodes_[lvl.tail].next = n;
    } else {
      lvl.head = n;
    }
    lvl.tail = n;
    lvl.total += qty;
    ++lvl.count;
    index_.insert(id, n);
  }

  void remove(std::uint32_t n) {
    const Node node = nodes_[n];
    Levels& v = levels(node.side);
    const std::size_t i = position(v, node.side, node.price);
    Level& lvl = v[i];
    if (node.prev != kNil) {
      nodes_[node.prev].next = node.next;
    } else {
      lvl.head = node.next;
    }
    if (node.next != kNil) {
      nodes_[node.next].prev = node.prev;
    } else {
      lvl.tail = node.prev;
    }
    lvl.total -= node.qty;
    if (--lvl.count == 0) v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
    index_.erase(node.id);
    release(n);
  }

  Qty match(OrderId taker, Side side, std::optional<Price> limit, Qty qty,
            std::vector<Trade>& trades) {
    Levels& v = levels(opposite(side));
    while (qty > 0 && !v.empty()) {
      Level& lvl = v.back();
      // A buyer takes asks at or below its limit; a seller takes bids at or above.
      if (limit && (side == Side::Buy ? lvl.price > *limit : lvl.price < *limit)) break;
      while (qty > 0 && lvl.head != kNil) {
        const std::uint32_t n = lvl.head;
        Node& maker = nodes_[n];
        const Qty fill = maker.qty < qty ? maker.qty : qty;
        trades.push_back(Trade{maker.id, taker, lvl.price, fill});
        maker.qty -= fill;
        lvl.total -= fill;
        qty -= fill;
        if (maker.qty == 0) {
          lvl.head = maker.next;
          if (lvl.head != kNil) {
            nodes_[lvl.head].prev = kNil;
          } else {
            lvl.tail = kNil;
          }
          --lvl.count;
          index_.erase(maker.id);
          release(n);
        }
      }
      if (lvl.head == kNil) v.pop_back();
    }
    return qty;
  }

  std::vector<Node> nodes_;
  std::uint32_t free_ = kNil;
  Levels bids_;  // ascending: best (highest) at the back
  Levels asks_;  // descending: best (lowest) at the back
  typename Index::template type<std::uint32_t, StdAlloc> index_;
};

// --- Book with stable level slots ----------------------------------------------

// Like PoolBook, but level data also lives in a pool with stable slots, and
// every order records its level's slot. Executions and cancels, most of the
// feed, then reach their level directly with no search. The sorted vector
// per side holds only (price, slot) pairs and is touched only when a level is
// created or removed, or when an add needs to find its level.
template <class Index = FlatIndex>
class LadderBook {
 public:
  using OrderView = OrderBook::OrderView;
  using LevelView = OrderBook::LevelView;
  using Snapshot = OrderBook::Snapshot;

  Status limit(OrderId id, Side side, Price price, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    if (index_.contains(id)) return Status::DuplicateId;
    qty = match(id, side, price, qty, trades);
    if (qty > 0) rest(id, side, price, qty);
    return Status::Ok;
  }

  Status market(OrderId id, Side side, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    match(id, side, std::nullopt, qty, trades);
    return Status::Ok;
  }

  Status cancel(OrderId id) {
    const std::uint32_t* n = index_.find(id);
    if (n == nullptr) return Status::UnknownId;
    remove(*n);
    return Status::Ok;
  }

  Status modify(OrderId id, Price price, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    const std::uint32_t* n = index_.find(id);
    if (n == nullptr) return Status::UnknownId;
    Node& node = nodes_[*n];
    Level& lvl = levels_[node.level];
    if (price == lvl.price && qty <= node.qty) {
      lvl.total -= node.qty - qty;
      node.qty = qty;
      return Status::Ok;
    }
    const Side side = lvl.side;
    remove(*n);
    return limit(id, side, price, qty, trades);
  }

  Status add_resting(OrderId id, Side side, Price price, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    if (index_.contains(id)) return Status::DuplicateId;
    rest(id, side, price, qty);
    return Status::Ok;
  }

  Status reduce(OrderId id, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    const std::uint32_t* n = index_.find(id);
    if (n == nullptr) return Status::UnknownId;
    Node& node = nodes_[*n];
    if (qty > node.qty) return Status::Overfill;
    if (qty == node.qty) {
      remove(*n);
    } else {
      node.qty -= qty;
      levels_[node.level].total -= qty;
    }
    return Status::Ok;
  }

  Status replace(OrderId old_id, OrderId new_id, Price price, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    const std::uint32_t* n = index_.find(old_id);
    if (n == nullptr) return Status::UnknownId;
    if (new_id != old_id && index_.contains(new_id)) return Status::DuplicateId;
    const Side side = levels_[nodes_[*n].level].side;
    remove(*n);
    rest(new_id, side, price, qty);
    return Status::Ok;
  }

  std::optional<Price> best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.back().price;
  }
  std::optional<Price> best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.back().price;
  }

  std::optional<OrderView> find(OrderId id) const {
    const std::uint32_t* n = index_.find(id);
    if (n == nullptr) return std::nullopt;
    const Node& node = nodes_[*n];
    const Level& lvl = levels_[node.level];
    return OrderView{id, lvl.side, lvl.price, node.qty};
  }

  Qty volume_at(Side side, Price price) const {
    const Entries& v = entries(side);
    const std::size_t i = position(v, side, price);
    return i < v.size() && v[i].price == price ? levels_[v[i].slot].total : 0;
  }

  std::size_t order_count() const noexcept { return index_.size(); }
  std::size_t level_count(Side side) const noexcept { return entries(side).size(); }

  std::vector<LevelView> depth(Side side, std::size_t max_levels) const {
    std::vector<LevelView> out;
    const Entries& v = entries(side);
    for (auto it = v.rbegin(); it != v.rend() && out.size() < max_levels; ++it) {
      const Level& lvl = levels_[it->slot];
      out.push_back({lvl.price, lvl.total, lvl.count});
    }
    return out;
  }

  Snapshot snapshot() const {
    Snapshot s;
    for (Side side : {Side::Buy, Side::Sell}) {
      auto& out = side == Side::Buy ? s.bids : s.asks;
      const Entries& v = entries(side);
      for (auto it = v.rbegin(); it != v.rend(); ++it) {
        auto& dst = out.emplace_back();
        dst.price = it->price;
        for (std::uint32_t n = levels_[it->slot].head; n != kNil; n = nodes_[n].next) {
          dst.queue.emplace_back(nodes_[n].id, nodes_[n].qty);
        }
      }
    }
    return s;
  }

  bool check_invariants(std::string* why = nullptr) const {
    std::ostringstream err;
    std::size_t orders = 0;
    for (Side side : {Side::Buy, Side::Sell}) {
      const Entries& v = entries(side);
      for (std::size_t i = 0; i < v.size(); ++i) {
        const Level& lvl = levels_[v[i].slot];
        if (lvl.price != v[i].price || lvl.side != side) {
          err << "entry " << v[i].price << " points at the wrong level; ";
        }
        if (i > 0 && !worse(side, v[i - 1].price, v[i].price)) {
          err << "levels out of order at " << v[i].price << "; ";
        }
        if (lvl.count == 0 || lvl.head == kNil) err << "empty level at " << lvl.price << "; ";
        Qty total = 0;
        std::uint32_t count = 0, prev = kNil;
        for (std::uint32_t n = lvl.head; n != kNil; prev = n, n = nodes_[n].next) {
          const Node& node = nodes_[n];
          ++orders;
          ++count;
          total += node.qty;
          if (node.qty <= 0) err << "order " << node.id << " has qty " << node.qty << "; ";
          if (node.prev != prev) err << "order " << node.id << " has a bad back link; ";
          if (node.level != v[i].slot) err << "order " << node.id << " has the wrong level; ";
          const std::uint32_t* at = index_.find(node.id);
          if (at == nullptr || *at != n) err << "order " << node.id << " has a stale index; ";
        }
        if (prev != lvl.tail) err << "level " << lvl.price << " tail is wrong; ";
        if (count != lvl.count) err << "level " << lvl.price << " count is wrong; ";
        if (total != lvl.total) {
          err << "level " << lvl.price << " total " << lvl.total << " != " << total << "; ";
        }
      }
    }
    if (orders != index_.size()) {
      err << "index has " << index_.size() << " entries but book has " << orders << "; ";
    }
    const std::string msg = err.str();
    if (why) *why = msg;
    return msg.empty();
  }

 private:
  static constexpr std::uint32_t kNil = 0xFFFFFFFF;

  struct Node {
    OrderId id;
    Qty qty;
    std::uint32_t level;
    std::uint32_t prev;
    std::uint32_t next;  // also links the free list
  };
  struct Level {
    Price price;
    Qty total;
    std::uint32_t head;  // also links the free list
    std::uint32_t tail;
    std::uint32_t count;
    Side side;
  };
  struct Entry {
    Price price;
    std::uint32_t slot;
  };
  using Entries = std::vector<Entry>;

  static bool worse(Side side, Price a, Price b) noexcept {
    return side == Side::Buy ? a < b : a > b;
  }
  Entries& entries(Side side) noexcept { return side == Side::Buy ? bids_ : asks_; }
  const Entries& entries(Side side) const noexcept { return side == Side::Buy ? bids_ : asks_; }

  // Index of the first entry that is not worse than `price`; checks the few
  // entries nearest the best price before a binary search.
  static std::size_t position(const Entries& v, Side side, Price price) noexcept {
    const std::size_t n = v.size();
    const std::size_t near = n < 8 ? n : 8;
    for (std::size_t k = 1; k <= near; ++k) {
      if (worse(side, v[n - k].price, price)) return n - k + 1;
    }
    if (near == n) return 0;
    const auto it =
        std::lower_bound(v.begin(), v.end() - static_cast<std::ptrdiff_t>(near), price,
                         [side](const Entry& e, Price p) { return worse(side, e.price, p); });
    return static_cast<std::size_t>(it - v.begin());
  }

  std::uint32_t alloc_node() {
    if (free_node_ != kNil) {
      const std::uint32_t n = free_node_;
      free_node_ = nodes_[n].next;
      return n;
    }
    nodes_.emplace_back();
    return static_cast<std::uint32_t>(nodes_.size() - 1);
  }

  std::uint32_t alloc_level(Side side, Price price) {
    std::uint32_t l;
    if (free_level_ != kNil) {
      l = free_level_;
      free_level_ = levels_[l].head;
    } else {
      levels_.emplace_back();
      l = static_cast<std::uint32_t>(levels_.size() - 1);
    }
    levels_[l] = Level{price, 0, kNil, kNil, 0, side};
    return l;
  }

  void rest(OrderId id, Side side, Price price, Qty qty) {
    Entries& v = entries(side);
    const std::size_t i = position(v, side, price);
    std::uint32_t l;
    if (i < v.size() && v[i].price == price) {
      l = v[i].slot;
    } else {
      l = alloc_level(side, price);
      v.insert(v.begin() + static_cast<std::ptrdiff_t>(i), Entry{price, l});
    }
    const std::uint32_t n = alloc_node();
    Level& lvl = levels_[l];
    nodes_[n] = Node{id, qty, l, lvl.tail, kNil};
    if (lvl.tail != kNil) {
      nodes_[lvl.tail].next = n;
    } else {
      lvl.head = n;
    }
    lvl.tail = n;
    lvl.total += qty;
    ++lvl.count;
    index_.insert(id, n);
  }

  void remove(std::uint32_t n) {
    const Node node = nodes_[n];
    Level& lvl = levels_[node.level];
    if (node.prev != kNil) {
      nodes_[node.prev].next = node.next;
    } else {
      lvl.head = node.next;
    }
    if (node.next != kNil) {
      nodes_[node.next].prev = node.prev;
    } else {
      lvl.tail = node.prev;
    }
    lvl.total -= node.qty;
    if (--lvl.count == 0) {
      Entries& v = entries(lvl.side);
      v.erase(v.begin() + static_cast<std::ptrdiff_t>(position(v, lvl.side, lvl.price)));
      lvl.head = free_level_;
      free_level_ = node.level;
    }
    index_.erase(node.id);
    nodes_[n].next = free_node_;
    free_node_ = n;
  }

  Qty match(OrderId taker, Side side, std::optional<Price> limit, Qty qty,
            std::vector<Trade>& trades) {
    Entries& v = entries(opposite(side));
    while (qty > 0 && !v.empty()) {
      const Entry best = v.back();
      // A buyer takes asks at or below its limit; a seller takes bids at or above.
      if (limit && (side == Side::Buy ? best.price > *limit : best.price < *limit)) break;
      Level& lvl = levels_[best.slot];
      while (qty > 0 && lvl.head != kNil) {
        const std::uint32_t n = lvl.head;
        Node& maker = nodes_[n];
        const Qty fill = maker.qty < qty ? maker.qty : qty;
        trades.push_back(Trade{maker.id, taker, best.price, fill});
        maker.qty -= fill;
        lvl.total -= fill;
        qty -= fill;
        if (maker.qty == 0) {
          lvl.head = maker.next;
          if (lvl.head != kNil) {
            nodes_[lvl.head].prev = kNil;
          } else {
            lvl.tail = kNil;
          }
          --lvl.count;
          index_.erase(maker.id);
          maker.next = free_node_;
          free_node_ = n;
        }
      }
      if (lvl.head == kNil) {
        v.pop_back();
        lvl.head = free_level_;
        free_level_ = best.slot;
      }
    }
    return qty;
  }

  std::vector<Node> nodes_;
  std::vector<Level> levels_;
  std::uint32_t free_node_ = kNil;
  std::uint32_t free_level_ = kNil;
  Entries bids_;  // ascending: best (highest) at the back
  Entries asks_;  // descending: best (lowest) at the back
  typename Index::template type<std::uint32_t, StdAlloc> index_;
};

}  // namespace minilob
