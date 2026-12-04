#pragma once
#include <atomic>
#include <cstddef>
#include <cassert>

namespace hft {
  /**
  * @brief Lock-free Single-Producer Single-Consumer (SPSC) Ring Buffer.
  * @tparam T The type of the data structure
  * @tparam SIZE Must be a power of 2 for bitwise index wrapping.
  * Usable capacity is SIZE - 1 (one slot stays empty to tell "full" from "empty").
  */
  template <typename T, size_t SIZE>
  class alignas(64) RingBuffer {
  public:

    static_assert((SIZE != 0) && ((SIZE & (SIZE - 1)) == 0), "RingBuffer size must be a power of 2.");

    RingBuffer() = default;
    ~RingBuffer() = default;

    RingBuffer(const RingBuffer&) = delete;
    RingBuffer& operator=(const RingBuffer&) = delete;

    // Producer side (feed handler). Returns false if full.
    inline bool push(const T& data) {

      const size_t current_write = write_index_.load(std::memory_order_relaxed); // only the producer writes this index
      const size_t next_write = (current_write + 1) & (SIZE - 1);

      if(next_write == read_index_.load(std::memory_order_acquire)) { // acquire: see the consumer's freed slot
        return false;
      }

      buffer_[current_write] = data;
      write_index_.store(next_write, std::memory_order_release); // release: payload is visible before the index moves

      return true;
    }

    // Consumer side (worker). Returns false if empty.
    inline bool pop(T& data) {
      const size_t current_read = read_index_.load(std::memory_order_relaxed); // only the consumer writes this index

      if(current_read == write_index_.load(std::memory_order_acquire)) { // acquire: pairs with push()'s release
        return false;
      }

      data = buffer_[current_read];

      const size_t next_read = (current_read + 1) & (SIZE - 1);
      read_index_.store(next_read, std::memory_order_release); // release: slot can be reused by the producer

      return true;
    }

    // empty()/size() are approximate while the other thread is active.
    bool empty() const {
      return read_index_.load(std::memory_order_acquire) == write_index_.load(std::memory_order_acquire);
    }

    size_t size() const {
      return (write_index_.load(std::memory_order_acquire) - read_index_.load(std::memory_order_acquire)) & (SIZE - 1);
    }

  private:
    // Each index on its own cache line to avoid false sharing between producer and consumer cores.
    alignas(64) std::atomic<size_t> write_index_{0};
    alignas(64) std::atomic<size_t> read_index_{0};
    alignas(64) T buffer_[SIZE];
  };

};
