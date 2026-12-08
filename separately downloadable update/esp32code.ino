#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <time.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFiClientSecure.h>
#include <RTClib.h>
#include <Adafruit_INA219.h>

// ====== Wi-Fi ======
const char* WIFI_SSID = "Dhanshiri 3d floor-5G";
const char* WIFI_PASS = "error404";
const char* AP_SSID = "ESP32-Gas";
const char* AP_PASS = "12345678";
const long  GMT_OFFSET_SEC = 6 * 3600;   // বাংলাদেশ UTC+6 (NTP-র জন্য)

// ====== Google Drive আপলোড (Apps Script) ======
const char* GAS_URL = "https://script.google.com/macros/s/AKfycbxvqs7mq5R2OarJwsPjxefvKaEIZtHrRRvC-a-JlJoZrDq8lgbiAVLScjIZy10XVsff/exec";
const char* GAS_KEY = "CHANGE_ME_123";   // Apps Script-এর SECRET-এর সাথে একই
const unsigned long SYNC_MS = 10000UL;                 // dashboard-এর সাথে যোগাযোগের ব্যবধান
const unsigned long AUTO_UPLOAD_MS = 10UL * 60UL * 1000UL;  // লগ চলাকালীন প্রতি ১০ মিনিটে Drive-এ আপলোড

#define RX2_PIN 16
#define TX2_PIN 17
#define SD_CS   5
#define NANO_F  13
#define NS      15
#define HIST    120

RTC_DS3231 rtc;
Adafruit_INA219 ina;
WebServer server(80);

bool rtcOk = false, inaOk = false, sdOk = false;
String sdMsg = "not tested";
float hist[NS][HIST];
String histT[HIST];
int head = 0, cnt = 0;
unsigned long lastRx = 0, totalRx = 0;

// ---- লগিং সেশন ----
String curFile = "";          // খালি = লগ বন্ধ
unsigned long rowsLogged = 0;

Preferences prefs;
long lastSeq = 0;             // সর্বশেষ চালানো cloud command
String lastRes = "";
unsigned long lastSync = 0, lastUpload = 0, lastWifiTry = 0;
float lastV[NS];
float lastRaw[6];
bool haveData = false;
String uploadToDrive(const String& nm);

const char CSV_HEADER[] =
  "Time,"
  "MQ137_raw,MQ137_V,MQ136_raw,MQ136_V,MP4_raw,MP4_V,"
  "MEMS_CH4_raw,MEMS_CH4_V,MEMS_H2S_raw,MEMS_H2S_V,MEMS_NH3_raw,MEMS_NH3_V,"
  "Lux,BME_T,BME_H,BME_P,CO2,SCD_T,SCD_H,INA_V,INA_mA";

String nowStr() {
  if (!rtcOk) return "--:--:--";
  DateTime n = rtc.now();
  char b[24];
  snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d",
           n.year(), n.month(), n.day(), n.hour(), n.minute(), n.second());
  return String(b);
}

// ফাইলের নাম: শুধু অক্ষর/সংখ্যা/_/-
String cleanName(String s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (isalnum((unsigned char)c) || c == '_' || c == '-') o += c;
    else if (c == ' ') o += '_';
  }
  if (o.length() > 20) o = o.substring(0, 20);
  return o;
}

void initSD() {
  sdOk = false;
  if (!SD.begin(SD_CS)) { sdMsg = "SD init failed"; return; }
  if (SD.cardType() == CARD_NONE) { sdMsg = "No card"; return; }
  sdOk = true;
  sdMsg = "OK, " + String((unsigned long)(SD.cardSize() / (1024 * 1024))) + " MB";
}

void ntpSync() {
  if (!rtcOk || WiFi.status() != WL_CONNECTED) return;
  configTime(GMT_OFFSET_SEC, 0, "pool.ntp.org", "time.google.com");
  struct tm tm;
  if (getLocalTime(&tm, 5000)) {
    rtc.adjust(DateTime(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                        tm.tm_hour, tm.tm_min, tm.tm_sec));
    Serial.println("RTC synced from NTP");
  } else {
    Serial.println("NTP failed (no internet?)");
  }
}

