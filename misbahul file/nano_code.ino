#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <RTClib.h>
#include <Adafruit_INA219.h>

// ====== আপনার Wi-Fi ======
const char* WIFI_SSID = "YOUR_WIFI_NAME";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";
// Wi-Fi না পেলে ESP32 নিজেই এই হটস্পট বানাবে
const char* AP_SSID = "ESP32-Gas";
const char* AP_PASS = "12345678";

#define RX2_PIN 16
#define TX2_PIN 17
#define SD_CS   5
#define NANO_F  13          // Nano থেকে আসা মানের সংখ্যা
#define NS      15          // 13 + INA ভোল্ট + INA mA
#define HIST    120         // শেষ ১২০টি পয়েন্ট (১০ সেকেন্ড হলে ২০ মিনিট)

RTC_DS3231 rtc;
Adafruit_INA219 ina;
WebServer server(80);

bool rtcOk = false, inaOk = false, sdOk = false;
String sdMsg = "not tested";
float hist[NS][HIST];
String histT[HIST];
int head = 0, cnt = 0;
unsigned long lastRx = 0, totalRx = 0;
String lastLine = "";

String nowStr() {
  if (!rtcOk) return "--:--:--";
  DateTime n = rtc.now();
  char b[24];
  snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d",
           n.year(), n.month(), n.day(), n.hour(), n.minute(), n.second());
  return String(b);
}

void initSD() {
  sdOk = false;
  if (!SD.begin(SD_CS)) { sdMsg = "SD init failed"; return; }
  if (SD.cardType() == CARD_NONE) { sdMsg = "No card"; return; }
  if (!SD.exists("/datalog.csv")) {
    File f = SD.open("/datalog.csv", FILE_WRITE);
    if (f) {
      f.println("Time,MQ137_V,MQ136_V,MP4_V,MEMS_CH4_V,MEMS_H2S_V,MEMS_NH3_V,Lux,BME_T,BME_H,BME_P,CO2,SCD_T,SCD_H,INA_V,INA_mA");
      f.close();
    }
  }
  sdOk = true;
  sdMsg = "OK, " + String((unsigned long)(SD.cardSize() / (1024 * 1024))) + " MB";
}

// Nano-র লাইন পড়ে সংরক্ষণ
void handleNano() {
  while (Serial2.available()) {
    String line = Serial2.readStringUntil('\n');
    line.trim();
    if (!line.startsWith("D,")) continue;
    lastLine = line;

    float v[NS];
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

    for (int i = 0; i < 6; i++) v[i] = v[i] * 5.0 / 1023.0;   // raw -> ভোল্ট
    v[13] = inaOk ? ina.getBusVoltage_V() : 0;
    v[14] = inaOk ? ina.getCurrent_mA() : 0;

    String t = nowStr();
    for (int i = 0; i < NS; i++) hist[i][head] = v[i];
    histT[head] = t.length() > 10 ? t.substring(11) : t;
    head = (head + 1) % HIST;
    if (cnt < HIST) cnt++;
    lastRx = millis();
    totalRx++;

    if (sdOk) {
      File f = SD.open("/datalog.csv", FILE_APPEND);
      if (f) {
        f.print(t);
        for (int i = 0; i < NS; i++) { f.print(','); f.print(v[i], 2); }
        f.println();
        f.close();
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
  j += ",\"rtc_ok\":" + String(rtcOk ? "true" : "false");
  j += ",\"ina_ok\":" + String(inaOk ? "true" : "false");
  j += ",\"sd_ok\":" + String(sdOk ? "true" : "false");
  j += ",\"sd_msg\":\"" + sdMsg + "\"";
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
a{color:#2563eb}
</style></head><body>
<h2>Environment & Gas Monitor</h2>
<div class="top" id="top"></div>
<div class="grid" id="grid"></div>
<p style="text-align:center"><a href="/download">SD কার্ডের CSV ডাউনলোড</a></p>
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
async function load(){
 try{
  const d=await (await fetch('/data')).json();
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
 }catch(e){}
}
load();setInterval(load,3000);
window.addEventListener('resize',load);
</script></body></html>
)rawliteral";

void setup() {
  Serial.begin(115200);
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

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting Wi-Fi");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) { delay(500); Serial.print("."); }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Open in browser: http://"); Serial.println(WiFi.localIP());
  } else {
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASS);
    Serial.println("Hotspot started: " + String(AP_SSID));
    Serial.print("Open: http://"); Serial.println(WiFi.softAPIP());
  }

  server.on("/", []() { server.send_P(200, "text/html", PAGE); });
  server.on("/data", []() { server.send(200, "application/json", buildData()); });
  server.on("/download", []() {
    if (!sdOk) { server.send(404, "text/plain", "SD not ready"); return; }
    File f = SD.open("/datalog.csv");
    if (!f) { server.send(404, "text/plain", "No file"); return; }
    server.sendHeader("Content-Disposition", "attachment; filename=datalog.csv");
    server.streamFile(f, "text/csv");
    f.close();
  });
  server.begin();
}

void loop() {
  handleNano();
  server.handleClient();
}
