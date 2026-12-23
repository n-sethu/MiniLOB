#pragma once

// Nasdaq TotalView-ITCH 5.0 decoding.
//
// Spec:
// https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf
// All integers are big-endian. Prices are 4-decimal fixed point (uint32),
// timestamps are nanoseconds since midnight (6 bytes). Every message starts
// with an 11-byte header: type, stock locate, tracking number, timestamp.
//
// Nasdaq's historical files use "BinaryFILE" framing: each message is
// preceded by a 2-byte big-endian length.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace minilob::itch {

using Bytes = std::span<const std::uint8_t>;

inline std::uint64_t load_be(const std::uint8_t* p, std::size_t n) noexcept {
  std::uint64_t v = 0;
  for (std::size_t i = 0; i < n; ++i) v = (v << 8) | p[i];
  return v;
}

// Length in bytes of each message type, including the type byte.
// Zero means the type is not part of ITCH 5.0.
constexpr std::size_t message_length(std::uint8_t type) noexcept {
  switch (type) {
    case 'S':
      return 12;  // System Event
    case 'R':
      return 39;  // Stock Directory
    case 'H':
      return 25;  // Stock Trading Action
    case 'Y':
      return 20;  // Reg SHO Restriction
    case 'L':
      return 26;  // Market Participant Position
    case 'V':
      return 35;  // MWCB Decline Level
    case 'W':
      return 12;  // MWCB Status
    case 'K':
      return 28;  // IPO Quoting Period Update
    case 'J':
      return 35;  // LULD Auction Collar
    case 'h':
      return 21;  // Operational Halt
    case 'A':
      return 36;  // Add Order
    case 'F':
      return 40;  // Add Order with MPID attribution
    case 'E':
      return 31;  // Order Executed
    case 'C':
      return 36;  // Order Executed with Price
    case 'X':
      return 23;  // Order Cancel
    case 'D':
      return 19;  // Order Delete
    case 'U':
      return 35;  // Order Replace
    case 'P':
      return 44;  // Trade (non-cross)
    case 'Q':
      return 40;  // Cross Trade
    case 'B':
      return 19;  // Broken Trade
    case 'I':
      return 50;  // Net Order Imbalance Indicator
    case 'N':
      return 20;  // Retail Price Improvement Indicator
    case 'O':
      return 48;  // Direct Listing with Capital Raise
    default:
      return 0;
  }
}

using Symbol = std::array<char, 8>;  // space padded on the right

inline std::string_view trim(const Symbol& s) noexcept {
  std::size_t n = s.size();
  while (n > 0 && s[n - 1] == ' ') --n;
  return {s.data(), n};
}

struct Header {
  char type;
  std::uint16_t locate;  // per-day id of the stock, set by Stock Directory
  std::uint16_t tracking;
  std::uint64_t timestamp;  // ns since midnight
};

struct SystemEvent {  // 'S'
  Header h;
  char code;  // O start msgs, S start sys hrs, Q start mkt hrs, M end mkt hrs, E end sys hrs, C end
              // msgs
};

struct StockDirectory {  // 'R'
  Header h;
  Symbol stock;
  char market_category;  // Q, G, S are Nasdaq-listed
};

struct TradingAction {  // 'H'
  Header h;
  Symbol stock;
  char state;  // H halted, P paused, Q quotation only, T trading
};

struct AddOrder {  // 'A' and 'F'
  Header h;
  std::uint64_t ref;
  char side;  // 'B' or 'S'
  std::uint32_t shares;
  Symbol stock;
  std::uint32_t price;
};

struct OrderExecuted {  // 'E'
  Header h;
  std::uint64_t ref;
  std::uint32_t shares;
  std::uint64_t match;
};

struct OrderExecutedWithPrice {  // 'C'
  Header h;
  std::uint64_t ref;
  std::uint32_t shares;
  std::uint64_t match;
  char printable;
  std::uint32_t price;
};

struct OrderCancel {  // 'X' (partial cancel)
  Header h;
  std::uint64_t ref;
  std::uint32_t shares;
};

struct OrderDelete {  // 'D'
  Header h;
  std::uint64_t ref;
};

struct OrderReplace {  // 'U'
  Header h;
  std::uint64_t old_ref;
  std::uint64_t new_ref;
  std::uint32_t shares;
  std::uint32_t price;
};

