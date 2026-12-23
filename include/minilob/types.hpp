#pragma once

#include <cstdint>
#include <string_view>

namespace minilob {

// Prices are integer ticks, never floating point. For Nasdaq ITCH one tick is
// $0.0001, so a price of 1234500 means $123.45.
using Price = std::int64_t;
using Qty = std::int64_t;
using OrderId = std::uint64_t;

enum class Side : std::uint8_t { Buy, Sell };

constexpr Side opposite(Side s) noexcept {
  return s == Side::Buy ? Side::Sell : Side::Buy;
}

enum class Status : std::uint8_t {
  Ok,
  DuplicateId,  // an order with this id is already resting
  UnknownId,    // no resting order has this id
  InvalidQty,   // quantity must be positive
  Overfill,     // asked to remove more shares than the order has
};

constexpr std::string_view to_string(Status s) noexcept {
  switch (s) {
    case Status::Ok:
      return "Ok";
    case Status::DuplicateId:
      return "DuplicateId";
    case Status::UnknownId:
      return "UnknownId";
    case Status::InvalidQty:
      return "InvalidQty";
    case Status::Overfill:
      return "Overfill";
  }
  return "?";
}

struct Trade {
  OrderId maker;  // resting order
  OrderId taker;  // incoming order
  Price price;    // always the maker's price
  Qty qty;

  friend bool operator==(const Trade&, const Trade&) = default;
};

}  // namespace minilob
