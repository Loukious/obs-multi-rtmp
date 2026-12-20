#include "chat-overlay-server.h"

#include <obs-module.h>
#include <util/bmem.h>
#include <QApplication>
#include <QByteArray>
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mmsystem.h>
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
static void CloseSocket(SocketHandle s) { if (s != INVALID_SOCKET) closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
static void CloseSocket(SocketHandle s) { if (s >= 0) close(s); }
#endif

namespace {

QByteArray BuildPresetWav(int presetId, int volumePercent)
{
    constexpr int sampleRate = 44100;
    constexpr double pi2 = 6.28318530717958647692;
    const double masterGain = std::clamp(volumePercent, 0, 100) / 100.0 * 22000.0;

    struct Note {
        double startSec;
        double durSec;
        double freqStart;
        double freqEnd;
        double decayRate;
        double amp;
        double h2; // 2nd harmonic weight
        double h3; // 3rd harmonic weight
    };

    std::vector<Note> notes;
    switch (presetId) {
    case 1: // Messenger-style bright rising two-note pop (B5 -> E6)
        notes = {
            {0.000, 0.095, 987.77, 1020.0, 28.0, 0.85, 0.28, 0.06},
            {0.068, 0.165, 1318.51, 1318.51, 16.0, 1.00, 0.24, 0.05},
        };
        break;
    case 2: // Apple-style warm glass bell chime (C6 -> G6)
        notes = {
            {0.000, 0.280, 1046.50, 1046.50, 9.5, 0.80, 0.35, 0.12},
            {0.090, 0.340, 1567.98, 1567.98, 8.0, 0.90, 0.30, 0.10},
        };
        break;
    case 3: // Samsung-style crisp 3-note crystal arpeggio (G5 -> B5 -> D6)
        notes = {
            {0.000, 0.150, 783.99, 783.99, 15.0, 0.72, 0.32, 0.10},
            {0.070, 0.160, 987.77, 987.77, 14.0, 0.82, 0.30, 0.09},
            {0.140, 0.280, 1174.66, 1174.66, 9.5, 0.95, 0.28, 0.08},
        };
        break;
    case 4: // Android-style warm rounded marimba double-tap (A5 -> D6)
        notes = {
            {0.000, 0.130, 880.00, 880.00, 20.0, 0.85, 0.18, 0.03},
            {0.085, 0.210, 1174.66, 1174.66, 13.0, 0.95, 0.16, 0.02},
        };
        break;
    case 5: // Soft bubble pop (subtle upward pitch sweep)
        notes = {
            {0.000, 0.075, 420.0, 940.0, 32.0, 0.95, 0.15, 0.02},
        };
        break;
    default: // Map legacy Hz values gracefully to Messenger-style pop
        notes = {
            {0.000, 0.095, 987.77, 1020.0, 28.0, 0.85, 0.28, 0.06},
            {0.068, 0.165, 1318.51, 1318.51, 16.0, 1.00, 0.24, 0.05},
        };
        break;
    }

    double totalSec = 0.0;
    for (const auto& n : notes) totalSec = std::max(totalSec, n.startSec + n.durSec);
    const int numSamples = std::max(1, static_cast<int>(std::ceil(totalSec * sampleRate)));
    std::vector<double> mix(static_cast<size_t>(numSamples), 0.0);

    for (const auto& n : notes) {
        const int startIdx = std::max(0, static_cast<int>(n.startSec * sampleRate));
        const int count = static_cast<int>(n.durSec * sampleRate);
        const int endIdx = std::min(numSamples, startIdx + count);
        constexpr double attackSec = 0.004;
        double phase = 0.0;
        for (int i = startIdx; i < endIdx; ++i) {
            const double t = double(i - startIdx) / double(sampleRate);
            const double frac = n.durSec > 0.0 ? std::clamp(t / n.durSec, 0.0, 1.0) : 1.0;
            const double freq = n.freqStart + (n.freqEnd - n.freqStart) * frac;
            phase += pi2 * freq / double(sampleRate);
            const double attack = t < attackSec ? (t / attackSec) : 1.0;
            const double tailFade = frac > 0.85 ? (1.0 - (frac - 0.85) / 0.15) : 1.0;
            const double env = attack * std::exp(-n.decayRate * t) * tailFade;
            const double wave = std::sin(phase) + n.h2 * std::sin(phase * 2.0) + n.h3 * std::sin(phase * 3.0);
            mix[static_cast<size_t>(i)] += wave * env * n.amp;
        }
    }

    double peak = 1.0;
    for (double v : mix) peak = std::max(peak, std::abs(v));
    const double norm = masterGain / peak;

    const int dataBytes = numSamples * 2;
    QByteArray wav;
    wav.reserve(44 + dataBytes);
    auto writeU32 = [&](uint32_t v) {
        char b[4] = {char(v & 0xff), char((v >> 8) & 0xff), char((v >> 16) & 0xff), char((v >> 24) & 0xff)};
        wav.append(b, 4);
    };
    auto writeU16 = [&](uint16_t v) {
        char b[2] = {char(v & 0xff), char((v >> 8) & 0xff)};
        wav.append(b, 2);
    };
    wav.append("RIFF", 4);
    writeU32(static_cast<uint32_t>(36 + dataBytes));
    wav.append("WAVEfmt ", 8);
    writeU32(16);
    writeU16(1);
    writeU16(1);
    writeU32(sampleRate);
    writeU32(sampleRate * 2);
    writeU16(2);
    writeU16(16);
    wav.append("data", 4);
    writeU32(static_cast<uint32_t>(dataBytes));

    for (double v : mix) {
        const int16_t s = static_cast<int16_t>(std::clamp(v * norm, -32767.0, 32767.0));
        writeU16(static_cast<uint16_t>(s));
    }
    return wav;
}

bool SendAll(SocketHandle sock, const char* data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        const int n = send(sock, data + sent, static_cast<int>(len - sent), 0);
#else
        const ssize_t n = send(sock, data + sent, len - sent, MSG_NOSIGNAL);
#endif
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

QJsonObject SettingsToJson(const ChatOverlaySettings& s)
{
    return {
        {QStringLiteral("fontSize"), s.fontSize},
        {QStringLiteral("showIcons"), s.showIcons},
        {QStringLiteral("showTimestamps"), s.showTimestamps},
        {QStringLiteral("fadeSeconds"), s.fadeSeconds},
        {QStringLiteral("bgOpacity"), s.bgOpacity},
        {QStringLiteral("showGifts"), s.showGifts},
        {QStringLiteral("showLikes"), s.showLikes},
        {QStringLiteral("showFloatingHearts"), s.showFloatingHearts},
        {QStringLiteral("showJoins"), s.showJoins},
    };
}

QJsonObject MessageToJson(const ChatOverlayMessage& m)
{
    return {
        {QStringLiteral("id"), m.id},
        {QStringLiteral("platform"), m.platform},
        {QStringLiteral("room"), m.roomLabel},
        {QStringLiteral("name"), m.name},
        {QStringLiteral("color"), m.color},
        {QStringLiteral("text"), m.text},
        {QStringLiteral("timestamp"), m.timestamp},
        {QStringLiteral("gift"), m.gift},
        {QStringLiteral("like"), m.like},
        {QStringLiteral("join"), m.join},
        {QStringLiteral("count"), static_cast<qint64>(m.count)},
    };
}

QByteArray OverlayHtml()
{
    return QByteArrayLiteral(R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Stream Chat Overlay</title>
<style>
:root {
  --font-size: 15px;
  --card-bg: rgba(15, 17, 23, 0.45);
}
* { box-sizing: border-box; margin: 0; padding: 0; }
html, body {
  width: 100%;
  height: 100%;
  overflow: hidden;
  background: transparent;
  font-family: "Segoe UI", "Inter", system-ui, -apple-system, sans-serif;
  font-size: var(--font-size);
  color: #f4f6fa;
}
#wrap {
  position: absolute;
  inset: 0;
  display: flex;
  flex-direction: column;
  padding: 10px;
  gap: 6px;
  overflow: hidden;
}
#chat {
  flex: 1 1 auto;
  min-height: 0;
  display: flex;
  flex-direction: column;
  justify-content: flex-end;
  gap: 6px;
  overflow: hidden;
}
#join-bar {
  flex: 0 0 auto;
  display: none;
  align-items: center;
  gap: 6px;
  padding: 6px 11px;
  border-radius: 999px;
  background: var(--card-bg);
  backdrop-filter: blur(6px);
  border-left: 3px solid #25f4ee;
  font-size: 0.9em;
  color: rgba(244, 246, 250, 0.9);
  text-shadow: 0 1px 2px rgba(0,0,0,0.85);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
  transition: opacity 0.4s ease;
}
#join-bar.visible { display: flex; opacity: 1; }
#join-bar.fading { opacity: 0; }
.msg {
  display: flex;
  align-items: flex-start;
  gap: 8px;
  padding: 7px 11px;
  border-radius: 10px;
  background: var(--card-bg);
  backdrop-filter: blur(6px);
  border-left: 3px solid var(--plat-color, #9146ff);
  line-height: 1.35;
  word-break: break-word;
  text-shadow: 0 1px 2px rgba(0,0,0,0.85);
  animation: slideIn 0.22s ease-out;
  transition: opacity 0.45s ease;
}
.msg.gift {
  background: linear-gradient(90deg, rgba(245, 176, 65, 0.34), var(--card-bg));
  border-left-color: #f5b041;
  box-shadow: 0 2px 10px rgba(245, 176, 65, 0.22);
}
.msg.like {
  background: linear-gradient(90deg, rgba(254, 44, 85, 0.26), var(--card-bg));
  border-left-color: #fe2c55;
}
.msg.fading { opacity: 0; }
.badge-emoji { margin-right: 5px; }
.msg.like .text { color: #ff8aa1; font-weight: 600; }
#alerts {
  position: fixed;
  top: 10px;
  left: 10px;
  right: 10px;
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 8px;
  pointer-events: none;
  z-index: 20;
}
.gift-banner {
  display: inline-flex;
  align-items: center;
  gap: 8px;
  padding: 8px 14px;
  border-radius: 999px;
  background: linear-gradient(135deg, rgba(245, 176, 65, 0.94), rgba(230, 126, 34, 0.94));
  color: #141210;
  font-weight: 700;
  box-shadow: 0 6px 20px rgba(0, 0, 0, 0.45);
  animation: giftPop 0.3s cubic-bezier(0.2, 1.3, 0.4, 1);
  transition: opacity 0.45s ease, transform 0.45s ease;
}
.like-banner {
  display: inline-flex;
  align-items: center;
  gap: 8px;
  padding: 7px 14px;
  border-radius: 999px;
  background: linear-gradient(135deg, rgba(254, 44, 85, 0.92), rgba(214, 28, 78, 0.92));
  color: #ffffff;
  font-weight: 700;
  box-shadow: 0 6px 18px rgba(254, 44, 85, 0.35);
  animation: giftPop 0.3s cubic-bezier(0.2, 1.3, 0.4, 1);
  transition: opacity 0.45s ease, transform 0.45s ease;
}
.gift-banner.leaving, .like-banner.leaving { opacity: 0; transform: translateY(-10px) scale(0.95); }
#hearts {
  position: fixed;
  right: 12px;
  bottom: 12px;
  width: 110px;
  height: 80%;
  pointer-events: none;
  overflow: visible;
  z-index: 15;
}
.heart {
  position: absolute;
  bottom: 0;
  font-size: 26px;
  line-height: 1;
  filter: drop-shadow(0 2px 6px rgba(0, 0, 0, 0.5));
  animation: heartFloat var(--dur, 2.4s) ease-out forwards;
}
@keyframes giftPop {
  from { opacity: 0; transform: translateX(-18px) scale(0.88); }
  to { opacity: 1; transform: translateX(0) scale(1); }
}
@keyframes heartFloat {
  0%   { opacity: 0; transform: translate(0, 0) scale(0.5); }
  15%  { opacity: 1; transform: translate(var(--sway1, -8px), -35px) scale(1.15); }
  65%  { opacity: 0.9; transform: translate(var(--sway2, 10px), -170px) scale(1.0); }
  100% { opacity: 0; transform: translate(var(--sway3, -6px), -290px) scale(0.75); }
}
body.alerts-only #wrap { display: none; }
body:not(.alerts-only) #alerts { display: none; }
.icon {
  flex: 0 0 auto;
  width: 1.25em;
  height: 1.25em;
  margin-top: 0.1em;
  border-radius: 4px;
  display: inline-flex;
  align-items: center;
  justify-content: center;
}
.icon.tiktok { background: #111; }
.icon.twitch { background: #9146ff; }
.icon.kick { background: #53fc18; }
.icon svg { width: 82%; height: 82%; display: block; }
body.no-icons .icon { display: none; }
.body { flex: 1 1 auto; min-width: 0; }
.time {
  color: rgba(255,255,255,0.58);
  font-size: 0.82em;
  margin-right: 6px;
}
body.no-time .time { display: none; }
.user {
  font-weight: 700;
  margin-right: 6px;
}
.text { color: #f4f6fa; }
.msg.gift .text { color: #ffd98a; font-weight: 600; }
@keyframes slideIn {
  from { opacity: 0; transform: translateY(10px); }
  to { opacity: 1; transform: translateY(0); }
}
</style>
</head>
<body class="no-time">
<div id="alerts"></div>
<div id="hearts"></div>
<div id="wrap">
  <div id="chat"></div>
  <div id="join-bar"></div>
</div>
<script>
const chat = document.getElementById('chat');
const joinBar = document.getElementById('join-bar');
const alerts = document.getElementById('alerts');
const hearts = document.getElementById('hearts');
const alertsOnly = new URLSearchParams(location.search).get('mode') === 'alerts';
if (alertsOnly) document.body.classList.add('alerts-only');
const seen = new Set();
let joinTimer = null;
let cfg = { fontSize: 15, showIcons: true, showTimestamps: false, fadeSeconds: 0, bgOpacity: 45, showGifts: true, showLikes: true, showFloatingHearts: true, showJoins: true };

const ICONS = {
  tiktok: '<svg viewBox="0 0 24 24" fill="none"><path d="M16.6 5.82A4.3 4.3 0 0 1 15.54 3h-3.09v12.4a2.59 2.59 0 0 1-2.59 2.5 2.59 2.59 0 0 1 0-5.18c.27 0 .54.04.79.12V9.66a5.7 5.7 0 0 0-.79-.06A5.69 5.69 0 0 0 4.17 15.3 5.69 5.69 0 0 0 9.86 21a5.69 5.69 0 0 0 5.69-5.69V9.01a7.35 7.35 0 0 0 4.3 1.38V7.3a4.3 4.3 0 0 1-3.25-1.48Z" fill="#25f4ee" transform="translate(-0.7,-0.6)"/><path d="M16.6 5.82A4.3 4.3 0 0 1 15.54 3h-3.09v12.4a2.59 2.59 0 0 1-2.59 2.5 2.59 2.59 0 0 1 0-5.18c.27 0 .54.04.79.12V9.66a5.7 5.7 0 0 0-.79-.06A5.69 5.69 0 0 0 4.17 15.3 5.69 5.69 0 0 0 9.86 21a5.69 5.69 0 0 0 5.69-5.69V9.01a7.35 7.35 0 0 0 4.3 1.38V7.3a4.3 4.3 0 0 1-3.25-1.48Z" fill="#fe2c55" transform="translate(0.7,0.6)"/><path d="M16.6 5.82A4.3 4.3 0 0 1 15.54 3h-3.09v12.4a2.59 2.59 0 0 1-2.59 2.5 2.59 2.59 0 0 1 0-5.18c.27 0 .54.04.79.12V9.66a5.7 5.7 0 0 0-.79-.06A5.69 5.69 0 0 0 4.17 15.3 5.69 5.69 0 0 0 9.86 21a5.69 5.69 0 0 0 5.69-5.69V9.01a7.35 7.35 0 0 0 4.3 1.38V7.3a4.3 4.3 0 0 1-3.25-1.48Z" fill="#ffffff"/></svg>',
  twitch: '<svg viewBox="0 0 24 24" fill="#fff"><path d="M4.3 3L3 6.5v12.8h4.5V22l2.8-2.7h3.9l5.8-5.8V3H4.3zm14 9.7l-2.8 2.8h-4.4l-2.5 2.5v-2.5H5.8V4.8h12.5v7.9zm-3-5.2v4.3h-1.8V7.5h1.8zm-4.5 0v4.3H9V7.5h1.8z"/></svg>',
  kick: '<svg viewBox="0 0 24 24" fill="#0b0e0f"><path d="M4 3h5.2v6.1L14.3 3H20l-6.1 7.6L20.5 21h-5.8l-5.5-7.4V21H4V3z"/></svg>'
};
const PLAT_COLORS = { tiktok: '#fe2c55', twitch: '#9146ff', kick: '#53fc18' };

function scheduleFade(el) {
  if (el._fadeTimer) { clearTimeout(el._fadeTimer); el._fadeTimer = null; }
  if (el._removeTimer) { clearTimeout(el._removeTimer); el._removeTimer = null; }
  el.classList.remove('fading');
  if (cfg.fadeSeconds > 0) {
    const shownAt = Number(el.dataset.ts || Date.now());
    const remaining = Math.max(250, cfg.fadeSeconds * 1000 - (Date.now() - shownAt));
    el._fadeTimer = setTimeout(() => {
      el.classList.add('fading');
      el._removeTimer = setTimeout(() => el.remove(), 500);
    }, remaining);
  }
}

function applySettings(s) {
  if (!s) return;
  cfg = { ...cfg, ...s };
  document.documentElement.style.setProperty('--font-size', (cfg.fontSize || 15) + 'px');
  const alpha = Math.max(0, Math.min(100, cfg.bgOpacity ?? 45)) / 100;
  document.documentElement.style.setProperty('--card-bg', `rgba(15, 17, 23, ${alpha.toFixed(2)})`);
  document.body.classList.toggle('no-icons', !cfg.showIcons);
  document.body.classList.toggle('no-time', !cfg.showTimestamps);
  for (const el of Array.from(chat.children)) scheduleFade(el);
}

function formatTime(ts) {
  const d = ts ? new Date(ts * 1000) : new Date();
  return d.toTimeString().slice(0, 8);
}

const HEART_COLORS = ['#fe2c55', '#ff4d79', '#ff6b81', '#ff2e63', '#ff85a1'];

function spawnHearts(count) {
  if (!cfg.showFloatingHearts) return;
  const maxActive = 18;
  const room = Math.max(0, maxActive - hearts.children.length);
  if (room === 0) return;
  const n = Math.min(room, Math.max(1, Math.min(6, Math.ceil(Math.sqrt(count || 1)))));
  for (let i = 0; i < n; i++) {
    setTimeout(() => {
      if (hearts.children.length >= maxActive) return;
      const h = document.createElement('span');
      h.className = 'heart';
      h.textContent = '♥';
      h.style.color = HEART_COLORS[Math.floor(Math.random() * HEART_COLORS.length)];
      h.style.right = (8 + Math.random() * 52).toFixed(0) + 'px';
      h.style.fontSize = (20 + Math.random() * 14).toFixed(0) + 'px';
      h.style.setProperty('--dur', (1.8 + Math.random() * 0.9).toFixed(2) + 's');
      h.style.setProperty('--sway1', ((Math.random() - 0.5) * 28).toFixed(0) + 'px');
      h.style.setProperty('--sway2', ((Math.random() - 0.5) * 44).toFixed(0) + 'px');
      h.style.setProperty('--sway3', ((Math.random() - 0.5) * 36).toFixed(0) + 'px');
      hearts.appendChild(h);
      setTimeout(() => h.remove(), 2900);
    }, i * 110);
  }
}

function showGiftBanner(m) {
  if (!alertsOnly || !cfg.showGifts) return;
  const b = document.createElement('div');
  b.className = 'gift-banner';
  b.textContent = '🎁 ' + m.name + ' sent ' + m.text;
  alerts.appendChild(b);
  while (alerts.children.length > 5) alerts.removeChild(alerts.firstChild);
  setTimeout(() => {
    b.classList.add('leaving');
    setTimeout(() => b.remove(), 500);
  }, 4500);
}

function showLikeBanner(m) {
  if (!alertsOnly || !cfg.showLikes) return;
  const b = document.createElement('div');
  b.className = 'like-banner';
  const c = m.count || 1;
  b.textContent = '♥ ' + m.name + (c > 1 ? (' sent ' + c + ' hearts') : ' liked the LIVE');
  alerts.appendChild(b);
  while (alerts.children.length > 5) alerts.removeChild(alerts.firstChild);
  setTimeout(() => {
    b.classList.add('leaving');
    setTimeout(() => b.remove(), 500);
  }, 4000);
}

function showJoin(m) {
  if (alertsOnly || !cfg.showJoins) return;
  joinBar.innerHTML = '';
  const wave = document.createElement('span');
  wave.textContent = '👋';
  const u = document.createElement('span');
  u.style.fontWeight = '700';
  u.style.color = m.color || '#25f4ee';
  u.textContent = m.name;
  const t = document.createElement('span');
  t.textContent = 'joined';
  joinBar.appendChild(wave);
  joinBar.appendChild(u);
  joinBar.appendChild(t);
  joinBar.classList.remove('fading');
  joinBar.classList.add('visible');
  if (joinTimer) clearTimeout(joinTimer);
  joinTimer = setTimeout(() => {
    joinBar.classList.add('fading');
    setTimeout(() => joinBar.classList.remove('visible', 'fading'), 450);
  }, 7000);
}

function addMessage(m, fromHistory) {
  if (!m) return;
  if (m.join) {
    if (!fromHistory) showJoin(m);
    return;
  }
  if (m.gift && !cfg.showGifts) return;
  if (m.like && !cfg.showLikes && !cfg.showFloatingHearts) return;
  if (!m.like && !m.text) return;
  const key = m.id ? (m.platform + ':' + m.id) : '';
  if (key && seen.has(key)) return;
  if (key) {
    seen.add(key);
    if (seen.size > 500) seen.delete(seen.values().next().value);
  }
  if (!fromHistory) {
    if (m.like) {
      spawnHearts(m.count || 1);
      showLikeBanner(m);
    }
    if (m.gift) showGiftBanner(m);
  }
  if (alertsOnly) return;
  if (m.like && !cfg.showLikes) return;
  const el = document.createElement('div');
  el.className = 'msg' + (m.gift ? ' gift' : (m.like ? ' like' : ''));
  const plat = (m.platform || 'tiktok').toLowerCase();
  el.style.setProperty('--plat-color', PLAT_COLORS[plat] || '#9146ff');

  const icon = document.createElement('span');
  icon.className = 'icon ' + plat;
  icon.innerHTML = ICONS[plat] || ICONS.tiktok;
  el.appendChild(icon);

  const body = document.createElement('div');
  body.className = 'body';

  const time = document.createElement('span');
  time.className = 'time';
  time.textContent = formatTime(m.timestamp);
  body.appendChild(time);

  if (m.gift || m.like) {
    const emoji = document.createElement('span');
    emoji.className = 'badge-emoji';
    emoji.textContent = m.gift ? '🎁' : '♥';
    if (m.like) emoji.style.color = '#fe2c55';
    body.appendChild(emoji);
  }

  const user = document.createElement('span');
  user.className = 'user';
  user.style.color = m.color || '#7dd3fc';
  user.textContent = (m.gift || m.like) ? m.name : (m.name + ':');
  body.appendChild(user);

  const text = document.createElement('span');
  text.className = 'text';
  if (m.gift) {
    text.textContent = 'sent ' + m.text;
  } else if (m.like) {
    text.textContent = 'liked the LIVE' + (m.count > 1 ? (' ×' + m.count) : '');
  } else {
    text.textContent = m.text;
  }
  body.appendChild(text);

  el.appendChild(body);
  el.dataset.ts = String(Date.now());
  chat.appendChild(el);
  while (chat.children.length > 50) {
    const old = chat.firstChild;
    if (old._fadeTimer) clearTimeout(old._fadeTimer);
    if (old._removeTimer) clearTimeout(old._removeTimer);
    chat.removeChild(old);
  }
  scheduleFade(el);
}

function connect() {
  const es = new EventSource('/events');
  es.addEventListener('settings', e => { try { applySettings(JSON.parse(e.data)); } catch {} });
  es.addEventListener('history', e => {
    try {
      const list = JSON.parse(e.data);
      for (const m of list) addMessage(m, true);
    } catch {}
  });
  es.addEventListener('message', e => { try { addMessage(JSON.parse(e.data), false); } catch {} });
  es.onerror = () => { es.close(); setTimeout(connect, 2000); };
}
connect();
</script>
</body>
</html>
)HTML");
}

} // namespace

QString ResolveChatUsernameColor(const QString& username, const QString& explicitColor)
{
    static const QRegularExpression hexRe(QStringLiteral("^#[0-9a-fA-F]{6}$"));
    const QString trimmed = explicitColor.trimmed();
    if (hexRe.match(trimmed).hasMatch()) return trimmed;

    static const QStringList palette{
        QStringLiteral("#ff6b81"), QStringLiteral("#70a1ff"), QStringLiteral("#2ed573"),
        QStringLiteral("#ffa502"), QStringLiteral("#eccc68"), QStringLiteral("#7bed9f"),
        QStringLiteral("#1e90ff"), QStringLiteral("#ff7f50"), QStringLiteral("#a29bfe"),
        QStringLiteral("#fd79a8"), QStringLiteral("#00cec9"), QStringLiteral("#fab1a0"),
    };
    uint32_t hash = 2166136261u;
    for (const char c : username.toLower().toUtf8()) {
        hash ^= static_cast<uint8_t>(c);
        hash *= 16777619u;
    }
    return palette.at(static_cast<int>(hash % static_cast<uint32_t>(palette.size())));
}

const char* PresetSoundRelPath(int presetId)
{
    switch (presetId) {
    case 1: return "sounds/apple-message.wav";
    case 2: return "sounds/apple-pop.wav";
    case 3: return "sounds/glass.wav";
    case 4: return "sounds/polite.wav";
    case 5: return "sounds/whistle.wav";
    default: return "sounds/apple-message.wav";
    }
}

QByteArray LoadAndScaleWav(const QString& path, int volumePercent)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QByteArray wav = file.read(4 * 1024 * 1024);
    if (wav.size() < 44 || !wav.startsWith("RIFF") || wav.mid(8, 4) != "WAVE") return {};
    if (volumePercent >= 100) return wav;
    const double scale = std::clamp(volumePercent, 0, 100) / 100.0;
    // Locate fmt and data chunks to scale 16-bit PCM samples cleanly.
    int bitsPerSample = 0;
    qsizetype pos = 12;
    while (pos + 8 <= wav.size()) {
        const QByteArray chunkId = wav.mid(pos, 4);
        const uint32_t chunkSize =
            uint32_t(uint8_t(wav[pos + 4])) | (uint32_t(uint8_t(wav[pos + 5])) << 8) |
            (uint32_t(uint8_t(wav[pos + 6])) << 16) | (uint32_t(uint8_t(wav[pos + 7])) << 24);
        const qsizetype dataStart = pos + 8;
        const qsizetype dataEnd = std::min<qsizetype>(wav.size(), dataStart + qsizetype(chunkSize));
        if (chunkId == "fmt " && dataEnd - dataStart >= 16) {
            const uint16_t audioFormat = uint16_t(uint8_t(wav[dataStart])) | (uint16_t(uint8_t(wav[dataStart + 1])) << 8);
            if (audioFormat == 1)
                bitsPerSample = uint16_t(uint8_t(wav[dataStart + 14])) | (uint16_t(uint8_t(wav[dataStart + 15])) << 8);
        } else if (chunkId == "data" && bitsPerSample == 16) {
            auto* samples = reinterpret_cast<int16_t*>(wav.data() + dataStart);
            const qsizetype count = (dataEnd - dataStart) / 2;
            for (qsizetype i = 0; i < count; ++i)
                samples[i] = static_cast<int16_t>(std::clamp(double(samples[i]) * scale, -32767.0, 32767.0));
            break;
        }
        pos = dataStart + qsizetype(chunkSize) + (chunkSize & 1u);
    }
    return wav;
}

void PlayChatBeep(const ChatSoundSettings& settings)
{
    if (settings.volume <= 0) return;
#ifdef _WIN32
    QString wavPath;
    if (settings.toneHz == 0 && !settings.customWavPath.trimmed().isEmpty() &&
        QFile::exists(settings.customWavPath.trimmed())) {
        wavPath = settings.customWavPath.trimmed();
    } else {
        if (char* p = obs_module_file(PresetSoundRelPath(settings.toneHz))) {
            wavPath = QString::fromUtf8(p);
            bfree(p);
        }
    }
    QByteArray next = !wavPath.isEmpty() ? LoadAndScaleWav(wavPath, settings.volume) : QByteArray();
    if (next.isEmpty()) next = BuildPresetWav(settings.toneHz, settings.volume);
    static std::mutex wavMutex;
    static QByteArray activeWav;
    std::lock_guard lock(wavMutex);
    PlaySoundW(nullptr, nullptr, 0);
    activeWav = std::move(next);
    PlaySoundW(reinterpret_cast<LPCWSTR>(activeWav.constData()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
#else
    QApplication::beep();
#endif
}

struct ChatOverlayServer::Impl {
    SocketHandle listenSock = kInvalidSocket;
    std::thread acceptThread;
    std::mutex mutex;
    ChatOverlaySettings settings;
    QList<ChatOverlayMessage> history;
    std::vector<SocketHandle> sseClients;
    QList<QByteArray> pendingEvents;
    std::atomic_bool stop{false};

    void EnqueueRaw(const QByteArray& chunk, bool priority = false)
    {
        if (sseClients.empty()) return;
        pendingEvents.push_back(chunk);
        constexpr qsizetype kMaxPending = 160;
        if (!priority && pendingEvents.size() > kMaxPending)
            pendingEvents.remove(0, pendingEvents.size() - kMaxPending);
    }

    void FlushPending()
    {
        QList<QByteArray> batch;
        {
            std::lock_guard lock(mutex);
            if (pendingEvents.isEmpty()) return;
            batch.swap(pendingEvents);
        }
        QByteArray merged;
        qsizetype total = 0;
        for (const auto& evt : batch) total += evt.size();
        merged.reserve(total);
        for (const auto& evt : batch) merged.append(evt);
        std::lock_guard lock(mutex);
        BroadcastRaw(merged);
    }

    void BroadcastRaw(const QByteArray& chunk)
    {
        std::vector<SocketHandle> alive;
        for (SocketHandle client : sseClients) {
            if (SendAll(client, chunk.constData(), static_cast<size_t>(chunk.size()))) {
                alive.push_back(client);
            } else {
                CloseSocket(client);
            }
        }
        sseClients.swap(alive);
    }

    void HandleClient(SocketHandle client)
    {
#ifdef _WIN32
        DWORD timeout = 2000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
        timeval tv{2, 0};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
        char reqBuf[2048]{};
        const int received = static_cast<int>(recv(client, reqBuf, sizeof(reqBuf) - 1, 0));
        if (received <= 0) { CloseSocket(client); return; }

        const QByteArray req(reqBuf, received);
        const auto firstLine = req.split('\n').value(0).trimmed();
        const auto parts = firstLine.split(' ');
        const QByteArray path = parts.size() >= 2 ? parts[1].split('?').value(0) : QByteArray("/");

        if (path == "/events") {
            const QByteArray header =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/event-stream\r\n"
                "Cache-Control: no-cache\r\n"
                "Connection: keep-alive\r\n"
                "Access-Control-Allow-Origin: *\r\n\r\n";
            if (!SendAll(client, header.constData(), static_cast<size_t>(header.size()))) {
                CloseSocket(client);
                return;
            }
            std::lock_guard lock(mutex);
            const QByteArray settingsEvt = "event: settings\ndata: " +
                QJsonDocument(SettingsToJson(settings)).toJson(QJsonDocument::Compact) + "\n\n";
            QJsonArray arr;
            for (const auto& m : history) arr.push_back(MessageToJson(m));
            const QByteArray historyEvt = "event: history\ndata: " +
                QJsonDocument(arr).toJson(QJsonDocument::Compact) + "\n\n";
            if (SendAll(client, settingsEvt.constData(), static_cast<size_t>(settingsEvt.size())) &&
                SendAll(client, historyEvt.constData(), static_cast<size_t>(historyEvt.size()))) {
                sseClients.push_back(client);
            } else {
                CloseSocket(client);
            }
            return;
        }

        if (path == "/history") {
            QByteArray body;
            {
                std::lock_guard lock(mutex);
                QJsonArray arr;
                for (const auto& m : history) arr.push_back(MessageToJson(m));
                body = QJsonDocument(QJsonObject{
                    {QStringLiteral("settings"), SettingsToJson(settings)},
                    {QStringLiteral("messages"), arr},
                }).toJson(QJsonDocument::Compact);
            }
            const QByteArray resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json; charset=utf-8\r\n"
                "Cache-Control: no-cache\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
                "Connection: close\r\n\r\n" + body;
            SendAll(client, resp.constData(), static_cast<size_t>(resp.size()));
            CloseSocket(client);
            return;
        }

        const qsizetype qPos = path.indexOf('?');
        const QByteArray route = qPos >= 0 ? path.left(qPos) : path;
        if (route == "/" || route == "/index.html" || route == "/alerts") {
            const QByteArray body = OverlayHtml();
            const QByteArray resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/html; charset=utf-8\r\n"
                "Cache-Control: no-cache\r\n"
                "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
                "Connection: close\r\n\r\n" + body;
            SendAll(client, resp.constData(), static_cast<size_t>(resp.size()));
            CloseSocket(client);
            return;
        }

        const QByteArray notFound = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        SendAll(client, notFound.constData(), static_cast<size_t>(notFound.size()));
        CloseSocket(client);
    }
};

ChatOverlayServer::ChatOverlayServer() : impl_(std::make_unique<Impl>())
{
#ifdef _WIN32
    static const bool wsaInit = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)wsaInit;
#endif
}

ChatOverlayServer::~ChatOverlayServer()
{
    Stop();
}

bool ChatOverlayServer::Start(const ChatOverlaySettings& settings)
{
    Stop();
    {
        std::lock_guard lock(impl_->mutex);
        impl_->settings = settings;
    }
    if (!settings.enabled) return false;

    SocketHandle sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == kInvalidSocket) return false;
    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int desiredPort = std::clamp(settings.port, 1024, 65535);
    addr.sin_port = htons(static_cast<uint16_t>(desiredPort));
    if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        addr.sin_port = 0; // fall back to any free localhost port
        if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            CloseSocket(sock);
            return false;
        }
    }
    if (listen(sock, 16) != 0) {
        CloseSocket(sock);
        return false;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
        actualPort_ = ntohs(addr.sin_port);
    } else {
        actualPort_ = desiredPort;
    }

    impl_->listenSock = sock;
    impl_->stop = false;
    running_ = true;

    impl_->acceptThread = std::thread([this] {
        auto lastPing = std::chrono::steady_clock::now();
        while (!impl_->stop) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(impl_->listenSock, &readSet);
            timeval tv{0, 25000};
            const int ready = select(static_cast<int>(impl_->listenSock) + 1, &readSet, nullptr, nullptr, &tv);
            if (ready > 0 && FD_ISSET(impl_->listenSock, &readSet)) {
                SocketHandle client = accept(impl_->listenSock, nullptr, nullptr);
                if (client != kInvalidSocket) impl_->HandleClient(client);
            }
            impl_->FlushPending();
            const auto now = std::chrono::steady_clock::now();
            if (now - lastPing >= std::chrono::seconds(15)) {
                lastPing = now;
                std::lock_guard lock(impl_->mutex);
                impl_->BroadcastRaw(": ping\n\n");
            }
        }
    });
    return true;
}

