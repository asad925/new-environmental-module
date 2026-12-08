// ===== ESP32 Gas Logger: remote dashboard + Drive upload (Google Apps Script) =====
const SECRET = "CHANGE_ME_123";        // ESP32-র GAS_KEY-র সাথে হুবহু এক; এটাই dashboard-এর পাসওয়ার্ড
const FOLDER_NAME = "ESP32_GasLogs";   // Drive-এ এই নামের folder হবে
const TZ_OFFSET_SEC = 6 * 3600;        // বাংলাদেশ UTC+6

function P_() { return PropertiesService.getScriptProperties(); }
function out_(s) { return ContentService.createTextOutput(s); }
function auth_(key) { if (key !== SECRET) throw new Error("ভুল পাসওয়ার্ড"); }

function getFolder_() {
  var it = DriveApp.getFoldersByName(FOLDER_NAME);
  return it.hasNext() ? it.next() : DriveApp.createFolder(FOLDER_NAME);
}
function getCmd_() {
  var s = P_().getProperty("cmd");
  return s ? JSON.parse(s) : { seq: 0, act: "none", name: "" };
}

// ---------- ESP32 <-> script ----------
function doGet(e) {
  var p = (e && e.parameter) || {};
  if (p.a === "sync") return sync_(p);
  return HtmlService.createHtmlOutput(PAGE)
    .setTitle("Gas Logger")
    .addMetaTag("viewport", "width=device-width, initial-scale=1");
}

function sync_(p) {
  if (p.key !== SECRET) return out_("unauthorized");
  var st = {
    ep: Number(p.ep) || 0, log: p.log || "", rows: Number(p.rows) || 0,
    age: Number(p.age), d: (p.d || "").split(","), r: (p.r || "").split(","),
    ack: Number(p.ack) || 0, res: p.res || "", seen: Date.now()
  };
  P_().setProperty("status", JSON.stringify(st));
  var c = getCmd_();
  var now = Math.floor(Date.now() / 1000) + TZ_OFFSET_SEC;   // ESP32 RTC এটা দিয়ে নিজে সিঙ্ক হয়
  return out_(c.seq + "|" + c.act + "|" + c.name + "|" + now);
}

// CSV upload (ESP32 POST)
function doPost(e) {
  try {
    if (!e.parameter || e.parameter.key !== SECRET) return out_("unauthorized");
    var name = (e.parameter.name || "log.csv").replace(/[^\w.\-]/g, "_");
    var csv = e.postData.contents;
    var folder = getFolder_();
    var it = folder.getFilesByName(name);
    if (it.hasNext()) it.next().setContent(csv);
    else folder.createFile(name, csv, MimeType.CSV);
    return out_("ok");
  } catch (err) { return out_("error: " + err); }
}

// ---------- Dashboard API (google.script.run) ----------
function apiState(key) {
  auth_(key);
  var f = [], it = getFolder_().getFiles();
  while (it.hasNext()) {
    var x = it.next();
    f.push({ n: x.getName(), s: x.getSize(), u: x.getUrl(), m: x.getLastUpdated().getTime() });
  }
  f.sort(function (a, b) { return b.m - a.m; });
  return {
    status: JSON.parse(P_().getProperty("status") || "null"),
    cmd: getCmd_(), now: Date.now(), files: f.slice(0, 50)
  };
}

function apiCmd(key, act, name) {
  auth_(key);
  if (["start", "stop", "upload"].indexOf(act) < 0) throw new Error("bad action");
  var c = getCmd_();
  var cmd = { seq: c.seq + 1, act: act, name: String(name || "").replace(/[^\w\-]/g, "").slice(0, 20) };
  P_().setProperty("cmd", JSON.stringify(cmd));
  return cmd;
}

