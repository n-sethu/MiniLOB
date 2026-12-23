#pragma once

#include <cstddef>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "minilob/types.hpp"

namespace minilob {

// Reference limit order book: price-time priority, integer tick prices,
// one FIFO queue per price level, and an id index for O(1) average lookup.
//
// This version favours being obviously correct over being fast. It is the
// reference that every faster version must agree with.
//
// Two interfaces share the same book:
//  * Matching engine: limit / market / cancel / modify. Incoming orders match
//    against resting orders and produce trades.
//  * Feed replay: add_resting / reduce / replace. Used to rebuild an
//    exchange's book from its feed, where the exchange has already done the
//    matching and reports executions explicitly, so nothing matches locally.
class OrderBook {
 public:
  struct OrderView {
    OrderId id;
    Side side;
    Price price;
    Qty qty;
    friend bool operator==(const OrderView&, const OrderView&) = default;
  };

  struct LevelView {
    Price price;
    Qty total;
    std::size_t orders;
    friend bool operator==(const LevelView&, const LevelView&) = default;
  };

  // Complete state including queue order, for exact comparison of two books.
  struct Snapshot {
    struct Level {
      Price price;
      std::vector<std::pair<OrderId, Qty>> queue;  // front of queue first
      friend bool operator==(const Level&, const Level&) = default;
    };
    std::vector<Level> bids;  // best (highest) first
    std::vector<Level> asks;  // best (lowest) first
    friend bool operator==(const Snapshot&, const Snapshot&) = default;
  };

  // --- Matching engine -----------------------------------------------------

  // Matches against the opposite side while prices cross, then rests any
  // remainder at `price`. Trades are appended to `trades`.
  Status limit(OrderId id, Side side, Price price, Qty qty, std::vector<Trade>& trades);

  // Matches up to `qty` at any price. Any unfilled remainder is discarded.
  // `id` only labels the taker side of the trades; it never rests.
  Status market(OrderId id, Side side, Qty qty, std::vector<Trade>& trades);

  Status cancel(OrderId id);

  // Same price and smaller or equal quantity keeps time priority. Anything
  // else loses priority and is treated as a new limit order with the same id,
  // which may trade immediately.
  Status modify(OrderId id, Price price, Qty qty, std::vector<Trade>& trades);

  // --- Feed replay ---------------------------------------------------------

  // Rests an order without matching, even if it crosses the book.
  Status add_resting(OrderId id, Side side, Price price, Qty qty);

  // Removes `qty` shares (an execution or a partial cancel). The order is
  // deleted when it reaches zero. Asking for more than remains is Overfill
  // and leaves the order untouched.
  Status reduce(OrderId id, Qty qty);

  // Deletes `old_id` and rests `new_id` on the same side, at the back of the
  // queue at `price`. No matching.
  Status replace(OrderId old_id, OrderId new_id, Price price, Qty qty);

  // --- Queries -------------------------------------------------------------

  std::optional<Price> best_bid() const;
  std::optional<Price> best_ask() const;
  std::optional<OrderView> find(OrderId id) const;
  Qty volume_at(Side side, Price price) const;
  std::size_t order_count() const noexcept { return index_.size(); }
  std::size_t level_count(Side side) const noexcept;
  std::vector<LevelView> depth(Side side, std::size_t max_levels) const;
  Snapshot snapshot() const;

  // Recomputes every level total and the id index from scratch and compares
  // them with the maintained values. For tests; O(n).
  bool check_invariants(std::string* why = nullptr) const;

 private:
  struct Order {
    OrderId id;
    Qty qty;
  };
  using Queue = std::list<Order>;
  struct Level {
    Queue queue;
    Qty total = 0;
  };
  using Bids = std::map<Price, Level, std::greater<>>;
  using Asks = std::map<Price, Level, std::less<>>;

  // Map nodes never move, so a Level pointer stays valid until the level is
  // erased, and list iterators stay valid until that order is erased.
  struct Locator {
    Side side;
    Price price;
    Level* level;
    Queue::iterator it;
  };

  template <class Book>
  void rest(Book& book, OrderId id, Side side, Price price, Qty qty);

  template <class Book>
  Qty match(Book& book, OrderId taker, std::optional<Price> limit, Qty qty,
            std::vector<Trade>& trades);

  void erase(std::unordered_map<OrderId, Locator>::iterator pos);

  Bids bids_;
  Asks asks_;
  std::unordered_map<OrderId, Locator> index_;
};

}  // namespace minilob
