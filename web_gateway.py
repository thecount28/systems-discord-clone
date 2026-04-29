#!/usr/bin/env python3
"""
Mobile Edge Gateway.

Responsibilities:
  1. Serve index.html/app.js over HTTPS so phones can use getUserMedia().
  2. Accept WSS browser clients.
  3. Translate JSON/binary WebSocket messages into the custom UDP protocol.
  4. Listen for UDP responses from the C++ server and forward them back to WSS.
"""

from __future__ import annotations

import argparse
import asyncio
import http.server
import json
import random
import ssl
import struct
import threading
import time
from dataclasses import dataclass

import websockets


PKT_AUDIO = 1
PKT_TEXT = 2
PKT_JOIN = 3
PKT_LEAVE = 4
HEADER = "!BHIIQ"
HEADER_SIZE = struct.calcsize(HEADER)


def now_us() -> int:
    return time.monotonic_ns() // 1000


def pack_packet(pkt_type: int, channel_id: int, user_id: int, seq: int, payload: bytes) -> bytes:
    return struct.pack(HEADER, pkt_type, channel_id, user_id, seq, now_us()) + payload


def unpack_packet(data: bytes):
    if len(data) < HEADER_SIZE:
        return None
    pkt_type, channel_id, user_id, seq, ts = struct.unpack_from(HEADER, data)
    return pkt_type, channel_id, user_id, seq, ts, data[HEADER_SIZE:]


class StaticHandler(http.server.SimpleHTTPRequestHandler):
    def end_headers(self) -> None:
        self.send_header("Cache-Control", "no-store")
        super().end_headers()


@dataclass
class WebClient:
    websocket: websockets.WebSocketServerProtocol
    user_id: int
    channel_id: int = 1
    seq: int = 0


class Gateway:
    def __init__(self, udp_host: str, udp_port: int) -> None:
        self.udp_target = (udp_host, udp_port)
        self.udp_transport: asyncio.DatagramTransport | None = None
        self.clients: dict[int, WebClient] = {}
        self.lock = asyncio.Lock()

    async def start_udp(self) -> None:
        loop = asyncio.get_running_loop()
        transport, _protocol = await loop.create_datagram_endpoint(
            lambda: GatewayUdpProtocol(self),
            local_addr=("0.0.0.0", 0),
        )
        self.udp_transport = transport
        print(f"UDP gateway socket bound on {transport.get_extra_info('sockname')}")

    def send_udp(self, client: WebClient, pkt_type: int, payload: bytes) -> None:
        client.seq = (client.seq + 1) & 0xFFFFFFFF
        packet = pack_packet(pkt_type, client.channel_id, client.user_id, client.seq, payload)
        self.udp_transport.sendto(packet, self.udp_target)

    async def ws_handler(self, websocket) -> None:
        client = WebClient(websocket=websocket, user_id=random.randint(1_000_000, 9_999_999))
        async with self.lock:
            self.clients[client.user_id] = client
        self.send_udp(client, PKT_JOIN, b"")

        try:
            async for message in websocket:
                if isinstance(message, bytes):
                    self.send_udp(client, PKT_AUDIO, message)
                    continue

                obj = json.loads(message)
                kind = obj.get("type")
                if kind == "join":
                    client.channel_id = int(obj.get("channel", 1))
                    self.send_udp(client, PKT_JOIN, b"")
                elif kind == "text":
                    self.send_udp(client, PKT_TEXT, obj.get("text", "").encode())
                elif kind == "ping":
                    await websocket.send(json.dumps({"type": "pong", "t": obj.get("t")}))
        finally:
            self.send_udp(client, PKT_LEAVE, b"")
            async with self.lock:
                self.clients.pop(client.user_id, None)

    async def forward_udp(self, data: bytes) -> None:
        packet = unpack_packet(data)
        if not packet:
            return
        pkt_type, channel_id, user_id, seq, ts, payload = packet

        async with self.lock:
            targets = [c for c in self.clients.values() if c.channel_id == channel_id and c.user_id != user_id]

        for client in targets:
            try:
                if pkt_type == PKT_AUDIO:
                    await client.websocket.send(payload)
                elif pkt_type == PKT_TEXT:
                    await client.websocket.send(json.dumps({
                        "type": "text",
                        "user": user_id,
                        "seq": seq,
                        "timestamp": ts,
                        "text": payload.decode(errors="replace"),
                    }))
            except Exception:
                pass


class GatewayUdpProtocol(asyncio.DatagramProtocol):
    def __init__(self, gateway: Gateway) -> None:
        self.gateway = gateway

    def datagram_received(self, data: bytes, addr) -> None:
        asyncio.create_task(self.gateway.forward_udp(data))


def run_https(host: str, port: int, cert: str, key: str) -> None:
    server = http.server.ThreadingHTTPServer((host, port), StaticHandler)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(certfile=cert, keyfile=key)
    server.socket = context.wrap_socket(server.socket, server_side=True)
    print(f"HTTPS mobile UI: https://{host}:{port}")
    server.serve_forever()


async def main_async(args: argparse.Namespace) -> None:
    gateway = Gateway(args.udp_host, args.udp_port)
    await gateway.start_udp()

    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(certfile=args.cert, keyfile=args.key)
    async with websockets.serve(gateway.ws_handler, args.host, args.wss_port, ssl=context, max_size=2**20):
        print(f"WSS gateway: wss://{args.host}:{args.wss_port} -> udp://{args.udp_host}:{args.udp_port}")
        await asyncio.Future()


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--https-port", type=int, default=8443)
    parser.add_argument("--wss-port", type=int, default=9443)
    parser.add_argument("--udp-host", default="127.0.0.1")
    parser.add_argument("--udp-port", type=int, default=7777)
    parser.add_argument("--cert", default="certs/cert.pem")
    parser.add_argument("--key", default="certs/key.pem")
    args = parser.parse_args()

    threading.Thread(target=run_https, args=(args.host, args.https_port, args.cert, args.key), daemon=True).start()
    asyncio.run(main_async(args))


if __name__ == "__main__":
    main()
