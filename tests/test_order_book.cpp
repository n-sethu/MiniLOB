#include <gtest/gtest.h>

#include <vector>

#include "minilob/order_book.hpp"

using minilob::OrderBook;
using minilob::Side;
using minilob::Status;
using minilob::Trade;

namespace {

class BookTest : public ::testing::Test {
 protected:
  OrderBook book;
  std::vector<Trade> trades;

  void expect_valid() {
    std::string why;
    EXPECT_TRUE(book.check_invariants(&why)) << why;
  }
};

TEST_F(BookTest, EmptyBook) {
  EXPECT_FALSE(book.best_bid());
  EXPECT_FALSE(book.best_ask());
  EXPECT_EQ(book.order_count(), 0u);
  EXPECT_EQ(book.cancel(1), Status::UnknownId);
}

TEST_F(BookTest, RestsNonCrossingOrders) {
  EXPECT_EQ(book.limit(1, Side::Buy, 100, 10, trades), Status::Ok);
  EXPECT_EQ(book.limit(2, Side::Sell, 101, 5, trades), Status::Ok);
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(book.best_bid(), 100);
  EXPECT_EQ(book.best_ask(), 101);
  EXPECT_EQ(book.volume_at(Side::Buy, 100), 10);
  expect_valid();
}

TEST_F(BookTest, RejectsBadInput) {
  EXPECT_EQ(book.limit(1, Side::Buy, 100, 0, trades), Status::InvalidQty);
  EXPECT_EQ(book.limit(1, Side::Buy, 100, -5, trades), Status::InvalidQty);
  EXPECT_EQ(book.limit(1, Side::Buy, 100, 5, trades), Status::Ok);
  EXPECT_EQ(book.limit(1, Side::Sell, 200, 5, trades), Status::DuplicateId);
  EXPECT_EQ(book.add_resting(1, Side::Sell, 200, 5), Status::DuplicateId);
  EXPECT_EQ(book.market(9, Side::Sell, 0, trades), Status::InvalidQty);
  EXPECT_EQ(book.order_count(), 1u);
}

TEST_F(BookTest, PriceThenTimePriority) {
  book.limit(1, Side::Sell, 101, 10, trades);
  book.limit(2, Side::Sell, 100, 10, trades);  // better price, later
  book.limit(3, Side::Sell, 100, 10, trades);  // same price, later still
  book.limit(9, Side::Buy, 101, 25, trades);
  ASSERT_EQ(trades.size(), 3u);
  EXPECT_EQ(trades[0], (Trade{2, 9, 100, 10}));
  EXPECT_EQ(trades[1], (Trade{3, 9, 100, 10}));
  EXPECT_EQ(trades[2], (Trade{1, 9, 101, 5}));
  EXPECT_EQ(book.find(1)->qty, 5);
  EXPECT_FALSE(book.find(9));  // fully filled, never rested
  expect_valid();
}

TEST_F(BookTest, TradesAtMakerPrice) {
  book.limit(1, Side::Buy, 105, 10, trades);
  book.limit(2, Side::Sell, 100, 4, trades);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0], (Trade{1, 2, 105, 4}));
}

TEST_F(BookTest, RemainderRestsAtLimit) {
  book.limit(1, Side::Sell, 100, 5, trades);
  book.limit(2, Side::Buy, 102, 8, trades);
  EXPECT_EQ(book.best_bid(), 102);
  EXPECT_EQ(book.find(2)->qty, 3);
  EXPECT_FALSE(book.best_ask());
  expect_valid();
}

TEST_F(BookTest, MarketOrderSweepsAndDiscardsRest) {
  book.limit(1, Side::Buy, 100, 5, trades);
  book.limit(2, Side::Buy, 99, 5, trades);
  EXPECT_EQ(book.market(7, Side::Sell, 20, trades), Status::Ok);
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[1], (Trade{2, 7, 99, 5}));
  EXPECT_EQ(book.order_count(), 0u);
  EXPECT_FALSE(book.find(7));
}

TEST_F(BookTest, CancelRemovesEmptyLevel) {
  book.limit(1, Side::Buy, 100, 5, trades);
  book.limit(2, Side::Buy, 99, 5, trades);
  EXPECT_EQ(book.cancel(1), Status::Ok);
  EXPECT_EQ(book.best_bid(), 99);
  EXPECT_EQ(book.level_count(Side::Buy), 1u);
  EXPECT_EQ(book.cancel(1), Status::UnknownId);
  expect_valid();
}