const PAGE = '<!DOCTYPE html><html><head><meta charset="utf-8">' +
'<style>' +
'body{font-family:Arial,sans-serif;background:#f2f4f7;margin:0;padding:12px;color:#222}' +
'.w{max-width:900px;margin:auto}.card{background:#fff;border-radius:10px;padding:12px;margin-bottom:12px;box-shadow:0 1px 4px #0003}' +
'h2{text-align:center}h3{margin:0 0 8px;font-size:15px}' +
'input{padding:8px;font-size:15px;border:1px solid #bbb;border-radius:6px}' +
'button{padding:8px 14px;font-size:14px;border:0;border-radius:6px;color:#fff;background:#2563eb;cursor:pointer;margin:2px}' +
'.g{background:#0a8f3c}.r{background:#d62828}.s{background:#666}' +
'.ok{color:#0a8f3c;font-weight:bold}.bad{color:#d62828;font-weight:bold}' +
'.vals{display:grid;grid-template-columns:repeat(auto-fit,minmax(130px,1fr));gap:8px}' +
'.v{background:#f6f8fa;border-radius:8px;padding:8px;font-size:12px}.v b{display:block;font-size:17px;margin-top:2px}' +
'table{border-collapse:collapse;width:100%;font-size:14px}td,th{border-bottom:1px solid #eee;padding:6px;text-align:left}' +
'</style></head><body><div class="w"><h2>Gas Logger (Remote)</h2>' +
'<div class="card" id="login"><h3>পাসওয়ার্ড</h3><input id="pw" type="password" placeholder="SECRET"> ' +
'<button onclick="go()">ঢুকুন</button><span id="lerr" class="bad"></span></div>' +
'<div id="main" style="display:none">' +
'<div class="card"><h3>ডিভাইস</h3><div id="dev"></div></div>' +
'<div class="card"><h3>নিয়ন্ত্রণ</h3>' +
'<input id="nm" placeholder="ফাইলের নাম (যেমন clean_air_1)"> ' +
'<button class="g" onclick="cmd(\'start\')">▶ Start</button>' +
'<button class="r" onclick="cmd(\'stop\')">■ Stop</button>' +
'<button class="s" onclick="cmd(\'upload\')">☁ এখনই আপলোড</button>' +
'<div id="cst" style="margin-top:8px;font-size:13px;color:#555"></div></div>' +
'<div class="card"><h3>সর্বশেষ রিডিং</h3><div class="vals" id="vals"></div></div>' +
'<div class="card"><h3>Drive-এর ফাইল</h3><table><thead><tr><th>ফাইল</th><th>সাইজ</th><th>সর্বশেষ আপডেট</th></tr></thead><tbody id="files"></tbody></table></div>' +
'</div></div>' +
'<script>' +
'var KEY="",T=null;' +
'var NAMES=["MQ137 (V)","MQ136 (V)","MP4 (V)","MEMS CH4 (V)","MEMS H2S (V)","MEMS NH3 (V)","Lux","BME Temp °C","BME Hum %","BME hPa","CO2 ppm","SCD Temp °C","SCD Hum %","INA V","INA mA"];' +
'function call(fn,args,ok){var r=google.script.run.withSuccessHandler(ok).withFailureHandler(function(e){document.getElementById("lerr").textContent=" "+(e.message||e);});r[fn].apply(r,args);}' +
'function go(){KEY=document.getElementById("pw").value;refresh(true);}' +
'function dt(ep){return new Date(ep*1000).toISOString().replace("T"," ").slice(0,19);}' +
'function ago(ms){var s=Math.round(ms/1000);return s<90?s+" সে.":Math.round(s/60)+" মি.";}' +
'function refresh(first){call("apiState",[KEY],function(d){' +
' document.getElementById("login").style.display="none";document.getElementById("main").style.display="block";' +
' var st=d.status,dev="";' +
' if(!st){dev="<span class=bad>ESP32 থেকে এখনো কিছু আসেনি</span>";}else{' +
'  var off=d.now-st.seen,on=off<40000;' +
'  dev=(on?"<span class=ok>● অনলাইন</span>":"<span class=bad>● অফলাইন</span>")+" (শেষ যোগাযোগ "+ago(off)+" আগে)<br>ডিভাইসের সময়: "+dt(st.ep)+"<br>"+' +
'  (st.log?"<span class=ok>লগ চলছে:</span> "+st.log+" ("+st.rows+" সারি)":"<span class=bad>লগ বন্ধ</span>")+"<br>Nano শেষ ডেটা: "+(st.age<0?"কিছু আসেনি":st.age+" সে. আগে");' +
'  var h="";for(var i=0;i<NAMES.length;i++){var v=st.d[i];if(v===undefined||v==="")continue;' +
'   h+="<div class=v>"+NAMES[i]+"<b>"+v+"</b>"+(i<6&&st.r[i]?"raw "+st.r[i]:"")+"</div>";}' +
'  document.getElementById("vals").innerHTML=h||"ডেটা নেই";' +
'  var c=d.cmd,cs="";' +
'  if(c.seq>0){cs=(st.ack===c.seq)?"শেষ কমান্ড #"+c.seq+" ("+c.act+") সম্পন্ন: "+st.res:"কমান্ড #"+c.seq+" ("+c.act+") পাঠানো হয়েছে, ESP32-র জন্য অপেক্ষা (১০ সে. পর্যন্ত লাগতে পারে)...";}' +
'  document.getElementById("cst").textContent=cs;}' +
' document.getElementById("dev").innerHTML=dev;' +
' document.getElementById("files").innerHTML=d.files.map(function(f){return "<tr><td><a href=\\""+f.u+"\\" target=_blank>"+f.n+"</a></td><td>"+(f.s/1024).toFixed(1)+" KB</td><td>"+new Date(f.m).toLocaleString()+"</td></tr>";}).join("")||"<tr><td colspan=3>কোনো ফাইল নেই</td></tr>";' +
' if(first&&!T)T=setInterval(function(){refresh(false);},10000);' +
'});}' +
'function cmd(a){call("apiCmd",[KEY,a,document.getElementById("nm").value],function(){refresh(false);});}' +
'</script></body></html>';
