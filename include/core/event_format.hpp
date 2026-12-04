#pragma once
#include <cstdint>

namespace hft {

  enum class MarketEventType : uint8_t {
    OrderAdd = 1,
    OrderModify = 2,
    OrderDelete = 3,
    Trade = 4,
    BookSnapshot = 5,
    SystemEvent = 6
  };

  enum class Side : uint8_t {
    Buy = 1,
    Sell = 2,
    None = 0
  };

  // Normalized event, exactly one 64-byte cache line.
  struct alignas(64) MarketEvent {
    uint64_t receive_ts;  // local receive time, TSC cycles (rte_rdtsc)
    uint64_t exchange_ts; // exchange timestamp, ns since midnight
    uint32_t security_id; // ITCH stock locate
    uint16_t exchange_id;
    MarketEventType type; // selects the valid union member
    Side side;
    uint64_t padding0;    // explicit padding to keep the layout visible

    union {
      // OrderAdd, OrderModify, OrderDelete
      struct {
        uint64_t order_id;
        int64_t price;      // 4 implied decimals (ITCH)
        uint32_t quantity;
        uint32_t priority;  // not populated yet
      } order;

      // Trade
      struct {
        uint64_t trade_id;
        int64_t price;
        uint32_t quantity;
        uint32_t flags; // aggressive / passive indicator
      } trade;

      // SystemEvent
      struct {
        uint8_t status; // 1 = Halted, 2 = Resumed, 3 = Pre-Open
        uint8_t padding[23];
      } system;
    };

    uint64_t reserved_padding;
  };

  static_assert(sizeof(MarketEvent) == 64, "MarketEvent must be exactly 64 bytes to fit perfectly on one cache line.");
};
