# Low-Latency Market Data Pipeline (DPDK)

## What it does
A C++20 program that receives **NASDAQ ITCH 5.0** market-data packets straight from the
network card, decodes them, and hands them to worker CPU cores as fast as possible.

```
NIC / .pcap ──▶ Ingestion core ──▶ 3 lock-free SPSC queues ──▶ 3 worker cores
               (poll + decode)     (routed by stock id % 3)     (print events)
```

1. **DPDK** takes the network card away from Linux. The card writes packets (DMA) directly
   into pre-allocated buffers (mbufs) in **hugepage** memory.
2. The **ingestion core** (lcore 1) polls the card nonstop, skips the 42-byte
   Ethernet/IP/UDP header, and decodes ITCH **'A' (Add Order)** messages into a 64-byte `MarketEvent`.
3. Each event goes to one of **3 lock-free ring buffers**. The same stock always goes to the same worker.
4. **Workers** (lcores 2-4) pop events and print one line each: time, stock, side, qty, price,
   order id, and receive-to-worker latency in ns.

## Why
In trading, being a few microseconds faster matters. The normal Linux network path
(interrupts, system calls, copies) costs several to tens of microseconds and has random spikes.
This project removes that cost:
- **Kernel bypass (DPDK):** no interrupts, no system calls, no copies.
- **Hugepages + mempool:** no memory allocation while running, few TLB misses.
- **Pinned busy-polling cores:** no scheduler delays.
- **64-byte events + lock-free SPSC queues:** one cache line per event, no locks between cores.

Measured pipeline latency (receive, decode, queue, worker) is about **300-500 ns** per event.

## Layout
```
main.cpp                               start-up, core layout, worker loop
include/core/event_format.hpp          MarketEvent (64 bytes)
include/core/ring_buffer.hpp           lock-free SPSC ring buffer
include/network/dpdk_receiver.hpp      NIC setup + packet polling
include/network/feed_handler_engine.hpp ingestion loop: receive, decode, route
include/decoders/nasdaq_itch_decoder.hpp ITCH 5.0 'A' decoder
scripts/                               hugepages + NIC bind/unbind
tools/make_itch_pcap.py                generates test .pcap files
```

## Requirements
I've tested it on Fedora/Ubuntu. 
- Fedora (tested on Fedora 44), x86-64, **at least 5 CPU cores**
- **DPDK 25.11** built from source (Fedora's packaged 24.11 does not support the RTL8111/8168 card)
- Real NIC mode only: Realtek RTL8111/8168 at PCI `0000:04:00.0` (edit the scripts if yours differs)

## 1. Install (one time)
```bash
# Build tools and DPDK dependencies
sudo dnf install -y cmake gcc-c++ make pkgconf-pkg-config meson ninja-build \
                    python3-pyelftools numactl-devel libpcap-devel tcpdump

# Build and install DPDK 25.11 into /usr/local
cd ~ && curl -LO https://fast.dpdk.org/rel/dpdk-25.11.tar.xz
tar xf dpdk-25.11.tar.xz && cd dpdk-25.11
meson setup build --prefix=/usr/local
ninja -C build && sudo ninja -C build install
echo /usr/local/lib64 | sudo tee /etc/ld.so.conf.d/dpdk-local.conf
sudo ldconfig

# Check the Realtek driver supports the card (should print a line with 8168)
/usr/local/bin/dpdk-pmdinfo.py /usr/local/lib64/dpdk/pmds-26.0/librte_net_r8169.so | grep 8168
```

## 2. Build
```bash
cd ~/Desktop/TRADING/OS_PROJECT
mkdir -p build && cd build
PKG_CONFIG_PATH=/usr/local/lib64/pkgconfig cmake .. && make
cd ..
```
CMake must report `Found libdpdk, version 25.11.0`. Warnings from `rte_spinlock.h` are harmless.

## 3. Reserve hugepages (after every reboot)
```bash
sudo sh -c 'sync; echo 3 > /proc/sys/vm/drop_caches; echo 1 > /proc/sys/vm/compact_memory'
bash scripts/setup_hugepages.sh          # expect 256 pages / 512 MB
```
If it reports fewer than ~30 pages, close big apps (e.g. Firefox) and run both lines again.

## 4a. Run with a .pcap file (no network card needed)
```bash
# Generate test data (one time): file name, number of packets
python3 tools/make_itch_pcap.py itch_test.pcap 100000
python3 tools/make_itch_pcap.py itch_big.pcap 1000000

# Replay it through DPDK
sudo ./build/hft_engine -l 0-4 --no-pci --vdev=net_pcap0,rx_pcap=itch_big.pcap
```
Press **Ctrl+C** when lines stop. The three `Total packets processed` lines must add up to the
packet count. Add `,infinite_rx=1` after the file name to replay it nonstop.

## 4b. Run with the real network card
```bash
bash scripts/bind_nic.sh                 # card -> vfio-pci (no-IOMMU mode); wired internet stops
sudo ./build/hft_engine -l 0-4           # wait for [RUNNING], Ctrl+C to stop
bash scripts/unbind_nic.sh               # card back to Linux; wired internet returns
```
Events only appear if another machine sends ITCH packets over the cable, e.g. from a second
computer: `sudo tcpreplay -i <its_interface> itch_test.pcap`.

## 5. Clean up
```bash
bash scripts/unbind_nic.sh               # only if the card is still bound
bash scripts/cleanup_hugepages.sh
```

## Options and notes
- `-l 0-4`: cores to use. 0 = main, 1 = ingestion, 2-4 = workers.
- `PRINT_EVERY` in `main.cpp`: print every Nth event (1 = all). Printing is slow, so with 1 the
  queues fill up and latency grows to milliseconds. Use 1000 or more to see the real speed.
- Without root, for quick tests: add `--no-huge -m 256 --no-shconf` (pcap mode only).
- Only ITCH `'A'` messages are decoded; other types are ignored. No MoldUDP64 support yet.
