#pragma once

#include <cstdint>
#include <cstddef>
#include <stdexcept>
#include <cstring>
#include <rte_ethdev.h> // ethdev API: port configure/start, RX/TX queue setup, rx_burst, stats
#include <rte_mbuf.h>   // packet buffer (mbuf) API: data pointer, length, free

namespace hft {

// Owns one NIC port / RX queue and hands out packets one at a time (zero-copy).
//
// Setup order required by DPDK:
//   rte_eth_dev_configure -> rte_eth_rx/tx_queue_setup -> rte_eth_dev_start
// Queues cannot be set up after start (without stopping the port first).
class DpdkSource {
public:
  DpdkSource(uint16_t port, uint16_t queue, rte_mempool* pool)
      : port_(port), queue_(queue), current_mbuf_(nullptr) {

    // rte_eth_dev_is_valid_port(port_id)
    //   Returns 1 if a device is attached at this port id, 0 otherwise.
    //   Port ids are assigned by rte_eal_init() in probe order: PCI devices bound to vfio-pci first,
    //   then --vdev devices. Fails here if the NIC isn't bound or no PMD supports it.
    if (!rte_eth_dev_is_valid_port(port_)) {
      throw std::runtime_error("Port ID is not valid.");
    }

    // rte_eth_conf: port-wide settings (RX mode, TX mode, offloads, RSS, link speed...).
    // Zero-initialized = driver defaults, no offloads.
    struct rte_eth_conf port_conf;
    std::memset(&port_conf, 0, sizeof(port_conf));
    // mq_mode: how the NIC spreads incoming packets over multiple RX queues.
    //   RTE_ETH_MQ_RX_NONE = no distribution (we use a single queue).
    //   RTE_ETH_MQ_RX_RSS  = hash on IP/port to spread flows across queues/cores.
    port_conf.rxmode.mq_mode = RTE_ETH_MQ_RX_NONE;

    // rte_eth_dev_configure(port_id, nb_rx_queue, nb_tx_queue, &conf)
    //   Applies port_conf and declares how many RX/TX queues will be set up.
    //   Must be called before any queue setup, while the port is stopped.
    //   Returns 0 on success, negative errno (e.g. -EINVAL for unsupported settings).
    int ret = rte_eth_dev_configure(port_, 1, 1, &port_conf);
    if (ret < 0) {
      throw std::runtime_error("Failed to configure DPDK device port, error: " + std::to_string(ret));
    }

    // rte_eth_rx_queue_setup(port_id, queue_id, nb_rx_desc, socket_id, rx_conf, mb_pool)
    //   Allocates the RX descriptor ring (nb_rx_desc slots) in hugepage memory on `socket_id`
    //   and pre-fills every descriptor with an empty mbuf taken from `mb_pool`.
    //   The NIC DMAs each incoming packet into the mbuf of the next free descriptor and sets
    //   its "done" bit; rx_burst later collects it and refills the slot from the same pool.
    //   - nb_rx_desc = 1024: ring size. Larger absorbs bursts better but uses more mbufs/cache.
    //   - socket_id: NUMA node of the NIC, so ring memory is local to the device.
    //   - rx_conf = NULL: use driver defaults (thresholds, drop policy, offloads).
    //   The pool must hold more mbufs than nb_rx_desc + in-flight packets, or RX starves.
    ret = rte_eth_rx_queue_setup(port_, queue_, 1024, rte_eth_dev_socket_id(port_), NULL, pool);
    if (ret < 0) {
      throw std::runtime_error("Failed to setup RX queue, error: " + std::to_string(ret));
    }

    // rte_eth_tx_queue_setup(port_id, queue_id, nb_tx_desc, socket_id, tx_conf)
    //   Allocates the TX descriptor ring. Packets are sent with rte_eth_tx_burst(); the NIC
    //   DMA-reads them from mbufs. Not used yet; set up because configure() declared 1 TX queue.
    ret = rte_eth_tx_queue_setup(port_, 0, 1024, rte_eth_dev_socket_id(port_), NULL);
    if (ret < 0) {
      throw std::runtime_error("Failed to setup TX queue, error: " + std::to_string(ret));
    }

    // rte_eth_dev_start(port_id)
    //   Programs the NIC with the ring addresses (base, size, head/tail registers), enables
    //   RX/TX, and brings the link up. From here the NIC starts filling RX descriptors.
    //   Undo with rte_eth_dev_stop() / rte_eth_dev_close() (not called yet on shutdown).
    ret = rte_eth_dev_start(port_);
    if (ret < 0) {
      throw std::runtime_error("Failed to start DPDK device, error: " + std::to_string(ret));
    }

    // rte_eth_promiscuous_enable(port_id)
    //   Accept every frame regardless of destination MAC (needed for mirrored/multicast feeds
    //   and test traffic). Returns 0 or negative errno; some vdevs (e.g. pcap) ignore it.
    rte_eth_promiscuous_enable(port_);
  }

