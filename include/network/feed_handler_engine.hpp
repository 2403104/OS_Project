#pragma once
#include "core/event_format.hpp"
#include "core/ring_buffer.hpp"
#include <chrono>
#include <atomic>
#include <bitset>
#include <iostream>
#include <iomanip>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace hft {
  // Ingestion loop: poll source -> decode -> route to a worker queue.
  // Source and decoder are template parameters so calls are inlined (no virtual dispatch).
  template <typename DataSource, typename ProtocolDecoder, size_t BufferCapacity, size_t NumWorkers>
  class FeedHandlerEngine {
  public:
    FeedHandlerEngine(std::array<RingBuffer<MarketEvent, BufferCapacity>, NumWorkers> &rbs, DataSource& source)
      : ring_buffers_(rbs)
      , source_(source)
      , is_running_(false) {}

  void start() {
        is_running_.store(true, std::memory_order_release);

        std::cout << "[ENGINE] Ingestion loop successfully running on HW Core ID: " << rte_lcore_id() << std::endl;

        MarketEvent internal_event;
        uint64_t total_raw_frames = 0;

        while(is_running_.load(std::memory_order_relaxed)) {
          const uint8_t* pkt_ptr = nullptr;
          size_t bytes_read = source_.next_packet_ptr(pkt_ptr);

          if(bytes_read == 0) {
            continue;
          }

          total_raw_frames++;
          uint64_t receive_ts = rte_rdtsc(); // TSC cycles, not ns

          bool success = ProtocolDecoder::decode(pkt_ptr, bytes_read, receive_ts, internal_event);

          if(success) {
            size_t security_id = internal_event.security_id;
            size_t target_worker = security_id % NumWorkers; // same stock -> same worker, preserves per-stock order
            // Back-pressure: blocks ingestion if that worker's queue is full.
            while(!ring_buffers_[target_worker].push(internal_event)) {
              #if defined(__x86_64__) || defined(_M_X64)
              _mm_pause();
              #endif
            }
          }
          source_.release_packet();
        }
      }

      void stop() {
        is_running_.store(false, std::memory_order_release);
      }

  private:
    std::array<RingBuffer<MarketEvent, BufferCapacity>, NumWorkers> &ring_buffers_;
    DataSource& source_;
    std::atomic<bool> is_running_;
  };
};
