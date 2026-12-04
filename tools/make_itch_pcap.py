#!/usr/bin/env python3
"""Generate a .pcap file full of NASDAQ ITCH 5.0 'A' (Add Order) messages.

Each packet = Ethernet(14) + IPv4(20) + UDP(8) + one 36-byte ITCH 'A' message,
which is exactly the layout dpdk_receiver.hpp (skip 42 bytes) and
nasdaq_itch_decoder.hpp (type 'A', 36 bytes) expect.

Usage:  python3 tools/make_itch_pcap.py [output.pcap] [num_packets]
Replay: sudo ./build/hft_engine -l 0-4 --no-pci --vdev=net_pcap0,rx_pcap=itch_test.pcap
"""
import random
import struct
import sys

OUT = sys.argv[1] if len(sys.argv) > 1 else "itch_test.pcap"  # output file name
COUNT = int(sys.argv[2]) if len(sys.argv) > 2 else 100_000     # how many packets

# (stock locate, symbol, base price in dollars)
STOCKS = [(1, "AAPL", 190.0), (2, "MSFT", 410.0), (3, "NVDA", 120.0), (4, "AMZN", 180.0),
          (5, "GOOG", 170.0), (6, "META", 500.0), (7, "TSLA", 250.0), (8, "AMD", 160.0),
          (9, "INTC", 30.0), (10, "NFLX", 650.0)]

SRC_MAC = bytes.fromhex("020000000001")  # made-up local MAC addresses
DST_MAC = bytes.fromhex("01005e000001")  # multicast-style destination MAC
SRC_IP = bytes([10, 0, 0, 1])            # sender IP 10.0.0.1
DST_IP = bytes([233, 54, 12, 1])         # multicast group IP (like a real feed)
SRC_PORT, DST_PORT = 40000, 26400        # UDP ports


def ip_checksum(header: bytes) -> int:
    """Standard IPv4 header checksum (one's-complement sum of 16-bit words)."""
    s = sum(struct.unpack("!10H", header))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return ~s & 0xFFFF


def itch_add_order(locate, ts_ns, order_ref, side, shares, symbol, price_int):
    """36-byte ITCH 5.0 'A' message, all fields big-endian."""
    return (b"A"
            + struct.pack("!H", locate)               # 1-2   stock locate
            + struct.pack("!H", 0)                    # 3-4   tracking number
            + ts_ns.to_bytes(6, "big")                # 5-10  timestamp (ns since midnight)
            + struct.pack("!Q", order_ref)            # 11-18 order reference number
            + side                                    # 19    'B' or 'S'
            + struct.pack("!I", shares)               # 20-23 shares
            + symbol.ljust(8).encode()                # 24-31 stock symbol, space padded
            + struct.pack("!I", price_int))           # 32-35 price, 4 implied decimals


def packet(payload: bytes, ip_id: int) -> bytes:
    """Wrap the payload in UDP, IPv4 and Ethernet headers (42 bytes total)."""
    udp = struct.pack("!HHHH", SRC_PORT, DST_PORT, 8 + len(payload), 0)  # checksum 0 = not used
    total_len = 20 + 8 + len(payload)
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, total_len, ip_id & 0xFFFF, 0, 64, 17, 0, SRC_IP, DST_IP)
    ip = ip[:10] + struct.pack("!H", ip_checksum(ip)) + ip[12:]
    eth = DST_MAC + SRC_MAC + struct.pack("!H", 0x0800)  # 0x0800 = IPv4
    return eth + ip + udp + payload


def main():
    rng = random.Random(42)  # fixed seed -> same file every time
    ts = (9 * 3600 + 30 * 60) * 1_000_000_000  # 09:30:00 market open, in ns since midnight
    with open(OUT, "wb") as f:
        # pcap global header: magic, v2.4, tz 0, sigfigs 0, snaplen 65535, linktype 1 (Ethernet)
        f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
        for i in range(COUNT):
            locate, sym, base = rng.choice(STOCKS)
            ts += rng.randint(200, 5000)  # 0.2 - 5 us between messages
            price = round(base * (1 + rng.uniform(-0.01, 0.01)), 2)
            msg = itch_add_order(locate, ts, 1_000_000 + i, rng.choice([b"B", b"S"]),
                                 rng.choice([100, 200, 300, 500, 1000]), sym, int(price * 10000))
            pkt = packet(msg, i)
            sec, usec = divmod(ts // 1000, 1_000_000)
            f.write(struct.pack("<IIII", sec, usec, len(pkt), len(pkt)))  # per-packet header
            f.write(pkt)
    print(f"wrote {COUNT} packets ({COUNT * (16 + 78) + 24} bytes) to {OUT}")


if __name__ == "__main__":
    main()