TEST_F(BookTest, ModifyDownKeepsPriority) {
  book.limit(1, Side::Buy, 100, 10, trades);
  book.limit(2, Side::Buy, 100, 10, trades);
  EXPECT_EQ(book.modify(1, 100, 4, trades), Status::Ok);
  EXPECT_EQ(book.volume_at(Side::Buy, 100), 14);
  book.market(9, Side::Sell, 4, trades);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].maker, 1u);
  expect_valid();
}

TEST_F(BookTest, ModifyUpLosesPriority) {
  book.limit(1, Side::Buy, 100, 10, trades);
  book.limit(2, Side::Buy, 100, 10, trades);
  EXPECT_EQ(book.modify(1, 100, 11, trades), Status::Ok);
  book.market(9, Side::Sell, 1, trades);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].maker, 2u);
}

TEST_F(BookTest, ModifyPriceCanTrade) {
  book.limit(1, Side::Sell, 101, 5, trades);
  book.limit(2, Side::Buy, 99, 5, trades);
  EXPECT_EQ(book.modify(2, 101, 5, trades), Status::Ok);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0], (Trade{1, 2, 101, 5}));
  EXPECT_EQ(book.order_count(), 0u);
  EXPECT_EQ(book.modify(2, 101, 5, trades), Status::UnknownId);
}

TEST_F(BookTest, FeedInterfaceNeverMatches) {
  EXPECT_EQ(book.add_resting(1, Side::Buy, 105, 10), Status::Ok);
  EXPECT_EQ(book.add_resting(2, Side::Sell, 100, 10), Status::Ok);
  EXPECT_EQ(book.best_bid(), 105);  // crossed, as a pre-open feed can be
  EXPECT_EQ(book.best_ask(), 100);
  expect_valid();
}

TEST_F(BookTest, ReduceAndOverfill) {
  book.add_resting(1, Side::Sell, 100, 10);
  EXPECT_EQ(book.reduce(1, 4), Status::Ok);
  EXPECT_EQ(book.find(1)->qty, 6);
  EXPECT_EQ(book.reduce(1, 7), Status::Overfill);
  EXPECT_EQ(book.find(1)->qty, 6);  // untouched
  EXPECT_EQ(book.reduce(1, 0), Status::InvalidQty);
  EXPECT_EQ(book.reduce(1, 6), Status::Ok);
  EXPECT_FALSE(book.find(1));
  EXPECT_EQ(book.reduce(1, 1), Status::UnknownId);
  expect_valid();
}

TEST_F(BookTest, ReplaceMovesToBackOfQueue) {
  book.add_resting(1, Side::Buy, 100, 10);
  book.add_resting(2, Side::Buy, 100, 10);
  EXPECT_EQ(book.replace(1, 3, 100, 10), Status::Ok);
  EXPECT_FALSE(book.find(1));
  const auto snap = book.snapshot();
  ASSERT_EQ(snap.bids.size(), 1u);
  ASSERT_EQ(snap.bids[0].queue.size(), 2u);
  EXPECT_EQ(snap.bids[0].queue[0].first, 2u);
  EXPECT_EQ(snap.bids[0].queue[1].first, 3u);
  EXPECT_EQ(book.replace(1, 4, 100, 1), Status::UnknownId);
  EXPECT_EQ(book.replace(2, 3, 100, 1), Status::DuplicateId);
  EXPECT_EQ(book.find(2)->qty, 10);  // failed replace changes nothing
  expect_valid();
}

TEST_F(BookTest, DepthIsBestFirst) {
  book.add_resting(1, Side::Buy, 98, 1);
  book.add_resting(2, Side::Buy, 100, 2);
  book.add_resting(3, Side::Buy, 100, 3);
  book.add_resting(4, Side::Buy, 99, 4);
  const auto d = book.depth(Side::Buy, 2);
  ASSERT_EQ(d.size(), 2u);
  EXPECT_EQ(d[0], (OrderBook::LevelView{100, 5, 2}));
  EXPECT_EQ(d[1], (OrderBook::LevelView{99, 4, 1}));
}

}  // namespace
