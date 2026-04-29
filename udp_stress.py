#!/usr/bin/env python3
"""
UDP fault injector for the Systems-Level Discord Clone.

It blasts the C++ relay with multi-channel audio/text datagrams, intentionally
scrambles sequence numbers, and injects small delays to exercise the jitter
buffer and thread-safe channel routing.
"""

from __future__ import annotations

import argparse
import asyncio
import os
import random
import socket
import statistics
import struct
import time
from dataclasses import dataclass, field


PKT_AUDIO = 1
PKT_TEXT = 2
PKT_JOIN = 3
HEADER = "!BHIIQ"


def now_us() -> int:
    return time.monotonic_ns() // 1000


def pack_packet(pkt_type: int, channel: int, user: int, seq: int, payload: bytes) -> bytes:
    return struct.pack(HEADER, pkt_type, channel, user, seq & 0xFFFFFFFF, now_us()) + payload


@dataclass
class Stats:
    sent: int = 0
    scrambled: int = 0
    delayed: int = 0
    send_latencies_ms: list[float] = field(default_factory=list)


async def client_task(client_id: int, args: argparse.Namespace) -> Stats:
    stats = Stats()
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setblocking(False)
    loop = asyncio.get_running_loop()
    target = (args.host, args.port)
    user_id = 100_000 + client_id
    channel = 1 + (client_id % args.channels)
    seq = 0

    await loop.sock_sendto(sock, pack_packet(PKT_JOIN, channel, user_id, seq, b""), target)
    deadline = time.perf_counter() + args.duration

    while time.perf_counter() < deadline:
        seq += 1
        send_seq = seq

        if random.random() < args.scramble_rate:
            send_seq += random.randint(1, 8)
            stats.scrambled += 1

        if random.random() < args.delay_rate:
            await asyncio.sleep(random.uniform(0.005, args.max_delay_ms / 1000.0))
            stats.delayed += 1

        payload = os.urandom(args.payload_bytes)
        pkt_type = PKT_TEXT if random.random() < args.text_rate else PKT_AUDIO
        if pkt_type == PKT_TEXT:
            payload = f"stress hello from user {user_id} seq {send_seq}".encode()

        start = time.perf_counter()
        await loop.sock_sendto(sock, pack_packet(pkt_type, channel, user_id, send_seq, payload), target)
        stats.send_latencies_ms.append((time.perf_counter() - start) * 1000.0)
        stats.sent += 1
        await asyncio.sleep(args.interval_ms / 1000.0)

    sock.close()
    return stats


async def main_async(args: argparse.Namespace) -> None:
    print(f"UDP stress: {args.clients} clients -> {args.host}:{args.port}, channels={args.channels}")
    tasks = [asyncio.create_task(client_task(i, args)) for i in range(args.clients)]
    results = await asyncio.gather(*tasks)

    sent = sum(r.sent for r in results)
    scrambled = sum(r.scrambled for r in results)
    delayed = sum(r.delayed for r in results)
    latencies = [v for r in results for v in r.send_latencies_ms]

    print("\nFault injection report")
    print("----------------------")
    print(f"Packets sent:          {sent}")
    print(f"Scrambled seq packets: {scrambled}")
    print(f"Delayed packets:       {delayed}")
    print(f"Mean send syscall:     {statistics.mean(latencies):.4f} ms" if latencies else "Mean send syscall:     n/a")
    print(f"Max send syscall:      {max(latencies):.4f} ms" if latencies else "Max send syscall:      n/a")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=7777)
    parser.add_argument("--clients", type=int, default=200)
    parser.add_argument("--channels", type=int, default=8)
    parser.add_argument("--duration", type=float, default=20.0)
    parser.add_argument("--interval-ms", type=float, default=5.0)
    parser.add_argument("--payload-bytes", type=int, default=640)
    parser.add_argument("--scramble-rate", type=float, default=0.15)
    parser.add_argument("--delay-rate", type=float, default=0.20)
    parser.add_argument("--max-delay-ms", type=float, default=80.0)
    parser.add_argument("--text-rate", type=float, default=0.02)
    args = parser.parse_args()
    asyncio.run(main_async(args))


if __name__ == "__main__":
    main()
