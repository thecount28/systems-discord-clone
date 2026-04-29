# Systems-Level Discord Clone

High-performance multi-channel VoIP/text platform for Linux systems engineering interviews. It demonstrates a custom UDP protocol, `epoll`, pthread CPU affinity, cache-line alignment, kernel/user boundary crossings through a character device, a native desktop client, and a mobile WebSocket-to-UDP edge gateway.

The previous working WebSocket relay was backed up in:

```text
backup-websocket-relay-20260430-015233
```

## Architecture

- `voip_dev.c` and `Makefile` - Linux kernel module exposing `/dev/voip_ring`, a kernel-space circular buffer.
- `server.cpp` - C++17 UDP relay using `epoll`, custom packet parsing, thread-safe channel maps, jitter buffers, and `pthread_setaffinity_np`.
- `desktop_client.py` - native desktop UDP client with `customtkinter` and `pyaudio`.
- `web_gateway.py` - HTTPS/WSS mobile gateway that translates browser traffic to UDP.
- `index.html` and `app.js` - Tailwind mobile web UI using Web Audio API.
- `udp_stress.py` - UDP fault injector for scrambled sequence numbers, jitter, and multi-channel load.

## 1. Install Packages

Inside Ubuntu/WSL:

```bash
sudo apt update
sudo apt install -y build-essential linux-headers-$(uname -r) openssl python3 python3-pip python3-venv portaudio19-dev
```

If `linux-headers-$(uname -r)` is unavailable on WSL, install Microsoft’s WSL2 kernel headers package for your kernel version or skip the LKM and run the server in passthrough mode. The C++ relay works without `/dev/voip_ring`; it prints a warning and continues.

Python dependencies:

```bash
python3 -m pip install --user websockets customtkinter pyaudio
```

## 2. Build and Load Kernel Module

```bash
cd /mnt/c/Users/Santhosh/Downloads/VoIP
make
sudo insmod voip_dev.ko
sudo chmod 666 /dev/voip_ring
ls -l /dev/voip_ring
dmesg | tail
```

Unload:

```bash
sudo rmmod voip_dev
```

This module demonstrates `file_operations`, `copy_from_user`, `copy_to_user`, wait queues, and a mutex-protected kernel circular buffer.

## 3. Build and Run UDP Server

```bash
g++ -std=c++17 -O2 -Wall -Wextra -pthread server.cpp -o discord_server
./discord_server 7777
```

Expected output includes:

```text
Pinned epoll/network thread to CPU core 0
Pinned audio-routing thread to CPU core 1
UDP Discord relay listening on 0.0.0.0:7777
```

If CPU affinity warns inside WSL, the server still runs; WSL may expose fewer schedulable CPUs depending on configuration.

## 4. Generate TLS Certs for Mobile Gateway

Use your current Windows Wi-Fi/hotspot IPv4 address in the SAN. Example:

```bash
mkdir -p certs
openssl req -x509 -newkey rsa:2048 -nodes \
  -keyout certs/key.pem \
  -out certs/cert.pem \
  -days 365 \
  -subj "/CN=localhost" \
  -addext "subjectAltName=DNS:localhost,IP:127.0.0.1,IP:<YOUR_WINDOWS_WIFI_IP>"
```

Run the gateway:

```bash
python3 web_gateway.py --https-port 8443 --wss-port 9443 --udp-host 127.0.0.1 --udp-port 7777
```

Open on the laptop:

```text
https://localhost:8443
```

For phone access through WSL2, run PowerShell as Administrator:

```powershell
netsh interface portproxy reset
$wslIp = (wsl hostname -I).Trim().Split()[0]
netsh interface portproxy add v4tov4 listenaddress=0.0.0.0 listenport=8443 connectaddress=$wslIp connectport=8443
netsh interface portproxy add v4tov4 listenaddress=0.0.0.0 listenport=9443 connectaddress=$wslIp connectport=9443
New-NetFirewallRule -DisplayName "Systems Discord HTTPS 8443" -Direction Inbound -Action Allow -Protocol TCP -LocalPort 8443
New-NetFirewallRule -DisplayName "Systems Discord WSS 9443" -Direction Inbound -Action Allow -Protocol TCP -LocalPort 9443
```

Then open:

```text
https://<YOUR_WINDOWS_WIFI_IP>:8443
```

The in-page gateway URL should be:

```text
wss://<YOUR_WINDOWS_WIFI_IP>:9443
```

## 5. Run Desktop Client

```bash
python3 desktop_client.py
```

Use server IP:

```text
127.0.0.1
```

If running from Windows Python instead of WSL Python, use your WSL IP or Windows port forwarding for UDP.

## 6. Run UDP Fault Injector

```bash
python3 udp_stress.py --host 127.0.0.1 --port 7777 --clients 200 --channels 8 --duration 20
```

This intentionally scrambles sequence numbers and injects delay so the C++ jitter buffer has to reorder or release packets under pressure.

## 7. Debugging

Debug build:

```bash
g++ -std=c++17 -g -O0 -Wall -Wextra -pthread server.cpp -o discord_server_dbg
gdb --args ./discord_server_dbg 7777
```

Useful GDB commands:

```gdb
run
info threads
thread apply all bt
break UdpDiscordServer::drain_udp_socket
break UdpDiscordServer::broadcast
continue
```

Valgrind:

```bash
valgrind --leak-check=full --show-leak-kinds=all --track-origins=yes ./discord_server_dbg 7777
```

Perf profiling:

```bash
sudo perf record -g ./discord_server 7777
sudo perf report
```

While `perf record` is running, generate load from another terminal:

```bash
python3 udp_stress.py --clients 500 --channels 16 --duration 30
```

## Interview Notes

- `epoll` is the user-space API that lets the Linux kernel report UDP socket readiness without one blocking thread per client.
- `pthread_setaffinity_np` pins the network ingress path to CPU 0 and routing path to CPU 1, reducing scheduler migration noise during profiling.
- `alignas(64)` puts hot shared structures on cache-line boundaries to reduce false sharing between cores.
- `/dev/voip_ring` forces explicit kernel/user copies through `copy_from_user` and `copy_to_user`, which is the same safety pattern used by real Linux device drivers.
- The jitter buffer holds per-user, per-channel audio packets by sequence number and releases in order, protecting playback from UDP reordering.
- The gateway is a protocol translation edge: browsers speak WSS because of mobile security rules, while native clients speak raw UDP directly.
