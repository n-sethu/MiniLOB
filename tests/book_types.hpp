#pragma once

// Every order book implementation. Each one runs the full unit and
// differential test suites.

#include <gtest/gtest.h>

#include "minilob/flat_book.hpp"
#include "minilob/order_book.hpp"

namespace minilob::test {

using AllBooks = ::testing::Types<OrderBook, FlatBook<StdAlloc, StdIndex>,
                                  FlatBook<PoolAlloc, StdIndex>, FlatBook<StdAlloc, FlatIndex>,
                                  FlatBook<PoolAlloc, FlatIndex>, PoolBook<StdIndex>,
                                  PoolBook<FlatIndex>, LadderBook<StdIndex>, LadderBook<FlatIndex>>;

}  // namespace minilob::test