struct CrossTrade {  // 'Q'
  Header h;
  std::uint64_t shares;
  Symbol stock;
  std::uint32_t price;
  std::uint64_t match;
  char cross_type;  // O opening, C closing, H halt/IPO, I intraday
};

// Any valid message this decoder does not unpack further.
struct Other {
  Header h;
};

enum class DecodeResult : std::uint8_t { Ok, Empty, UnknownType, BadLength };

namespace detail {

inline Header header(const std::uint8_t* p) noexcept {
  return Header{static_cast<char>(p[0]), static_cast<std::uint16_t>(load_be(p + 1, 2)),
                static_cast<std::uint16_t>(load_be(p + 3, 2)), load_be(p + 5, 6)};
}

inline Symbol symbol(const std::uint8_t* p) noexcept {
  Symbol s;
  for (std::size_t i = 0; i < s.size(); ++i) s[i] = static_cast<char>(p[i]);
  return s;
}

inline std::uint32_t u32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(load_be(p, 4));
}

template <class Handler, class Msg>
void deliver(Handler& h, const Msg& m) {
  if constexpr (requires { h.on(m); }) h.on(m);
}

}  // namespace detail

// Decodes one message (without its 2-byte frame) and calls handler.on(msg)
// for the decoded type, if the handler has such an overload.
template <class Handler>
DecodeResult decode(Bytes msg, Handler& handler) {
  using namespace detail;
  if (msg.empty()) return DecodeResult::Empty;
  const std::size_t want = message_length(msg[0]);
  if (want == 0) return DecodeResult::UnknownType;
  if (msg.size() != want) return DecodeResult::BadLength;
  const std::uint8_t* p = msg.data();
  const Header h = header(p);
  switch (h.type) {
    case 'S':
      deliver(handler, SystemEvent{h, static_cast<char>(p[11])});
      break;
    case 'R':
      deliver(handler, StockDirectory{h, symbol(p + 11), static_cast<char>(p[19])});
      break;
    case 'H':
      deliver(handler, TradingAction{h, symbol(p + 11), static_cast<char>(p[19])});
      break;
    case 'A':
    case 'F':
      deliver(handler, AddOrder{h, load_be(p + 11, 8), static_cast<char>(p[19]), u32(p + 20),
                                symbol(p + 24), u32(p + 32)});
      break;
    case 'E':
      deliver(handler, OrderExecuted{h, load_be(p + 11, 8), u32(p + 19), load_be(p + 23, 8)});
      break;
    case 'C':
      deliver(handler,
              OrderExecutedWithPrice{h, load_be(p + 11, 8), u32(p + 19), load_be(p + 23, 8),
                                     static_cast<char>(p[31]), u32(p + 32)});
      break;
    case 'X':
      deliver(handler, OrderCancel{h, load_be(p + 11, 8), u32(p + 19)});
      break;
    case 'D':
      deliver(handler, OrderDelete{h, load_be(p + 11, 8)});
      break;
    case 'U':
      deliver(handler,
              OrderReplace{h, load_be(p + 11, 8), load_be(p + 19, 8), u32(p + 27), u32(p + 31)});
      break;
    case 'Q':
      deliver(handler, CrossTrade{h, load_be(p + 11, 8), symbol(p + 19), u32(p + 27),
                                  load_be(p + 31, 8), static_cast<char>(p[39])});
      break;
    default:
      deliver(handler, Other{h});
      break;
  }
  return DecodeResult::Ok;
}

// Streams length-prefixed messages from a file. Gzip files are decompressed
// on the fly and plain files are read as-is, so a 10 GB day never has to be
// unpacked to disk. A path of "-" reads standard input.
class FileReader {
 public:
  explicit FileReader(const std::string& path, std::size_t buffer_bytes = 1 << 20);
  ~FileReader();
  FileReader(const FileReader&) = delete;
  FileReader& operator=(const FileReader&) = delete;

  // Sets `msg` to the next message and returns true, or returns false at a
  // clean end of file. Throws std::runtime_error on a truncated file.
  // `msg` stays valid until the next call.
  bool next(Bytes& msg);

  std::uint64_t messages() const noexcept { return messages_; }

 private:
  bool fill(std::size_t need);

  void* file_ = nullptr;  // gzFile, kept opaque so zlib.h stays out of this header
  std::vector<std::uint8_t> buf_;
  std::size_t pos_ = 0;
  std::size_t end_ = 0;
  bool eof_ = false;
  std::uint64_t messages_ = 0;
};

}  // namespace minilob::itch
