// Benchmarks an order book implementation on a full ITCH 5.0 day.
//
//   lob_bench FILE --book NAME [--mode throughput|latency] [--max-messages N]
//
// The file is read in large chunks. Only decoding and book updates are timed,
// so disk reads and gzip decompression are excluded. Every stock in the file
// gets its own book, as an exchange feed handler would keep.
//
// throughput: one clock read per chunk; reports messages per second.
// latency:    one clock read around every order message (add, execute,
//             cancel, delete, replace); reports percentiles. The clock on
//             Apple Silicon ticks every 41.7 ns, which limits resolution.
//
// Prints one JSON line. The fingerprint hashes every book's final state, so
// two implementations that disagree anywhere in the day print different
// fingerprints.

#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "minilob/flat_book.hpp"
#include "minilob/itch.hpp"
#include "minilob/order_book.hpp"

namespace {

using namespace minilob;
using Clock = std::chrono::steady_clock;

template <class Book>
struct Engine {
  std::vector<std::unique_ptr<Book>> books = std::vector<std::unique_ptr<Book>>(1 << 16);
  std::uint64_t errors = 0;

  Book& book(std::uint16_t locate) {
    auto& b = books[locate];
    if (!b) b = std::make_unique<Book>();
    return *b;
  }
  void check(Status s) { errors += s != Status::Ok; }

  void on(const itch::AddOrder& m) {
    check(book(m.h.locate)
              .add_resting(m.ref, m.side == 'B' ? Side::Buy : Side::Sell, m.price, m.shares));
  }
  void on(const itch::OrderExecuted& m) { check(book(m.h.locate).reduce(m.ref, m.shares)); }
  void on(const itch::OrderExecutedWithPrice& m) {
    check(book(m.h.locate).reduce(m.ref, m.shares));
  }
  void on(const itch::OrderCancel& m) { check(book(m.h.locate).reduce(m.ref, m.shares)); }
  void on(const itch::OrderDelete& m) { check(book(m.h.locate).cancel(m.ref)); }
  void on(const itch::OrderReplace& m) {
    check(book(m.h.locate).replace(m.old_ref, m.new_ref, m.price, m.shares));
  }

  std::uint64_t fingerprint() const {
    std::uint64_t h = 1469598103934665603ull;
    auto mix = [&](std::uint64_t v) {
      h ^= v;
      h *= 1099511628211ull;
    };
    for (std::size_t loc = 0; loc < books.size(); ++loc) {
      if (!books[loc]) continue;
      const Book& b = *books[loc];
      mix(loc);
      mix(b.order_count());
      for (Side s : {Side::Buy, Side::Sell}) {
        for (const auto& lvl : b.depth(s, 10)) {
          mix(static_cast<std::uint64_t>(lvl.price));
          mix(static_cast<std::uint64_t>(lvl.total));
          mix(lvl.orders);
        }
      }
    }
    return h;
  }

  std::size_t resting_orders() const {
    std::size_t n = 0;
    for (const auto& b : books) n += b ? b->order_count() : 0;
    return n;
  }
};

bool is_order_message(std::uint8_t t) {
  return t == 'A' || t == 'F' || t == 'E' || t == 'C' || t == 'X' || t == 'D' || t == 'U';
}

// Reads the file in chunks and hands back whole frames.
class Chunks {
 public:
  explicit Chunks(const std::string& path) : buf_(64u << 20) {
    file_ = gzopen(path.c_str(), "rb");
    if (file_ == nullptr) throw std::runtime_error("cannot open " + path);
    gzbuffer(file_, 4u << 20);
  }
  ~Chunks() { gzclose(file_); }

  // Returns the bytes of whole frames in the next chunk; empty at the end.
  std::string_view next() {
    std::memmove(buf_.data(), buf_.data() + used_, have_ - used_);
    have_ -= used_;
    used_ = 0;
    const int n = gzread(file_, buf_.data() + have_, static_cast<unsigned>(buf_.size() - have_));
    if (n < 0) throw std::runtime_error("read error");
    have_ += static_cast<std::size_t>(n);
    std::size_t pos = 0;
    while (pos + 2 <= have_) {
      const std::size_t len = (std::size_t{buf_[pos]} << 8) | buf_[pos + 1];
      if (pos + 2 + len > have_) break;
      pos += 2 + len;
    }
    if (n == 0 && pos != have_) throw std::runtime_error("truncated file");
    used_ = pos;
    return {reinterpret_cast<const char*>(buf_.data()), pos};
  }

