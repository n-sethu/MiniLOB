// Replays a Nasdaq ITCH 5.0 file (gzip or raw) through the order book and
// reports whether the feed and the rebuilt books stayed consistent.
//
//   lob_replay FILE [--symbols AAPL,MSFT] [--depth N] [--max-messages N] [--strict]
//
// FILE may be "-" for standard input.

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "minilob/itch.hpp"
#include "minilob/replay.hpp"

namespace {

void usage() {
  std::cerr << "usage: lob_replay FILE [--symbols A,B,...] [--depth N] [--max-messages N] "
               "[--strict]\n"
               "  FILE            ITCH 5.0 BinaryFILE, gzip or raw, or - for stdin\n"
               "  --symbols       only rebuild these stocks (default: every stock)\n"
               "  --depth         price levels to print per side at the end (default 5)\n"
               "  --max-messages  stop after this many messages\n"
               "  --strict        exit 1 if any consistency check failed\n";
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

std::uint64_t number(std::string_view flag, std::string_view text) {
  std::uint64_t v = 0;
  const auto* end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(text.data(), end, v);
  if (ec != std::errc{} || ptr != end) {
    std::cerr << flag << " needs a non-negative whole number, got '" << text << "'\n";
    std::exit(2);
  }
  return v;
}

std::string clock(std::uint64_t ns) {
  const std::uint64_t s = ns / 1'000'000'000;
  char buf[32];
  std::snprintf(
      buf, sizeof buf, "%02llu:%02llu:%02llu.%06llu", static_cast<unsigned long long>(s / 3600),
      static_cast<unsigned long long>(s / 60 % 60), static_cast<unsigned long long>(s % 60),
      static_cast<unsigned long long>(ns / 1000 % 1'000'000));
  return buf;
}

std::string dollars(minilob::Price p) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%lld.%04lld", static_cast<long long>(p / 10000),
                static_cast<long long>(p % 10000));
  return buf;
}

void print_book(const minilob::SymbolState& st, std::size_t depth) {
  const auto& b = st.book;
  std::cout << "\n"
            << st.symbol << "  orders=" << b.order_count() << " adds=" << st.adds
            << " executions=" << st.executions << " (" << st.executed_shares << " sh)"
            << " cancels=" << st.cancels << " deletes=" << st.deletes << " replaces=" << st.replaces
            << " crossed=" << st.crossed << " locked=" << st.locked << "/" << st.continuous_checks
            << "\n";
  if (depth == 0) return;
  const auto bids = b.depth(minilob::Side::Buy, depth);
  const auto asks = b.depth(minilob::Side::Sell, depth);
  std::printf("  %10s %12s | %-12s %-10s\n", "bid size", "bid", "ask", "ask size");
  for (std::size_t i = 0; i < depth && (i < bids.size() || i < asks.size()); ++i) {
    std::string bs, bp, ap, as;
    if (i < bids.size()) {
      bs = std::to_string(bids[i].total);
      bp = dollars(bids[i].price);
    }
    if (i < asks.size()) {
      ap = dollars(asks[i].price);
      as = std::to_string(asks[i].total);
    }
    std::printf("  %10s %12s | %-12s %-10s\n", bs.c_str(), bp.c_str(), ap.c_str(), as.c_str());
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::string path;
  std::vector<std::string> symbols;
  std::size_t depth = 5;
  std::uint64_t max_messages = 0;
  bool strict = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    auto value = [&]() -> std::string_view {
      if (i + 1 >= argc) {
        usage();
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--symbols") {
      symbols = split(value());
    } else if (arg == "--depth") {
      depth = number(arg, value());
    } else if (arg == "--max-messages") {
      max_messages = number(arg, value());
    } else if (arg == "--strict") {
      strict = true;
    } else if (arg == "-h" || arg == "--help") {
      usage();
      return 0;
    } else if (path.empty() && (arg == "-" || !arg.starts_with("-"))) {
      path = arg;
    } else {
      usage();
      return 2;
    }
  }
  if (path.empty()) {
    usage();
    return 2;
  }

  minilob::Replayer replayer(symbols);
  const auto start = std::chrono::steady_clock::now();
  bool truncated = false;
  try {
    minilob::itch::FileReader reader(path);
    minilob::itch::Bytes msg;
    while (reader.next(msg)) {
      replayer.process(msg);
      if (max_messages != 0 && reader.messages() >= max_messages) break;
    }
  } catch (const std::exception& e) {
    // A file cut short (for example a partial download) is still worth
    // reporting on, so print what was replayed before failing.
    std::cerr << "error: " << e.what() << "\n";
    truncated = true;
  }
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

  const auto& s = replayer.stats();
  std::cout << "messages        " << s.messages << "\n"
            << "feed time       " << clock(s.first_timestamp) << " to " << clock(s.last_timestamp)
            << "\n"
            << "wall time       " << secs << " s ("
            << (secs > 0 ? static_cast<double>(s.messages) / secs / 1e6 : 0.0)
            << " M msg/s, including decompression)\n"
            << "decode errors   " << s.decode_errors << "\n"
            << "unknown ids     " << s.unknown_id << "\n"
            << "overfills       " << s.overfill << "\n"
            << "duplicate ids   " << s.duplicate_id << "\n"
            << "crossed (cont.) " << s.crossed << "\n"
            << "locked (cont.)  " << s.locked << "\n"
            << "cross settling  " << s.settling << "\n";

  for (const auto& v : replayer.violations()) {
    std::cout << "  " << clock(v.timestamp) << " " << v.symbol << " '" << v.msg_type << "' "
              << v.what << "\n";
  }

  const auto books = replayer.symbols();
  if (!symbols.empty() || books.size() <= 20) {
    for (const auto* st : books) print_book(*st, depth);
  } else {
    std::cout << "\n" << books.size() << " stocks replayed; pass --symbols to print books\n";
    std::vector<const minilob::SymbolState*> crossed;
    for (const auto* st : books) {
      if (st->crossed > 0) crossed.push_back(st);
    }
    std::sort(crossed.begin(), crossed.end(),
              [](const auto* a, const auto* b) { return a->crossed > b->crossed; });
    for (std::size_t i = 0; i < crossed.size() && i < 20; ++i) {
      std::cout << "  crossed " << crossed[i]->crossed << " times: " << crossed[i]->symbol << "\n";
    }
  }

  const char* result = !s.clean()  ? "PROBLEMS FOUND"
                       : truncated ? "CLEAN SO FAR (input ended early)"
                                   : "CLEAN";
  std::cout << "\nresult          " << result << "\n";
  if (truncated) return 1;
  return strict && !s.clean() ? 1 : 0;
}
