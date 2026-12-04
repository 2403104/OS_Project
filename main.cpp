#include <iostream>
#include <atomic>
#include <memory>
#include <csignal>
#include <bitset>
#include <iomanip>
#include <vector>
#include <sstream>

#include <rte_eal.h>
#include <rte_lcore.h>
#include <rte_launch.h>
#include <rte_mempool.h>
#include <rte_mbuf.h>
#include <rte_cycles.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include "include/network/feed_handler_engine.hpp"
#include "include/core/ring_buffer.hpp"
#include "include/network/dpdk_receiver.hpp"
#include "include/decoders/nasdaq_itch_decoder.hpp"

constexpr uint8_t NUM_WORKERS = 3;
constexpr size_t RING_BUFFER_CAPACITY = 131072; // must be a power of two (bitmask wrap-around)
constexpr uint64_t PRINT_EVERY = 1; // print every Nth event; printing is slow, use >= 1000 to measure real latency

using QueueType = hft::RingBuffer<hft::MarketEvent, RING_BUFFER_CAPACITY>;
using QueueArray = std::array<QueueType, NUM_WORKERS>;
using EngineType = hft::FeedHandlerEngine<hft::DpdkSource, hft::NasdaqItchDecoder, RING_BUFFER_CAPACITY, NUM_WORKERS>;

std::atomic<bool> keep_running{true};

void signal_handler(int signum) {
  if (signum == SIGINT || signum == SIGTERM) {
    std::cout << "\n[MAIN] Termination signal received. Shutting down..." << std::endl;
    keep_running.store(false);
  }
}

// DPDK lcore functions receive a single void* argument.
struct WorkerContext {
  uint8_t worker_id;
  QueueType *ring_buffer;
};

int launch_worker_core(void* arg) {
  auto* ctx = static_cast<WorkerContext*>(arg);
  uint8_t worker_id = ctx->worker_id;
  QueueType& my_queue = *(ctx->ring_buffer);
  unsigned int hw_core_id = rte_lcore_id();

  hft::MarketEvent event;
  uint64_t processed_events = 0;

  std::string worker_tag = "W" + std::to_string(worker_id) + "(C" + std::to_string(hw_core_id) + ")";
  const uint64_t tsc_hz = rte_get_tsc_hz(); // TSC ticks per second, to convert cycles -> ns

  while (keep_running.load(std::memory_order_relaxed)) {
    if (my_queue.pop(event)) {
      processed_events++;

      if (processed_events % PRINT_EVERY == 0) {
        uint64_t latency_ns = (rte_rdtsc() - event.receive_ts) * 1000000000ULL / tsc_hz; // ingestion receive -> worker
        uint64_t t = event.exchange_ts; // ns since midnight
        uint64_t hh = t / 3600000000000ULL, mm = (t / 60000000000ULL) % 60, ss = (t / 1000000000ULL) % 60, ns = t % 1000000000ULL;
        std::ostringstream line; // build the full line first so output from different workers doesn't interleave
        line << std::left << std::setfill(' ')
             << std::setw(8)  << worker_tag
             << std::right << std::setw(9) << processed_events << "  "
             << std::setfill('0') << std::setw(2) << hh << ':' << std::setw(2) << mm << ':' << std::setw(2) << ss << '.' << std::setw(9) << ns
             << std::setfill(' ') << "  stock " << std::setw(3) << event.security_id
             << "  " << std::left << std::setw(4) << (event.side == hft::Side::Buy ? "BUY" : "SELL")
             << std::right << std::setw(6) << event.order.quantity << " @ $"
             << event.order.price / 10000 << '.' << std::setfill('0') << std::setw(4) << event.order.price % 10000 // ITCH price has 4 implied decimals
             << std::setfill(' ') << "  order " << std::setw(8) << event.order.order_id
             << "  latency " << std::setw(10) << latency_ns << " ns"
             << "\n";

        std::cout << line.str();
      }
    } else {
#if defined(__x86_64__) || defined(_M_X64)
      _mm_pause(); // spin-wait hint: saves power, avoids pipeline flush when the loop exits
#endif
    }
  }

  std::ostringstream exit_summary;
  exit_summary << "[" << worker_tag << "] Total packets processed: " << processed_events << "\n";
  std::cout << exit_summary.str() << std::flush;

  return 0;
}

