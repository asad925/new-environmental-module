/*
  ESP32 Gas / Environment Dashboard
  Libraries: RTClib, Adafruit INA219 (SD, WiFi, WebServer come with ESP32 core)
  Wiring: Nano TX -> ESP32 GPIO16 (RX2), Nano GND <-> ESP32 GND  (use a level shifter/divider 5V->3.3V!)
          I2C: SDA=21, SCL=22 (DS3231 + INA219)   SD CS = GPIO5
*/
#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <RTClib.h>
#include <Adafruit_INA219.h>
#include <math.h>

// ================= USER CONFIG =================
const char* WIFI_SSID = "YOUR_WIFI_NAME";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";
const char* AP_SSID   = "ESP32-Gas";      // fallback hotspot
const char* AP_PASS   = "12345678";

#define RX2_PIN 16
#define TX2_PIN 17
#define SD_CS   5
#define NANO_BAUD    38400
#define NANO_SEND_MS 500          // must match Nano SEND_MS
#define LOG_EVERY    2            // log every N packets -> 1 s
#define LOG_MS       (LOG_EVERY * NANO_SEND_MS)
#define LOG_FILE     "/gaslog.csv"

#define VREF 5.0f                 // Nano ADC reference
#define VC   5.0f                 // sensor circuit supply voltage

// smoothing (0..1, bigger = faster/less smooth)
#define GAS_ALPHA 0.30f           // on each Nano packet
#define ENV_ALPHA 0.50f
#define GLIDE     0.30f           // 10 Hz glide toward newest value (smooth display)

// INA219
#define INA_INVERT 0              // 1 = flip current sign
#define INA_DEADBAND_MA 5.0f      // |I| below this = IDLE
// positive current = CHARGING (into battery)

// Battery SoC: 0 = Li-ion (BATT_CELLS in series), 1 = 12V lead-acid
#define BATT_TYPE  0
#define BATT_CELLS 1

// ---------- GAS CALIBRATION ----------
// Rs = RL * (VC - Vout) / Vout          (kOhm if RL in kOhm)
// x  = useRatio ? Rs/R0 : Rs
// useLog=false: ppm = a3*x^3 + a2*x^2 + a1*x + a0
// useLog=true : ppm = 10^( a3*L^3 + a2*L^2 + a1*L + a0 ),  L = log10(x)
// cal=false -> UI shows raw voltage bar until you fill coefficients and set cal=true
struct GasCfg {
  const char* name;
  float rl, r0, a3, a2, a1, a0;
  bool useRatio, useLog, cal;
  float maxPpm, warn, danger;       // bar full-scale and alarm levels (ppm)
};
GasCfg GAS[6] = {
  //  name          RL    R0    a3 a2 a1 a0  ratio  log   cal   max    warn  danger
  {"MQ137 NH3",    10.0, 10.0, 0, 0, 0, 0,  true,  true, false, 100,   25,   50},
  {"MQ136 H2S",    10.0, 10.0, 0, 0, 0, 0,  true,  true, false, 50,    10,   20},
  {"MP4 CH4",      10.0, 10.0, 0, 0, 0, 0,  true,  true, false, 10000, 1000, 5000},
  {"MEMS CH4",     10.0, 10.0, 0, 0, 0, 0,  true,  true, false, 10000, 1000, 5000},
  {"MEMS H2S",     10.0, 10.0, 0, 0, 0, 0,  true,  true, false, 50,    10,   20},
  {"MEMS NH3",     10.0, 10.0, 0, 0, 0, 0,  true,  true, false, 100,   25,   50},
};
// ===============================================

// value index map (also CSV columns after epoch)
// 0-5 ppm | 6-11 volts | 12 lux | 13 bmeT | 14 bmeH | 15 bmeP | 16 co2 | 17 scdT | 18 scdH | 19 inaV | 20 inamA | 21 SoC
#define NV 22

RTC_DS3231 rtc;
Adafruit_INA219 ina;
WebServer server(80);

bool rtcOk = false, inaOk = false, sdOk = false;
String sdMsg = "not tested";
float val[NV], tgt[NV], vEma[6], rsNow[6], envE[7];
float inaVe = NAN, inaIe = NAN, socE = NAN;
unsigned long lastRx = 0, totalRx = 0, lastTick = 0;
bool gotAny = false;

// ---------- helpers ----------
float emaStep(float prev, float x, float a) {
  if (isnan(x)) return prev;
  if (isnan(prev)) return x;
  return prev + a * (x - prev);
}

uint32_t epochNow() { return rtcOk ? rtc.now().unixtime() : (uint32_t)(millis() / 1000); }