  // Returns UDP payload length (0 if nothing usable) and points pkt_ptr at it.
  // The mbuf stays owned here until release_packet().
  size_t next_packet_ptr(const uint8_t*& pkt_ptr) {
    // rte_eth_rx_burst(port_id, queue_id, rx_pkts[], nb_pkts)
    //   Non-blocking poll of the RX ring. Checks the "done" bit of the next descriptors, hands
    //   up to nb_pkts filled mbufs to the caller, refills those slots with fresh mbufs from
    //   the pool, and updates the NIC tail register. Returns the number received (0..nb_pkts).
    //   No interrupt, no syscall: it only reads descriptor memory.
    //   nb_pkts = 1 here; bursts of ~32 amortize per-call overhead much better.
    uint16_t n = rte_eth_rx_burst(port_, queue_, &current_mbuf_, 1);

    if (n == 0) {
      current_mbuf_ = nullptr;
      ++empty_polls_;
      return 0;
    }

    empty_polls_ = 0;

    // rte_pktmbuf_data_len(m)
    //   Bytes of packet data in this mbuf segment (copied from the RX descriptor length).
    //   For multi-segment packets use rte_pktmbuf_pkt_len() for the total; not needed for
    //   small single-segment market data frames.
    size_t full_frame_len = rte_pktmbuf_data_len(current_mbuf_);
    packets_received_++;

    // 42 = Ethernet(14) + IPv4 without options(20) + UDP(8)
    // No EtherType / IP protocol / VLAN checks yet: any frame >= 42 bytes is passed on.
    if (full_frame_len < 42) {
      small_packet_drops_++;
      // rte_pktmbuf_free(m): returns the mbuf (all segments) to its mempool (per-lcore cache first).
      rte_pktmbuf_free(current_mbuf_);
      current_mbuf_ = nullptr;
      return 0;
    }

    // rte_pktmbuf_mtod(m, type)
    //   "mbuf to data": pointer to the first byte of packet data (buf_addr + data_off, i.e. after
    //   the 128-byte headroom). Zero-copy: points directly into the DMA'd buffer.
    const uint8_t* raw = rte_pktmbuf_mtod(current_mbuf_, const uint8_t*);
    pkt_ptr = raw + 42;
    return full_frame_len - 42;
  }

  // Must be called after each successful next_packet_ptr(), otherwise the pool leaks mbufs
  // and RX eventually stops (no free mbufs to refill descriptors -> NIC drops packets).
  void release_packet() {
    if (current_mbuf_) {
      rte_pktmbuf_free(current_mbuf_);
      current_mbuf_ = nullptr;
    }
  }

  // rte_eth_stats_get(port_id, &stats)
  //   Reads NIC counters: ipackets/opackets, ibytes/obytes, imissed (dropped because the RX
  //   ring was full - the key "are we keeping up?" metric), ierrors, rx_nombuf (no free mbuf).
  // TODO: stats are fetched but not printed yet.
  void print_port_stats() const {
    struct rte_eth_stats stats;
    rte_eth_stats_get(port_, &stats);
  }

private:
  uint16_t port_;
  uint16_t queue_;
  rte_mbuf* current_mbuf_; // packet currently handed to the caller (nullptr if none)

  uint64_t packets_received_ = 0;
  uint64_t small_packet_drops_ = 0;
  uint64_t empty_polls_ = 0;
};

}