int launch_ingestion_core(void *arg) {
  auto *engine_ptr = static_cast<EngineType*> (arg);
  engine_ptr -> start();
  return 0;
}

int main(int argc, char* argv[]) {
  std::signal(SIGINT, signal_handler);
  std::signal(SIGTERM, signal_handler);

  // Bootstraps DPDK: parses EAL args (e.g. -l 0-4), maps hugepages, probes NICs, spawns one pinned thread per lcore.
  int args_parsed = rte_eal_init(argc, argv);
  if (args_parsed < 0) {
    std::cerr << "Error with EAL initialization" << std::endl;
    return -1;
  }

  try {
    // Pre-allocated mbuf pool in hugepage memory; the NIC DMAs packets directly into these buffers.
    struct rte_mempool* mbuf_pool = rte_pktmbuf_pool_create(
      "MBUF_POOL",
      16383,                     // number of mbufs (2^n - 1 is optimal for the internal ring)
      256,                       // per-lcore cache size
      0,                         // private area size
      RTE_MBUF_DEFAULT_BUF_SIZE, // 2048 data + 128 headroom
      rte_socket_id()            // NUMA node
    );

    if (mbuf_pool == nullptr) {
      throw std::runtime_error("Cannot create mbuf pool");
    }

    uint16_t port_id = 0;  // DPDK's index for the NIC (first probed device / vdev)
    uint16_t queue_id = 0; // RX queue (descriptor ring) on that port

    // 24 MB of queues: too large for the stack.
    auto ring_buffers = std::make_unique<QueueArray>();
    hft::DpdkSource source(port_id, queue_id, mbuf_pool);
    EngineType engine(*ring_buffers, source);

    // Needs 5 lcores, e.g. -l 0-4: main, ingestion, 3 workers.
    unsigned int ingestion_core = rte_get_next_lcore(-1, 1, 0); // first lcore after main (skip_main = 1)
    if(ingestion_core == RTE_MAX_LCORE) {
      throw std::runtime_error("No dedicated ingestion core found. Pass '-l 0-4'");
    }

    std::vector<unsigned int> worker_cores(NUM_WORKERS);
    std::vector<WorkerContext> worker_contexts(NUM_WORKERS);

    unsigned int current_core = ingestion_core;
    for(uint8_t num = 0; num < NUM_WORKERS; num++) {
      current_core = rte_get_next_lcore(current_core, 1, 0); // next enabled lcore id > current_core
      if(current_core == RTE_MAX_LCORE) {
        throw std::runtime_error("Not enough worker cores allocated in EAL options.");
      }
      worker_cores[num] = current_core;
      worker_contexts[num] = WorkerContext{num, &((*ring_buffers)[num])};
    }

    for(uint8_t num = 0; num < NUM_WORKERS; num++) {
      std::cout << "[MAIN] Launching Worker " << (int)num << " onto EAL Core: " << worker_cores[num] << std::endl;
      rte_eal_remote_launch(launch_worker_core, &worker_contexts[num], worker_cores[num]);
    }

    std::cout << "[MAIN] Launching Ingestion Engine onto EAL Core: " << ingestion_core << std::endl;
    rte_eal_remote_launch(launch_ingestion_core, &engine, ingestion_core);

    std::cout << "[RUNNING] Multi-core pipeline active. Press Ctrl+C to stop..." << std::endl;

    while(keep_running.load()) {
      rte_delay_us_sleep(100000);
    }

    engine.stop();

    rte_eal_wait_lcore(ingestion_core);
    for (unsigned int core_id : worker_cores) {
      rte_eal_wait_lcore(core_id);
    }

  } catch(const std::exception& e) {
    std::cerr << "CRASH: " << e.what() << std::endl;
  }

  rte_eal_cleanup();
  return 0;
}