static const float LI_V[] = {3.27, 3.61, 3.69, 3.73, 3.77, 3.80, 3.84, 3.87, 3.91, 3.98, 4.08, 4.20};
static const float LI_S[] = {0, 5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
static const float PB_V[] = {11.50, 11.75, 11.95, 12.15, 12.35, 12.55, 12.70};
static const float PB_S[] = {0, 10, 25, 50, 75, 90, 100};

float interp(const float* x, const float* y, int n, float v) {
  if (v <= x[0]) return y[0];
  if (v >= x[n - 1]) return y[n - 1];
  for (int i = 1; i < n; i++)
    if (v < x[i]) return y[i - 1] + (y[i] - y[i - 1]) * (v - x[i - 1]) / (x[i] - x[i - 1]);
  return y[n - 1];
}
float socFromV(float v) {
  if (BATT_TYPE == 1) return interp(PB_V, PB_S, 7, v);
  return interp(LI_V, LI_S, 12, v / BATT_CELLS);
}

float gasPpm(int i, float vout) {
  const GasCfg& g = GAS[i];
  if (vout < 0.005f) vout = 0.005f;
  if (vout > VC - 0.005f) vout = VC - 0.005f;
  float rs = g.rl * (VC - vout) / vout;
  rsNow[i] = rs;
  if (!g.cal) return NAN;
  float x = g.useRatio ? rs / g.r0 : rs;
  if (x <= 0) return 0;
  float y;
  if (g.useLog) {
    float lx = log10f(x);
    y = powf(10.0f, ((g.a3 * lx + g.a2) * lx + g.a1) * lx + g.a0);
  } else {
    y = ((g.a3 * x + g.a2) * x + g.a1) * x + g.a0;
  }
  if (isnan(y) || y < 0) y = 0;
  if (y > g.maxPpm * 3) y = g.maxPpm * 3;
  return y;
}

// ---------- SD ----------
void initSD() {
  sdOk = false;
  if (!SD.begin(SD_CS)) { sdMsg = "SD init failed"; return; }
  if (SD.cardType() == CARD_NONE) { sdMsg = "No card"; return; }
  if (!SD.exists(LOG_FILE)) {
    File f = SD.open(LOG_FILE, FILE_WRITE);
    if (f) {
      f.print("epoch,ppm_MQ137,ppm_MQ136,ppm_MP4,ppm_MEMS_CH4,ppm_MEMS_H2S,ppm_MEMS_NH3,"
              "V_MQ137,V_MQ136,V_MP4,V_MEMS_CH4,V_MEMS_H2S,V_MEMS_NH3,"
              "lux,BME_T,BME_H,BME_P,CO2,SCD_T,SCD_H,INA_V,INA_mA,SoC\n");
      f.close();
    }
  }
  sdOk = true;
  sdMsg = "OK " + String((unsigned long)(SD.cardSize() / (1024 * 1024))) + " MB";
}

void logRow() {
  char b[420];
  int n = snprintf(b, sizeof b, "%lu", (unsigned long)epochNow());
  for (int i = 0; i < NV && n < (int)sizeof b - 14; i++) {
    float x = (i < 19) ? tgt[i] : val[i];
    n += snprintf(b + n, sizeof b - n, ",%.2f", x);
  }
  File f = SD.open(LOG_FILE, FILE_APPEND);
  if (f) { f.print(b); f.print('\n'); f.close(); }
}

// ---------- Nano parsing ----------
void processLine(char* line) {
  if (line[0] != 'D') return;
  float f[13];
  int n = 0;
  char* p = line + 1;
  while (*p == ',' && n < 13) {
    p++;
    char* e;
    f[n++] = strtof(p, &e);
    p = e;
  }
  if (n < 13) return;

  for (int i = 0; i < 6; i++) {
    float vin = f[i] * VREF / 1023.0f;
    vEma[i] = emaStep(vEma[i], vin, GAS_ALPHA);
    tgt[i] = gasPpm(i, vEma[i]);
    tgt[6 + i] = vEma[i];
  }
  // env: lux,bmeT,bmeH,bmeP,co2,scdT,scdH
  float lux = f[6] < 0 ? NAN : f[6];
  float co2 = f[10] < 1 ? NAN : f[10];
  float st = co2 != co2 ? NAN : f[11];
  float sh = co2 != co2 ? NAN : f[12];
  float in[7] = {lux, f[7], f[8], f[9], co2, st, sh};
  for (int k = 0; k < 7; k++) {
    envE[k] = emaStep(envE[k], in[k], ENV_ALPHA);
    tgt[12 + k] = envE[k];
  }
  lastRx = millis();
  totalRx++;
  gotAny = true;
  if (sdOk && (totalRx % LOG_EVERY) == 0) logRow();
}

void readNano() {
  static char lb[200];
  static uint8_t ll = 0;
  while (Serial2.available()) {
    char c = Serial2.read();
    if (c == '\n') { lb[ll] = 0; ll = 0; processLine(lb); }
    else if (c != '\r' && ll < sizeof(lb) - 1) lb[ll++] = c;
  }
}

// 10 Hz: INA read + glide
void tick() {
  if (inaOk) {
    float v = ina.getBusVoltage_V();
    float i = ina.getCurrent_mA();
    if (INA_INVERT) i = -i;
    inaVe = emaStep(inaVe, v, 0.25f);
    inaIe = emaStep(inaIe, i, 0.30f);
    socE = emaStep(socE, socFromV(inaVe), 0.02f);
    val[19] = inaVe; val[20] = inaIe; val[21] = socE;
  }
  for (int i = 0; i < 19; i++) {
    if (isnan(tgt[i])) val[i] = NAN;
    else if (isnan(val[i])) val[i] = tgt[i];
    else val[i] += (tgt[i] - val[i]) * GLIDE;
  }
}

// ---------- JSON ----------
void addF(String& s, float v, int d) {
  if (isnan(v) || isinf(v)) s += "null";
  else s += String(v, d);
}

String buildLive() {
  String j;
  j.reserve(900);
  j = "{\"e\":" + String((unsigned long)epochNow()) + ",\"v\":[";
  for (int i = 0; i < NV; i++) {
    if (i) j += ',';
    addF(j, val[i], (i == 12 || i == 16 || i == 20) ? 1 : 2);
  }
  j += "],\"rs\":[";
  for (int i = 0; i < 6; i++) { if (i) j += ','; addF(j, rsNow[i], 2); }
  j += "],\"rtc\":" + String(rtcOk ? "true" : "false");
  j += ",\"ina\":" + String(inaOk ? "true" : "false");
  j += ",\"sd\":" + String(sdOk ? "true" : "false");
  j += ",\"sdm\":\"" + sdMsg + "\"";
  j += ",\"age\":" + String(gotAny ? (long)((millis() - lastRx) / 1000) : -1);
  j += ",\"n\":" + String(totalRx) + "}";
  return j;
}

String buildCfg() {
  String j = "{\"gas\":[";
  for (int i = 0; i < 6; i++) {
    if (i) j += ',';
    j += "{\"n\":\"" + String(GAS[i].name) + "\",\"u\":\"ppm\",\"max\":" + String(GAS[i].maxPpm, 1) +
         ",\"w\":" + String(GAS[i].warn, 1) + ",\"d\":" + String(GAS[i].danger, 1) +
         ",\"cal\":" + String(GAS[i].cal ? "true" : "false") + "}";
  }
  j += "],\"dead\":" + String(INA_DEADBAND_MA, 1) + ",\"logms\":" + String(LOG_MS) + "}";
  return j;
}

// ---------- history from SD (binary search by epoch) ----------
void seekEpoch(File& f, uint32_t from, size_t hdr) {
  size_t lo = hdr, hi = f.size();
  while (hi > lo + 1024) {
    size_t mid = (lo + hi) / 2;
    f.seek(mid);
    f.readStringUntil('\n');
    String l = f.readStringUntil('\n');
    if (l.length() == 0) { hi = mid; continue; }
    if ((uint32_t)strtoul(l.c_str(), nullptr, 10) < from) lo = mid; else hi = mid;
  }
  f.seek(lo);
  if (lo > hdr) f.readStringUntil('\n');
}

void handleHist() {
  if (!sdOk) { server.send(404, "text/plain", "SD not ready"); return; }
  uint32_t from = strtoul(server.arg("from").c_str(), nullptr, 10);
  uint32_t to = server.hasArg("to") ? strtoul(server.arg("to").c_str(), nullptr, 10) : 0xFFFFFFFF;
  int maxN = server.hasArg("max") ? server.arg("max").toInt() : 600;
  maxN = constrain(maxN, 50, 1500);
  File f = SD.open(LOG_FILE, FILE_READ);
  if (!f) { server.send(404, "text/plain", "No file"); return; }
  f.seek(0);
  f.readStringUntil('\n');
  size_t hdr = f.position();
  seekEpoch(f, from, hdr);
  float rows = (float)(to - from) * 1000.0f / LOG_MS;
  uint32_t stride = (uint32_t)ceilf(rows / maxN);
  if (stride < 1) stride = 1;
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/plain", "");
  String out; out.reserve(1500);
  uint32_t idx = 0;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    if (line.length() < 20) continue;
    uint32_t e = strtoul(line.c_str(), nullptr, 10);
    if (e < from) continue;
    if (e > to) break;
    if ((idx++ % stride) == 0) {
      out += line; out += '\n';
      if (out.length() > 1200) { server.sendContent(out); out = ""; }
    }
  }
  if (out.length()) server.sendContent(out);
  server.sendContent("");
  f.close();
}

