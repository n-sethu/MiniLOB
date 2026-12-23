#include "minilob/replay.hpp"

#include <string>
#include <utility>

namespace minilob {

Replayer::Replayer(std::vector<std::string> symbols)
    : wanted_(symbols.begin(), symbols.end()), by_locate_(1 << 16) {}

void Replayer::process(itch::Bytes msg) {
  ++stats_.messages;
  if (!msg.empty()) ++stats_.by_type[msg[0]];
  if (itch::decode(msg, *this) != itch::DecodeResult::Ok) {
    ++stats_.decode_errors;
    return;
  }
  const std::uint64_t ts = itch::load_be(msg.data() + 5, 6);
  if (stats_.first_timestamp == 0) stats_.first_timestamp = ts;
  stats_.last_timestamp = ts;
}

const SymbolState* Replayer::find(std::string_view symbol) const {
  for (const auto& st : by_locate_) {
    if (st && st->symbol == symbol) return st.get();
  }
  return nullptr;
}

std::vector<const SymbolState*> Replayer::symbols() const {
  std::vector<const SymbolState*> out;
  for (const auto& st : by_locate_) {
    if (st) out.push_back(st.get());
  }
  return out;
}

SymbolState* Replayer::create(std::uint16_t locate, std::string symbol) {
  auto st = std::make_unique<SymbolState>();
  st->symbol = std::move(symbol);
  st->locate = locate;
  by_locate_[locate] = std::move(st);
  return by_locate_[locate].get();
}

// The stock locate in every header is the cheap filter: messages for stocks we
// are not tracking are dropped before touching any book.
SymbolState* Replayer::state(const itch::Header& h) {
  SymbolState* st = by_locate_[h.locate].get();
  if (st == nullptr && wanted_.empty()) {
    // Replaying everything and no directory entry was seen for this locate.
    st = create(h.locate, "#" + std::to_string(h.locate));
  }
  return st;
}

void Replayer::violation(const itch::Header& h, const SymbolState& st, std::string what) {
  if (violations_.size() < kMaxViolations) {
    violations_.push_back(Violation{h.timestamp, st.symbol, h.type, std::move(what)});
  }
}

void Replayer::check(Status s, const itch::Header& h, SymbolState& st) {
  switch (s) {
    case Status::Ok:
      return;
    case Status::UnknownId:
      ++stats_.unknown_id;
      break;
    case Status::Overfill:
      ++stats_.overfill;
      break;
    case Status::DuplicateId:
      ++stats_.duplicate_id;
      break;
    case Status::InvalidQty:
      ++stats_.decode_errors;
      break;
  }
  violation(h, st, std::string(to_string(s)));
}

void Replayer::after_update(const itch::Header& h, SymbolState& st) {
  if (!st.in_continuous(market_hours_)) return;
  ++st.continuous_checks;
  const auto bid = st.book.best_bid();
  const auto ask = st.book.best_ask();
  const bool is_crossed = bid && ask && *bid > *ask;
  if (st.settling_cross) {
    if (is_crossed && h.timestamp - st.cross_timestamp <= SymbolState::kSettleNs) {
      ++st.settling;
      ++stats_.settling;
      return;
    }
    st.settling_cross = false;
  }
  if (!bid || !ask) return;
  if (is_crossed) {
    ++st.crossed;
    ++stats_.crossed;
    violation(h, st,
              "crossed book: bid " + std::to_string(*bid) + " > ask " + std::to_string(*ask));
  } else if (*bid == *ask) {
    ++st.locked;
    ++stats_.locked;
  }
}

void Replayer::on(const itch::SystemEvent& m) {
  if (m.code == 'Q') market_hours_ = true;
  if (m.code == 'M') market_hours_ = false;
}

void Replayer::on(const itch::StockDirectory& m) {
  std::string symbol(itch::trim(m.stock));
  if (!wanted_.empty() && !wanted_.contains(symbol)) return;
  SymbolState* st = by_locate_[m.h.locate].get();
  if (st == nullptr) st = create(m.h.locate, std::move(symbol));
  st->nasdaq_listed =
      m.market_category == 'Q' || m.market_category == 'G' || m.market_category == 'S';
}

void Replayer::on(const itch::TradingAction& m) {
  SymbolState* st = state(m.h);
  if (st == nullptr) return;
  st->trading_state = m.state;
  if (m.state != 'T' && st->nasdaq_listed) st->awaiting_halt_cross = true;
}

void Replayer::on(const itch::CrossTrade& m) {
  SymbolState* st = state(m.h);
  if (st == nullptr) return;
  if (m.cross_type == 'O') st->opening_cross_done = true;
  if (m.cross_type == 'H') st->awaiting_halt_cross = false;
  if (m.cross_type == 'O' || m.cross_type == 'H') {
    st->settling_cross = true;
    st->cross_timestamp = m.h.timestamp;
  }
}

void Replayer::on(const itch::AddOrder& m) {
  SymbolState* st = state(m.h);
  if (st == nullptr) return;
  ++st->adds;
  if (m.side != 'B' && m.side != 'S') {
    ++stats_.decode_errors;
    violation(m.h, *st, std::string("bad side ") + m.side);
    return;
  }
  const Side side = m.side == 'B' ? Side::Buy : Side::Sell;
  check(st->book.add_resting(m.ref, side, m.price, m.shares), m.h, *st);
  after_update(m.h, *st);
}

void Replayer::on(const itch::OrderExecuted& m) {
  SymbolState* st = state(m.h);
  if (st == nullptr) return;
  ++st->executions;
  st->executed_shares += m.shares;
  check(st->book.reduce(m.ref, m.shares), m.h, *st);
  after_update(m.h, *st);
}

void Replayer::on(const itch::OrderExecutedWithPrice& m) {
  SymbolState* st = state(m.h);
  if (st == nullptr) return;
  ++st->executions;
  st->executed_shares += m.shares;
  check(st->book.reduce(m.ref, m.shares), m.h, *st);
  after_update(m.h, *st);
}

void Replayer::on(const itch::OrderCancel& m) {
  SymbolState* st = state(m.h);
  if (st == nullptr) return;
  ++st->cancels;
  check(st->book.reduce(m.ref, m.shares), m.h, *st);
  after_update(m.h, *st);
}

void Replayer::on(const itch::OrderDelete& m) {
  SymbolState* st = state(m.h);
  if (st == nullptr) return;
  ++st->deletes;
  check(st->book.cancel(m.ref), m.h, *st);
  after_update(m.h, *st);
}

void Replayer::on(const itch::OrderReplace& m) {
  SymbolState* st = state(m.h);
  if (st == nullptr) return;
  ++st->replaces;
  check(st->book.replace(m.old_ref, m.new_ref, m.price, m.shares), m.h, *st);
  after_update(m.h, *st);
}

}  // namespace minilob