void ChatOverlayServer::Stop()
{
    impl_->stop = true;
    running_ = false;
    if (impl_->listenSock != kInvalidSocket) {
        CloseSocket(impl_->listenSock);
        impl_->listenSock = kInvalidSocket;
    }
    if (impl_->acceptThread.joinable()) impl_->acceptThread.join();
    {
        std::lock_guard lock(impl_->mutex);
        for (SocketHandle client : impl_->sseClients) CloseSocket(client);
        impl_->sseClients.clear();
    }
    actualPort_ = 0;
}

QString ChatOverlayServer::Url() const
{
    const int p = actualPort_.load();
    return p > 0 ? QStringLiteral("http://127.0.0.1:%1/").arg(p) : QString();
}

void ChatOverlayServer::UpdateSettings(const ChatOverlaySettings& settings)
{
    const bool needRestart = (settings.enabled != running_.load()) ||
        (settings.enabled && actualPort_.load() != settings.port);
    if (needRestart) {
        if (settings.enabled) Start(settings);
        else Stop();
        return;
    }
    std::lock_guard lock(impl_->mutex);
    impl_->settings = settings;
    const QByteArray evt = "event: settings\ndata: " +
        QJsonDocument(SettingsToJson(settings)).toJson(QJsonDocument::Compact) + "\n\n";
    impl_->EnqueueRaw(evt, true);
}

void ChatOverlayServer::PushMessage(const ChatOverlayMessage& message)
{
    std::lock_guard lock(impl_->mutex);
    if (!message.join) {
        impl_->history.push_back(message);
        if (impl_->history.size() > 60) impl_->history.removeFirst();
    }
    if (impl_->sseClients.empty()) return;
    const QByteArray evt = "event: message\ndata: " +
        QJsonDocument(MessageToJson(message)).toJson(QJsonDocument::Compact) + "\n\n";
    impl_->EnqueueRaw(evt, false);
}