void handleInfo() {
  String j = "{\"first\":0,\"last\":0,\"kb\":0}";
  if (sdOk) {
    File f = SD.open(LOG_FILE, FILE_READ);
    if (f) {
      size_t sz = f.size();
      f.readStringUntil('\n');
      size_t hdr = f.position();
      String first = f.readStringUntil('\n');
      size_t st = sz > hdr + 400 ? sz - 400 : hdr;
      f.seek(st);
      if (st > hdr) f.readStringUntil('\n');
      String last = "", l;
      while (f.available()) { l = f.readStringUntil('\n'); if (l.length() > 20) last = l; }
      j = "{\"first\":" + String((unsigned long)strtoul(first.c_str(), nullptr, 10)) +
          ",\"last\":" + String((unsigned long)strtoul(last.c_str(), nullptr, 10)) +
          ",\"kb\":" + String((unsigned long)(sz / 1024)) + "}";
      f.close();
    }
  }
  server.send(200, "application/json", j);
}

// ---------- web page ----------
const char PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#05080a">
<title>Gas Lab</title>
<style>
:root{--g:#39ff88;--a:#ffb000;--c:#38e1ff;--r:#ff4d4d;--card:rgba(18,28,25,.85);--ln:rgba(57,255,136,.2);--dim:#6f9a88}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html,body{margin:0;height:100%;background:#000;color:#d6ffe8;font-family:"Courier New",ui-monospace,monospace}
body{display:flex;justify-content:center}
#phone{width:100%;max-width:440px;height:100vh;height:100dvh;max-height:920px;position:relative;display:flex;flex-direction:column;
 background:radial-gradient(120% 55% at 50% 0,#10281f 0,#05080a 62%);overflow:hidden}
#phone:after{content:"";position:absolute;inset:0;pointer-events:none;z-index:50;
 background:repeating-linear-gradient(0deg,rgba(0,0,0,.22) 0 1px,transparent 1px 3px)}
@media(min-width:600px){#phone{margin:10px 0;border-radius:38px;border:6px solid #1c2124;box-shadow:0 0 50px #39ff8826}}
#sb{display:flex;justify-content:space-between;align-items:center;padding:10px 18px 4px;font-size:13px;color:var(--g);text-shadow:0 0 6px var(--g)}
#sb b{letter-spacing:2px}
#alert{display:none;margin:4px 12px;padding:6px 10px;border-radius:10px;background:#3a0a0a;border:1px solid var(--r);color:#ff9a9a;font-size:13px;text-align:center;animation:bl 1s infinite}
#alert.w{background:#3a2c05;border-color:var(--a);color:#ffd27a}
@keyframes bl{50%{opacity:.45}}
#pages{flex:1;overflow-y:auto;overflow-x:hidden;padding:6px 12px 12px;scrollbar-width:none}
#pages::-webkit-scrollbar{display:none}
.pg{display:none}.pg.on{display:block}
.card{background:var(--card);border:1px solid var(--ln);border-radius:18px;padding:12px;margin-bottom:10px;box-shadow:inset 0 0 18px rgba(57,255,136,.05),0 4px 14px rgba(0,0,0,.4);backdrop-filter:blur(6px)}
.row{display:grid;grid-template-columns:1fr 1fr;gap:10px}.row .card{margin-bottom:10px}
.ctr{text-align:center}
.big{font-size:44px;letter-spacing:3px;color:var(--g)}
.glow{text-shadow:0 0 10px var(--g),0 0 22px rgba(57,255,136,.5)}
.dim{color:var(--dim)}.sm{font-size:11px}
.lbl{font-size:11px;letter-spacing:2px;color:var(--dim);margin-bottom:6px}
.ring{width:100%;max-width:130px}
.rbg{fill:none;stroke:#13241d;stroke-width:10}
.rfg{fill:none;stroke:var(--g);stroke-width:10;stroke-linecap:round;transition:stroke-dashoffset .8s,stroke .5s;filter:drop-shadow(0 0 5px currentColor)}
.rtx{fill:#d6ffe8;font-size:24px;font-family:inherit}
.tubes{display:flex;justify-content:space-around;align-items:flex-end}
.tw{text-align:center}.tw b{display:block;margin-top:4px;font-size:15px}
.tube{width:26px;height:110px;margin:auto;border:2px solid #2c4a3e;border-radius:14px;background:#07110d;position:relative;overflow:hidden}
.tube:after{content:"";position:absolute;inset:0;background:repeating-linear-gradient(0deg,transparent 0 9px,rgba(255,255,255,.12) 9px 10px)}
.liq{position:absolute;bottom:0;left:0;right:0;height:0;transition:height .7s ease}
.liq.t{background:linear-gradient(0deg,#ff9d00,#ff3d3d)}.liq.h{background:linear-gradient(0deg,#1e90ff,#38e1ff)}
.hb{display:grid;grid-template-columns:62px 1fr 78px;gap:8px;align-items:center;margin:7px 0;font-size:12px}
.hb b{text-align:right;font-size:12px}
.bar{height:12px;border-radius:7px;background:#07110d;border:1px solid #1f3a30;overflow:hidden}
.fill{height:100%;width:0;border-radius:7px;background:linear-gradient(90deg,var(--g),var(--c));transition:width .6s ease}
.chips{display:flex;flex-wrap:wrap;gap:6px}
.chip{font-size:11px;padding:4px 9px;border-radius:12px;background:#0a1511;border:1px solid #1f3a30;display:flex;align-items:center;gap:6px}
.dot{width:8px;height:8px;border-radius:50%;background:var(--g);box-shadow:0 0 6px currentColor;color:var(--g)}
.dot.l1{background:var(--a);color:var(--a)}.dot.l2{background:var(--r);color:var(--r)}.dot.off{background:#444;color:#444;box-shadow:none}
.gas.l1{border-color:var(--a)}.gas.l2{border-color:var(--r);animation:bl 1s infinite}
.gh{display:flex;justify-content:space-between;align-items:baseline;margin-bottom:6px}
.gn{font-size:13px;color:var(--c)}.gv{font-size:22px;color:var(--g);text-shadow:0 0 8px var(--g)}
.seg{position:relative;height:18px;border-radius:5px;overflow:hidden}
.seg .cov{position:absolute;right:0;top:0;bottom:0;background:#060c09;transition:width .6s ease}
.seg:after{content:"";position:absolute;inset:0;background:repeating-linear-gradient(90deg,transparent 0 6px,#060c09 6px 8px)}
.gf{display:flex;justify-content:space-between;font-size:10px;color:var(--dim);margin:5px 0 2px}
canvas.spark{width:100%;height:34px;display:block}
canvas.tall{height:80px}
#arrow{width:100%;height:110px;display:block}
.pst{text-align:center;font-size:20px;letter-spacing:3px;margin-top:2px}
.row3{display:grid;grid-template-columns:repeat(3,1fr);gap:8px}.row3 .card{padding:8px;text-align:center;margin-bottom:10px}
.row3 b{display:block;font-size:20px;color:var(--g);margin-top:3px}
#scope{width:100%;height:250px;display:block;border-radius:10px;border:2px solid #1c3a2c;background:#020d07;touch-action:manipulation}
.ctl{display:flex;flex-wrap:wrap;gap:6px;margin-top:8px;align-items:center;font-size:11px}
select,button,.btn{background:#0b1a14;color:var(--g);border:1px solid #2a5a45;border-radius:10px;padding:7px 9px;font-family:inherit;font-size:12px;text-decoration:none}
button:active,.btn:active{background:#163528}
#meas{margin-top:8px;font-size:11px;line-height:1.5;white-space:pre-wrap;color:#9fe8c3}
#tabs{display:flex;border-top:1px solid var(--ln);background:rgba(5,10,8,.95);padding:6px 4px calc(6px + env(safe-area-inset-bottom))}
#tabs button{flex:1;border:none;background:none;color:var(--dim);font-size:10px;letter-spacing:1px;padding:4px 0;border-radius:12px}
#tabs button i{display:block;font-style:normal;font-size:20px}
#tabs button.on{color:var(--g);text-shadow:0 0 8px var(--g)}
</style></head><body>
<div id="phone">
 <div id="sb"><span id="sbt">--:--</span><b>GAS·LAB</b><span id="sbb">--%</span></div>
 <div id="alert"></div>
 <div id="pages">
  <section class="pg on" id="p0"></section>
  <section class="pg" id="p1"></section>
  <section class="pg" id="p2"></section>
  <section class="pg" id="p3"></section>
  <section class="pg" id="p4"></section>
 </div>
 <div id="tabs">
  <button class="on" data-p="0"><i>⌂</i>HOME</button>
  <button data-p="1"><i>☁</i>GAS</button>
  <button data-p="2"><i>⚡</i>POWER</button>
  <button data-p="3"><i>∿</i>SCOPE</button>
  <button data-p="4"><i>⚙</i>SYS</button>
 </div>
</div>
<script>
const $=s=>document.querySelector(s);
const clamp=(x,a=0,b=1)=>Math.max(a,Math.min(b,x));
const isN=x=>x!=null&&!isNaN(x);
const f=(v,d)=>isN(v)?v.toFixed(d):'--';
const pct=(x,a,b)=>isN(x)?clamp((x-a)/(b-a))*100:0;
const p2=n=>String(n).padStart(2,'0');
const fmtT=e=>{const d=new Date(e*1000);return p2(d.getUTCHours())+':'+p2(d.getUTCMinutes())+':'+p2(d.getUTCSeconds())};
const fmtD=e=>{const d=new Date(e*1000);return['SUN','MON','TUE','WED','THU','FRI','SAT'][d.getUTCDay()]+' '+p2(d.getUTCDate())+'/'+p2(d.getUTCMonth()+1)+'/'+d.getUTCFullYear()};
let cfg=null,L=null,page=0,offline=false,anchorE=0,anchorP=0,haveAnchor=false;
const LB=[],LBMAX=300;
const nowE=()=>anchorE+(performance.now()-anchorP)/1000;
const lvl=i=>{const c=cfg.gas[i],v=L.v[i];if(!c.cal||!isN(v))return 0;return v>=c.d?2:v>=c.w?1:0};
const LC=['#39ff88','#ffb000','#ff4d4d'];
function stateTxt(){const I=L.v[20];if(!isN(I))return'NO INA';if(Math.abs(I)<cfg.dead)return'IDLE';return I>0?'CHARGING':'DISCHARGING'}

function spark(cv,arr,col){
 const dpr=devicePixelRatio||1,w=cv.clientWidth,h=cv.clientHeight;if(!w)return;
 cv.width=w*dpr;cv.height=h*dpr;const g=cv.getContext('2d');g.scale(dpr,dpr);
 const a=arr.filter(isN);if(a.length<2)return;
 let mn=Math.min(...a),mx=Math.max(...a);if(mx-mn<1e-6){mx+=1;mn-=1}
 g.strokeStyle=col;g.lineWidth=1.6;g.shadowColor=col;g.shadowBlur=6;g.beginPath();
 let px=0,py=0;
 a.forEach((y,i)=>{const X=i/(a.length-1)*w,Y=h-3-(y-mn)/(mx-mn)*(h-6);
  if(i==0)g.moveTo(X,Y);else g.quadraticCurveTo(px,py,(px+X)/2,(py+Y)/2);px=X;py=Y});
 g.lineTo(px,py);g.stroke();
}
const hbar=(id,l)=>`<div class="hb"><span>${l}</span><div class="bar"><div class="fill" id="${id}"></div></div><b id="${id}v">--</b></div>`;

let NAMES=[];
function build(){
 NAMES=[...cfg.gas.map(g=>g.n+' ppm'),...cfg.gas.map(g=>g.n+' V'),'Light lux','BME Temp C','BME Hum %','Pressure hPa','CO2 ppm','SCD Temp C','SCD Hum %','INA Volt V','INA Curr mA','Battery SoC %'];
 $('#p0').innerHTML=`
 <div class="card ctr"><div id="bigclk" class="big glow">--:--:--</div><div id="bigdate" class="dim">--</div></div>
 <div class="row">
  <div class="card ctr"><div class="lbl">BATTERY</div>
   <svg viewBox="0 0 120 120" class="ring"><circle cx="60" cy="60" r="50" class="rbg"/><circle id="rfg" cx="60" cy="60" r="50" class="rfg" transform="rotate(-90 60 60)"/><text id="rtx" x="60" y="68" text-anchor="middle" class="rtx">--</text></svg>
   <div id="rst" class="dim sm">--</div></div>
  <div class="card"><div class="lbl">TEMP · HUM</div><div class="tubes">
   <div class="tw"><div class="tube"><div class="liq t" id="liqT"></div></div><b id="tT">--</b></div>
   <div class="tw"><div class="tube"><div class="liq h" id="liqH"></div></div><b id="tH">--</b></div></div>
   <div id="tS" class="dim sm ctr" style="margin-top:6px"></div></div>
 </div>
 <div class="card"><div class="lbl">ENVIRONMENT</div>${hbar('bP','PRESS')}${hbar('bC','CO2')}${hbar('bL','LIGHT')}</div>
 <div class="card"><div class="lbl">GAS STATUS</div><div id="gmini" class="chips"></div></div>
 <div class="card"><div class="lbl">SYSTEM</div><div id="leds" class="chips"></div></div>`;
 $('#p1').innerHTML=cfg.gas.map((c,i)=>{
  const w=c.cal?c.w/c.max*100:100,d=c.cal?c.d/c.max*100:100;
  return `<div class="card gas" id="g${i}"><div class="gh"><span class="gn">${c.n}</span><span class="gv" id="gv${i}">--</span></div>
  <div class="seg" style="background:linear-gradient(90deg,#1fbf5a 0 ${w}%,#e0b000 ${w}% ${d}%,#e03a3a ${d}% 100%)"><div class="cov" id="gc${i}" style="width:100%"></div></div>
  <div class="gf"><span id="gr${i}">--</span><span>${c.cal?'warn '+c.w+' · danger '+c.d+' ppm':'NOT CALIBRATED (volts)'}</span></div>
  <canvas class="spark" id="gk${i}"></canvas></div>`}).join('');
 $('#p2').innerHTML=`
 <div class="card"><div class="lbl">CURRENT FLOW</div><canvas id="arrow"></canvas><div class="pst" id="pst">--</div></div>
 <div class="row3"><div class="card"><div class="lbl">VOLT</div><b id="pV">--</b></div><div class="card"><div class="lbl">mA</div><b id="pI">--</b></div><div class="card"><div class="lbl">mW</div><b id="pW">--</b></div></div>
 <div class="card"><div class="lbl">STATE OF CHARGE</div>${hbar('bS','SoC')}</div>
 <div class="card"><div class="lbl">CURRENT HISTORY (mA)</div><canvas class="spark tall" id="pk"></canvas></div>`;
 $('#p3').innerHTML=`
 <div class="card"><canvas id="scope"></canvas>
  <div class="ctl">CH1<select id="ch1"></select>CH2<select id="ch2"><option value="-1">OFF</option></select></div>
  <div class="ctl">T/DIV<select id="tdiv"><option value="1">1s</option><option value="2">2s</option><option value="5">5s</option><option value="10" selected>10s</option><option value="30">30s</option><option value="60">1min</option><option value="300">5min</option><option value="900">15min</option><option value="3600">1h</option></select>
   <button id="bL">◀</button><button id="bR">▶</button><button id="bRun">STOP</button><button id="bCur">CUR×</button></div>
  <div id="meas"></div></div>`;
 $('#p4').innerHTML=`
 <div class="card"><div class="lbl">STATUS</div><div id="sysl" style="font-size:13px;line-height:1.8"></div></div>
 <div class="card"><div class="lbl">SD LOG</div><div id="sdi" style="font-size:13px;line-height:1.8">--</div>
  <div class="ctl"><a class="btn" href="/download" download>⬇ DOWNLOAD CSV</a><button id="bSync">⏱ SYNC CLOCK FROM PHONE</button></div></div>`;
 NAMES.forEach((n,i)=>{$('#ch1').add(new Option(n,i));$('#ch2').add(new Option(n,i))});
 $('#ch1').value=0;$('#ch2').value=-1;
 $('#tdiv').onchange=()=>{span=10*+$('#tdiv').value;needFetch=true};
 $('#bL').onclick=()=>{endE=(endE||nowE())-span/2;needFetch=true};
 $('#bR').onclick=()=>{if(endE!=null){endE+=span/2;if(endE>=nowE())endE=null;needFetch=true}};
 $('#bRun').onclick=()=>{endE=endE==null?nowE():null;needFetch=true};
 $('#bCur').onclick=()=>{curX=null};
 $('#ch1').onchange=$('#ch2').onchange=()=>{needFetch=true};
 $('#scope').addEventListener('pointerdown',e=>{const r=e.target.getBoundingClientRect();const x=(e.clientX-r.left-34)/(r.width-68);curX=(x>=0&&x<=1)?x:null});
 $('#bSync').onclick=async()=>{const e=Math.floor(Date.now()/1000-new Date().getTimezoneOffset()*60);await fetch('/settime?e='+e);haveAnchor=false;$('#bSync').textContent='✔ SYNCED'};
 document.querySelectorAll('#tabs button').forEach(b=>b.onclick=()=>{
  page=+b.dataset.p;document.querySelectorAll('#tabs button').forEach(x=>x.classList.toggle('on',x===b));
  document.querySelectorAll('.pg').forEach((s,i)=>s.classList.toggle('on',i===page));
  $('#pages').scrollTop=0;needFetch=true;if(page===4)sysInfo();render()});
}

// ---------- live ----------
async function live(){
 try{
  const d=await (await fetch('/live')).json();
  const np=performance.now();
  if(!haveAnchor||Math.abs(d.e-nowE())>2){anchorE=d.e;anchorP=np;haveAnchor=true}
  L=d;offline=false;
  LB.push({t:nowE(),v:d.v.slice()});if(LB.length>LBMAX)LB.shift();
  render();
 }catch(e){offline=true;alerts()}
 setTimeout(live,400);
}
function alerts(){
 const a=$('#alert');
 if(offline){a.style.display='block';a.className='';a.textContent='⚠ CONNECTION LOST';return}
 if(!L){a.style.display='none';return}
 let worst=0,txt='';
 cfg.gas.forEach((c,i)=>{const l=lvl(i);if(l>worst){worst=l;txt=c.n+' '+(l==2?'DANGER ':'WARNING ')+f(L.v[i],1)+' ppm'}});
 if(L.age<0||L.age>10){worst=Math.max(worst,1);if(!txt)txt='NANO NOT SENDING';}
 if(worst){a.style.display='block';a.className=worst==1?'w':'';a.textContent='⚠ '+txt}else a.style.display='none';
}
function clockTick(){
 if(!haveAnchor)return;const e=nowE();
 $('#sbt').textContent=fmtT(e).slice(0,5);
 if(page===0){$('#bigclk').textContent=fmtT(e);$('#bigdate').textContent=fmtD(e)}
}
function render(){
 if(!L)return;alerts();
 $('#sbb').textContent='🔋'+f(L.v[21],0)+'%';
 [rHome,rGas,rPower,()=>{},rSys][page]();
}
function rHome(){
 const v=L.v,C=314.16,soc=v[21],r=$('#rfg');
 r.style.strokeDasharray=C;r.style.strokeDashoffset=C*(1-(isN(soc)?clamp(soc/100):0));
 r.style.stroke=soc<20?'#ff4d4d':soc<50?'#ffb000':'#39ff88';
 $('#rtx').textContent=f(soc,0)+'%';$('#rst').textContent=stateTxt();
 $('#liqT').style.height=pct(v[13],0,50)+'%';$('#liqH').style.height=pct(v[14],0,100)+'%';
 $('#tT').textContent=f(v[13],1)+'°C';$('#tH').textContent=f(v[14],0)+'%';
 $('#tS').textContent='SCD40: '+f(v[17],1)+'°C · '+f(v[18],0)+'%';
 $('#bP').style.width=pct(v[15],950,1050)+'%';$('#bPv').textContent=f(v[15],1)+' hPa';
 $('#bC').style.width=pct(v[16],400,2000)+'%';$('#bCv').textContent=f(v[16],0)+' ppm';
 $('#bL').style.width=(isN(v[12])?clamp(Math.log10(1+v[12])/5)*100:0)+'%';$('#bLv').textContent=f(v[12],0)+' lx';
 $('#gmini').innerHTML=cfg.gas.map((c,i)=>`<span class="chip"><span class="dot ${c.cal?'l'+lvl(i):'off'}"></span>${c.n.split(' ')[1]||c.n} ${c.cal?f(v[i],1):f(v[6+i],2)+'V'}</span>`).join('');
 const led=(n,ok)=>`<span class="chip"><span class="dot ${ok?'':'l2'}"></span>${n}</span>`;
 $('#leds').innerHTML=led('NANO '+(L.age<0?'--':L.age+'s'),L.age>=0&&L.age<10)+led('RTC',L.rtc)+led('INA219',L.ina)+led('SD',L.sd);
}
function rGas(){
 const rows=LB.slice(-120);
 cfg.gas.forEach((c,i)=>{
  const ppm=L.v[i],vv=L.v[6+i],p=c.cal?pct(ppm,0,c.max):pct(vv,0,5),l=lvl(i);
  $('#gc'+i).style.width=(100-p)+'%';
  $('#gv'+i).textContent=c.cal?f(ppm,ppm<10?2:1)+' '+c.u:f(vv,2)+' V';
  $('#gr'+i).textContent='Rs '+f(L.rs[i],2)+' k · '+f(vv,3)+' V';
  $('#g'+i).className='card gas l'+l;
  spark($('#gk'+i),rows.map(r=>r.v[c.cal?i:6+i]),LC[l]);
 });
}
function rPower(){
 const v=L.v;
 $('#pV').textContent=f(v[19],2);$('#pI').textContent=f(v[20],0);$('#pW').textContent=f(v[19]*v[20],0);
 const st=stateTxt();$('#pst').textContent=st;$('#pst').style.color=st=='CHARGING'?'#39ff88':st=='DISCHARGING'?'#ffb000':'#6f9a88';
 $('#bS').style.width=pct(v[21],0,100)+'%';$('#bSv').textContent=f(v[21],0)+'%';
 spark($('#pk'),LB.slice(-150).map(r=>r.v[20]),'#38e1ff');
}
async function sysInfo(){
 try{const d=await (await fetch('/info')).json();
  $('#sdi').innerHTML=d.last?'From: '+fmtD(d.first)+' '+fmtT(d.first)+'<br>To: '+fmtD(d.last)+' '+fmtT(d.last)+'<br>Size: '+d.kb+' KB':'No data yet'}catch(e){}
}
function rSys(){
 const ok=b=>b?'<span style="color:#39ff88">OK</span>':'<span style="color:#ff4d4d">FAIL</span>';
 $('#sysl').innerHTML='Nano: '+(L.age<0?'<span style="color:#ff4d4d">no data</span>':L.age+'s ago')+' · packets '+L.n+'<br>RTC '+ok(L.rtc)+' · INA219 '+ok(L.ina)+'<br>SD '+ok(L.sd)+' '+L.sdm+'<br>Log interval: '+cfg.logms/1000+' s';
}

// ---------- current-flow arrow ----------
let aoff=0,alast=0;
function arrowDraw(ts){
 const cv=$('#arrow'),dpr=devicePixelRatio||1,w=cv.clientWidth,h=cv.clientHeight;if(!w||!L)return;
 if(cv.width!==Math.round(w*dpr)){cv.width=Math.round(w*dpr);cv.height=Math.round(h*dpr)}
 const g=cv.getContext('2d');g.setTransform(dpr,0,0,dpr,0,0);g.clearRect(0,0,w,h);
 const dt=Math.min(.05,(ts-alast)/1000);alast=ts;
 const I=L.v[20],a=isN(I)?Math.abs(I):0,idle=a<cfg.dead,dir=I>=0?1:-1;
 const k=Math.min(1,Math.log10(1+a)/Math.log10(2001));
 aoff=(aoff+dir*(idle?0:30+170*k)*dt)%40;
 const col=idle?'#4a6a5c':(dir>0?'#39ff88':'#ffb000'),cy=h/2,x0=62,x1=w-72;
 g.lineWidth=2;g.strokeStyle='#1c3a2c';g.strokeRect(6,cy-26,46,52);
 g.fillStyle='#9fe8c3';g.font='12px monospace';g.textAlign='center';g.fillText('SRC',29,cy+4);
 const bx=w-66,bw=52,bh=34;g.strokeStyle=col;g.strokeRect(bx,cy-bh/2,bw,bh);g.fillStyle=col;g.fillRect(bx+bw,cy-7,5,14);
 const s=isN(L.v[21])?clamp(L.v[21]/100):0;g.globalAlpha=.8;g.fillRect(bx+3,cy-bh/2+3,(bw-6)*s,bh-6);g.globalAlpha=1;
 g.strokeStyle=col;g.lineWidth=2+(idle?0:3*k);g.shadowColor=col;g.shadowBlur=idle?0:8;
 const sz=8+14*k;
 for(let x=x0-40+((aoff%40)+40)%40;x<x1;x+=40){
  const edge=Math.min(x-x0,x1-x)/30;g.globalAlpha=idle?.35:clamp(edge,0,1);
  const P=d=>x+dir*d;g.beginPath();g.moveTo(P(-8),cy-sz);g.lineTo(P(8),cy);g.lineTo(P(-8),cy+sz);g.stroke();
 }
 g.globalAlpha=1;g.shadowBlur=0;
 g.fillStyle=col;g.textAlign='center';g.fillText(isN(I)?(I>0?'+':'')+I.toFixed(0)+' mA':'--',(x0+x1)/2,h-6);
}

// ---------- scope (DSO) ----------
let span=100,endE=null,curX=null,needFetch=true,sd=[],sdBusy=false,lastMeas='';
async function dsoFetch(){
 if(sdBusy)return;sdBusy=true;
 try{
  const to=Math.floor(endE||nowE()),from=to-span;
  const r=await fetch('/hist?from='+from+'&to='+to+'&max=700');
  const out=[];
  if(r.ok){(await r.text()).split('\n').forEach(l=>{const a=l.split(',');if(a.length<23)return;out.push({t:+a[0],v:a.slice(1,23).map(Number)})})}
  sd=out;
 }catch(e){}
 sdBusy=false;
}
function scopeDraw(){
 const cv=$('#scope'),dpr=devicePixelRatio||1,w=cv.clientWidth,h=cv.clientHeight;if(!w||!haveAnchor)return;
 if(cv.width!==Math.round(w*dpr)){cv.width=Math.round(w*dpr);cv.height=Math.round(h*dpr)}
 const g=cv.getContext('2d');g.setTransform(dpr,0,0,dpr,0,0);
 g.fillStyle='#020d07';g.fillRect(0,0,w,h);
 const L0=34,R0=34,T0=6,B0=16,W=w-L0-R0,H=h-T0-B0;
 g.strokeStyle='rgba(57,255,136,.2)';g.lineWidth=1;
 for(let i=0;i<=10;i++){const x=L0+W*i/10;g.beginPath();g.moveTo(x,T0);g.lineTo(x,T0+H);g.stroke()}
 for(let j=0;j<=8;j++){const y=T0+H*j/8;g.beginPath();g.moveTo(L0,y);g.lineTo(L0+W,y);g.stroke()}
 const live=endE==null,tEnd=endE||nowE(),tS=tEnd-span;
 g.font='10px monospace';g.fillStyle='#7fbf9f';g.textAlign='left';g.fillText(fmtT(tS),L0,h-3);
 g.textAlign='center';g.fillText(fmtT(tS+span/2),L0+W/2,h-3);g.textAlign='right';g.fillText(fmtT(tEnd),L0+W,h-3);
 const ds=(live&&span<=120)?LB:sd;
 const chs=[+$('#ch1').value,+$('#ch2').value],cols=['#ffe600','#38e1ff'];
 let meas='';
 chs.forEach((c,k)=>{
  if(c<0)return;
  const pts=ds.filter(r=>r.t>=tS&&r.t<=tEnd&&isN(r.v[c]));
  if(!pts.length){meas+='CH'+(k+1)+' '+NAMES[c]+': no data\n';return}
  let mn=1e30,mx=-1e30,sum=0;pts.forEach(r=>{const y=r.v[c];if(y<mn)mn=y;if(y>mx)mx=y;sum+=y});
  let rg=mx-mn;if(rg<1e-6)rg=Math.max(1,Math.abs(mx)*.1);
  const lo=mn-rg*.1,hi=mx+rg*.1;
  g.strokeStyle=cols[k];g.lineWidth=1.8;g.shadowColor=cols[k];g.shadowBlur=6;g.beginPath();
  pts.forEach((r,i)=>{const x=L0+W*(r.t-tS)/span,y=T0+H*(1-(r.v[c]-lo)/(hi-lo));i?g.lineTo(x,y):g.moveTo(x,y)});
  g.stroke();g.shadowBlur=0;
  g.fillStyle=cols[k];g.textAlign=k?'left':'right';
  for(let j=0;j<=8;j+=4){const y=T0+H*j/8,v=hi-(hi-lo)*j/8;g.fillText(Math.abs(v)>=100?v.toFixed(0):v.toFixed(2),k?L0+W+2:L0-3,y+3)}
  meas+='CH'+(k+1)+' '+NAMES[c]+'  min '+mn.toFixed(2)+'  max '+mx.toFixed(2)+'  avg '+(sum/pts.length).toFixed(2)+'  ('+((hi-lo)/8).toPrecision(3)+'/div)\n';
  if(curX!=null){
   const tc=tS+curX*span;let best=pts[0];pts.forEach(r=>{if(Math.abs(r.t-tc)<Math.abs(best.t-tc))best=r});
   meas+='  ▸ cursor '+fmtT(best.t)+' = '+best.v[c].toFixed(2)+'\n';
  }
 });
 if(curX!=null){g.strokeStyle='rgba(255,255,255,.6)';g.setLineDash([4,4]);g.beginPath();g.moveTo(L0+W*curX,T0);g.lineTo(L0+W*curX,T0+H);g.stroke();g.setLineDash([])}
 meas=(live?'● LIVE':'■ HOLD')+'  '+span+'s window  '+(live&&span<=120?'(realtime)':'(SD log)')+'\n'+meas;
 if(meas!==lastMeas){$('#meas').textContent=meas;lastMeas=meas}
 $('#bRun').textContent=live?'STOP':'RUN';
}

function loop(ts){requestAnimationFrame(loop);if(page===3)scopeDraw();else if(page===2)arrowDraw(ts)}
setInterval(()=>{if(page!==3)return;
 if(needFetch||(endE==null&&span>120)){needFetch=false;if(!(endE==null&&span<=120))dsoFetch()}},2000);
setInterval(()=>{if(page===3&&needFetch&&!(endE==null&&span<=120)){needFetch=false;dsoFetch()}},300);

(async function init(){
 for(;;){try{cfg=await (await fetch('/cfg')).json();break}catch(e){await new Promise(r=>setTimeout(r,1000))}}
 build();live();setInterval(clockTick,250);requestAnimationFrame(loop);
})();
</script></body></html>
)rawliteral";

// ---------- setup / loop ----------
void setup() {
  Serial.begin(115200);
  Serial2.setRxBufferSize(1024);
  Serial2.begin(NANO_BAUD, SERIAL_8N1, RX2_PIN, TX2_PIN);
  delay(300);
  Serial.println("\n=== ESP32 Gas Dashboard ===");

  for (int i = 0; i < NV; i++) { val[i] = NAN; tgt[i] = NAN; }
  for (int i = 0; i < 6; i++) { vEma[i] = NAN; rsNow[i] = NAN; }
  for (int i = 0; i < 7; i++) envE[i] = NAN;

  Wire.begin(21, 22);
  rtcOk = rtc.begin();
  if (rtcOk && rtc.lostPower()) rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
  Serial.println(rtcOk ? "RTC: OK" : "RTC: NOT FOUND");

  inaOk = ina.begin();
  // ina.setCalibration_32V_1A();  // or _16V_400mA for better resolution on small currents
  Serial.println(inaOk ? "INA219: OK" : "INA219: NOT FOUND");

  initSD();
  Serial.println("SD: " + sdMsg);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting Wi-Fi");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) { delay(500); Serial.print("."); }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Open: http://"); Serial.println(WiFi.localIP());
  } else {
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASS);
    Serial.print("Hotspot "); Serial.print(AP_SSID); Serial.print("  open: http://"); Serial.println(WiFi.softAPIP());
  }
  WiFi.setSleep(false);

  server.on("/", []() { server.send_P(200, "text/html", PAGE); });
  server.on("/live", []() { server.send(200, "application/json", buildLive()); });
  server.on("/cfg", []() { server.send(200, "application/json", buildCfg()); });
  server.on("/hist", handleHist);
  server.on("/info", handleInfo);
  server.on("/settime", []() {
    if (rtcOk && server.hasArg("e")) {
      rtc.adjust(DateTime((uint32_t)strtoul(server.arg("e").c_str(), nullptr, 10)));
      server.send(200, "text/plain", "OK");
    } else server.send(400, "text/plain", "RTC not ready");
  });
  server.on("/download", []() {
    if (!sdOk) { server.send(404, "text/plain", "SD not ready"); return; }
    File f = SD.open(LOG_FILE);
    if (!f) { server.send(404, "text/plain", "No file"); return; }
    server.sendHeader("Content-Disposition", "attachment; filename=gaslog.csv");
    server.streamFile(f, "text/csv");
    f.close();
  });
  server.begin();
}

void loop() {
  readNano();
  server.handleClient();
  unsigned long m = millis();
  if (m - lastTick >= 100) { lastTick = m; tick(); }
}
