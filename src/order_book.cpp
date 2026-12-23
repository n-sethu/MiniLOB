#include "minilob/order_book.hpp"

#include <sstream>
#include <type_traits>

namespace minilob {

template <class Book>
void OrderBook::rest(Book& book, OrderId id, Side side, Price price, Qty qty) {
  Level& level = book[price];
  level.queue.push_back(Order{id, qty});
  level.total += qty;
  index_.emplace(id, Locator{side, price, &level, std::prev(level.queue.end())});
}

template <class Book>
Qty OrderBook::match(Book& book, OrderId taker, std::optional<Price> limit, Qty qty,
                     std::vector<Trade>& trades) {
  while (qty > 0 && !book.empty()) {
    auto level_it = book.begin();
    if (limit) {
      // A seller takes bids priced at or above its limit; a buyer takes asks
      // priced at or below it.
      const bool crosses =
          std::is_same_v<Book, Bids> ? level_it->first >= *limit : level_it->first <= *limit;
      if (!crosses) break;
    }
    Level& level = level_it->second;
    while (qty > 0 && !level.queue.empty()) {
      Order& maker = level.queue.front();
      const Qty fill = maker.qty < qty ? maker.qty : qty;
      trades.push_back(Trade{maker.id, taker, level_it->first, fill});
      maker.qty -= fill;
      level.total -= fill;
      qty -= fill;
      if (maker.qty == 0) {
        index_.erase(maker.id);
        level.queue.pop_front();
      }
    }
    if (level.queue.empty()) book.erase(level_it);
  }
  return qty;
}

void OrderBook::erase(std::unordered_map<OrderId, Locator>::iterator pos) {
  const Locator loc = pos->second;
  loc.level->total -= loc.it->qty;
  loc.level->queue.erase(loc.it);
  if (loc.level->queue.empty()) {
    if (loc.side == Side::Buy) {
      bids_.erase(loc.price);
    } else {
      asks_.erase(loc.price);
    }
  }
  index_.erase(pos);
}

Status OrderBook::limit(OrderId id, Side side, Price price, Qty qty, std::vector<Trade>& trades) {
  if (qty <= 0) return Status::InvalidQty;
  if (index_.contains(id)) return Status::DuplicateId;
  if (side == Side::Buy) {
    qty = match(asks_, id, price, qty, trades);
    if (qty > 0) rest(bids_, id, side, price, qty);
  } else {
    qty = match(bids_, id, price, qty, trades);
    if (qty > 0) rest(asks_, id, side, price, qty);
  }
  return Status::Ok;
}

Status OrderBook::market(OrderId id, Side side, Qty qty, std::vector<Trade>& trades) {
  if (qty <= 0) return Status::InvalidQty;
  if (side == Side::Buy) {
    match(asks_, id, std::nullopt, qty, trades);
  } else {
    match(bids_, id, std::nullopt, qty, trades);
  }
  return Status::Ok;
}

Status OrderBook::cancel(OrderId id) {
  auto pos = index_.find(id);
  if (pos == index_.end()) return Status::UnknownId;
  erase(pos);
  return Status::Ok;
}

Status OrderBook::modify(OrderId id, Price price, Qty qty, std::vector<Trade>& trades) {
  if (qty <= 0) return Status::InvalidQty;
  auto pos = index_.find(id);
  if (pos == index_.end()) return Status::UnknownId;
  Locator& loc = pos->second;
  if (price == loc.price && qty <= loc.it->qty) {
    loc.level->total -= loc.it->qty - qty;
    loc.it->qty = qty;
    return Status::Ok;
  }
  const Side side = loc.side;
  erase(pos);
  return limit(id, side, price, qty, trades);
}

Status OrderBook::add_resting(OrderId id, Side side, Price price, Qty qty) {
  if (qty <= 0) return Status::InvalidQty;
  if (index_.contains(id)) return Status::DuplicateId;
  if (side == Side::Buy) {
    rest(bids_, id, side, price, qty);
  } else {
    rest(asks_, id, side, price, qty);
  }
  return Status::Ok;
}

Status OrderBook::reduce(OrderId id, Qty qty) {
  if (qty <= 0) return Status::InvalidQty;
  auto pos = index_.find(id);
  if (pos == index_.end()) return Status::UnknownId;
  Locator& loc = pos->second;
  if (qty > loc.it->qty) return Status::Overfill;
  if (qty == loc.it->qty) {
    erase(pos);
  } else {
    loc.it->qty -= qty;
    loc.level->total -= qty;
  }
  return Status::Ok;
}

Status OrderBook::replace(OrderId old_id, OrderId new_id, Price price, Qty qty) {
  if (qty <= 0) return Status::InvalidQty;
  auto pos = index_.find(old_id);
  if (pos == index_.end()) return Status::UnknownId;
  if (new_id != old_id && index_.contains(new_id)) return Status::DuplicateId;
  const Side side = pos->second.side;
  erase(pos);
  return add_resting(new_id, side, price, qty);
}

std::optional<Price> OrderBook::best_bid() const {
  if (bids_.empty()) return std::nullopt;
  return bids_.begin()->first;
}

std::optional<Price> OrderBook::best_ask() const {
  if (asks_.empty()) return std::nullopt;
  return asks_.begin()->first;
}

std::optional<OrderBook::OrderView> OrderBook::find(OrderId id) const {
  auto pos = index_.find(id);
  if (pos == index_.end()) return std::nullopt;
  const Locator& loc = pos->second;
  return OrderView{id, loc.side, loc.price, loc.it->qty};
}

Qty OrderBook::volume_at(Side side, Price price) const {
  if (side == Side::Buy) {
    auto it = bids_.find(price);
    return it == bids_.end() ? 0 : it->second.total;
  }
  auto it = asks_.find(price);
  return it == asks_.end() ? 0 : it->second.total;
}

std::size_t OrderBook::level_count(Side side) const noexcept {
  return side == Side::Buy ? bids_.size() : asks_.size();
}

namespace {

template <class Book, class Out>
void collect_depth(const Book& book, std::size_t max_levels, Out& out) {
  for (const auto& [price, level] : book) {
    if (out.size() >= max_levels) break;
    out.push_back({price, level.total, level.queue.size()});
  }
}

template <class Book, class Out>
void collect_snapshot(const Book& book, Out& out) {
  for (const auto& [price, level] : book) {
    auto& dst = out.emplace_back();
    dst.price = price;
    for (const auto& o : level.queue) dst.queue.emplace_back(o.id, o.qty);
  }
}

}  // namespace

std::vector<OrderBook::LevelView> OrderBook::depth(Side side, std::size_t max_levels) const {
  std::vector<LevelView> out;
  if (side == Side::Buy) {
    collect_depth(bids_, max_levels, out);
  } else {
    collect_depth(asks_, max_levels, out);
  }
  return out;
}

OrderBook::Snapshot OrderBook::snapshot() const {
  Snapshot s;
  collect_snapshot(bids_, s.bids);
  collect_snapshot(asks_, s.asks);
  return s;
}

bool OrderBook::check_invariants(std::string* why) const {
  std::ostringstream err;
  std::size_t orders = 0;
  auto check_side = [&](const auto& book, Side side) {
    for (const auto& [price, level] : book) {
      if (level.queue.empty()) err << "empty level at " << price << "; ";
      Qty total = 0;
      for (auto it = level.queue.begin(); it != level.queue.end(); ++it) {
        ++orders;
        if (it->qty <= 0) err << "order " << it->id << " has qty " << it->qty << "; ";
        total += it->qty;
        auto pos = index_.find(it->id);
        if (pos == index_.end()) {
          err << "order " << it->id << " missing from index; ";
        } else if (pos->second.side != side || pos->second.price != price || pos->second.it != it ||
                   pos->second.level != &level) {
          err << "order " << it->id << " has a stale locator; ";
        }
      }
      if (total != level.total) {
        err << "level " << price << " total " << level.total << " != " << total << "; ";
      }
    }
  };
  check_side(bids_, Side::Buy);
  check_side(asks_, Side::Sell);
  if (orders != index_.size()) {
    err << "index has " << index_.size() << " entries but book has " << orders << "; ";
  }
  const std::string msg = err.str();
  if (why) *why = msg;
  return msg.empty();
}

}  // namespace minilob
