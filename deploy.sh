#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT_DIR"

UDP_PORT="${UDP_PORT:-7777}"
HTTPS_PORT="${HTTPS_PORT:-8443}"
WSS_PORT="${WSS_PORT:-9443}"
CERT_DIR="$ROOT_DIR/certs"

mkdir -p "$CERT_DIR"

echo "[1/4] Building UDP relay"
g++ -std=c++17 -O2 -Wall -Wextra -pthread server.cpp -o discord_server

if [[ ! -f "$CERT_DIR/cert.pem" || ! -f "$CERT_DIR/key.pem" ]]; then
  echo "[2/4] Generating self-signed cert"
  LAN_IP="$(hostname -I 2>/dev/null | awk '{print $1}')"
  SAN="DNS:localhost,IP:127.0.0.1"
  if [[ -n "${LAN_IP:-}" ]]; then
    SAN="${SAN},IP:${LAN_IP}"
  fi
  openssl req -x509 -newkey rsa:2048 -nodes \
    -keyout "$CERT_DIR/key.pem" \
    -out "$CERT_DIR/cert.pem" \
    -days 365 \
    -subj "/CN=localhost" \
    -addext "subjectAltName=${SAN}"
else
  echo "[2/4] Reusing certs/"
fi

echo "[3/4] Starting UDP relay on :${UDP_PORT}"
"$ROOT_DIR/discord_server" "$UDP_PORT" &
SERVER_PID=$!

cleanup() {
  echo
  echo "Stopping services"
  kill "$SERVER_PID" 2>/dev/null || true
  wait "$SERVER_PID" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

echo "[4/4] Starting HTTPS/WSS gateway"
echo "Open https://localhost:${HTTPS_PORT}"
python3 web_gateway.py \
  --host 0.0.0.0 \
  --https-port "$HTTPS_PORT" \
  --wss-port "$WSS_PORT" \
  --udp-host 127.0.0.1 \
  --udp-port "$UDP_PORT"
