#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "minilob/itch.hpp"
#include "minilob/order_book.hpp"

namespace minilob {

// Book and counters for one stock during an ITCH replay.
struct SymbolState {
  std::string symbol;
  std::uint16_t locate = 0;
  bool nasdaq_listed = false;
  char trading_state = 0;  // last 'H' message: T trading, H halted, P paused, Q quote only
  bool opening_cross_done = false;
  // Set when a Nasdaq-listed stock is halted or paused. It reopens through a
  // halt cross, and the book can cross until that auction's executions are
  // reported, so checks wait for the cross ('Q' message, type 'H').
  bool awaiting_halt_cross = false;
  // Set by an opening or halt cross. Nasdaq reports part of a cross's
  // executions (non-printable 'C' messages at the cross price) just after the
  // cross message, mixed with new orders, and the book stays crossed until
  // they arrive. Seen on real data to last well under a millisecond. Settling
  // ends when the book first uncrosses; a book still crossed kSettleNs after
  // the cross is a violation.
  bool settling_cross = false;
  std::uint64_t cross_timestamp = 0;
  static constexpr std::uint64_t kSettleNs = 1'000'000'000;
  OrderBook book;

  std::uint64_t adds = 0;
  std::uint64_t executions = 0;
  std::uint64_t executed_shares = 0;
  std::uint64_t cancels = 0;
  std::uint64_t deletes = 0;
  std::uint64_t replaces = 0;
  std::uint64_t continuous_checks = 0;  // book updates seen during continuous trading
  std::uint64_t crossed = 0;            // of those, best bid > best ask
  std::uint64_t locked = 0;             // of those, best bid == best ask
  std::uint64_t settling = 0;           // crossed updates accepted while a cross settled

  // Continuous trading: market hours, stock trading, and for Nasdaq-listed
  // stocks the opening cross (and any reopening cross after a halt) has run.
  // Before a cross, orders queue for the auction and the visible book can
  // legitimately cross.
  bool in_continuous(bool market_hours) const noexcept {
    return market_hours && trading_state == 'T' &&
           (!nasdaq_listed || (opening_cross_done && !awaiting_halt_cross));
  }
};

struct ReplayStats {
  std::uint64_t messages = 0;
  std::array<std::uint64_t, 256> by_type{};
  std::uint64_t decode_errors = 0;
  std::uint64_t unknown_id = 0;    // execute/cancel/delete/replace of an order we do not have
  std::uint64_t overfill = 0;      // removing more shares than the order has (negative size)
  std::uint64_t duplicate_id = 0;  // add of an id that is already resting
  std::uint64_t crossed = 0;       // crossed book during continuous trading
  std::uint64_t locked = 0;        // locked book during continuous trading (reported, allowed)
  std::uint64_t settling = 0;      // crossed updates accepted just after a cross (allowed)
  std::uint64_t first_timestamp = 0;
  std::uint64_t last_timestamp = 0;

  bool clean() const noexcept {
    return decode_errors == 0 && unknown_id == 0 && overfill == 0 && duplicate_id == 0 &&
           crossed == 0;
  }
};

struct Violation {
  std::uint64_t timestamp;
  std::string symbol;
  char msg_type;
  std::string what;
};

// Rebuilds per-stock order books from an ITCH 5.0 message stream and checks
// that the stream is consistent with the book at every step.
class Replayer {
 public:
  // `symbols` limits the replay to those stocks; empty means every stock.
  explicit Replayer(std::vector<std::string> symbols = {});

  void process(itch::Bytes msg);

  const ReplayStats& stats() const noexcept { return stats_; }
  const std::vector<Violation>& violations() const noexcept { return violations_; }
  bool market_hours() const noexcept { return market_hours_; }
  const SymbolState* find(std::string_view symbol) const;
  // The tracked stock with this stock locate code, or nullptr.
  const SymbolState* by_locate(std::uint16_t locate) const noexcept {
    return by_locate_[locate].get();
  }
  std::vector<const SymbolState*> symbols() const;

  // Handlers called by itch::decode.
  void on(const itch::SystemEvent& m);
  void on(const itch::StockDirectory& m);
  void on(const itch::TradingAction& m);
  void on(const itch::AddOrder& m);
  void on(const itch::OrderExecuted& m);
  void on(const itch::OrderExecutedWithPrice& m);
  void on(const itch::OrderCancel& m);
  void on(const itch::OrderDelete& m);
  void on(const itch::OrderReplace& m);
  void on(const itch::CrossTrade& m);

  static constexpr std::size_t kMaxViolations = 100;

 private:
  SymbolState* state(const itch::Header& h);
  SymbolState* create(std::uint16_t locate, std::string symbol);
  void check(Status s, const itch::Header& h, SymbolState& st);
  void after_update(const itch::Header& h, SymbolState& st);
  void violation(const itch::Header& h, const SymbolState& st, std::string what);

  std::unordered_set<std::string> wanted_;
  std::vector<std::unique_ptr<SymbolState>> by_locate_;
  ReplayStats stats_;
  std::vector<Violation> violations_;
  bool market_hours_ = false;
};

}  // namespace minilob
