// SPDX-License-Identifier: GPL-3.0-or-later

#include "devtools/preview_server.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include "cli/keys.h"
#include "cli/png.h"
#include "cli/session.h"
#include "devtools/json.h"

namespace idw::devtools::preview {
namespace {

namespace fs = std::filesystem;

constexpr char kIndexHtml[] = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Density — Live Preview</title>
<style>
  :root {
    --bg: #0b0e14; --panel: #121722; --panel2: #181f2e; --border: #263047;
    --text: #e6ecf5; --muted: #8b9bb4; --accent: #3b82f6; --accent2: #60a5fa;
    --ok: #22c55e; --err: #ef4444; --warn: #f59e0b;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body { background: var(--bg); color: var(--text); font: 13px/1.45 -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; height: 100vh; display: flex; flex-direction: column; overflow: hidden; }
  header { height: 48px; background: var(--panel); border-bottom: 1px solid var(--border); display: flex; align-items: center; justify-content: space-between; padding: 0 16px; gap: 12px; }
  .brand { display: flex; align-items: center; gap: 10px; font-weight: 600; letter-spacing: .2px; }
  .dot { width: 8px; height: 8px; border-radius: 50%; background: var(--muted); }
  .dot.on { background: var(--ok); box-shadow: 0 0 8px var(--ok); }
  .dot.off { background: var(--err); }
  .actions { display: flex; align-items: center; gap: 8px; }
  button, input { background: var(--panel2); color: var(--text); border: 1px solid var(--border); border-radius: 6px; padding: 6px 10px; font: inherit; }
  button { cursor: pointer; transition: .12s; }
  button:hover { border-color: var(--accent2); background: #1f2940; }
  button.primary { background: var(--accent); border-color: var(--accent); color: #fff; font-weight: 500; }
  button.primary:hover { background: #2563eb; }
  main { flex: 1; display: grid; grid-template-columns: minmax(340px, 44%) 1fr; min-height: 0; }
  .stage { display: flex; flex-direction: column; align-items: center; justify-content: center; gap: 12px; padding: 16px; border-right: 1px solid var(--border); overflow: auto; }
  .bezel { background: #05070b; border: 2px solid #2b3448; border-radius: 34px; padding: 12px; box-shadow: 0 24px 60px rgba(0,0,0,.55); display: flex; align-items: center; justify-content: center; }
  #screen { display: block; max-height: calc(100vh - 180px); max-width: 100%; border-radius: 22px; background: #000; user-select: none; -webkit-user-drag: none; cursor: pointer; }
  .device-bar { display: flex; gap: 6px; flex-wrap: wrap; justify-content: center; }
  .inspector { display: flex; flex-direction: column; min-height: 0; }
  .tabs { display: flex; background: var(--panel); border-bottom: 1px solid var(--border); padding: 0 12px; gap: 4px; }
  .tab { background: transparent; border: none; border-bottom: 2px solid transparent; border-radius: 0; padding: 10px 12px; color: var(--muted); }
  .tab.active { color: var(--text); border-bottom-color: var(--accent2); }
  .pane { flex: 1; overflow: auto; padding: 12px 14px; display: none; min-height: 0; }
  .pane.active { display: block; }
  pre { font: 12px/1.45 "Cascadia Code", Consolas, ui-monospace, monospace; white-space: pre-wrap; word-break: break-word; color: #cbd5e1; }
  .card { background: var(--panel); border: 1px solid var(--border); border-radius: 8px; padding: 10px 12px; margin-bottom: 8px; display: flex; justify-content: space-between; align-items: center; gap: 10px; }
  .meta { color: var(--muted); font-size: 12px; }
  .status-line { font-size: 12px; color: var(--muted); }
</style>
</head>
<body>
<header>
  <div class="brand">
    <span class="dot" id="dot"></span>
    <span>Density Live Preview</span>
    <span class="status-line" id="statusText">connecting…</span>
  </div>
  <div class="actions">
    <input id="typeInput" placeholder="Type text…" size="18">
    <button onclick="sendType()">Send</button>
    <button class="primary" onclick="reloadApp()">Rebuild &amp; Reload</button>
  </div>
</header>
<main>
  <section class="stage">
    <div class="bezel">
      <img id="screen" alt="iOS Live Preview" draggable="false">
    </div>
    <div class="device-bar">
      <button onclick="sendAction('home')">Home</button>
      <button onclick="sendAction('switcher')">Switcher</button>
      <button onclick="sendAction('wake')">Wake</button>
      <button onclick="sendKey('power')">Lock</button>
      <button onclick="sendKey('volup')">Vol +</button>
      <button onclick="sendKey('voldown')">Vol -</button>
    </div>
  </section>
  <section class="inspector">
    <nav class="tabs">
      <button class="tab active" onclick="showTab('logs', this)">Logs</button>
      <button class="tab" onclick="showTab('apps', this)">Apps</button>
      <button class="tab" onclick="showTab('crashes', this)">Crashes</button>
      <button class="tab" onclick="showTab('preview', this)">Preview Info</button>
    </nav>
    <div class="pane active" id="pane-logs"><pre id="logsPre">waiting for logs…</pre></div>
    <div class="pane" id="pane-apps"><div id="appsList" class="meta">loading…</div></div>
    <div class="pane" id="pane-crashes"><div id="crashesList" class="meta">none</div></div>
    <div class="pane" id="pane-preview"><pre id="infoPre"></pre></div>
  </section>
</main>
<script>
const screenEl = document.getElementById('screen');
let downPos = null, downAt = 0, busyFrame = false;

function showTab(name, btn) {
  document.querySelectorAll('.tab').forEach(t => t.classList.remove('active'));
  document.querySelectorAll('.pane').forEach(p => p.classList.remove('active'));
  btn.classList.add('active');
  document.getElementById('pane-' + name).classList.add('active');
  if (name === 'apps') refreshApps();
  if (name === 'crashes') refreshCrashes();
}

async function sendInput(body) {
  await fetch('/api/input', { method: 'POST', headers: {'Content-Type':'application/x-www-form-urlencoded'}, body: new URLSearchParams(body) });
}
function sendAction(a) { sendInput({ action: a }); }
function sendKey(k) { sendInput({ action: 'key', value: k }); }
function sendType() {
  const inp = document.getElementById('typeInput');
  if (!inp.value) return;
  sendInput({ action: 'type', value: inp.value });
  inp.value = '';
}
document.getElementById('typeInput').addEventListener('keydown', e => {
  if (e.key === 'Enter') sendType();
});

function normPos(e) {
  const r = screenEl.getBoundingClientRect();
  return [Math.max(0, Math.min(1, (e.clientX - r.left) / r.width)), Math.max(0, Math.min(1, (e.clientY - r.top) / r.height))];
}
screenEl.addEventListener('mousedown', e => { if (e.button === 0) { downPos = normPos(e); downAt = performance.now(); } });
window.addEventListener('mouseup', e => {
  if (!downPos || e.button !== 0) return;
  const upPos = normPos(e);
  const dt = Math.max(0.05, Math.min(2.0, (performance.now() - downAt) / 1000));
  const dist = Math.hypot(upPos[0]-downPos[0], upPos[1]-downPos[1]);
  if (dist < 0.015) sendInput({ action: 'tap', x: upPos[0].toFixed(4), y: upPos[1].toFixed(4), t: dt.toFixed(3) });
  else sendInput({ action: 'swipe', x0: downPos[0].toFixed(4), y0: downPos[1].toFixed(4), x1: upPos[0].toFixed(4), y1: upPos[1].toFixed(4), t: dt.toFixed(3) });
  downPos = null;
});
screenEl.addEventListener('contextmenu', e => { e.preventDefault(); sendAction('home'); });

async function reloadApp() {
  const btn = document.querySelector('button.primary');
  btn.disabled = true; btn.textContent = 'Reloading…';
  try { await fetch('/api/reload', { method: 'POST' }); } finally { btn.disabled = false; btn.textContent = 'Rebuild & Reload'; }
}

async function refreshFrame() {
  if (busyFrame) return;
  busyFrame = true;
  try {
    const res = await fetch('/api/frame.png?t=' + Date.now(), { cache: 'no-store' });
    if (res.ok) {
      const blob = await res.blob();
      const url = URL.createObjectURL(blob);
      const old = screenEl.dataset.url;
      screenEl.src = url;
      screenEl.dataset.url = url;
      if (old) URL.revokeObjectURL(old);
    }
  } finally { busyFrame = false; }
}

async function refreshStatus() {
  try {
    const res = await fetch('/api/status', { cache: 'no-store' });
    const data = await res.json();
    const dot = document.getElementById('dot');
    dot.className = 'dot ' + (data.running ? 'on' : 'off');
    document.getElementById('statusText').textContent = data.running ? 'iOS running · ' + (data.reloads || 0) + ' reloads' : 'iOS stopped';
    document.getElementById('infoPre').textContent = JSON.stringify(data, null, 2);
  } catch {}
}

async function refreshLogs() {
  try {
    const res = await fetch('/api/logs', { cache: 'no-store' });
    const text = await res.text();
    const pre = document.getElementById('logsPre');
    const atBottom = pre.parentElement.scrollHeight - pre.parentElement.scrollTop - pre.parentElement.clientHeight < 40;
    pre.textContent = text || '(no logs yet)';
    if (atBottom) pre.parentElement.scrollTop = pre.parentElement.scrollHeight;
  } catch {}
}

async function refreshApps() {
  const el = document.getElementById('appsList');
  try {
    const res = await fetch('/api/apps', { cache: 'no-store' });
    const data = await res.json();
    if (!data.apps || !data.apps.length) { el.innerHTML = '<div class="meta">No user apps reported yet (ensure devagent is running).</div>'; return; }
    el.innerHTML = data.apps.map(a =>
      `<div class="card"><div><strong>${a.name || a.bundle_id}</strong><div class="meta">${a.bundle_id} · ${a.version || ''}</div></div>` +
      `<div class="actions"><button onclick="fetch('/api/launch?id=${encodeURIComponent(a.bundle_id)}',{method:'POST'})">Launch</button>` +
      `<button onclick="fetch('/api/terminate?id=${encodeURIComponent(a.bundle_id)}',{method:'POST'})">Stop</button></div></div>`
    ).join('');
  } catch { el.innerHTML = '<div class="meta">Error reading apps.</div>'; }
}

async function refreshCrashes() {
  const el = document.getElementById('crashesList');
  try {
    const res = await fetch('/api/crashes', { cache: 'no-store' });
    const data = await res.json();
    if (!data.crashes || !data.crashes.length) { el.innerHTML = '<div class="meta">No crash reports recorded.</div>'; return; }
    el.innerHTML = data.crashes.map(c =>
      `<div class="card" style="display:block"><strong>${c.file}</strong><pre>${c.content}</pre></div>`
    ).join('');
  } catch { el.innerHTML = '<div class="meta">Error reading crashes.</div>'; }
}

setInterval(refreshFrame, 250);
setInterval(refreshStatus, 1000);
setInterval(refreshLogs, 1000);
refreshFrame(); refreshStatus(); refreshLogs();
</script>
</body>
</html>
)HTML";

std::string url_decode(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '+' ) {
      out.push_back(' ');
    } else if (in[i] == '%' && i + 2 < in.size()) {
      char h[3] = {in[i + 1], in[i + 2], 0};
      out.push_back(static_cast<char>(strtoul(h, nullptr, 16)));
      i += 2;
    } else {
      out.push_back(in[i]);
    }
  }
  return out;
}

std::string param_of(const std::string& qs, const std::string& key) {
  const std::string prefix = key + "=";
  size_t pos = 0;
  while (pos < qs.size()) {
    const size_t amp = qs.find('&', pos);
    const std::string part = qs.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
    if (part.starts_with(prefix)) return url_decode(part.substr(prefix.size()));
    if (amp == std::string::npos) break;
    pos = amp + 1;
  }
  return {};
}

void send_http(SOCKET s, const char* status, const char* ctype, const void* body, size_t len) {
  char hdr[256];
  const int hn = snprintf(hdr, sizeof hdr,
                          "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                          status, ctype, len);
  send(s, hdr, hn, 0);
  size_t off = 0;
  while (off < len) {
    const int w = send(s, static_cast<const char*>(body) + off, static_cast<int>(std::min<size_t>(len - off, 65536)), 0);
    if (w <= 0) break;
    off += static_cast<size_t>(w);
  }
}

void send_text(SOCKET s, const char* status, const char* ctype, const std::string& body) {
  send_http(s, status, ctype, body.data(), body.size());
}

std::string tail_file(const fs::path& p, size_t max_bytes = 32768) {
  std::ifstream in(p, std::ios::binary | std::ios::ate);
  if (!in) return {};
  const auto end = in.tellg();
  if (end <= 0) return {};
  const auto size = static_cast<size_t>(end);
  const size_t take = std::min(size, max_bytes);
  in.seekg(static_cast<std::streamoff>(size - take));
  std::string out(take, '\0');
  in.read(out.data(), static_cast<std::streamsize>(take));
  return out;
}

std::string read_crashes_json(const fs::path& root) {
  const fs::path dir = root.parent_path() / L"crashes";
  std::vector<fs::path> files;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    if (e.is_regular_file(ec) && e.path().extension() == L".json") files.push_back(e.path());
  }
  std::sort(files.rbegin(), files.rend());
  std::string out = "{\"crashes\":[";
  const size_t count = std::min<size_t>(files.size(), 10);
  for (size_t i = 0; i < count; ++i) {
    if (i) out += ",";
    const std::string content = tail_file(files[i], 16384);
    out += "{\"file\":" + json::quote(to_utf8(files[i].filename().wstring())) +
           ",\"content\":" + json::quote(content) + "}";
  }
  out += "]}";
  return out;
}

void handle_input(const Config& cfg, const std::string& body) {
  const std::string action = param_of(body, "action");
  Session session(cfg.root, 2000);
  if (!session.runs()) return;
  std::string ans;
  if (action == "tap") {
    const std::string x = param_of(body, "x"), y = param_of(body, "y"), t = param_of(body, "t");
    const double ms = std::clamp(strtod(t.c_str(), nullptr) * 1000.0, 50.0, 2000.0);
    session.ask({"swipe", x, y, x, y, std::to_string(ms)}, &ans);
  } else if (action == "swipe") {
    const std::string x0 = param_of(body, "x0"), y0 = param_of(body, "y0");
    const std::string x1 = param_of(body, "x1"), y1 = param_of(body, "y1");
    const std::string t = param_of(body, "t");
    const double ms = std::clamp(strtod(t.c_str(), nullptr) * 1000.0, 80.0, 3000.0);
    session.ask({"swipe", x0, y0, x1, y1, std::to_string(ms)}, &ans);
  } else if (action == "home" || action == "switcher" || action == "wake") {
    session.ask({action}, &ans);
  } else if (action == "key") {
    const std::string v = param_of(body, "value");
    if (const uint32_t btn = idw::keys::button(v)) {
      char usage[16];
      snprintf(usage, sizeof usage, "%x", static_cast<unsigned>(btn));
      session.ask({"button", usage}, &ans);
    } else if (const std::string chord = idw::keys::chord(v); !chord.empty()) {
      session.ask({"keys", chord}, &ans);
    }
  } else if (action == "type") {
    const std::wstring w = to_wide(param_of(body, "value"));
    std::vector<std::string> req = {"keys"};
    for (wchar_t c : w) {
      const std::string ch = idw::keys::of_letter(c);
      if (!ch.empty()) req.push_back(ch);
    }
    if (req.size() > 1) session.ask(req, &ans);
  }
}

void handle_client(SOCKET s, const Config& cfg) {
  char buf[8192];
  const int n = recv(s, buf, sizeof buf - 1, 0);
  if (n <= 0) {
    closesocket(s);
    return;
  }
  buf[n] = 0;
  std::string req(buf, static_cast<size_t>(n));
  const size_t hdr_end = req.find("\r\n\r\n");
  std::string body = (hdr_end != std::string::npos) ? req.substr(hdr_end + 4) : "";
  const size_t line_end = req.find("\r\n");
  std::istringstream iss(req.substr(0, line_end));
  std::string method, target;
  iss >> method >> target;

  std::string path = target, query;
  if (const size_t q = target.find('?'); q != std::string::npos) {
    path = target.substr(0, q);
    query = target.substr(q + 1);
  }

  if (method == "GET" && (path == "/" || path == "/index.html")) {
    send_http(s, "200 OK", "text/html; charset=utf-8", kIndexHtml, strlen(kIndexHtml));
  } else if (method == "GET" && path == "/api/frame.png") {
    Session session(cfg.root, 1500);
    std::string raw;
    uint32_t size[2]{};
    std::vector<uint8_t> png_bytes;
    if (session.runs() && session.ask({"shot"}, &raw) && raw.size() >= sizeof size) {
      memcpy(size, raw.data(), sizeof size);
      if (size[0] && raw.size() == sizeof size + 4ull * size[0] * size[1] &&
          idw::png::encode(size[0], size[1], raw.data() + sizeof size, &png_bytes)) {
        send_http(s, "200 OK", "image/png", png_bytes.data(), png_bytes.size());
        closesocket(s);
        return;
      }
    }
    send_text(s, "503 Service Unavailable", "text/plain", "no frame");
  } else if (method == "GET" && path == "/api/status") {
    const std::string body_json = cfg.status_json ? cfg.status_json() : "{\"running\":false}";
    send_text(s, "200 OK", "application/json", body_json);
  } else if (method == "GET" && path == "/api/logs") {
    send_text(s, "200 OK", "text/plain; charset=utf-8", tail_file(cfg.log_file));
  } else if (method == "GET" && path == "/api/apps") {
    const std::string body_json = cfg.apps_json ? cfg.apps_json() : "{\"apps\":[]}";
    send_text(s, "200 OK", "application/json", body_json);
  } else if (method == "GET" && path == "/api/crashes") {
    send_text(s, "200 OK", "application/json", read_crashes_json(cfg.root));
  } else if (method == "POST" && path == "/api/input") {
    handle_input(cfg, body);
    send_text(s, "200 OK", "application/json", "{\"ok\":true}");
  } else if (method == "POST" && path == "/api/reload") {
    std::string msg;
    const bool ok = cfg.on_reload ? cfg.on_reload(&msg) : false;
    send_text(s, ok ? "200 OK" : "500 Internal Server Error", "application/json",
              std::string("{\"ok\":") + (ok ? "true" : "false") + ",\"message\":" + json::quote(msg) + "}");
  } else if (method == "POST" && path == "/api/launch") {
    const std::string id = param_of(query, "id");
    const std::string res = cfg.on_launch ? cfg.on_launch(id) : "{\"ok\":false}";
    send_text(s, "200 OK", "application/json", res);
  } else if (method == "POST" && path == "/api/terminate") {
    const std::string id = param_of(query, "id");
    const std::string res = cfg.on_terminate ? cfg.on_terminate(id) : "{\"ok\":false}";
    send_text(s, "200 OK", "application/json", res);
  } else {
    send_text(s, "404 Not Found", "text/plain", "not found");
  }
  closesocket(s);
}

}  // namespace

int serve(const Config& config, std::atomic<bool>* stop, std::string* error) {
  WSADATA wsa{};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    if (error) *error = "WSAStartup failed";
    return 1;
  }
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) {
    if (error) *error = "cannot create socket";
    return 1;
  }
  int yes = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof yes);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(config.port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0 || listen(listener, 16) != 0) {
    if (error) *error = "cannot bind http://127.0.0.1:" + std::to_string(config.port);
    closesocket(listener);
    return 1;
  }
  u_long nonblock = 1;
  ioctlsocket(listener, FIONBIO, &nonblock);
  while (!stop || !stop->load()) {
    SOCKET client = accept(listener, nullptr, nullptr);
    if (client == INVALID_SOCKET) {
      Sleep(20);
      continue;
    }
    std::thread(handle_client, client, std::cref(config)).detach();
  }
  closesocket(listener);
  return 0;
}

}  // namespace idw::devtools::preview