// ব্রাউজারের local epoch দিয়ে RTC সেট
bool setRtcFromArg(const String& e) {
  if (!rtcOk || e.length() == 0) return false;
  uint32_t t = strtoul(e.c_str(), NULL, 10);
  if (t < 1700000000UL) return false;        // অস্বাভাবিক মান বাদ
  rtc.adjust(DateTime(t));
  return true;
}

void handleNano() {
  while (Serial2.available()) {
    String line = Serial2.readStringUntil('\n');
    line.trim();
    if (!line.startsWith("D,")) continue;

    float v[NS];
    float raw[6];
    String s = line.substring(2);
    int n = 0, st = 0;
    while (n < NANO_F) {
      int c = s.indexOf(',', st);
      String p = (c < 0) ? s.substring(st) : s.substring(st, c);
      v[n++] = p.toFloat();
      if (c < 0) break;
      st = c + 1;
    }
    if (n < NANO_F) { Serial.println("Incomplete line skipped"); continue; }

    for (int i = 0; i < 6; i++) { raw[i] = v[i]; v[i] = v[i] * 5.0 / 1023.0; }
    v[13] = inaOk ? ina.getBusVoltage_V() : 0;
    v[14] = inaOk ? ina.getCurrent_mA() : 0;

    for (int i = 0; i < NS; i++) lastV[i] = v[i];
    for (int i = 0; i < 6; i++) lastRaw[i] = raw[i];
    haveData = true;

    String t = nowStr();
    for (int i = 0; i < NS; i++) hist[i][head] = v[i];
    histT[head] = t.length() > 10 ? t.substring(11) : t;
    head = (head + 1) % HIST;
    if (cnt < HIST) cnt++;
    lastRx = millis();
    totalRx++;

    if (sdOk && curFile.length()) {
      File f = SD.open(curFile, FILE_APPEND);
      if (f) {
        f.print(t);
        for (int i = 0; i < 6; i++) {            // প্রতিটি analog: raw, volt
          f.print(','); f.print((int)raw[i]);
          f.print(','); f.print(v[i], 3);
        }
        for (int i = 6; i < NS; i++) { f.print(','); f.print(v[i], 2); }
        f.println();
        f.close();
        rowsLogged++;
      }
    }
    Serial.println("Nano data received: " + t);
  }
}

String buildData() {
  String j;
  j.reserve(14000);
  j = "{\"t\":[";
  int old = (head - cnt + HIST) % HIST;
  for (int k = 0; k < cnt; k++) {
    if (k) j += ',';
    j += '"' + histT[(old + k) % HIST] + '"';
  }
  j += "],\"s\":[";
  for (int s = 0; s < NS; s++) {
    if (s) j += ',';
    j += '[';
    for (int k = 0; k < cnt; k++) {
      if (k) j += ',';
      j += String(hist[s][(old + k) % HIST], 2);
    }
    j += ']';
  }
  j += "],\"rtc\":\"" + nowStr() + "\"";
  j += ",\"rtc_epoch\":" + String(rtcOk ? (unsigned long)rtc.now().unixtime() : 0UL);
  j += ",\"rtc_ok\":" + String(rtcOk ? "true" : "false");
  j += ",\"ina_ok\":" + String(inaOk ? "true" : "false");
  j += ",\"sd_ok\":" + String(sdOk ? "true" : "false");
  j += ",\"sd_msg\":\"" + sdMsg + "\"";
  j += ",\"log\":\"" + curFile + "\"";
  j += ",\"rows\":" + String(rowsLogged);
  j += ",\"age\":" + String(totalRx ? (long)((millis() - lastRx) / 1000) : -1);
  j += ",\"n\":" + String(totalRx);
  j += "}";
  return j;
}

