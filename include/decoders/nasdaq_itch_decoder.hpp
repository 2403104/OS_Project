#pragma once
#include "core/event_format.hpp"
#include <cstring>
#include <cstdint>

namespace hft {
  class NasdaqItchDecoder {
  public:
    /**
     * @brief Decodes a raw NASDAQ ITCH 5.0 Add Order Message (Type 'A')
     * @param buffer Pointer to the raw ITCH message (UDP payload)
     * @param length Length of the buffer
     * @param receive_ts Local receive timestamp (TSC cycles)
     * @param out_event The 64-byte unified MarketEvent struct to populate
     * @return true if successfully parsed, false otherwise (other message types are ignored)
     */
     static inline bool decode(const uint8_t* buffer, size_t length, uint64_t receive_ts, MarketEvent& out_event) {
      if (length == 0 || !buffer) return false;

      out_event.receive_ts = receive_ts;
      out_event.exchange_id = 1; // NASDAQ

      const char msg_type = static_cast<char>(buffer[0]);
      switch (msg_type) {
        case 'A' : {
          if(length < 36) return false;
          out_event.type = MarketEventType::OrderAdd;

          // ITCH fields are big-endian; offsets per ITCH 5.0 spec. Bytes 3-4 (tracking) and 24-31 (symbol) are skipped.
          out_event.security_id = __builtin_bswap16(read_unaligned<uint16_t>(buffer + 1));
          out_event.exchange_ts = parse_48bit_ts(buffer + 5);
          out_event.order.order_id = __builtin_bswap64(read_unaligned<uint64_t>(buffer + 11));
          out_event.side = (buffer[19] == 'B') ? Side::Buy : Side::Sell;
          out_event.order.quantity = __builtin_bswap32(read_unaligned<uint32_t>(buffer + 20));
          out_event.order.price = static_cast<int64_t>(__builtin_bswap32(read_unaligned<uint32_t>(buffer + 32)));
          return true;
        }
        default:
          return false;
      }
     }
    private:
      // memcpy avoids unaligned-access UB; compiles to a single load.
      template <typename T>
      static inline T read_unaligned(const uint8_t* ptr) {
        T val;
        std::memcpy(&val, ptr, sizeof(T));
        return val;
      }
      // 6-byte big-endian timestamp (ns since midnight).
      static inline uint64_t parse_48bit_ts(const uint8_t* buffer) {
        uint64_t nanos = 0;
        nanos |= static_cast<uint64_t>(buffer[0]) << 40;
        nanos |= static_cast<uint64_t>(buffer[1]) << 32;
        nanos |= static_cast<uint64_t>(buffer[2]) << 24;
        nanos |= static_cast<uint64_t>(buffer[3]) << 16;
        nanos |= static_cast<uint64_t>(buffer[4]) << 8;
        nanos |= static_cast<uint64_t>(buffer[5]);
        return nanos;
      }
  };
}
