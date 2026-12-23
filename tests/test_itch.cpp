#include <gtest/gtest.h>
#include <zlib.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

#include "minilob/itch.hpp"
#include "minilob/replay.hpp"

namespace itch = minilob::itch;
using minilob::Replayer;
using minilob::Side;

namespace {

const std::string kSynthetic = std::string(MINILOB_TEST_DATA_DIR) + "/synthetic.itch";

// --- Tiny message builder for hand-made cases -------------------------------

struct Msg {
  std::vector<std::uint8_t> b;
  Msg& u(std::uint64_t v, int n) {
    for (int i = n - 1; i >= 0; --i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    return *this;
  }
  Msg& c(char ch) {
    b.push_back(static_cast<std::uint8_t>(ch));
    return *this;
  }
  Msg& s(const std::string& sym) {
    for (std::size_t i = 0; i < 8; ++i) c(i < sym.size() ? sym[i] : ' ');
    return *this;
  }
  itch::Bytes bytes() const { return b; }
};

Msg hdr(char type, std::uint16_t locate, std::uint64_t ts = 0) {
  return Msg{}.c(type).u(locate, 2).u(0, 2).u(ts, 6);
}
Msg system_event(char code) {
  return hdr('S', 0).c(code);
}
Msg directory(std::uint16_t loc, const std::string& sym, char cat) {
  Msg m = hdr('R', loc).s(sym).c(cat);
  m.b.resize(39, ' ');
  return m;
}
Msg trading(std::uint16_t loc, const std::string& sym, char state) {
  return hdr('H', loc).s(sym).c(state).c(' ').u(0, 4);
}
constexpr std::uint64_t kSecond = 1'000'000'000;

Msg add(std::uint16_t loc, std::uint64_t ref, char side, std::uint32_t sh, std::uint32_t px,
        std::uint64_t ts = 0) {
  return hdr('A', loc, ts).u(ref, 8).c(side).u(sh, 4).s("TEST").u(px, 4);
}
Msg exec(std::uint16_t loc, std::uint64_t ref, std::uint32_t sh) {
  return hdr('E', loc).u(ref, 8).u(sh, 4).u(1, 8);
}
Msg exec_px(std::uint16_t loc, std::uint64_t ref, std::uint32_t sh, std::uint32_t px,
            std::uint64_t ts = 0) {
  return hdr('C', loc, ts).u(ref, 8).u(sh, 4).u(1, 8).c('N').u(px, 4);
}
Msg del(std::uint16_t loc, std::uint64_t ref, std::uint64_t ts = 0) {
  return hdr('D', loc, ts).u(ref, 8);
}

void feed(Replayer& r, std::initializer_list<Msg> msgs) {
  for (const auto& m : msgs) r.process(m.bytes());
}

// Records what decode() delivered.
struct Capture {
  std::vector<char> seen;
  itch::AddOrder add{};
  itch::OrderReplace replace{};
  itch::CrossTrade cross{};
  void on(const itch::AddOrder& m) { seen.push_back('A'), add = m; }
  void on(const itch::OrderReplace& m) { seen.push_back('U'), replace = m; }
  void on(const itch::CrossTrade& m) { seen.push_back('Q'), cross = m; }
  void on(const itch::Other& m) { seen.push_back(m.h.type); }
};

// --- Decoder --------------------------------------------------------------

TEST(ItchDecode, AddOrderFields) {
  const Msg m =
      hdr('A', 7, 0x0102030405).u(0xABCDEF01234ull, 8).c('S').u(300, 4).s("AAPL").u(1234500, 4);
  ASSERT_EQ(m.b.size(), 36u);
  Capture cap;
  ASSERT_EQ(itch::decode(m.bytes(), cap), itch::DecodeResult::Ok);
  EXPECT_EQ(cap.add.h.locate, 7);
  EXPECT_EQ(cap.add.h.timestamp, 0x0102030405u);
  EXPECT_EQ(cap.add.ref, 0xABCDEF01234ull);
  EXPECT_EQ(cap.add.side, 'S');
  EXPECT_EQ(cap.add.shares, 300u);
  EXPECT_EQ(itch::trim(cap.add.stock), "AAPL");
  EXPECT_EQ(cap.add.price, 1234500u);
}

TEST(ItchDecode, ReplaceAndCrossFields) {
  Capture cap;
  const Msg u = hdr('U', 1).u(11, 8).u(12, 8).u(500, 4).u(99, 4);
  ASSERT_EQ(itch::decode(u.bytes(), cap), itch::DecodeResult::Ok);
  EXPECT_EQ(cap.replace.old_ref, 11u);
  EXPECT_EQ(cap.replace.new_ref, 12u);
  EXPECT_EQ(cap.replace.shares, 500u);
  EXPECT_EQ(cap.replace.price, 99u);

  const Msg q = hdr('Q', 1).u(1'000'000, 8).s("MSFT").u(4'000'000, 4).u(77, 8).c('O');
  ASSERT_EQ(itch::decode(q.bytes(), cap), itch::DecodeResult::Ok);
  EXPECT_EQ(cap.cross.shares, 1'000'000u);
  EXPECT_EQ(cap.cross.price, 4'000'000u);
  EXPECT_EQ(cap.cross.cross_type, 'O');
}

TEST(ItchDecode, RejectsBadMessages) {
  Capture cap;
  EXPECT_EQ(itch::decode(itch::Bytes{}, cap), itch::DecodeResult::Empty);
  EXPECT_EQ(itch::decode(Msg{}.c('Z').bytes(), cap), itch::DecodeResult::UnknownType);
  Msg short_add = add(1, 1, 'B', 1, 1);
  short_add.b.pop_back();
  EXPECT_EQ(itch::decode(short_add.bytes(), cap), itch::DecodeResult::BadLength);
  EXPECT_TRUE(cap.seen.empty());
}

TEST(ItchDecode, UnhandledTypesStillValidated) {
  Capture cap;
  Msg noii = hdr('I', 1);
  noii.b.resize(50);
  EXPECT_EQ(itch::decode(noii.bytes(), cap), itch::DecodeResult::Ok);
  ASSERT_EQ(cap.seen.size(), 1u);
  EXPECT_EQ(cap.seen[0], 'I');
}

// --- Reader ---------------------------------------------------------------

std::filesystem::path temp_file(const std::string& name) {
  return std::filesystem::temp_directory_path() / ("minilob_" + name);
}

std::vector<char> read_all(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

std::uint64_t count_messages(const std::string& path, std::size_t buffer = 1 << 20) {
  itch::FileReader r(path, buffer);
  itch::Bytes msg;
  while (r.next(msg)) {
  }
  return r.messages();
}

TEST(ItchReader, ReadsSyntheticFile) {
  EXPECT_EQ(count_messages(kSynthetic), 35u);
}

TEST(ItchReader, ReadsGzipTransparently) {
  const auto raw = read_all(kSynthetic);
  const auto gz = temp_file("synthetic.itch.gz").string();
  gzFile f = gzopen(gz.c_str(), "wb");
  ASSERT_NE(f, nullptr);
  ASSERT_EQ(gzwrite(f, raw.data(), static_cast<unsigned>(raw.size())),
            static_cast<int>(raw.size()));
  gzclose(f);
  EXPECT_EQ(count_messages(gz), 35u);
  std::filesystem::remove(gz);
}

TEST(ItchReader, FramesSpanBufferRefills) {
  // Many messages through the smallest buffer forces frames to straddle refills.
  const auto raw = read_all(kSynthetic);
  const auto path = temp_file("repeated.itch").string();
  {
    std::ofstream out(path, std::ios::binary);
    for (int i = 0; i < 500; ++i) out.write(raw.data(), static_cast<std::streamsize>(raw.size()));
  }
  EXPECT_EQ(count_messages(path, 1), 35u * 500);
  std::filesystem::remove(path);
}

TEST(ItchReader, TruncatedFileThrows) {
  const auto raw = read_all(kSynthetic);
  const auto path = temp_file("truncated.itch").string();
  {
    std::ofstream out(path, std::ios::binary);
    out.write(raw.data(), static_cast<std::streamsize>(raw.size() - 3));
  }
  EXPECT_THROW(count_messages(path), std::runtime_error);
  std::filesystem::remove(path);
}

TEST(ItchReader, MissingFileThrows) {
  EXPECT_THROW(itch::FileReader("/nonexistent/minilob.itch"), std::runtime_error);
}

// --- Replay of the synthetic day ------------------------------------------

Replayer replay_file(std::vector<std::string> symbols) {
  Replayer r(std::move(symbols));
  itch::FileReader reader(kSynthetic);
  itch::Bytes msg;
  while (reader.next(msg)) r.process(msg);
  return r;
}

TEST(ItchReplay, SyntheticDayEndState) {
  const Replayer r = replay_file({});
  const auto& s = r.stats();
  EXPECT_EQ(s.messages, 35u);
  EXPECT_TRUE(s.clean()) << "unknown=" << s.unknown_id << " overfill=" << s.overfill
                         << " crossed=" << s.crossed;
  EXPECT_EQ(s.by_type['A'], 9u);
  EXPECT_EQ(s.by_type['F'], 1u);
  EXPECT_FALSE(r.market_hours());

  const auto* synth = r.find("SYNTH");
  ASSERT_NE(synth, nullptr);
  EXPECT_TRUE(synth->nasdaq_listed);
  EXPECT_TRUE(synth->opening_cross_done);
  EXPECT_EQ(synth->executed_shares, 310u);
  EXPECT_EQ(synth->continuous_checks, 6u);
  const auto& b = synth->book;
  EXPECT_EQ(b.order_count(), 3u);
  EXPECT_EQ(b.best_bid(), 99800);
  EXPECT_EQ(b.best_ask(), 99900);
  EXPECT_EQ(b.find(4)->qty, 100);
  EXPECT_EQ(b.find(6)->price, 100200);
  EXPECT_EQ(b.find(6)->qty, 250);
  EXPECT_EQ(b.find(6)->side, Side::Sell);
  EXPECT_FALSE(b.find(2));  // replaced
  EXPECT_FALSE(b.find(5));  // executed
  EXPECT_FALSE(b.find(7));  // deleted

  const auto* other = r.find("OTHER");
  ASSERT_NE(other, nullptr);
  EXPECT_FALSE(other->nasdaq_listed);
  EXPECT_EQ(other->continuous_checks, 3u);  // checked without an opening cross
  EXPECT_EQ(other->book.find(100)->qty, 300);
  EXPECT_EQ(other->book.best_bid(), 499900);

  EXPECT_TRUE(r.find("SKIP")->book.order_count() == 0);
}

TEST(ItchReplay, SymbolFilterSkipsOtherStocks) {
  const Replayer r = replay_file({"SYNTH"});
  EXPECT_TRUE(r.stats().clean());
  EXPECT_NE(r.find("SYNTH"), nullptr);
  EXPECT_EQ(r.find("OTHER"), nullptr);
  EXPECT_EQ(r.find("SKIP"), nullptr);
  EXPECT_EQ(r.symbols().size(), 1u);
}

// --- Consistency checks catch bad feeds ------------------------------------

TEST(ItchReplay, FlagsUnknownIdsAndOverfills) {
  Replayer r;
  feed(r, {directory(1, "TEST", 'Q'), add(1, 1, 'B', 100, 10000), exec(1, 1, 150), exec(1, 99, 1),
           del(1, 98), add(1, 1, 'S', 5, 10100)});
  const auto& s = r.stats();
  EXPECT_EQ(s.overfill, 1u);
  EXPECT_EQ(s.unknown_id, 2u);
  EXPECT_EQ(s.duplicate_id, 1u);
  EXPECT_FALSE(s.clean());
  ASSERT_EQ(r.violations().size(), 4u);
  EXPECT_EQ(r.violations()[0].what, "Overfill");
  EXPECT_EQ(r.violations()[0].symbol, "TEST");
}

TEST(ItchReplay, CrossedBookOnlyCountsInContinuousTrading) {
  Replayer r;
  feed(r, {directory(1, "TEST", 'Q'), trading(1, "TEST", 'T'), add(1, 1, 'B', 100, 10100),
           add(1, 2, 'S', 100, 10000),                    // crossed pre-market: fine
           system_event('Q'), add(1, 3, 'B', 1, 9000)});  // market hours, no cross yet: fine
  EXPECT_EQ(r.stats().crossed, 0u);
  EXPECT_TRUE(r.stats().clean());

  Msg cross = hdr('Q', 1).u(100, 8).s("TEST").u(10050, 4).u(1, 8).c('O');
  feed(r, {cross, del(1, 3, 2 * kSecond)});  // still crossed 2 s after the cross: a problem
  EXPECT_EQ(r.stats().crossed, 1u);
  EXPECT_FALSE(r.stats().clean());

  feed(r, {trading(1, "TEST", 'H'), del(1, 2), add(1, 4, 'S', 1, 10000)});  // halted: not checked
  EXPECT_EQ(r.stats().crossed, 1u);
}

TEST(ItchReplay, HaltedStockIsCheckedAgainAfterItsReopeningCross) {
  Replayer r;
  Msg open_cross = hdr('Q', 1).u(0, 8).s("TEST").u(10000, 4).u(1, 8).c('O');
  Msg halt_cross = hdr('Q', 1).u(100, 8).s("TEST").u(10050, 4).u(2, 8).c('H');
  feed(r, {directory(1, "TEST", 'Q'), trading(1, "TEST", 'T'), system_event('Q'), open_cross,
           trading(1, "TEST", 'P'),  // LULD pause: auction orders build up crossed
           add(1, 1, 'B', 100, 10100), add(1, 2, 'S', 100, 10000),
           trading(1, "TEST", 'T'),  // resumes; the reopening auction executes next
           exec(1, 1, 50), exec(1, 2, 50)});
  EXPECT_EQ(r.stats().crossed, 0u);
  EXPECT_EQ(r.find("TEST")->continuous_checks, 0u);

  feed(r, {halt_cross, add(1, 3, 'B', 1, 9000, 2 * kSecond)});
  EXPECT_EQ(r.find("TEST")->continuous_checks, 1u);
  EXPECT_EQ(r.stats().crossed, 1u);  // still crossed 2 s after the cross: a problem
}

TEST(ItchReplay, CrossExecutionsAfterTheCrossMessageAreAllowed) {
  // As seen on 2019-12-30 (for example MKD at 10:54:21): after a halt cross
  // message, the rest of the auction's executions arrive as 'C' messages at
  // the cross price, mixed with new orders, and the book is crossed until
  // they do.
  Replayer r;
  const std::uint64_t t = 10 * 3600 * kSecond;
  Msg open_cross = hdr('Q', 1).u(0, 8).s("TEST").u(10000, 4).u(1, 8).c('O');
  Msg halt_cross = hdr('Q', 1, t).u(300, 8).s("TEST").u(10050, 4).u(2, 8).c('H');
  feed(r, {directory(1, "TEST", 'G'), trading(1, "TEST", 'T'), system_event('Q'), open_cross,
           trading(1, "TEST", 'P'), add(1, 1, 'B', 100, 10200), add(1, 2, 'B', 100, 10100),
           add(1, 3, 'S', 200, 10000), halt_cross, trading(1, "TEST", 'T'),
           exec_px(1, 1, 100, 10050, t + 100),  // still crossed (10100 > 10000): settling
           add(1, 4, 'S', 5, 20000, t + 150),   // new order far away: settling
           exec_px(1, 3, 100, 10050, t + 200),  // still crossed: settling
           exec_px(1, 2, 100, 10050, t + 300),  // bids gone: uncrossed, settling ends
           exec_px(1, 3, 100, 10050, t + 400)});
  EXPECT_EQ(r.stats().settling, 3u);
  EXPECT_EQ(r.stats().crossed, 0u);
  EXPECT_TRUE(r.stats().clean());

  // Settled: crossing again is a real problem, even straight away.
  feed(r, {add(1, 5, 'S', 10, 10000, t + 500), add(1, 6, 'B', 10, 10100, t + 600)});
  EXPECT_EQ(r.stats().crossed, 1u);
}

TEST(ItchReplay, SettlingEndsOneSecondAfterTheCross) {
  Replayer r;
  const std::uint64_t t = 10 * 3600 * kSecond;
  Msg open_cross = hdr('Q', 1, t).u(0, 8).s("TEST").u(10000, 4).u(1, 8).c('O');
  feed(r, {directory(1, "TEST", 'Q'), trading(1, "TEST", 'T'), add(1, 1, 'B', 100, 10100),
           add(1, 2, 'S', 100, 10000), system_event('Q'), open_cross,
           add(1, 3, 'B', 5, 9000, t + kSecond / 2),    // within the window: accepted
           add(1, 4, 'B', 5, 9000, t + 2 * kSecond)});  // still crossed: flagged
  EXPECT_EQ(r.stats().settling, 1u);
  EXPECT_EQ(r.stats().crossed, 1u);
}

TEST(ItchReplay, LockedBookIsCountedNotFailed) {
  Replayer r;
  feed(r, {directory(1, "TEST", 'N'), trading(1, "TEST", 'T'), system_event('Q'),
           add(1, 1, 'B', 100, 10000), add(1, 2, 'S', 100, 10000)});
  EXPECT_EQ(r.stats().locked, 1u);
  EXPECT_TRUE(r.stats().clean());
}

}  // namespace
