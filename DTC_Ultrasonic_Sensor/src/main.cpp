#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <esp_now.h>
#include <esp_wifi.h>

// ====== EDIT THESE TWO LINES BEFORE FLASHING ======
#define WIFI_SSID     "iPhone"
#define WIFI_PASSWORD "heigui12"
// ==================================================

// ---- Node registry: same binary on every board, MAC decides the role ----
struct NodeId {
  const char* name;
  uint8_t mac[6];
};

const NodeId NODE_REGISTRY[] = {
  { "A", { 0x3C, 0x0F, 0x02, 0x57, 0x85, 0xB4 } },
  { "B", { 0x3C, 0x0F, 0x02, 0x57, 0x96, 0x54 } },
};
const size_t NODE_COUNT = sizeof(NODE_REGISTRY) / sizeof(NODE_REGISTRY[0]);

// Pins
const int TRIG_PIN = 17;
const int ECHO_PIN = 16;

// ESP-NOW
static uint8_t BROADCAST_MAC[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

// Distance / averaging
const float PULSE_TIMEOUT_US = 50000;
const float MEASURE_PERIOD_MS = 100;
const size_t WINDOW = 8;
constexpr int MAX_HOLD_TIMEOUTS = 3;
const float CLOG_DIFF_DEFAULT_CM = 10.0f; // used when NVS has no saved value
const unsigned long PEER_STALE_MS = 500;

// Runtime-tunable clog threshold. Loaded from NVS at boot, synced over ESP-NOW.
float clog_diff_cm = CLOG_DIFF_DEFAULT_CM;
Preferences prefs;

// Resolved at boot
const char* my_name   = "?";
const char* peer_name = "?";
char hostname[16] = "sensor-?";

// ---- ESP-NOW wire format ----
// Two message types; recv dispatches by length (different sizes).
struct __attribute__((packed)) Reading {
  char     name[2];
  uint8_t  valid;
  float    cm_avg;
  uint32_t seq;
};
struct __attribute__((packed)) Config {
  char     name[2];
  float    clog_diff_cm;
  uint32_t seq;
};
static_assert(sizeof(Reading) != sizeof(Config), "Reading and Config must differ in size for length-based dispatch");
static_assert(sizeof(Reading) <= 250 && sizeof(Config) <= 250, "ESP-NOW max payload is 250 bytes");

struct UltrasonicSensor {
  const char* name;
  int trig_pin;
  int echo_pin;
  float window_buf[WINDOW];
  size_t window_idx;
  bool window_filled;
  float last_valid_cm;
  int consecutive_timeouts;
  bool valid;
  float current_cm;
};

UltrasonicSensor self = { "?", TRIG_PIN, ECHO_PIN, {0}, 0, false, -1, 0, false, 0 };

volatile bool          peer_valid    = false;
volatile float         peer_cm       = 0;
volatile unsigned long peer_last_ms  = 0;
volatile uint32_t      peer_seq      = 0;

// Deferred application of config received from peer (avoid NVS writes in callback).
volatile bool  pending_peer_config = false;
volatile float pending_clog_diff   = 0;

uint32_t tx_seq = 0;
uint32_t config_seq = 0;

WebServer server(80);

// ---- Logging: Serial + TCP socket (port 23) + in-memory ring buffer ----
WiFiServer logServer(23);
WiFiClient logClient;

// Ring buffer holds CSV rows only (one row per loop cycle).
// Free-form text logs (logf/logln) go to Serial + TCP socket only.
#define LOG_BUF_SIZE 8192
static char   log_buf[LOG_BUF_SIZE];
static size_t log_write_idx = 0;
static bool   log_buf_full = false;

static inline void logBufPutByte(char c) {
  log_buf[log_write_idx] = c;
  log_write_idx = (log_write_idx + 1) % LOG_BUF_SIZE;
  if (log_write_idx == 0) log_buf_full = true;
}

size_t logBufSize() {
  return log_buf_full ? LOG_BUF_SIZE : log_write_idx;
}

void logBufClear() {
  log_write_idx = 0;
  log_buf_full = false;
}

void logRaw(const char* s, size_t n) {
  Serial.write((const uint8_t*)s, n);
  if (logClient && logClient.connected()) logClient.write((const uint8_t*)s, n);
}

void logf(const char* fmt, ...) {
  char buf[256];
  va_list args;
  va_start(args, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  if (n < 0) return;
  if (n > (int)sizeof(buf) - 1) n = sizeof(buf) - 1;
  logRaw(buf, n);
}

void logln(const char* s) {
  logRaw(s, strlen(s));
  logRaw("\n", 1);
}

void serviceLogClients() {
  if (logServer.hasClient()) {
    if (logClient && logClient.connected()) logClient.stop();
    logClient = logServer.available();
    logClient.printf("[connected to %s.local]\n", hostname);
  }
}

float movingAverage(UltrasonicSensor& s, float sample) {
  s.window_buf[s.window_idx] = sample;
  s.window_idx = (s.window_idx + 1) % WINDOW;
  if (s.window_idx == 0) s.window_filled = true;
  size_t n = s.window_filled ? WINDOW : s.window_idx;
  float sum = 0;
  for (size_t i = 0; i < n; i++) sum += s.window_buf[i];
  return sum / n;
}

void setupSensor(UltrasonicSensor& s) {
  pinMode(s.trig_pin, OUTPUT);
  pinMode(s.echo_pin, INPUT);
  digitalWrite(s.trig_pin, HIGH);
}

void measureSensor(UltrasonicSensor& s) {
  digitalWrite(s.trig_pin, LOW);
  delayMicroseconds(20);
  digitalWrite(s.trig_pin, HIGH);

  unsigned long pulse_us = pulseIn(s.echo_pin, HIGH, PULSE_TIMEOUT_US);

  if (pulse_us == 0 || pulse_us >= 33000) {
    s.consecutive_timeouts++;
    if (s.consecutive_timeouts <= MAX_HOLD_TIMEOUTS && s.last_valid_cm > 0) {
      s.current_cm = s.last_valid_cm;
      s.valid = true;
      logf("[%s] %lu, %.1f, ---, Holding (timeout #%d)\n",
           s.name, pulse_us, s.last_valid_cm, s.consecutive_timeouts);
    } else {
      s.valid = false;
      logf("[%s] %lu, ---, ---, No Object Detected\n", s.name, pulse_us);
    }
  } else {
    float cm = pulse_us / 58.0f;
    float mm = pulse_us / 5.8f;
    float cm_avg = movingAverage(s, cm);

    s.last_valid_cm = cm;
    s.consecutive_timeouts = 0;
    s.current_cm = cm_avg;
    s.valid = true;

    logf("[%s] %lu, %.1f, %.0f, Object Detected (avg = %.1fcm)\n",
         s.name, pulse_us, cm, mm, cm_avg);
  }
}

void onEspNowRecv(const uint8_t* /*mac*/, const uint8_t* data, int len) {
  if (len == (int)sizeof(Reading)) {
    Reading r;
    memcpy(&r, data, sizeof(r));
    if (r.name[0] == my_name[0]) return;
    peer_cm      = r.cm_avg;
    peer_valid   = (r.valid != 0);
    peer_seq     = r.seq;
    peer_last_ms = millis();
  } else if (len == (int)sizeof(Config)) {
    Config c;
    memcpy(&c, data, sizeof(c));
    if (c.name[0] == my_name[0]) return;
    // Defer NVS write + serial log to loop() — keep callback fast.
    pending_clog_diff   = c.clog_diff_cm;
    pending_peer_config = true;
  }
}

void onEspNowSent(const uint8_t* /*mac*/, esp_now_send_status_t /*status*/) {}

bool resolveRoleFromMac() {
  uint8_t my_mac[6];
  WiFi.macAddress(my_mac);
  Serial.printf("My MAC: %02X:%02X:%02X:%02X:%02X:%02X\n",
                my_mac[0], my_mac[1], my_mac[2], my_mac[3], my_mac[4], my_mac[5]);

  int my_idx = -1;
  for (size_t i = 0; i < NODE_COUNT; i++) {
    if (memcmp(my_mac, NODE_REGISTRY[i].mac, 6) == 0) { my_idx = (int)i; break; }
  }
  if (my_idx < 0) return false;

  my_name   = NODE_REGISTRY[my_idx].name;
  self.name = my_name;
  for (size_t i = 0; i < NODE_COUNT; i++) {
    if ((int)i != my_idx) { peer_name = NODE_REGISTRY[i].name; break; }
  }
  hostname[7] = (char)(my_name[0] | 0x20); // "sensor-a" / "sensor-b"
  return true;
}

void haltUnknownMac() {
  while (true) {
    Serial.println("[FATAL] My MAC is not in NODE_REGISTRY. Add it to main.cpp and reflash.");
    delay(2000);
  }
}

// ---- Differential logic ----
enum class Verdict { Skip, Ok, ClogA, ClogB };

struct DiffResult {
  Verdict verdict;
  bool a_valid, b_valid;
  float a_cm, b_cm, diff;
  unsigned long peer_age_ms;
  const char* skip_reason;
};

DiffResult computeDiff() {
  DiffResult r{};
  r.peer_age_ms = millis() - peer_last_ms;

  bool am_a = (my_name[0] == 'A');
  r.a_valid = am_a ? self.valid : peer_valid;
  r.b_valid = am_a ? peer_valid : self.valid;
  r.a_cm    = am_a ? self.current_cm : peer_cm;
  r.b_cm    = am_a ? peer_cm : self.current_cm;
  r.diff    = r.a_cm - r.b_cm;
  r.skip_reason = "";

  if (!self.valid)            { r.verdict = Verdict::Skip; r.skip_reason = "self invalid"; return r; }
  if (peer_last_ms == 0)      { r.verdict = Verdict::Skip; r.skip_reason = "no peer packet yet"; return r; }
  if (!peer_valid || r.peer_age_ms > PEER_STALE_MS) {
    r.verdict = Verdict::Skip; r.skip_reason = "peer stale"; return r;
  }

  float abs_diff = fabsf(r.diff);
  if (abs_diff < clog_diff_cm) r.verdict = Verdict::Ok;
  else if (r.diff > 0)         r.verdict = Verdict::ClogA;
  else                         r.verdict = Verdict::ClogB;
  return r;
}

void logDiffToSerial(const DiffResult& r) {
  switch (r.verdict) {
    case Verdict::Skip:
      logf("[DIFF] skip - %s (peer age=%lums)\n", r.skip_reason, r.peer_age_ms);
      break;
    case Verdict::Ok:
      logf("[DIFF] OK    A=%.1fcm B=%.1fcm  diff=%.1fcm  thr=%.1fcm\n",
           r.a_cm, r.b_cm, r.diff, clog_diff_cm);
      break;
    case Verdict::ClogA:
      logf("[DIFF] CLOGGED: Sensor A (water lower by %.1fcm, thr=%.1fcm)\n",
           fabsf(r.diff), clog_diff_cm);
      break;
    case Verdict::ClogB:
      logf("[DIFF] CLOGGED: Sensor B (water lower by %.1fcm, thr=%.1fcm)\n",
           fabsf(r.diff), clog_diff_cm);
      break;
  }
}

// ---- Threshold setting (called from local web UI) ----
void applyLocalThreshold(float new_value) {
  clog_diff_cm = new_value;
  prefs.putFloat("clog_diff", clog_diff_cm);

  // Broadcast to peer so it stays in sync.
  Config c;
  c.name[0] = my_name[0];
  c.name[1] = 0;
  c.clog_diff_cm = clog_diff_cm;
  c.seq = ++config_seq;
  esp_now_send(BROADCAST_MAC, reinterpret_cast<const uint8_t*>(&c), sizeof(c));

  logf("[CFG] local set: clog_diff=%.2fcm (broadcast to peer)\n", clog_diff_cm);
}

// ---- Web server ----
const char PAGE_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html><head><title>DTC Sensor Pair</title><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>
  body { font-family: -apple-system, system-ui, sans-serif; max-width: 600px; margin: 20px auto; padding: 0 16px; color: #222; }
  h1 { font-size: 20px; }
  .banner { padding: 24px; border-radius: 10px; font-size: 22px; font-weight: 600; text-align: center; margin: 16px 0; }
  .ok   { background: #c8e6c9; color: #1b5e20; }
  .warn { background: #ffcdd2; color: #b71c1c; }
  .skip { background: #eceff1; color: #455a64; }
  table { width: 100%; border-collapse: collapse; }
  td, th { padding: 10px 8px; border-bottom: 1px solid #eee; text-align: left; }
  th { width: 40%; color: #555; font-weight: 500; }
  input[type=number] { width: 80px; padding: 6px; font-size: 14px; }
  button { padding: 6px 14px; font-size: 14px; margin-left: 6px; cursor: pointer; }
  .small { color: #888; font-size: 12px; margin-top: 16px; }
  .dot { display:inline-block; width:8px; height:8px; border-radius:50%; background:#4caf50; margin-right:6px; animation: pulse 1s infinite; }
  @keyframes pulse { 0%{opacity:1} 50%{opacity:.3} 100%{opacity:1} }
</style></head><body>
<h1>DTC Differential Sensor Pair</h1>
<div id="banner" class="banner skip">Loading...</div>
<table>
  <tr><th>Sensor A</th><td id="a">-</td></tr>
  <tr><th>Sensor B</th><td id="b">-</td></tr>
  <tr><th>Diff (A - B)</th><td id="diff">-</td></tr>
  <tr><th>Peer freshness</th><td id="age">-</td></tr>
  <tr><th>Clog threshold</th><td>
    <input id="thr" type="number" step="0.1" min="0.1" max="50">
    <button id="setthr">Set + sync</button>
    <span id="thr_msg" style="font-size:12px;color:#888;margin-left:8px"></span>
  </td></tr>
  <tr><th>Log buffer</th><td>
    <span id="logfill">-</span>
    <button id="dl" style="margin-left:8px">Download log</button>
    <button id="clr">Clear</button>
    <span id="log_msg" style="font-size:12px;color:#888;margin-left:8px"></span>
  </td></tr>
</table>
<div class="small"><span class="dot"></span>Served by <b id="host">-</b>. Refreshes every 1s.</div>
<script>
async function tick() {
  try {
    const r = await fetch('/api/status', {cache:'no-store'});
    const j = await r.json();
    document.getElementById('host').textContent = j.self_name + ' (' + j.hostname + '.local)';
    document.getElementById('a').textContent = j.a_valid ? j.a_cm.toFixed(1) + ' cm' : 'invalid';
    document.getElementById('b').textContent = j.b_valid ? j.b_cm.toFixed(1) + ' cm' : 'invalid';
    document.getElementById('diff').textContent = (j.a_valid && j.b_valid) ? j.diff.toFixed(1) + ' cm' : '-';
    document.getElementById('age').textContent = j.peer_age_ms + ' ms';
    const thr = document.getElementById('thr');
    if (document.activeElement !== thr) thr.value = j.clog_diff_cm.toFixed(1);
    const kb = (j.log_bytes / 1024).toFixed(1);
    const cap = (j.log_capacity / 1024).toFixed(0);
    document.getElementById('logfill').textContent = kb + ' / ' + cap + ' KB';
    const banner = document.getElementById('banner');
    banner.className = 'banner ' + j.banner_class;
    banner.textContent = j.banner_text;
  } catch(e) {
    document.getElementById('banner').className = 'banner skip';
    document.getElementById('banner').textContent = 'Cannot reach node';
  }
}
document.getElementById('setthr').addEventListener('click', async () => {
  const v = parseFloat(document.getElementById('thr').value);
  const msg = document.getElementById('thr_msg');
  if (!isFinite(v) || v <= 0 || v > 50) { msg.textContent = 'invalid'; return; }
  msg.textContent = 'sending...';
  try {
    const r = await fetch('/api/threshold?value=' + encodeURIComponent(v), {method:'POST'});
    const j = await r.json();
    msg.textContent = j.ok ? 'set to ' + j.clog_diff_cm.toFixed(2) + ' cm' : 'failed';
    setTimeout(() => msg.textContent = '', 2000);
  } catch(e) { msg.textContent = 'error'; }
});
document.getElementById('dl').addEventListener('click', () => {
  window.location.href = '/log.csv';
});
document.getElementById('clr').addEventListener('click', async () => {
  const msg = document.getElementById('log_msg');
  msg.textContent = 'clearing...';
  try { await fetch('/api/log/clear', {method:'POST'}); msg.textContent = 'cleared'; }
  catch(e) { msg.textContent = 'error'; }
  setTimeout(() => msg.textContent = '', 1500);
});
setInterval(tick, 1000); tick();
</script></body></html>)HTML";

void handleRoot() {
  server.send_P(200, "text/html", PAGE_HTML);
}

void handleApiStatus() {
  DiffResult r = computeDiff();
  const char* banner_text;
  const char* banner_class;
  char clogged_buf[80];
  switch (r.verdict) {
    case Verdict::Ok:    banner_text = "OK — flow balanced"; banner_class = "ok"; break;
    case Verdict::ClogA:
      snprintf(clogged_buf, sizeof(clogged_buf), "CLOGGED — Sensor A (lower by %.1fcm)", fabsf(r.diff));
      banner_text = clogged_buf; banner_class = "warn"; break;
    case Verdict::ClogB:
      snprintf(clogged_buf, sizeof(clogged_buf), "CLOGGED — Sensor B (lower by %.1fcm)", fabsf(r.diff));
      banner_text = clogged_buf; banner_class = "warn"; break;
    case Verdict::Skip:
    default:
      snprintf(clogged_buf, sizeof(clogged_buf), "Waiting — %s", r.skip_reason);
      banner_text = clogged_buf; banner_class = "skip"; break;
  }

  char body[640];
  snprintf(body, sizeof(body),
    "{\"self_name\":\"%s\",\"hostname\":\"%s\","
    "\"a_valid\":%s,\"b_valid\":%s,"
    "\"a_cm\":%.2f,\"b_cm\":%.2f,\"diff\":%.2f,"
    "\"peer_age_ms\":%lu,"
    "\"clog_diff_cm\":%.2f,"
    "\"log_bytes\":%u,\"log_capacity\":%u,"
    "\"banner_text\":\"%s\",\"banner_class\":\"%s\"}",
    my_name, hostname,
    r.a_valid ? "true" : "false", r.b_valid ? "true" : "false",
    r.a_cm, r.b_cm, r.diff,
    r.peer_age_ms,
    clog_diff_cm,
    (unsigned)logBufSize(), (unsigned)LOG_BUF_SIZE,
    banner_text, banner_class);

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", body);
}

static const char CSV_HEADER[] =
  "millis,node,a_valid,b_valid,a_cm,b_cm,diff_cm,threshold_cm,peer_age_ms,verdict\n";

void writeCsvCycle(const DiffResult& r) {
  const char* verdict_str;
  switch (r.verdict) {
    case Verdict::Ok:    verdict_str = "OK";     break;
    case Verdict::ClogA: verdict_str = "CLOG_A"; break;
    case Verdict::ClogB: verdict_str = "CLOG_B"; break;
    case Verdict::Skip:  verdict_str = "SKIP";   break;
    default:             verdict_str = "?";      break;
  }
  char line[160];
  int n = snprintf(line, sizeof(line),
    "%lu,%s,%d,%d,%.2f,%.2f,%.2f,%.2f,%lu,%s\n",
    millis(),
    my_name,
    r.a_valid ? 1 : 0,
    r.b_valid ? 1 : 0,
    r.a_cm, r.b_cm, r.diff,
    clog_diff_cm,
    r.peer_age_ms,
    verdict_str);
  if (n < 0) return;
  if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
  for (int i = 0; i < n; i++) logBufPutByte(line[i]);
}

void handleLogCsv() {
  size_t hlen = sizeof(CSV_HEADER) - 1;
  size_t total = logBufSize();

  // If we've wrapped, the oldest byte may be mid-row. Skip to the first '\n'
  // so the first emitted row is complete.
  size_t read_start = log_buf_full ? log_write_idx : 0;
  size_t skip = 0;
  if (log_buf_full) {
    while (skip < total && log_buf[(read_start + skip) % LOG_BUF_SIZE] != '\n') skip++;
    if (skip < total) skip++;
  }
  size_t data_bytes = total - skip;
  size_t data_start = (read_start + skip) % LOG_BUF_SIZE;

  char* tmp = (char*)malloc(hlen + data_bytes + 1);
  if (!tmp) { server.send(500, "text/plain", "out of memory"); return; }
  memcpy(tmp, CSV_HEADER, hlen);
  if (data_bytes > 0) {
    if (data_start + data_bytes <= LOG_BUF_SIZE) {
      memcpy(tmp + hlen, log_buf + data_start, data_bytes);
    } else {
      size_t first = LOG_BUF_SIZE - data_start;
      memcpy(tmp + hlen, log_buf + data_start, first);
      memcpy(tmp + hlen + first, log_buf, data_bytes - first);
    }
  }
  tmp[hlen + data_bytes] = 0;

  char disp[80];
  snprintf(disp, sizeof(disp), "attachment; filename=\"%s-log.csv\"", hostname);
  server.sendHeader("Content-Disposition", disp);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/csv; charset=utf-8", tmp);
  free(tmp);
}

void handleApiLogClear() {
  logBufClear();
  logln("[LOG] buffer cleared by dashboard");
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleApiThreshold() {
  if (!server.hasArg("value")) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"missing value\"}");
    return;
  }
  float v = server.arg("value").toFloat();
  if (!(v > 0 && v <= 50.0f)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"out of range\"}");
    return;
  }
  applyLocalThreshold(v);
  char body[80];
  snprintf(body, sizeof(body), "{\"ok\":true,\"clog_diff_cm\":%.2f}", clog_diff_cm);
  server.send(200, "application/json", body);
}

void setupWebServer() {
  if (MDNS.begin(hostname)) {
    MDNS.addService("http", "tcp", 80);
    Serial.printf("mDNS: http://%s.local/\n", hostname);
  } else {
    Serial.println("mDNS init FAILED");
  }
  server.on("/", handleRoot);
  server.on("/api/status", handleApiStatus);
  server.on("/api/threshold", handleApiThreshold);
  server.on("/log.csv", handleLogCsv);
  server.on("/api/log/clear", handleApiLogClear);
  server.begin();
  Serial.printf("HTTP: http://%s/\n", WiFi.localIP().toString().c_str());

  logServer.begin();
  logServer.setNoDelay(true);
  Serial.printf("LOG : socket://%s.local:23\n", hostname);
}

void setupEspNow() {
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init FAILED");
    return;
  }
  esp_now_register_recv_cb(onEspNowRecv);
  esp_now_register_send_cb(onEspNowSent);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, BROADCAST_MAC, 6);
  peer.channel = 0;       // follow current Wi-Fi channel
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) {
    Serial.println("ESP-NOW add broadcast peer FAILED");
  } else {
    Serial.printf("ESP-NOW ready on channel %u\n", WiFi.channel());
  }
}

void setupOTA() {
  ArduinoOTA.setHostname(hostname);
  // To require a password, uncomment:
  // ArduinoOTA.setPassword("DTC_OTA");
  ArduinoOTA.onStart([]() { Serial.println("[OTA] start"); });
  ArduinoOTA.onEnd([]()   { Serial.println("[OTA] end");   });
  ArduinoOTA.onError([](ota_error_t e) { Serial.printf("[OTA] error %u\n", e); });
  ArduinoOTA.begin();
  Serial.printf("[OTA] ready as %s.local\n", hostname);
}

void sendReading() {
  Reading r;
  r.name[0] = my_name[0];
  r.name[1] = 0;
  r.valid   = self.valid ? 1 : 0;
  r.cm_avg  = self.current_cm;
  r.seq     = ++tx_seq;
  esp_now_send(BROADCAST_MAC, reinterpret_cast<const uint8_t*>(&r), sizeof(r));
}

void connectWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Wi-Fi: connecting to '%s'", WIFI_SSID);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("Wi-Fi connected: IP=%s  RSSI=%d  channel=%u\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
  } else {
    Serial.println("Wi-Fi connect FAILED — continuing without network (ESP-NOW only on ch.1)");
    esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE);
  }
}

void setup() {
  Serial.begin(115200);
  setupSensor(self);
  delay(500);
  Serial.println("\nDifferential Pair — Wi-Fi dashboard + OTA + tunable threshold");

  prefs.begin("dtc", false);
  clog_diff_cm = prefs.getFloat("clog_diff", CLOG_DIFF_DEFAULT_CM);
  Serial.printf("Loaded clog_diff_cm = %.2fcm from NVS\n", clog_diff_cm);

  connectWifi();
  if (!resolveRoleFromMac()) haltUnknownMac();
  Serial.printf("Role: I am [%s], peer is [%s]   TRIG=%d ECHO=%d\n",
                my_name, peer_name, TRIG_PIN, ECHO_PIN);

  setupEspNow();
  if (WiFi.status() == WL_CONNECTED) {
    setupWebServer();
    setupOTA();
  }
}

void loop() {
  ArduinoOTA.handle();
  serviceLogClients();

  measureSensor(self);
  sendReading();

  // Apply any config received from the peer (deferred from ESP-NOW callback).
  if (pending_peer_config) {
    pending_peer_config = false;
    clog_diff_cm = pending_clog_diff;
    prefs.putFloat("clog_diff", clog_diff_cm);
    logf("[CFG] applied from peer: clog_diff=%.2fcm\n", clog_diff_cm);
  }

  DiffResult r = computeDiff();
  logDiffToSerial(r);
  writeCsvCycle(r);

  server.handleClient();
  delay(MEASURE_PERIOD_MS);
}
