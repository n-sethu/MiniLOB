// Replays an ITCH 5.0 day and writes one row per stock per second of market
// hours (09:30:00 to 16:00:00) with the book's top five levels and running
// totals of order flow.
//
//   lob_features FILE --symbols AAPL,MSFT,... --date YYYY-MM-DD --out FILE.csv
//
// Running totals (cum_*) only ever grow, so any window's value is the
// difference of two rows. ml/ builds windowed features and labels from them.
//
// Order flow imbalance (Cont, Kukanov and Stoikov, 2014) is updated after
// every book change, from the best bid and ask and their sizes:
//   e = [Pb >= Pb'] qb - [Pb <= Pb'] qb' - [Pa <= Pa'] qa + [Pa >= Pa'] qa'
// where primed values are from just before the change.

#include <cstdint>
#include <cstdio>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "minilob/itch.hpp"
#include "minilob/replay.hpp"

namespace {

using namespace minilob;

constexpr std::uint64_t kSecond = 1'000'000'000;
constexpr std::uint64_t kOpen = (9 * 3600 + 30 * 60) * kSecond;
constexpr std::uint64_t kClose = 16 * 3600 * kSecond;
constexpr std::size_t kLevels = 5;

struct Flow {
  bool have_prev = false;
  Price prev_bid = 0, prev_ask = 0;
  Qty prev_bid_size = 0, prev_ask_size = 0;
  std::int64_t cum_ofi = 0;
  std::int64_t cum_buy_volume = 0;   // executions against resting asks
  std::int64_t cum_sell_volume = 0;  // executions against resting bids
  std::int64_t cum_trades = 0;
  std::int64_t cum_updates = 0;
};

void update_ofi(Flow& f, const OrderBook& book) {
  const auto bid = book.best_bid();
  const auto ask = book.best_ask();
  if (!bid || !ask) {
    f.have_prev = false;
    return;
  }
  const Qty qb = book.volume_at(Side::Buy, *bid);
  const Qty qa = book.volume_at(Side::Sell, *ask);
  if (f.have_prev) {
    std::int64_t e = 0;
    if (*bid >= f.prev_bid) e += qb;
    if (*bid <= f.prev_bid) e -= f.prev_bid_size;
    if (*ask <= f.prev_ask) e -= qa;
    if (*ask >= f.prev_ask) e += f.prev_ask_size;
    f.cum_ofi += e;
  }
  f.have_prev = true;
  f.prev_bid = *bid;
  f.prev_ask = *ask;
  f.prev_bid_size = qb;
  f.prev_ask_size = qa;
}

std::vector<std::string> split(std::string_view s) {
  std::vector<std::string> out;
  while (!s.empty()) {
    const auto comma = s.find(',');
    if (comma != 0) out.emplace_back(s.substr(0, comma));
    if (comma == std::string_view::npos) break;
    s.remove_prefix(comma + 1);
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  std::string path, out_path, date;
  std::vector<std::string> symbols;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--symbols" && i + 1 < argc) {
      symbols = split(argv[++i]);
    } else if (a == "--out" && i + 1 < argc) {
      out_path = argv[++i];
    } else if (a == "--date" && i + 1 < argc) {
      date = argv[++i];
    } else if (path.empty()) {
      path = a;
    } else {
      std::cerr << "unexpected argument " << a << "\n";
      return 2;
    }
  }
  if (path.empty() || out_path.empty() || date.empty() || symbols.empty()) {
    std::cerr << "usage: lob_features FILE --symbols A,B,... --date YYYY-MM-DD --out FILE.csv\n";
    return 2;
  }

  FILE* out = std::fopen(out_path.c_str(), "w");
  if (out == nullptr) {
    std::cerr << "cannot write " << out_path << "\n";
    return 1;
  }
  std::fprintf(out, "date,symbol,second");
  for (std::size_t i = 1; i <= kLevels; ++i) std::fprintf(out, ",bid%zu,bid_size%zu", i, i);
  for (std::size_t i = 1; i <= kLevels; ++i) std::fprintf(out, ",ask%zu,ask_size%zu", i, i);
  std::fprintf(out,
               ",cum_ofi,cum_buy_volume,cum_sell_volume,cum_trades,cum_updates,"
               "trading_state\n");

  Replayer replayer(symbols);
  std::vector<Flow> flow(1 << 16);
  std::uint64_t next_sample = kOpen;
  std::uint64_t rows = 0;

  auto emit = [&](std::uint64_t ts) {
    for (const SymbolState* st : replayer.symbols()) {
      const Flow& f = flow[st->locate];
      std::fprintf(out, "%s,%s,%llu", date.c_str(), st->symbol.c_str(),
                   static_cast<unsigned long long>(ts / kSecond));
      for (Side side : {Side::Buy, Side::Sell}) {
        const auto levels = st->book.depth(side, kLevels);
        for (std::size_t i = 0; i < kLevels; ++i) {
          if (i < levels.size()) {
            std::fprintf(out, ",%lld,%lld", static_cast<long long>(levels[i].price),
                         static_cast<long long>(levels[i].total));
          } else {
            std::fprintf(out, ",,0");
          }
        }
      }
      std::fprintf(out, ",%lld,%lld,%lld,%lld,%lld,%c\n", static_cast<long long>(f.cum_ofi),
                   static_cast<long long>(f.cum_buy_volume),
                   static_cast<long long>(f.cum_sell_volume), static_cast<long long>(f.cum_trades),
                   static_cast<long long>(f.cum_updates),
                   st->trading_state ? st->trading_state : '?');
      ++rows;
    }
  };

  try {
    itch::FileReader reader(path);
    itch::Bytes msg;
    while (reader.next(msg)) {
      if (msg.size() < 11) continue;
      const std::uint64_t ts = itch::load_be(msg.data() + 5, 6);
      // Snapshot the book as it stood at each whole second, before this message.
      while (ts >= next_sample && next_sample <= kClose) {
        emit(next_sample);
        next_sample += kSecond;
      }
      const auto locate = static_cast<std::uint16_t>(itch::load_be(msg.data() + 1, 2));
      const SymbolState* st = replayer.by_locate(locate);
      const char type = static_cast<char>(msg[0]);
      if (st != nullptr && (type == 'E' || type == 'C')) {
        // Which side the executed resting order was on tells who initiated.
        const auto ref = itch::load_be(msg.data() + 11, 8);
        const auto shares = static_cast<std::int64_t>(itch::load_be(msg.data() + 19, 4));
        if (const auto order = st->book.find(ref)) {
          Flow& f = flow[locate];
          (order->side == Side::Sell ? f.cum_buy_volume : f.cum_sell_volume) += shares;
          ++f.cum_trades;
        }
      }
      replayer.process(msg);
      st = replayer.by_locate(locate);
      if (st != nullptr && (type == 'A' || type == 'F' || type == 'E' || type == 'C' ||
                            type == 'X' || type == 'D' || type == 'U')) {
        Flow& f = flow[locate];
        ++f.cum_updates;
        update_ofi(f, st->book);
      }
    }
  } catch (const std::exception& e) {
    std::cerr << "error: " << e.what() << "\n";
    std::fclose(out);
    return 1;
  }
  while (next_sample <= kClose) {  // feed ended early: keep the grid complete
    emit(next_sample);
    next_sample += kSecond;
  }
  std::fclose(out);

  const auto& s = replayer.stats();
  std::cerr << date << ": " << s.messages << " messages, " << rows << " rows, "
            << (s.clean() ? "clean" : "CONSISTENCY PROBLEMS") << "\n";
  return s.clean() ? 0 : 1;
}