 private:
  gzFile file_;
  std::vector<std::uint8_t> buf_;
  std::size_t have_ = 0;
  std::size_t used_ = 0;
};

struct Result {
  std::uint64_t messages = 0;
  std::uint64_t order_messages = 0;
  double seconds = 0;
  std::vector<std::uint64_t> latency_hist;  // nanoseconds, one bucket each
  std::uint64_t latency_overflow = 0;
  std::uint64_t latency_max = 0;
  std::uint64_t errors = 0;
  std::uint64_t fingerprint = 0;
  std::size_t resting = 0;
};

constexpr std::size_t kHistNs = 100'000;

template <class Book>
Result run(const std::string& path, bool latency, std::uint64_t max_messages) {
  Engine<Book> engine;
  Result r;
  if (latency) r.latency_hist.assign(kHistNs, 0);
  Chunks chunks(path);
  Clock::duration busy{};
  bool done = false;
  for (auto chunk = chunks.next(); !chunk.empty() && !done; chunk = chunks.next()) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(chunk.data());
    const auto* end = p + chunk.size();
    const auto t0 = Clock::now();
    while (p < end) {
      const std::size_t len = (std::size_t{p[0]} << 8) | p[1];
      const itch::Bytes msg(p + 2, len);
      p += 2 + len;
      if (latency && len > 0 && is_order_message(msg[0])) {
        const auto a = Clock::now();
        itch::decode(msg, engine);
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - a).count());
        if (ns < kHistNs) {
          ++r.latency_hist[ns];
        } else {
          ++r.latency_overflow;
        }
        r.latency_max = std::max(r.latency_max, ns);
        ++r.order_messages;
      } else {
        itch::decode(msg, engine);
      }
      if (++r.messages == max_messages) {
        done = true;
        break;
      }
    }
    busy += Clock::now() - t0;
  }
  r.seconds = std::chrono::duration<double>(busy).count();
  r.errors = engine.errors;
  r.fingerprint = engine.fingerprint();
  r.resting = engine.resting_orders();
  return r;
}

std::uint64_t percentile(const Result& r, double q) {
  const auto total = static_cast<double>(r.order_messages);
  const auto want = static_cast<std::uint64_t>(q * total);
  std::uint64_t seen = 0;
  for (std::size_t ns = 0; ns < r.latency_hist.size(); ++ns) {
    seen += r.latency_hist[ns];
    if (seen > want) return ns;
  }
  return r.latency_max;
}

}  // namespace

int main(int argc, char** argv) {
  std::string path, book = "ref", mode = "throughput";
  std::uint64_t max_messages = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--book" && i + 1 < argc) {
      book = argv[++i];
    } else if (a == "--mode" && i + 1 < argc) {
      mode = argv[++i];
    } else if (a == "--max-messages" && i + 1 < argc) {
      max_messages = std::stoull(argv[++i]);
    } else if (path.empty()) {
      path = a;
    } else {
      std::fprintf(stderr, "unexpected argument %s\n", argv[i]);
      return 2;
    }
  }
  if (path.empty() || (mode != "throughput" && mode != "latency")) {
    std::fprintf(
        stderr,
        "usage: lob_bench FILE --book ref|flat|flat_pool|compact|compact_hash|ladder|ladder_hash "
        "[--mode throughput|latency] [--max-messages N]\n");
    return 2;
  }
  const bool latency = mode == "latency";

  Result r;
  if (book == "ref") {
    r = run<OrderBook>(path, latency, max_messages);
  } else if (book == "flat") {
    r = run<FlatBook<StdAlloc, StdIndex>>(path, latency, max_messages);
  } else if (book == "flat_pool") {
    r = run<FlatBook<PoolAlloc, StdIndex>>(path, latency, max_messages);
  } else if (book == "compact") {
    r = run<PoolBook<StdIndex>>(path, latency, max_messages);
  } else if (book == "compact_hash") {
    r = run<PoolBook<FlatIndex>>(path, latency, max_messages);
  } else if (book == "ladder") {
    r = run<LadderBook<StdIndex>>(path, latency, max_messages);
  } else if (book == "ladder_hash") {
    r = run<LadderBook<FlatIndex>>(path, latency, max_messages);
  } else {
    std::fprintf(stderr, "unknown book %s\n", book.c_str());
    return 2;
  }

  std::printf(
      "{\"book\":\"%s\",\"mode\":\"%s\",\"messages\":%llu,\"seconds\":%.4f,"
      "\"msgs_per_sec\":%.0f,\"errors\":%llu,\"resting_at_end\":%zu,\"fingerprint\":\"%016llx\"",
      book.c_str(), mode.c_str(), static_cast<unsigned long long>(r.messages), r.seconds,
      static_cast<double>(r.messages) / r.seconds, static_cast<unsigned long long>(r.errors),
      r.resting, static_cast<unsigned long long>(r.fingerprint));
  if (latency) {
    std::printf(
        ",\"order_messages\":%llu,\"p50_ns\":%llu,\"p99_ns\":%llu,\"p999_ns\":%llu,"
        "\"max_ns\":%llu",
        static_cast<unsigned long long>(r.order_messages),
        static_cast<unsigned long long>(percentile(r, 0.50)),
        static_cast<unsigned long long>(percentile(r, 0.99)),
        static_cast<unsigned long long>(percentile(r, 0.999)),
        static_cast<unsigned long long>(r.latency_max));
  }
  std::printf("}\n");
  return r.errors == 0 ? 0 : 1;
}
