#pragma once

// A deliberately naive order book used only as a test oracle: one flat vector
// of orders, linear scans for everything, and time priority from a sequence
// number. Too slow for real use, but short enough to check by eye, and it
// shares no code or data structures with OrderBook.

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

#include "minilob/order_book.hpp"

namespace minilob::test {

class NaiveBook {
 public:
  Status limit(OrderId id, Side side, Price price, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    if (find(id)) return Status::DuplicateId;
    qty = match(id, side, price, qty, trades);
    if (qty > 0) orders_.push_back({id, side, price, qty, seq_++});
    return Status::Ok;
  }

  Status market(OrderId id, Side side, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    match(id, side, std::nullopt, qty, trades);
    return Status::Ok;
  }

  Status cancel(OrderId id) {
    auto it = find(id);
    if (!it) return Status::UnknownId;
    orders_.erase(*it);
    return Status::Ok;
  }

  Status modify(OrderId id, Price price, Qty qty, std::vector<Trade>& trades) {
    if (qty <= 0) return Status::InvalidQty;
    auto it = find(id);
    if (!it) return Status::UnknownId;
    if ((*it)->price == price && qty <= (*it)->qty) {
      (*it)->qty = qty;
      return Status::Ok;
    }
    const Side side = (*it)->side;
    orders_.erase(*it);
    return limit(id, side, price, qty, trades);
  }

  Status add_resting(OrderId id, Side side, Price price, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    if (find(id)) return Status::DuplicateId;
    orders_.push_back({id, side, price, qty, seq_++});
    return Status::Ok;
  }

  Status reduce(OrderId id, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    auto it = find(id);
    if (!it) return Status::UnknownId;
    if (qty > (*it)->qty) return Status::Overfill;
    (*it)->qty -= qty;
    if ((*it)->qty == 0) orders_.erase(*it);
    return Status::Ok;
  }

  Status replace(OrderId old_id, OrderId new_id, Price price, Qty qty) {
    if (qty <= 0) return Status::InvalidQty;
    auto it = find(old_id);
    if (!it) return Status::UnknownId;
    if (new_id != old_id && find(new_id)) return Status::DuplicateId;
    const Side side = (*it)->side;
    orders_.erase(*it);
    return add_resting(new_id, side, price, qty);
  }

  std::optional<Price> best(Side side) const {
    std::optional<Price> b;
    for (const auto& o : orders_) {
      if (o.side != side) continue;
      if (!b || (side == Side::Buy ? o.price > *b : o.price < *b)) b = o.price;
    }
    return b;
  }

  std::size_t order_count() const { return orders_.size(); }

  OrderBook::Snapshot snapshot() const {
    std::vector<O> sorted = orders_;
    std::sort(sorted.begin(), sorted.end(), [](const O& a, const O& b) {
      if (a.price != b.price) return a.price < b.price;
      return a.seq < b.seq;
    });
    OrderBook::Snapshot s;
    for (const auto& o : sorted) {
      auto& levels = o.side == Side::Buy ? s.bids : s.asks;
      auto lvl = std::find_if(levels.begin(), levels.end(),
                              [&](const auto& l) { return l.price == o.price; });
      if (lvl == levels.end()) {
        levels.push_back({o.price, {}});
        lvl = levels.end() - 1;
      }
      lvl->queue.emplace_back(o.id, o.qty);
    }
    std::reverse(s.bids.begin(), s.bids.end());  // bids best (highest) first
    return s;
  }

 private:
  struct O {
    OrderId id;
    Side side;
    Price price;
    Qty qty;
    std::uint64_t seq;
  };
  using It = std::vector<O>::iterator;

  std::optional<It> find(OrderId id) {
    auto it = std::find_if(orders_.begin(), orders_.end(), [&](const O& o) { return o.id == id; });
    if (it == orders_.end()) return std::nullopt;
    return it;
  }

  Qty match(OrderId taker, Side side, std::optional<Price> limit, Qty qty,
            std::vector<Trade>& trades) {
    while (qty > 0) {
      // Best opposite order: best price, then earliest sequence number.
      auto best = orders_.end();
      for (auto it = orders_.begin(); it != orders_.end(); ++it) {
        if (it->side == side) continue;
        if (limit && (side == Side::Buy ? it->price > *limit : it->price < *limit)) continue;
        if (best == orders_.end()) {
          best = it;
          continue;
        }
        const bool better = side == Side::Buy ? it->price < best->price : it->price > best->price;
        if (better || (it->price == best->price && it->seq < best->seq)) best = it;
      }
      if (best == orders_.end()) break;
      const Qty fill = std::min(qty, best->qty);
      trades.push_back(Trade{best->id, taker, best->price, fill});
      best->qty -= fill;
      qty -= fill;
      if (best->qty == 0) orders_.erase(best);
    }
    return qty;
  }

  std::vector<O> orders_;
  std::uint64_t seq_ = 0;
};

}  // namespace minilob::test
