"use strict";

const statusEl = document.getElementById("status");
const gatewayUrl = document.getElementById("gatewayUrl");
const connectBtn = document.getElementById("connectBtn");
const muteBtn = document.getElementById("muteBtn");
const latencyEl = document.getElementById("latency");
const meterEl = document.getElementById("meter");
const chatEl = document.getElementById("chat");
const messageEl = document.getElementById("message");
const sendBtn = document.getElementById("sendBtn");
const channelBtns = [...document.querySelectorAll(".channel")];

let ws = null;
let audioContext = null;
let mediaStream = null;
let source = null;
let processor = null;
let muted = false;
let channel = 1;
let seqTimer = null;
let nextPlayback = 0;
let accumulator = [];

const targetRate = 16000;
const packetSamples = 320;

gatewayUrl.value = localStorage.getItem("gatewayUrl") || `wss://${window.location.hostname}:9443`;

function setStatus(text, online = false) {
  statusEl.textContent = text;
  statusEl.className = `rounded-full border px-3 py-1 text-sm ${online ? "border-voice text-voice" : "border-line text-slate-300"}`;
}

function log(line) {
  const div = document.createElement("div");
  div.textContent = line;
  chatEl.appendChild(div);
  chatEl.scrollTop = chatEl.scrollHeight;
}

function downsample(input, fromRate, toRate) {
  if (fromRate === toRate) return input;
  const ratio = fromRate / toRate;
  const out = new Float32Array(Math.floor(input.length / ratio));
  for (let i = 0; i < out.length; i++) {
    const start = Math.floor(i * ratio);
    const end = Math.min(input.length, Math.floor((i + 1) * ratio));
    let sum = 0;
    for (let j = start; j < end; j++) sum += input[j];
    out[i] = sum / Math.max(1, end - start);
  }
  return out;
}

function floatToInt16(samples) {
  const out = new Int16Array(samples.length);
  for (let i = 0; i < samples.length; i++) {
    const s = Math.max(-1, Math.min(1, samples[i]));
    out[i] = s < 0 ? s * 0x8000 : s * 0x7fff;
  }
  return out;
}

function int16ToFloat(samples) {
  const out = new Float32Array(samples.length);
  for (let i = 0; i < samples.length; i++) out[i] = samples[i] / 32768;
  return out;
}

function updateMeter(samples) {
  let peak = 0;
  for (const s of samples) peak = Math.max(peak, Math.abs(s));
  meterEl.style.width = `${Math.min(100, peak * 140)}%`;
}

function sendAudio(input) {
  if (!ws || ws.readyState !== WebSocket.OPEN || muted) return;
  const mono = downsample(input, audioContext.sampleRate, targetRate);
  accumulator.push(...mono);
  while (accumulator.length >= packetSamples) {
    const chunk = accumulator.splice(0, packetSamples);
    const pcm = floatToInt16(chunk);
    ws.send(pcm.buffer);
    updateMeter(chunk);
  }
}

function playAudio(buffer) {
  const samples = int16ToFloat(new Int16Array(buffer));
  const audioBuffer = audioContext.createBuffer(1, samples.length, targetRate);
  audioBuffer.copyToChannel(samples, 0);
  const node = audioContext.createBufferSource();
  node.buffer = audioBuffer;
  node.connect(audioContext.destination);
  nextPlayback = Math.max(nextPlayback, audioContext.currentTime + 0.04);
  node.start(nextPlayback);
  nextPlayback += audioBuffer.duration;
}

async function connect() {
  localStorage.setItem("gatewayUrl", gatewayUrl.value.trim());
  audioContext = new AudioContext({ latencyHint: "interactive" });
  mediaStream = await navigator.mediaDevices.getUserMedia({ audio: { echoCancellation: true, noiseSuppression: true } });
  source = audioContext.createMediaStreamSource(mediaStream);
  processor = audioContext.createScriptProcessor(1024, 1, 1);
  processor.onaudioprocess = (event) => sendAudio(event.inputBuffer.getChannelData(0));
  source.connect(processor);
  processor.connect(audioContext.destination);

  ws = new WebSocket(gatewayUrl.value.trim());
  ws.binaryType = "arraybuffer";
  ws.onopen = () => {
    setStatus("Connected", true);
    connectBtn.textContent = "Disconnect";
    muteBtn.disabled = false;
    ws.send(JSON.stringify({ type: "join", channel }));
    seqTimer = setInterval(() => ws?.readyState === WebSocket.OPEN && ws.send(JSON.stringify({ type: "ping", t: Date.now() })), 1000);
  };
  ws.onmessage = (event) => {
    if (typeof event.data === "string") {
      const obj = JSON.parse(event.data);
      if (obj.type === "pong") latencyEl.textContent = `${Date.now() - obj.t} ms`;
      if (obj.type === "text") log(`user-${obj.user}: ${obj.text}`);
      return;
    }
    playAudio(event.data);
  };
  ws.onclose = cleanup;
  ws.onerror = () => setStatus("Error");
}

function cleanup() {
  clearInterval(seqTimer);
  seqTimer = null;
  if (processor) processor.disconnect();
  if (source) source.disconnect();
  if (mediaStream) mediaStream.getTracks().forEach((track) => track.stop());
  if (audioContext) audioContext.close();
  ws = null;
  audioContext = null;
  connectBtn.textContent = "Connect";
  muteBtn.disabled = true;
  setStatus("Offline");
}

connectBtn.addEventListener("click", async () => {
  if (ws && ws.readyState === WebSocket.OPEN) {
    ws.close();
    return;
  }
  try {
    setStatus("Connecting");
    await connect();
  } catch (err) {
    console.error(err);
    cleanup();
  }
});

muteBtn.addEventListener("click", () => {
  muted = !muted;
  muteBtn.textContent = muted ? "Unmute" : "Mute";
});

sendBtn.addEventListener("click", () => {
  const text = messageEl.value.trim();
  if (!text || !ws || ws.readyState !== WebSocket.OPEN) return;
  ws.send(JSON.stringify({ type: "text", text }));
  log(`me: ${text}`);
  messageEl.value = "";
});

messageEl.addEventListener("keydown", (event) => {
  if (event.key === "Enter") sendBtn.click();
});

channelBtns.forEach((btn) => {
  btn.addEventListener("click", () => {
    channel = Number(btn.dataset.channel);
    channelBtns.forEach((b) => b.classList.remove("bg-slate-800"));
    btn.classList.add("bg-slate-800");
    log(`-- switched to channel ${channel} --`);
    if (ws?.readyState === WebSocket.OPEN) ws.send(JSON.stringify({ type: "join", channel }));
  });
});

setStatus("Offline");
