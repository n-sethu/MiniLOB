// Sends the same random operations to OrderBook and to the naive oracle and
// requires identical statuses, trades and books after every step.
//
// MINILOB_FUZZ_OPS sets the total operation count (default 200000).
// MINILOB_FUZZ_SEED picks the first seed, to reproduce a failure.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "book_types.hpp"
#include "minilob/order_book.hpp"
#include "naive_book.hpp"

using minilob::OrderBook;
using minilob::OrderId;
using minilob::Price;
using minilob::Qty;
using minilob::Side;
using minilob::Status;
using minilob::Trade;
using minilob::test::NaiveBook;

namespace {

std::uint64_t env_or(const char* name, std::uint64_t fallback) {
  const char* v = std::getenv(name);
  return v ? std::strtoull(v, nullptr, 10) : fallback;
}

struct Config {
  Price mid = 1000;
  Price band = 20;  // prices fall in mid +/- band ticks
  Qty max_qty = 100;
  std::size_t target_orders = 300;
  bool feed_ops = true;  // mix in add_resting / reduce / replace
};

template <class Book>
void run(std::uint64_t seed, std::uint64_t ops, const Config& cfg) {
  std::mt19937_64 rng(seed);
  auto uniform = [&](std::int64_t lo, std::int64_t hi) {
    return std::uniform_int_distribution<std::int64_t>(lo, hi)(rng);
  };

  Book book;
  NaiveBook ref;
  std::vector<OrderId> issued;  // every id ever used; many are no longer live
  OrderId next_id = 1;
  std::vector<Trade> got, want;

  // Ids that were live when last checked. Dead ones are dropped lazily.
  std::vector<OrderId> live;
  auto pick_id = [&]() -> OrderId {
    // Mostly a live order, sometimes any id ever issued (likely dead),
    // sometimes one never seen. Hitting live orders keeps cancels effective,
    // so the book stays a realistic size for the whole run.
    const int roll = static_cast<int>(uniform(0, 19));
    if (issued.empty() || roll == 0) return next_id + 1'000'000;
    if (roll == 1) {
      return issued[static_cast<std::size_t>(
          uniform(0, static_cast<std::int64_t>(issued.size()) - 1))];
    }
    while (!live.empty()) {
      const auto k =
          static_cast<std::size_t>(uniform(0, static_cast<std::int64_t>(live.size()) - 1));
      if (book.find(live[k])) return live[k];
      live[k] = live.back();
      live.pop_back();
    }
    return issued.back();
  };
  auto new_id = [&]() -> OrderId {
    // Occasionally reuse an id to exercise DuplicateId.
    if (!issued.empty() && uniform(0, 49) == 0) return pick_id();
    issued.push_back(next_id);
    live.push_back(next_id);
    return next_id++;
  };
  // Buyers mostly price below the middle and sellers above it, like a real
  // book, with enough overlap that a good share of orders trade.
  auto price_for = [&](Side s) {
    const Price reach = std::max<Price>(1, cfg.band / 4);
    return s == Side::Buy ? cfg.mid + uniform(-cfg.band, reach)
                          : cfg.mid + uniform(-reach, cfg.band);
  };
  auto price = [&] { return cfg.mid + uniform(-cfg.band, cfg.band); };
  auto qty = [&] { return uniform(0, 49) == 0 ? uniform(-1, 0) : uniform(1, cfg.max_qty); };
  auto side = [&] { return uniform(0, 1) ? Side::Buy : Side::Sell; };

  std::uint64_t book_size_sum = 0;
  std::uint64_t trade_count = 0;
  std::size_t book_size_max = 0;
  for (std::uint64_t i = 0; i < ops; ++i) {
    got.clear();
    want.clear();
    Status a{}, b{};
    const int roll = static_cast<int>(uniform(0, 99));
    int op = !cfg.feed_ops && roll >= 80 ? roll % 80 : roll;
    // Steer the book toward target_orders resting orders: deep enough for long
    // queues and many levels, small enough that the naive oracle stays fast.
    if (op >= 45 && op < 80 && book.order_count() < cfg.target_orders && uniform(0, 1)) op = 0;
    if (op < 40 && book.order_count() > 2 * cfg.target_orders && uniform(0, 1)) op = 50;
    std::string what;
    if (op < 40) {
      const OrderId id = new_id();
      const Side s = side();
      const Price p = price_for(s);
      const Qty q = qty();
      what = "limit";
      a = book.limit(id, s, p, q, got);
      b = ref.limit(id, s, p, q, want);
    } else if (op < 45) {
      const OrderId id = new_id();
      const Side s = side();
      const Qty q = qty();
      what = "market";
      a = book.market(id, s, q, got);
      b = ref.market(id, s, q, want);
    } else if (op < 65) {
      const OrderId id = pick_id();
      what = "cancel";
      a = book.cancel(id);
      b = ref.cancel(id);
    } else if (op < 80) {
      const OrderId id = pick_id();
      const Price p =
          uniform(0, 1) ? price() : book.find(id).value_or(OrderBook::OrderView{}).price;
      const Qty q = qty();
      what = "modify";
      a = book.modify(id, p, q, got);
      b = ref.modify(id, p, q, want);
    } else if (op < 87) {
      const OrderId id = new_id();
      const Side s = side();
      const Price p = price_for(s);
      const Qty q = qty();
      what = "add_resting";
      a = book.add_resting(id, s, p, q);
      b = ref.add_resting(id, s, p, q);
    } else if (op < 95) {
      const OrderId id = pick_id();
      const Qty q = uniform(-1, cfg.max_qty / 2);
      what = "reduce";
      a = book.reduce(id, q);
      b = ref.reduce(id, q);
    } else {
      const OrderId old_id = pick_id();
      const OrderId id = new_id();
      const Price p = price();
      const Qty q = qty();
      what = "replace";
      a = book.replace(old_id, id, p, q);
      b = ref.replace(old_id, id, p, q);
    }

    const std::string where =
        "seed " + std::to_string(seed) + " op " + std::to_string(i) + " (" + what + ")";
    ASSERT_EQ(a, b) << where;
    ASSERT_EQ(got, want) << where;
    trade_count += got.size();
    ASSERT_EQ(book.order_count(), ref.order_count()) << where;
    ASSERT_EQ(book.best_bid(), ref.best(Side::Buy)) << where;
    ASSERT_EQ(book.best_ask(), ref.best(Side::Sell)) << where;
    book_size_sum += book.order_count();
    book_size_max = std::max(book_size_max, book.order_count());
    if (i % 512 == 0 || i + 1 == ops) {
      ASSERT_EQ(book.snapshot(), ref.snapshot()) << where;
      std::string why;
      ASSERT_TRUE(book.check_invariants(&why)) << where << ": " << why;
    }
  }
  if (ops > 0) {
    std::printf("seed %llu: %llu ops, %llu trades, resting orders avg %.0f max %zu\n",
                static_cast<unsigned long long>(seed), static_cast<unsigned long long>(ops),
                static_cast<unsigned long long>(trade_count),
                static_cast<double>(book_size_sum) / static_cast<double>(ops), book_size_max);
  }
}

constexpr int kSeeds = 8;

std::uint64_t ops_per_seed() {
  return env_or("MINILOB_FUZZ_OPS", 200'000) / kSeeds;
}

template <class Book>
class Differential : public ::testing::Test {};
using Books = minilob::test::AllBooks;
TYPED_TEST_SUITE(Differential, Books);

TYPED_TEST(Differential, MatchingEngineOnly) {
  Config cfg;
  cfg.feed_ops = false;
  const std::uint64_t first = env_or("MINILOB_FUZZ_SEED", 1);
  for (std::uint64_t s = first; s < first + kSeeds / 2; ++s) {
    run<TypeParam>(s, ops_per_seed(), cfg);
  }
}

TYPED_TEST(Differential, AllOperations) {
  const std::uint64_t first = env_or("MINILOB_FUZZ_SEED", 1) + 1000;
  for (std::uint64_t s = first; s < first + kSeeds / 2; ++s) {
    run<TypeParam>(s, ops_per_seed(), Config{});
  }
}

TYPED_TEST(Differential, NarrowBandDeepQueues) {
  // Few price levels and small sizes: long queues, many partial fills.
  Config cfg;
  cfg.band = 2;
  cfg.max_qty = 10;
  cfg.target_orders = 100;
  run<TypeParam>(env_or("MINILOB_FUZZ_SEED", 1) + 2000, ops_per_seed(), cfg);
}

TYPED_TEST(Differential, WideBandManyLevels) {
  // Hundreds of sparse levels: exercises level insert and erase away from the
  // best price, where the flat books move the most data.
  Config cfg;
  cfg.band = 400;
  cfg.target_orders = 800;
  run<TypeParam>(env_or("MINILOB_FUZZ_SEED", 1) + 3000, ops_per_seed(), cfg);
}

}  // namespace
