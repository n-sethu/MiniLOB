#include <gtest/gtest.h>

#include <vector>

#include "book_types.hpp"
#include "minilob/order_book.hpp"

using minilob::OrderBook;
using minilob::Side;
using minilob::Status;
using minilob::Trade;

namespace {

using Books = minilob::test::AllBooks;

template <class Book>
class BookTest : public ::testing::Test {
 protected:
  Book book;
  std::vector<Trade> trades;

  void expect_valid() {
    std::string why;
    EXPECT_TRUE(book.check_invariants(&why)) << why;
  }
};
TYPED_TEST_SUITE(BookTest, Books);

TYPED_TEST(BookTest, EmptyBook) {
  EXPECT_FALSE(this->book.best_bid());
  EXPECT_FALSE(this->book.best_ask());
  EXPECT_EQ(this->book.order_count(), 0u);
  EXPECT_EQ(this->book.cancel(1), Status::UnknownId);
}

TYPED_TEST(BookTest, RestsNonCrossingOrders) {
  EXPECT_EQ(this->book.limit(1, Side::Buy, 100, 10, this->trades), Status::Ok);
  EXPECT_EQ(this->book.limit(2, Side::Sell, 101, 5, this->trades), Status::Ok);
  EXPECT_TRUE(this->trades.empty());
  EXPECT_EQ(this->book.best_bid(), 100);
  EXPECT_EQ(this->book.best_ask(), 101);
  EXPECT_EQ(this->book.volume_at(Side::Buy, 100), 10);
  this->expect_valid();
}

TYPED_TEST(BookTest, RejectsBadInput) {
  EXPECT_EQ(this->book.limit(1, Side::Buy, 100, 0, this->trades), Status::InvalidQty);
  EXPECT_EQ(this->book.limit(1, Side::Buy, 100, -5, this->trades), Status::InvalidQty);
  EXPECT_EQ(this->book.limit(1, Side::Buy, 100, 5, this->trades), Status::Ok);
  EXPECT_EQ(this->book.limit(1, Side::Sell, 200, 5, this->trades), Status::DuplicateId);
  EXPECT_EQ(this->book.add_resting(1, Side::Sell, 200, 5), Status::DuplicateId);
  EXPECT_EQ(this->book.market(9, Side::Sell, 0, this->trades), Status::InvalidQty);
  EXPECT_EQ(this->book.order_count(), 1u);
}

TYPED_TEST(BookTest, PriceThenTimePriority) {
  this->book.limit(1, Side::Sell, 101, 10, this->trades);
  this->book.limit(2, Side::Sell, 100, 10, this->trades);  // better price, later
  this->book.limit(3, Side::Sell, 100, 10, this->trades);  // same price, later still
  this->book.limit(9, Side::Buy, 101, 25, this->trades);
  ASSERT_EQ(this->trades.size(), 3u);
  EXPECT_EQ(this->trades[0], (Trade{2, 9, 100, 10}));
  EXPECT_EQ(this->trades[1], (Trade{3, 9, 100, 10}));
  EXPECT_EQ(this->trades[2], (Trade{1, 9, 101, 5}));
  EXPECT_EQ(this->book.find(1)->qty, 5);
  EXPECT_FALSE(this->book.find(9));  // fully filled, never rested
  this->expect_valid();
}

TYPED_TEST(BookTest, TradesAtMakerPrice) {
  this->book.limit(1, Side::Buy, 105, 10, this->trades);
  this->book.limit(2, Side::Sell, 100, 4, this->trades);
  ASSERT_EQ(this->trades.size(), 1u);
  EXPECT_EQ(this->trades[0], (Trade{1, 2, 105, 4}));
}

TYPED_TEST(BookTest, RemainderRestsAtLimit) {
  this->book.limit(1, Side::Sell, 100, 5, this->trades);
  this->book.limit(2, Side::Buy, 102, 8, this->trades);
  EXPECT_EQ(this->book.best_bid(), 102);
  EXPECT_EQ(this->book.find(2)->qty, 3);
  EXPECT_FALSE(this->book.best_ask());
  this->expect_valid();
}

TYPED_TEST(BookTest, MarketOrderSweepsAndDiscardsRest) {
  this->book.limit(1, Side::Buy, 100, 5, this->trades);
  this->book.limit(2, Side::Buy, 99, 5, this->trades);
  EXPECT_EQ(this->book.market(7, Side::Sell, 20, this->trades), Status::Ok);
  ASSERT_EQ(this->trades.size(), 2u);
  EXPECT_EQ(this->trades[1], (Trade{2, 7, 99, 5}));
  EXPECT_EQ(this->book.order_count(), 0u);
  EXPECT_FALSE(this->book.find(7));
}

TYPED_TEST(BookTest, CancelRemovesEmptyLevel) {
  this->book.limit(1, Side::Buy, 100, 5, this->trades);
  this->book.limit(2, Side::Buy, 99, 5, this->trades);
  EXPECT_EQ(this->book.cancel(1), Status::Ok);
  EXPECT_EQ(this->book.best_bid(), 99);
  EXPECT_EQ(this->book.level_count(Side::Buy), 1u);
  EXPECT_EQ(this->book.cancel(1), Status::UnknownId);
  this->expect_valid();
}

TYPED_TEST(BookTest, ModifyDownKeepsPriority) {
  this->book.limit(1, Side::Buy, 100, 10, this->trades);
  this->book.limit(2, Side::Buy, 100, 10, this->trades);
  EXPECT_EQ(this->book.modify(1, 100, 4, this->trades), Status::Ok);
  EXPECT_EQ(this->book.volume_at(Side::Buy, 100), 14);
  this->book.market(9, Side::Sell, 4, this->trades);
  ASSERT_EQ(this->trades.size(), 1u);
  EXPECT_EQ(this->trades[0].maker, 1u);
  this->expect_valid();
}

TYPED_TEST(BookTest, ModifyUpLosesPriority) {
  this->book.limit(1, Side::Buy, 100, 10, this->trades);
  this->book.limit(2, Side::Buy, 100, 10, this->trades);
  EXPECT_EQ(this->book.modify(1, 100, 11, this->trades), Status::Ok);
  this->book.market(9, Side::Sell, 1, this->trades);
  ASSERT_EQ(this->trades.size(), 1u);
  EXPECT_EQ(this->trades[0].maker, 2u);
}

TYPED_TEST(BookTest, ModifyPriceCanTrade) {
  this->book.limit(1, Side::Sell, 101, 5, this->trades);
  this->book.limit(2, Side::Buy, 99, 5, this->trades);
  EXPECT_EQ(this->book.modify(2, 101, 5, this->trades), Status::Ok);
  ASSERT_EQ(this->trades.size(), 1u);
  EXPECT_EQ(this->trades[0], (Trade{1, 2, 101, 5}));
  EXPECT_EQ(this->book.order_count(), 0u);
  EXPECT_EQ(this->book.modify(2, 101, 5, this->trades), Status::UnknownId);
}

TYPED_TEST(BookTest, FeedInterfaceNeverMatches) {
  EXPECT_EQ(this->book.add_resting(1, Side::Buy, 105, 10), Status::Ok);
  EXPECT_EQ(this->book.add_resting(2, Side::Sell, 100, 10), Status::Ok);
  EXPECT_EQ(this->book.best_bid(), 105);  // crossed, as a pre-open feed can be
  EXPECT_EQ(this->book.best_ask(), 100);
  this->expect_valid();
}

TYPED_TEST(BookTest, ReduceAndOverfill) {
  this->book.add_resting(1, Side::Sell, 100, 10);
  EXPECT_EQ(this->book.reduce(1, 4), Status::Ok);
  EXPECT_EQ(this->book.find(1)->qty, 6);
  EXPECT_EQ(this->book.reduce(1, 7), Status::Overfill);
  EXPECT_EQ(this->book.find(1)->qty, 6);  // untouched
  EXPECT_EQ(this->book.reduce(1, 0), Status::InvalidQty);
  EXPECT_EQ(this->book.reduce(1, 6), Status::Ok);
  EXPECT_FALSE(this->book.find(1));
  EXPECT_EQ(this->book.reduce(1, 1), Status::UnknownId);
  this->expect_valid();
}

TYPED_TEST(BookTest, ReplaceMovesToBackOfQueue) {
  this->book.add_resting(1, Side::Buy, 100, 10);
  this->book.add_resting(2, Side::Buy, 100, 10);
  EXPECT_EQ(this->book.replace(1, 3, 100, 10), Status::Ok);
  EXPECT_FALSE(this->book.find(1));
  const auto snap = this->book.snapshot();
  ASSERT_EQ(snap.bids.size(), 1u);
  ASSERT_EQ(snap.bids[0].queue.size(), 2u);
  EXPECT_EQ(snap.bids[0].queue[0].first, 2u);
  EXPECT_EQ(snap.bids[0].queue[1].first, 3u);
  EXPECT_EQ(this->book.replace(1, 4, 100, 1), Status::UnknownId);
  EXPECT_EQ(this->book.replace(2, 3, 100, 1), Status::DuplicateId);
  EXPECT_EQ(this->book.find(2)->qty, 10);  // failed replace changes nothing
  this->expect_valid();
}

TYPED_TEST(BookTest, DepthIsBestFirst) {
  this->book.add_resting(1, Side::Buy, 98, 1);
  this->book.add_resting(2, Side::Buy, 100, 2);
  this->book.add_resting(3, Side::Buy, 100, 3);
  this->book.add_resting(4, Side::Buy, 99, 4);
  const auto d = this->book.depth(Side::Buy, 2);
  ASSERT_EQ(d.size(), 2u);
  EXPECT_EQ(d[0], (OrderBook::LevelView{100, 5, 2}));
  EXPECT_EQ(d[1], (OrderBook::LevelView{99, 4, 1}));
}

}  // namespace
