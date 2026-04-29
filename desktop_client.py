#!/usr/bin/env python3
"""
Native UDP desktop client for the Systems-Level Discord Clone.

Dependencies:
    python3 -m pip install customtkinter pyaudio

The client sends the same custom UDP protocol as the C++ server:
    type, channel_id, user_id, seq_num, timestamp_us, payload
"""

from __future__ import annotations

import queue
import random
import socket
import struct
import threading
import time
from tkinter import messagebox

import customtkinter as ctk
import pyaudio


PKT_AUDIO = 1
PKT_TEXT = 2
PKT_JOIN = 3
PKT_LEAVE = 4
HEADER = "!BHIIQ"
HEADER_SIZE = struct.calcsize(HEADER)

SAMPLE_RATE = 16000
CHANNELS = 1
FORMAT = pyaudio.paInt16
FRAMES_PER_PACKET = 320


def now_us() -> int:
    return time.monotonic_ns() // 1000


def pack_packet(pkt_type: int, channel_id: int, user_id: int, seq: int, payload: bytes) -> bytes:
    return struct.pack(HEADER, pkt_type, channel_id, user_id, seq, now_us()) + payload


def unpack_packet(data: bytes):
    if len(data) < HEADER_SIZE:
        return None
    pkt_type, channel_id, user_id, seq, ts = struct.unpack_from(HEADER, data)
    return pkt_type, channel_id, user_id, seq, ts, data[HEADER_SIZE:]