const char PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Gas Monitor</title>
<style>
body{font-family:Arial,sans-serif;background:#f2f4f7;margin:0;padding:12px;color:#222}
h2{text-align:center;margin:6px 0}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(320px,1fr));gap:12px;max-width:1200px;margin:auto}
.card{background:#fff;border-radius:10px;padding:12px;box-shadow:0 1px 4px #0003}
.card h3{margin:0 0 6px;font-size:15px}
canvas{width:100%;height:220px;display:block}
.leg span{display:inline-block;margin:4px 10px 0 0;font-size:12px}
.leg i{display:inline-block;width:10px;height:10px;border-radius:2px;margin-right:4px}
.ok{color:#0a8f3c;font-weight:bold}.bad{color:#d62828;font-weight:bold}
.top{max-width:1200px;margin:0 auto 12px;display:flex;flex-wrap:wrap;gap:10px;justify-content:center}
.pill{background:#fff;border-radius:20px;padding:6px 14px;box-shadow:0 1px 3px #0003;font-size:14px}
.ctl{max-width:1200px;margin:0 auto 12px}
.ctl input{padding:8px;font-size:15px;border:1px solid #bbb;border-radius:6px;width:200px}
button{padding:8px 14px;font-size:14px;border:0;border-radius:6px;color:#fff;background:#2563eb;cursor:pointer;margin:2px}
button.g{background:#0a8f3c}button.r{background:#d62828}button.s{background:#666}
table{border-collapse:collapse;width:100%;margin-top:8px;font-size:14px}
td,th{border-bottom:1px solid #eee;padding:6px;text-align:left}
a{color:#2563eb}
</style></head><body>
<h2>Environment & Gas Monitor</h2>
<div class="top" id="top"></div>

<div class="ctl card">
 <h3>ডেটা লগিং</h3>
 <input id="nm" placeholder="ফাইলের নাম/লেবেল (যেমন clean_air_1)">
 <button class="g" onclick="startLog()">▶ Start</button>
 <button class="r" onclick="stopLog()">■ Stop</button>
 <button class="s" onclick="syncTime()">🕒 সময় সিঙ্ক</button>
 <div id="logst" style="margin-top:8px;font-size:14px"></div>
 <div id="msg" style="margin-top:4px;font-size:13px;color:#666"></div>
 <table><thead><tr><th>ফাইল</th><th>সাইজ</th><th></th></tr></thead><tbody id="files"></tbody></table>
</div>

<div class="grid" id="grid"></div>
<script>
const COL=['#e6194b','#3cb44b','#4363d8','#f58231','#911eb4','#008080'];
const CH=[
 {t:'Gas sensors (Volt)',idx:[0,1,2,3,4,5],n:['MQ137','MQ136','MP4','MEMS CH4','MEMS H2S','MEMS NH3']},
 {t:'CO2 (ppm) - SCD40',idx:[10],n:['CO2']},
 {t:'Temperature (°C)',idx:[7,11],n:['BME280','SCD40']},
 {t:'Humidity (%)',idx:[8,12],n:['BME280','SCD40']},
 {t:'Pressure (hPa)',idx:[9],n:['BME280']},
 {t:'Light (lux)',idx:[6],n:['BH1750']},
 {t:'INA219 Voltage (V)',idx:[13],n:['Voltage']},
 {t:'INA219 Current (mA)',idx:[14],n:['Current']}
];
const grid=document.getElementById('grid');
CH.forEach((c,i)=>{
 const d=document.createElement('div');d.className='card';
 d.innerHTML='<h3>'+c.t+'</h3><canvas id="c'+i+'"></canvas><div class="leg" id="l'+i+'"></div>';
 grid.appendChild(d);
});
function localEpoch(){return Math.floor(Date.now()/1000-new Date().getTimezoneOffset()*60);}
async function api(u){try{return await (await fetch(u)).text();}catch(e){return 'সংযোগ ব্যর্থ';}}
function msg(t){document.getElementById('msg').textContent=t;}
async function syncTime(){msg(await api('/settime?e='+localEpoch()));load();}
async function startLog(){
 const n=document.getElementById('nm').value;
 msg(await api('/start?name='+encodeURIComponent(n)+'&e='+localEpoch()));
 loadFiles();load();
}
async function stopLog(){msg(await api('/stop'));loadFiles();load();}
async function upFile(f){msg('আপলোড হচ্ছে, অপেক্ষা করুন...');msg(await api('/upload?f='+encodeURIComponent(f)));}
async function delFile(f){
 if(!confirm(f+' মুছে ফেলবেন?'))return;
 msg(await api('/del?f='+encodeURIComponent(f)));loadFiles();
}
async function loadFiles(){
 try{
  const l=await (await fetch('/files')).json();
  document.getElementById('files').innerHTML=l.map(f=>
   '<tr><td><a href="/dl?f='+encodeURIComponent(f.n)+'">'+f.n+'</a></td><td>'+(f.s/1024).toFixed(1)+' KB</td>'+
   '<td><button onclick="upFile(\''+f.n+'\')">☁ Drive</button><button class="r" onclick="delFile(\''+f.n+'\')">মুছুন</button></td></tr>').join('')
   ||'<tr><td colspan="3">কোনো ফাইল নেই</td></tr>';
 }catch(e){}
}
function draw(id,t,ser,names){
 const cv=document.getElementById(id),dpr=window.devicePixelRatio||1;
 const w=cv.clientWidth,h=cv.clientHeight;
 cv.width=w*dpr;cv.height=h*dpr;
 const g=cv.getContext('2d');g.scale(dpr,dpr);g.clearRect(0,0,w,h);
 let mn=1e18,mx=-1e18;
 ser.forEach(s=>s.forEach(v=>{if(v<mn)mn=v;if(v>mx)mx=v;}));
 g.font='11px Arial';g.fillStyle='#666';
 if(mn>mx){g.fillText('অপেক্ষা করছি...',10,20);return;}
 if(mn===mx){mn-=1;mx+=1;}
 const p=(mx-mn)*0.1;mn-=p;mx+=p;
 const L=46,R=8,T=8,B=20,W=w-L-R,H=h-T-B;
 g.strokeStyle='#e5e5e5';g.lineWidth=1;
 for(let i=0;i<=4;i++){
  const y=T+H*i/4;
  g.beginPath();g.moveTo(L,y);g.lineTo(w-R,y);g.stroke();
  g.fillText((mx-(mx-mn)*i/4).toFixed(mx-mn<10?2:0),2,y+4);
 }
 const n=t.length;
 if(n>0){g.fillText(t[0],L,h-4);const e=t[n-1];g.fillText(e,w-R-g.measureText(e).width,h-4);}
 ser.forEach((s,k)=>{
  g.strokeStyle=COL[k%COL.length];g.lineWidth=2;g.beginPath();
  s.forEach((v,i)=>{
   const x=L+(n>1?W*i/(n-1):W/2),y=T+H*(1-(v-mn)/(mx-mn));
   i?g.lineTo(x,y):g.moveTo(x,y);
  });
  g.stroke();
 });
}
function st(ok){return ok?'<span class="ok">OK</span>':'<span class="bad">FAIL</span>';}
let autoDone=false;
async function load(){
 try{
  const d=await (await fetch('/data')).json();
  // পেজ খুললে RTC ৩ সেকেন্ডের বেশি ভুল হলে একবার নিজে থেকে সিঙ্ক
  if(!autoDone&&d.rtc_ok){
   autoDone=true;
   if(Math.abs(d.rtc_epoch-localEpoch())>3){await api('/settime?e='+localEpoch());msg('RTC স্বয়ংক্রিয়ভাবে সিঙ্ক হয়েছে');return load();}
  }
  CH.forEach((c,i)=>{
   const ser=c.idx.map(x=>d.s[x]);
   draw('c'+i,d.t,ser,c.n);
   const last=ser.map((s,k)=>'<span><i style="background:'+COL[k]+'"></i>'+c.n[k]+': <b>'+(s.length?s[s.length-1]:'-')+'</b></span>').join('');
   document.getElementById('l'+i).innerHTML=last;
  });
  const nano=d.age<0?'<span class="bad">কোনো ডেটা আসেনি</span>':(d.age>30?'<span class="bad">'+d.age+' সে. আগে</span>':'<span class="ok">চালু ('+d.age+' সে. আগে)</span>');
  document.getElementById('top').innerHTML=
   '<div class="pill">Nano: '+nano+'</div>'+
   '<div class="pill">RTC '+st(d.rtc_ok)+' '+d.rtc+'</div>'+
   '<div class="pill">INA219 '+st(d.ina_ok)+'</div>'+
   '<div class="pill">SD '+st(d.sd_ok)+' '+d.sd_msg+'</div>'+
   '<div class="pill">মোট রিডিং: '+d.n+'</div>';
  document.getElementById('logst').innerHTML=d.log?
   '<span class="ok">● লগ চলছে:</span> '+d.log+' ('+d.rows+' সারি)':
   '<span class="bad">● লগ বন্ধ</span>';
 }catch(e){}
}
load();loadFiles();setInterval(load,3000);
window.addEventListener('resize',load);
</script></body></html>
)rawliteral";

// ---------- HTTP handlers ----------
bool validCsvName(const String& f) {
  return f.length() > 4 && f.endsWith(".csv") && f.indexOf('/') < 0 && f.indexOf("..") < 0;
}

void hSetTime() {
  server.send(200, "text/plain", setRtcFromArg(server.arg("e")) ? "সময় সেট হয়েছে: " + nowStr() : "সময় সেট ব্যর্থ");
}

String startLog(String rawName) {
  if (!sdOk) return "SD card not ready";
  if (!rtcOk) return "RTC not found";
  String base = cleanName(rawName);
  if (base.length() == 0) base = "log";
  String path = "/" + base + ".csv";
  int k = 2;
  while (SD.exists(path)) { path = "/" + base + "_" + String(k++) + ".csv"; }
  File f = SD.open(path, FILE_WRITE);
  if (!f) return "File create failed";
  f.println(CSV_HEADER);
  f.close();
  curFile = path;
  rowsLogged = 0;
  lastUpload = millis();
  prefs.putString("logf", curFile);
  return "Started " + path;
}

String stopLog() {
  String old = curFile;
  if (!old.length()) return "Already stopped";
  curFile = "";
  prefs.putString("logf", "");
  return "Stopped " + old + " | " + uploadToDrive(old.substring(1));
}

void hStart() {
  setRtcFromArg(server.arg("e"));                 // শুরুর সময় ব্রাউজার থেকে সিঙ্ক
  server.send(200, "text/plain", startLog(server.arg("name")));
}

void hStop() {
  server.send(200, "text/plain", stopLog());
}

void hFiles() {
  String j = "[";
  if (sdOk) {
    File root = SD.open("/");
    File f = root.openNextFile();
    bool first = true;
    while (f) {
      String nm = String(f.name());
      if (nm.startsWith("/")) nm = nm.substring(1);
      if (!f.isDirectory() && nm.endsWith(".csv") && !nm.startsWith(".")) {
        if (!first) j += ',';
        first = false;
        j += "{\"n\":\"" + nm + "\",\"s\":" + String((unsigned long)f.size()) + "}";
      }
      f = root.openNextFile();
    }
    root.close();
  }
  j += "]";
  server.send(200, "application/json", j);
}

void hDownload() {
  String nm = server.arg("f");
  if (!sdOk || !validCsvName(nm)) { server.send(404, "text/plain", "Bad request"); return; }
  File f = SD.open("/" + nm);
  if (!f) { server.send(404, "text/plain", "No file"); return; }
  server.sendHeader("Content-Disposition", "attachment; filename=" + nm);
  server.streamFile(f, "text/csv");
  f.close();
}

void hDelete() {
  String nm = server.arg("f");
  if (!sdOk || !validCsvName(nm)) { server.send(200, "text/plain", "Bad request"); return; }
  if (("/" + nm) == curFile) { server.send(200, "text/plain", "চলমান ফাইল মোছা যাবে না, আগে Stop করুন"); return; }
  server.send(200, "text/plain", SD.remove("/" + nm) ? nm + " মুছে গেছে" : "মোছা ব্যর্থ");
}

String uploadToDrive(const String& nm) {
  if (WiFi.status() != WL_CONNECTED) return "Wi-Fi/internet নেই (hotspot mode-এ আপলোড হবে না)";
  File f = SD.open("/" + nm);
  if (!f) return "ফাইল পাওয়া যায়নি";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);  // Apps Script 302 দেয়; তার আগেই কাজ হয়ে যায়
  http.setTimeout(30000);
  String url = String(GAS_URL) + "?key=" + GAS_KEY + "&name=" + nm;
  if (!http.begin(client, url)) { f.close(); return "সংযোগ শুরু ব্যর্থ"; }
  http.addHeader("Content-Type", "text/csv");
  int code = http.sendRequest("POST", &f, f.size());
  http.end();
  f.close();
  if (code == 200 || code == 302) return nm + " Drive-এ আপলোড হয়েছে";
  return "আপলোড ব্যর্থ, code " + String(code);
}

void hUpload() {
  String nm = server.arg("f");
  if (!sdOk || !validCsvName(nm)) { server.send(200, "text/plain", "Bad request"); return; }
  server.send(200, "text/plain", uploadToDrive(nm));
}

String urlEncode(const String& s) {
  String o;
  char buf[4];
  for (size_t i = 0; i < s.length(); i++) {
    unsigned char c = s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '/') o += (char)c;
    else { snprintf(buf, sizeof(buf), "%%%02X", c); o += buf; }
  }
  return o;
}

// উত্তরের ফরম্যাট: seq|action|name|serverLocalEpoch
void applyCloud(const String& b) {
  int p1 = b.indexOf('|'), p2 = b.indexOf('|', p1 + 1), p3 = b.indexOf('|', p2 + 1);
  if (p1 < 0 || p2 < 0 || p3 < 0) { Serial.println("Cloud: bad reply: " + b.substring(0, 60)); return; }
  long seq = b.substring(0, p1).toInt();
  String act = b.substring(p1 + 1, p2);
  String name = b.substring(p2 + 1, p3);
  uint32_t ep = strtoul(b.substring(p3 + 1).c_str(), NULL, 10);

  if (rtcOk && ep > 1700000000UL) {               // RTC অটো-সিঙ্ক
    long diff = (long)ep - (long)rtc.now().unixtime();
    if (abs(diff) > 5) { rtc.adjust(DateTime(ep)); Serial.println("RTC synced from cloud"); }
  }

  if (seq > 0 && seq != lastSeq) {
    lastSeq = seq;
    prefs.putLong("seq", seq);
    if (act == "start") lastRes = startLog(name);
    else if (act == "stop") lastRes = stopLog();
    else if (act == "upload") {
      String f = name.length() ? name + ".csv" : (curFile.length() ? curFile.substring(1) : "");
      lastRes = f.length() ? uploadToDrive(f) : "No file to upload";
    } else lastRes = "Unknown command";
    Serial.println("Cloud cmd #" + String(seq) + " " + act + ": " + lastRes);
  }
}

void cloudSync() {
  if (WiFi.status() != WL_CONNECTED) return;
  String u = String(GAS_URL) + "?a=sync&key=" + GAS_KEY;
  u += "&ack=" + String(lastSeq);
  u += "&ep=" + String(rtcOk ? (unsigned long)rtc.now().unixtime() : 0UL);
  u += "&log=" + (curFile.length() ? curFile.substring(1) : String(""));
  u += "&rows=" + String(rowsLogged);
  u += "&age=" + String(totalRx ? (long)((millis() - lastRx) / 1000) : -1);
  u += "&res=" + urlEncode(lastRes);
  if (haveData) {
    u += "&d=";
    for (int i = 0; i < NS; i++) { if (i) u += ','; u += String(lastV[i], 2); }
    u += "&r=";
    for (int i = 0; i < 6; i++) { if (i) u += ','; u += String((int)lastRaw[i]); }
  }
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.setTimeout(15000);
  if (!http.begin(client, u)) return;
  int code = http.GET();
  if (code == 200) {
    String body = http.getString();
    body.trim();
    applyCloud(body);
  } else {
    Serial.println("Cloud sync HTTP " + String(code));
  }
  http.end();
}

void setup() {
  Serial.begin(115200);
  Serial2.setRxBufferSize(1024);   // cloud sync-এর সময় Nano-র লাইন হারাবে না
  Serial2.begin(9600, SERIAL_8N1, RX2_PIN, TX2_PIN);
  Serial2.setTimeout(200);
  delay(500);
  Serial.println("\n=== ESP32 Gas Monitor ===");

  Wire.begin(21, 22);

  rtcOk = rtc.begin();
  if (rtcOk && rtc.lostPower()) rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
  Serial.println(rtcOk ? "RTC: OK" : "RTC: NOT FOUND");

  inaOk = ina.begin();
  Serial.println(inaOk ? "INA219: OK" : "INA219: NOT FOUND");

  initSD();
  Serial.println("SD: " + sdMsg);

  prefs.begin("gas", false);
  lastSeq = prefs.getLong("seq", 0);
  String lf = prefs.getString("logf", "");     // বিদ্যুৎ গিয়ে ফিরলে আগের ফাইলেই লগ চালু
  if (sdOk && lf.length() && SD.exists(lf)) { curFile = lf; Serial.println("Resumed logging: " + lf); }

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting Wi-Fi");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) { delay(500); Serial.print("."); }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Open in browser: http://"); Serial.println(WiFi.localIP());
    ntpSync();                       // ইন্টারনেট থাকলে RTC অটো সিঙ্ক
  } else {
    WiFi.mode(WIFI_AP_STA);          // hotspot চালু থাকবে, পাশাপাশি router খুঁজতে থাকবে
    WiFi.softAP(AP_SSID, AP_PASS);
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    Serial.println("Hotspot started: " + String(AP_SSID));
    Serial.print("Open: http://"); Serial.println(WiFi.softAPIP());
  }

  server.on("/", []() { server.send_P(200, "text/html", PAGE); });
  server.on("/data", []() { server.send(200, "application/json", buildData()); });
  server.on("/settime", hSetTime);
  server.on("/start", hStart);
  server.on("/stop", hStop);
  server.on("/files", hFiles);
  server.on("/dl", hDownload);
  server.on("/del", hDelete);
  server.on("/upload", hUpload);
  server.begin();
}

void loop() {
  handleNano();
  server.handleClient();

  if (WiFi.status() != WL_CONNECTED && millis() - lastWifiTry > 60000UL) {   // Wi-Fi গেলে আবার চেষ্টা
    lastWifiTry = millis();
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  }
  if (millis() - lastSync >= SYNC_MS) { lastSync = millis(); cloudSync(); }
  if (curFile.length() && WiFi.status() == WL_CONNECTED && millis() - lastUpload >= AUTO_UPLOAD_MS) {
    lastUpload = millis();
    Serial.println("Auto upload: " + uploadToDrive(curFile.substring(1)));
  }
}