class DesktopClient(ctk.CTk):
    def __init__(self) -> None:
        super().__init__()
        self.title("Systems Discord UDP Client")
        self.geometry("980x640")
        ctk.set_appearance_mode("dark")

        self.server_addr = ("127.0.0.1", 7777)
        self.user_id = random.randint(1000, 999999)
        self.channel_id = 1
        self.seq = 0
        self.running = False
        self.muted = False
        self.deafened = False
        self.rx_audio: queue.Queue[bytes] = queue.Queue(maxsize=200)

        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.settimeout(0.2)

        self.audio = pyaudio.PyAudio()
        self.input_stream = None
        self.output_stream = None

        self.build_ui()

    def build_ui(self) -> None:
        self.grid_columnconfigure(1, weight=1)
        self.grid_rowconfigure(0, weight=1)

        sidebar = ctk.CTkFrame(self, width=220, corner_radius=0)
        sidebar.grid(row=0, column=0, sticky="nsew")
        ctk.CTkLabel(sidebar, text="Voice Channels", font=("Segoe UI", 18, "bold")).pack(pady=(20, 12))

        for cid, name in [(1, "general"), (2, "kernel-lab"), (3, "audio-test")]:
            ctk.CTkButton(sidebar, text=f"# {name}", command=lambda c=cid: self.switch_channel(c)).pack(fill="x", padx=16, pady=6)

        self.status = ctk.CTkLabel(sidebar, text="Disconnected", text_color="#f87171")
        self.status.pack(side="bottom", pady=16)

        main = ctk.CTkFrame(self, corner_radius=0)
        main.grid(row=0, column=1, sticky="nsew")
        main.grid_rowconfigure(1, weight=1)
        main.grid_columnconfigure(0, weight=1)

        top = ctk.CTkFrame(main)
        top.grid(row=0, column=0, sticky="ew", padx=16, pady=16)
        top.grid_columnconfigure(1, weight=1)

        self.server_entry = ctk.CTkEntry(top, placeholder_text="Server IP")
        self.server_entry.insert(0, "127.0.0.1")
        self.server_entry.grid(row=0, column=0, padx=8, pady=8)
        self.connect_btn = ctk.CTkButton(top, text="Connect", command=self.toggle_connection)
        self.connect_btn.grid(row=0, column=1, sticky="w", padx=8)
        self.mute_btn = ctk.CTkButton(top, text="Mute", command=self.toggle_mute)
        self.mute_btn.grid(row=0, column=2, padx=8)
        self.deafen_btn = ctk.CTkButton(top, text="Deafen", command=self.toggle_deafen)
        self.deafen_btn.grid(row=0, column=3, padx=8)

        self.chat = ctk.CTkTextbox(main)
        self.chat.grid(row=1, column=0, sticky="nsew", padx=16, pady=(0, 10))
        self.chat.insert("end", "Text chat will appear here.\n")

        bottom = ctk.CTkFrame(main)
        bottom.grid(row=2, column=0, sticky="ew", padx=16, pady=(0, 16))
        bottom.grid_columnconfigure(0, weight=1)
        self.message_entry = ctk.CTkEntry(bottom, placeholder_text="Message channel")
        self.message_entry.grid(row=0, column=0, sticky="ew", padx=8, pady=8)
        self.message_entry.bind("<Return>", lambda _event: self.send_text())
        ctk.CTkButton(bottom, text="Send", command=self.send_text).grid(row=0, column=1, padx=8)

    def switch_channel(self, channel_id: int) -> None:
        self.channel_id = channel_id
        self.chat.insert("end", f"\n-- switched to channel {channel_id} --\n")
        if self.running:
            self.send_packet(PKT_JOIN, b"")

    def toggle_connection(self) -> None:
        if self.running:
            self.running = False
            self.send_packet(PKT_LEAVE, b"")
            self.status.configure(text="Disconnected", text_color="#f87171")
            self.connect_btn.configure(text="Connect")
            return

        host = self.server_entry.get().strip() or "127.0.0.1"
        self.server_addr = (host, 7777)
        self.running = True
        self.status.configure(text=f"Connected as {self.user_id}", text_color="#34d399")
        self.connect_btn.configure(text="Disconnect")
        self.open_audio()
        self.send_packet(PKT_JOIN, b"")
        threading.Thread(target=self.recv_loop, daemon=True).start()
        threading.Thread(target=self.capture_loop, daemon=True).start()
        threading.Thread(target=self.playback_loop, daemon=True).start()

    def open_audio(self) -> None:
        if self.input_stream:
            return
        self.input_stream = self.audio.open(format=FORMAT, channels=CHANNELS, rate=SAMPLE_RATE, input=True, frames_per_buffer=FRAMES_PER_PACKET)
        self.output_stream = self.audio.open(format=FORMAT, channels=CHANNELS, rate=SAMPLE_RATE, output=True, frames_per_buffer=FRAMES_PER_PACKET)

    def send_packet(self, pkt_type: int, payload: bytes) -> None:
        self.seq = (self.seq + 1) & 0xFFFFFFFF
        self.sock.sendto(pack_packet(pkt_type, self.channel_id, self.user_id, self.seq, payload), self.server_addr)

    def capture_loop(self) -> None:
        while self.running:
            if self.muted:
                time.sleep(0.02)
                continue
            try:
                data = self.input_stream.read(FRAMES_PER_PACKET, exception_on_overflow=False)
                self.send_packet(PKT_AUDIO, data)
            except Exception as exc:
                print(f"capture error: {exc}")

    def recv_loop(self) -> None:
        while self.running:
            try:
                data, _addr = self.sock.recvfrom(2048)
            except socket.timeout:
                continue
            packet = unpack_packet(data)
            if not packet:
                continue
            pkt_type, channel_id, user_id, _seq, _ts, payload = packet
            if channel_id != self.channel_id or user_id == self.user_id:
                continue
            if pkt_type == PKT_AUDIO:
                try:
                    self.rx_audio.put_nowait(payload)
                except queue.Full:
                    pass
            elif pkt_type == PKT_TEXT:
                self.chat.insert("end", f"user-{user_id}: {payload.decode(errors='replace')}\n")
                self.chat.see("end")

    def playback_loop(self) -> None:
        while self.running:
            if self.deafened:
                time.sleep(0.02)
                continue
            try:
                payload = self.rx_audio.get(timeout=0.2)
                self.output_stream.write(payload)
            except queue.Empty:
                continue

    def send_text(self) -> None:
        text = self.message_entry.get().strip()
        if not text or not self.running:
            return
        self.message_entry.delete(0, "end")
        self.chat.insert("end", f"me: {text}\n")
        self.send_packet(PKT_TEXT, text.encode())

    def toggle_mute(self) -> None:
        self.muted = not self.muted
        self.mute_btn.configure(text="Unmute" if self.muted else "Mute")

    def toggle_deafen(self) -> None:
        self.deafened = not self.deafened
        self.deafen_btn.configure(text="Undeafen" if self.deafened else "Deafen")


if __name__ == "__main__":
    try:
        DesktopClient().mainloop()
    except Exception as exc:
        messagebox.showerror("Desktop Client Error", str(exc))
