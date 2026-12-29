#include "baseos_config.h"
#if BASEOS_NET
#include <WiFi.h>
#include <WebServer.h>
#include "web_mirror.h"
#include "gps_nmea.h"
#include <SD.h>
#include <strings.h>
#include "shared_state.h"
#include "sd_storage.h"
#include "app_image.h"
#include "app_loader.h"
#include "app_launcher.h"
#include "notify.h"
#include "sys_ctrl.h"

// ---------------------------------------------------------------------
//  The page (flash only, zero RAM). Decodes fast RLE565 frames (5-10x smaller than raw RGB565).
// ---------------------------------------------------------------------
static const char INDEX_HTML[] PROGMEM = R"HTML(<!doctype html>
<html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no">
<title>BaseOS Handheld</title>
<style>
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent;-webkit-user-select:none;user-select:none}
body{margin:0;min-height:100vh;background:radial-gradient(circle at 50% 0%,#15223b 0%,#060a14 70%);color:#edf2fc;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;text-align:center;touch-action:none}
#w{max-width:410px;margin:0 auto;padding:10px 12px 18px}
.shell{background:linear-gradient(180deg,#151e31 0%,#0c1220 100%);border:1px solid #263656;border-radius:24px;padding:12px 12px 14px;box-shadow:0 18px 45px rgba(0,0,0,.6),inset 0 1px 0 rgba(255,255,255,.08)}
.top{display:flex;align-items:center;justify-content:space-between;padding:0 6px 8px;font-size:11px;letter-spacing:.08em;text-transform:uppercase;color:#8aa0c4}
.brand{font-weight:700;color:#dbe7ff}
.st{display:inline-flex;align-items:center;gap:6px;background:#0a101d;border:1px solid #233352;border-radius:999px;padding:3px 9px;font-size:11px;text-transform:none;letter-spacing:0}
.dot{width:7px;height:7px;border-radius:50%;background:#ffb830;box-shadow:0 0 8px #ffb830}
.dot.ok{background:#3cd68a;box-shadow:0 0 8px #3cd68a}
.bezel{background:#04070e;border:2px solid #243554;border-radius:14px;padding:6px;box-shadow:inset 0 0 16px rgba(0,0,0,.9),0 0 24px rgba(56,152,255,.12)}
canvas{display:block;width:100%;max-height:52vh;aspect-ratio:1;margin:0 auto;image-rendering:pixelated;background:#000;border-radius:8px}
.pad{margin-top:12px}
.g{display:grid;gap:7px;margin-bottom:7px}
button{touch-action:none;position:relative;display:flex;flex-direction:column;align-items:center;justify-content:center;height:44px;border:1px solid #253656;border-radius:12px;background:linear-gradient(180deg,#1a253d 0%,#121a2d 100%);color:#edf2fc;font-size:14px;font-weight:600;box-shadow:0 2px 6px rgba(0,0,0,.35),inset 0 1px 0 rgba(255,255,255,.07);transition:transform .05s,background .05s}
button small{font-size:9px;font-weight:500;color:#7e93b8;letter-spacing:.06em;margin-top:1px}
button.ok{background:linear-gradient(180deg,#3d9fff 0%,#2374dc 100%);border-color:#68b8ff;color:#fff;box-shadow:0 4px 14px rgba(56,152,255,.4),inset 0 1px 0 rgba(255,255,255,.35)}
button.act{border-color:#265a49;color:#5be2a2}
button.bk{border-color:#5a2a38;color:#ff8496}
button.ptt{height:34px;font-size:12px;letter-spacing:.06em;border-radius:10px;color:#9eb5dc}
button.on{transform:scale(.95);background:#2e84f5;border-color:#72bcff;color:#fff}
button.on small{color:#dcebff}
.x{visibility:hidden}
.up{margin-top:10px;background:#0d1424;border:1px dashed #2b3e63;border-radius:14px;padding:8px 10px}
#ub{width:100%;height:38px;font-size:13px;background:linear-gradient(180deg,#1a2944 0%,#131e33 100%);border-color:#324a75}
#us{font-size:11px;color:#8aa0c4;margin-top:5px;min-height:14px}
</style></head><body><div id="w"><div class="shell">
<div class="top"><span class="brand">BaseOS v4.2</span><span class="st"><i id="d" class="dot"></i><span id="s">connecting...</span></span></div>
<div class="bezel"><canvas id="c" width="240" height="240"></canvas></div>
<div id="p" class="pad"></div>
<div class="up"><input type="file" id="f" accept=".bapp,.bin" style="display:none">
<button id="ub">Install .bapp or .bin to /apps (SD)</button>
<div id="us"></div></div>
</div></div>
<script>
const G=[
 {c:4,k:[['MENU',6,'',''],['HOME',7,'',''],['ACT',20,'','act'],['BACK',5,'','bk']]},
 {c:3,k:[['',-1,'',''],['UP',0,'',''],['',-1,'',''],['LEFT',2,'',''],['OK',4,'','ok'],['RIGHT',3,'',''],['',-1,'',''],['DOWN',1,'',''],['',-1,'','']]},
 {c:2,k:[['PTT-A',22,'','ptt'],['PTT-B',23,'','ptt']]},
 {c:3,k:[
  ['1',8,'.,?!',''],['2',9,'ABC',''],['3',10,'DEF',''],
  ['4',11,'GHI',''],['5',12,'JKL',''],['6',13,'MNO',''],
  ['7',14,'PQRS',''],['8',15,'TUV',''],['9',16,'WXYZ',''],
  ['*',17,'MODE',''],['0',18,'SPACE',''],['#',19,'SYM','']
 ]}
];
const P=document.getElementById('p');
G.forEach(g=>{
 const d=document.createElement('div');d.className='g';
 d.style.gridTemplateColumns='repeat('+g.c+',1fr)';
 g.k.forEach(([l,b,sub,cls])=>{
  const e=document.createElement('button');
  if(b<0){e.className='x';}
  else{
   if(cls)e.className=cls;
   e.innerHTML=sub?(l+'<small>'+sub+'</small>'):l;
   let t=0,ht=0,fired=false;
   const send=(h)=>{
    fetch('/key?bit='+b+(h?'&hold=1':'')+(PIN?'&pin='+encodeURIComponent(PIN):'')).then(()=>{
     fastLeft=5;
     if(!busy){if(tm){clearTimeout(tm);tm=0;}tm=setTimeout(F,12);}
    }).catch(()=>{});
   };
   e.onpointerdown=ev=>{
    ev.preventDefault();try{e.setPointerCapture(ev.pointerId);}catch(x){}
    t=Date.now();fired=false;e.classList.add('on');
    ht=setTimeout(()=>{if(t){fired=true;t=0;e.classList.remove('on');send(true);}},550);
   };
   e.onpointerup=()=>{
    if(ht){clearTimeout(ht);ht=0;}
    if(!t||fired){t=0;e.classList.remove('on');return;}
    t=0;e.classList.remove('on');send(false);
   };
   e.onpointerleave=e.onpointercancel=()=>{if(ht){clearTimeout(ht);ht=0;}t=0;e.classList.remove('on');};
  }
  d.appendChild(e);
 });
 P.appendChild(d);
});
const cv=document.getElementById('c'),cx=cv.getContext('2d'),im=cx.createImageData(240,240),S=document.getElementById('s'),D=document.getElementById('d');
const o=im.data;
let seq=0,fastLeft=0,tm=0,busy=false,PIN=localStorage.getItem('bp')||'';
function decodeRle(b){
 let p=0,j=0,n=b.length;
 while(p<n&&j<230400){
  const h=b[p++];
  if((h&128)===0){
   let c=h+1;
   const v=b[p]|(b[p+1]<<8);p+=2;
   const r=((v>>11)*527+23)>>6,g=(((v>>5)&63)*259+33)>>6,bl=((v&31)*527+23)>>6;
   while(c--&&j<230400){o[j++]=r;o[j++]=g;o[j++]=bl;o[j++]=255;}
  }else{
   let c=(h&127)+1;
   while(c--&&p+1<n&&j<230400){
    const v=b[p]|(b[p+1]<<8);p+=2;
    o[j++]=((v>>11)*527+23)>>6;o[j++]=(((v>>5)&63)*259+33)>>6;o[j++]=((v&31)*527+23)>>6;o[j++]=255;
   }
  }
 }
 return j===230400;
}
async function F(){
 if(busy)return;
 busy=true;tm=0;
 let d=fastLeft>0?28:180;
 if(fastLeft>0)fastLeft--;
 const ac=new AbortController(),to=setTimeout(()=>ac.abort(),6000);
 try{
  const r=await fetch('/fb?since='+seq+(PIN?'&pin='+encodeURIComponent(PIN):''),{cache:'no-store',signal:ac.signal});
  if(r.status==403){clearTimeout(to);const np=prompt('Enter 4-digit BaseOS Mirror PIN:');if(np!==null){PIN=np;localStorage.setItem('bp',PIN);}busy=false;tm=setTimeout(F,500);return;}
  clearTimeout(to);
  if(r.status==200){
   const b=new Uint8Array(await r.arrayBuffer());
   const enc=r.headers.get('X-Encoding');
   let ok=false;
   if(enc==='rle565'){ok=decodeRle(b);}
   else if(b.length===115200){
    for(let i=0,j=0;i<115200;i+=2,j+=4){
     const v=b[i]|(b[i+1]<<8);
     o[j]=((v>>11)*527+23)>>6;o[j+1]=(((v>>5)&63)*259+33)>>6;o[j+2]=((v&31)*527+23)>>6;o[j+3]=255;
    }
    ok=true;
   }
   if(ok){
    cx.putImageData(im,0,0);
    const ns=+r.headers.get('X-Frame')||seq;
    if(ns!==seq){seq=ns;fastLeft=Math.min(fastLeft,1);}
   }
  }
  S.textContent='Live';D.className='dot ok';
 }catch(e){clearTimeout(to);S.textContent='Reconnecting...';D.className='dot';d=800;}
 busy=false;
 tm=setTimeout(F,d);
}
F();
const uf=document.getElementById('f'),ub=document.getElementById('ub'),us=document.getElementById('us');
ub.onclick=()=>uf.click();
uf.onchange=async()=>{const f=uf.files[0];if(!f)return;us.textContent='Installing '+f.name+' ...';
const d=new FormData();d.append('f',f,f.name);
try{const r=await fetch('/upload'+(PIN?'?pin='+encodeURIComponent(PIN):''),{method:'POST',body:d});us.textContent=await r.text();}catch(e){us.textContent='Upload failed';}
uf.value='';};
</script></body></html>)HTML";

// ---------------------------------------------------------------------
//  State
// ---------------------------------------------------------------------
static WebServer     s_server(WEB_PORT);
static DisplayStrip* s_disp = nullptr;
static Keypad165*    s_kp = nullptr;
static DrawFn        s_draw = nullptr;

static bool     s_running = false;
static bool     s_routes = false;
static bool     s_awake = false;
static uint32_t s_seq = 1;
static uint32_t s_lastReq = 0;
static char s_url[32] = "";
static bool s_streaming = false;
static uint8_t s_pinFails = 0;
static uint32_t s_lockoutUntil = 0;
bool web_isStreamingMirror() { return s_streaming; }
bool web_clientConnected() { return s_running && s_lastReq != 0 && (uint32_t)(millis() - s_lastReq) < 10000UL; }
static bool pinAuthorized() {
  const char* pin = sys_prefs().mirrorPin;
  if (!pin || !pin[0]) return true;
  const uint32_t now = millis();
  if (s_lockoutUntil && (int32_t)(now - s_lockoutUntil) < 0) return false;
  if (s_server.hasArg("pin") && strcmp(s_server.arg("pin").c_str(), pin) == 0) { s_pinFails = 0; s_lockoutUntil = 0; return true; }
  if (++s_pinFails >= 5) { s_lockoutUntil = now + 30000UL; s_pinFails = 0; }
  return false;
}

// ---------------------------------------------------------------------
//  Handlers
// ---------------------------------------------------------------------
static void handleRoot() {
  s_lastReq = millis();
  s_server.send_P(200, "text/html", INDEX_HTML);
}

static void handleKey() {
  s_lastReq = millis();
  if (!pinAuthorized()) { s_server.send(403, "text/plain", "PIN required"); return; }
  if (!s_kp || !s_server.hasArg("bit")) {
    s_server.send(400, "text/plain", "bad request");
    return;
  }
  const long bit = s_server.arg("bit").toInt();
  const bool hold = s_server.hasArg("hold");
  if (bit < 0 || bit >= KEYPAD_BITS) {
    s_server.send(400, "text/plain", "bad key");
    return;
  }
  sys_activity(millis());
  sys_wake();
  if (!s_kp->injectKey((uint8_t)bit, hold)) {
    s_server.send(503, "text/plain", "busy");
    return;
  }
  // Do NOT increment s_seq here: wait until loop() actually updates and renders the new frame
  // so /fb never wastes time sending a stale pre-keypress screen.
  s_server.send(200, "text/plain", "ok");
}

static bool writeAll(WiFiClient& cl, const uint8_t* p, size_t n) {
  uint8_t stall = 0;
  while (n > 0) {
    if (!cl.connected()) return false;
    size_t chunk = n > 1436 ? 1436 : n;
    const size_t w = cl.write(p, chunk);
    if (w == 0) {
      if (++stall > 40) return false;
      delay(4);
      continue;
    }
    stall = 0;
    p += w;
    n -= w;
  }
  return true;
}

// Streams one rendered strip using fast PackBits-style RGB565 RLE through a tiny 1436-byte TCP buffer.
static uint8_t s_rleBuf[1436];

static bool flushRle(WiFiClient& cl, size_t& fill) {
  if (fill == 0) return true;
  const bool ok = writeAll(cl, s_rleBuf, fill);
  fill = 0;
  return ok;
}

static bool encodeAndSendStrip(WiFiClient& cl, const uint16_t* px, size_t count, size_t& fill) {
  size_t i = 0;
  while (i < count) {
    const uint16_t v = px[i];
    size_t run = 1;
    while (i + run < count && run < 128 && px[i + run] == v) run++;
    if (run >= 2) {
      if (fill + 3 > sizeof(s_rleBuf) && !flushRle(cl, fill)) return false;
      s_rleBuf[fill++] = (uint8_t)(run - 1);
      s_rleBuf[fill++] = (uint8_t)(v & 0xFF);
      s_rleBuf[fill++] = (uint8_t)(v >> 8);
      i += run;
    } else {
      const size_t start = i;
      size_t lit = 0;
      while (i < count && lit < 128) {
        if (i + 2 < count && px[i] == px[i + 1] && px[i] == px[i + 2]) break;
        i++;
        lit++;
      }
      const size_t need = 1 + lit * 2;
      if (fill + need > sizeof(s_rleBuf) && !flushRle(cl, fill)) return false;
      s_rleBuf[fill++] = (uint8_t)(0x80u | (lit - 1));
      for (size_t k = 0; k < lit; k++) {
        const uint16_t w = px[start + k];
        s_rleBuf[fill++] = (uint8_t)(w & 0xFF);
        s_rleBuf[fill++] = (uint8_t)(w >> 8);
      }
    }
  }
  return true;
}

static void handleFb() {
  s_lastReq = millis();
  if (!pinAuthorized()) { s_server.send(403, "text/plain", "PIN required"); return; }
  if (!s_disp || !s_draw) {
    s_server.send(503, "text/plain", "not ready");
    return;
  }
  const uint32_t since = s_server.hasArg("since") ? (uint32_t)s_server.arg("since").toInt() : 0;
  if (since == s_seq) {
    s_server.send(204);
    return;
  }
  static uint32_t lastFrameMs = 0;
  if (since != 0 && (uint32_t)(millis() - lastFrameMs) < 80) { s_server.send(204); return; }   // cap mirror load
  lastFrameMs = millis();

  WiFiClient& cl = s_server.client();
  char hdr[200];
  const int n = snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/octet-stream\r\n"
                         "X-Encoding: rle565\r\n"
                         "X-Frame: %lu\r\n"
                         "Cache-Control: no-store\r\n"
                         "Connection: close\r\n\r\n",
                         (unsigned long)s_seq);
  if (!writeAll(cl, (const uint8_t*)hdr, (size_t)n)) { cl.stop(); return; }

  const size_t stripPx = (size_t)TFT_W * STRIP_H;
  size_t fill = 0;
  s_streaming = true;
  for (uint8_t i = 0; i < STRIP_COUNT; i++) {
    const uint16_t* px = s_disp->renderStrip(i, s_draw, nullptr);
    if (!encodeAndSendStrip(cl, px, stripPx, fill)) break;
    gps_poll();
  }
  s_streaming = false;
  flushRle(cl, fill);
  cl.stop();
}

// ---------------------------------------------------------------------
//  /upload: .bapp or .bin files straight onto the SD card (/apps)
// ---------------------------------------------------------------------
#define UPLOAD_TMP APPS_DIR "/_upload.tmp"

static File     s_upFile;
static bool     s_upOk = false;
static bool     s_upDone = false;
static char     s_upName[48] = "";
static char     s_upErr[44] = "";
static uint32_t s_upBytes = 0;
static uint8_t  s_upHdr[24];
static uint8_t  s_upHdrN = 0;

static void upFail(const char* why) {
  snprintf(s_upErr, sizeof(s_upErr), "%s", why);
  if (s_upFile) s_upFile.close();
  if (sd_ready()) SD.remove(UPLOAD_TMP);
  s_upOk = false;
}

static bool upName(const char* in, char* out, size_t cap) {
  const char* b = in;
  for (const char* p = in; *p; p++) if (*p == '/' || *p == '\\') b = p + 1;
  const size_t n = strlen(b);
  if (n < 5 || n >= cap || n > 40 || b[0] == '.') return false;
  const bool isBapp = (n > 5 && strcasecmp(b + n - 5, ".bapp") == 0);
  const bool isBin  = (n > 4 && strcasecmp(b + n - 4, ".bin") == 0);
  if (!isBapp && !isBin) return false;
  for (size_t i = 0; i < n; i++) {
    const char ch = b[i];
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                    ch == '_' || ch == '-' || ch == '.' || ch == ' ' || ch == '(' || ch == ')';
    if (!ok) return false;
    out[i] = ch;
  }
  out[n] = '\0';
  return strstr(out, "..") == nullptr;
}

static void handleUploadData() {
  HTTPUpload& up = s_server.upload();
  s_lastReq = millis();
  switch (up.status) {
    case UPLOAD_FILE_START:
      s_upOk = false;
      s_upDone = false;
      s_upErr[0] = '\0';
      s_upBytes = 0;
      s_upHdrN = 0;
      if (!pinAuthorized()) { upFail("PIN required"); break; }
      if (!sd_ready())                                              { upFail("No SD card"); break; }
      if (!upName(up.filename.c_str(), s_upName, sizeof(s_upName))) { upFail("Use a .bapp or .bin filename"); break; }
      if (!SD.exists(APPS_DIR)) SD.mkdir(APPS_DIR);
      SD.remove(UPLOAD_TMP);
      s_upFile = SD.open(UPLOAD_TMP, FILE_WRITE);
      if (!s_upFile)                                                { upFail("Cannot create file on SD"); break; }
      s_upOk = true;
      break;

    case UPLOAD_FILE_WRITE:
      if (!s_upOk) break;
      if (s_upBytes + up.currentSize > APP_MAX_BYTES) { upFail("Too big (max 1.9 MB)"); break; }
      for (size_t i = 0; i < up.currentSize && s_upHdrN < sizeof(s_upHdr); i++) s_upHdr[s_upHdrN++] = up.buf[i];
      if (s_upFile.write(up.buf, up.currentSize) != up.currentSize) { upFail("SD write error"); break; }
      s_upBytes += up.currentSize;
      gps_poll();
      break;

    case UPLOAD_FILE_END: {
      if (!s_upOk) break;
      s_upFile.close();
      const char* why = nullptr;
      const size_t un = strlen(s_upName);
      const bool isBapp = (un > 5 && strcasecmp(s_upName + un - 5, ".bapp") == 0);
      if (isBapp) {
        if (s_upBytes == 0 || s_upBytes > BAPP_MAX_BYTES)      { upFail("Bad .bapp size (1 B - 16 KB)"); break; }
      } else {
        if (s_upBytes < 4096)                                  { upFail("File too small"); break; }
        if (!app_image_header_ok(s_upHdr, s_upHdrN, &why))     { upFail(why ? why : "Not an ESP32 app image"); break; }
      }
      if (!sd_ready())                                          { upFail("SD card removed"); break; }
      char dst[64];
      snprintf(dst, sizeof(dst), "%s/%s", APPS_DIR, s_upName);
      SD.remove(dst);
      if (!SD.rename(UPLOAD_TMP, dst))                         { upFail("Rename failed"); break; }
      s_upOk = false;
      s_upDone = true;
      loader_forgetCache(dst);
      launcher_appsChanged();
      notify_push("Upload complete", s_upName, NL_OK);
      break;
    }

    case UPLOAD_FILE_ABORTED:
      upFail("Upload aborted");
      break;
  }
}

static void handleUploadDone() {
  s_lastReq = millis();
  if (s_upDone) {
    char msg[80];
    snprintf(msg, sizeof(msg), "Uploaded %s (%lu KB) to /apps", s_upName, (unsigned long)((s_upBytes + 512) / 1024));
    s_server.send(200, "text/plain", msg);
  } else {
    s_server.send(400, "text/plain", s_upErr[0] ? s_upErr : "Upload failed");
  }
}

static void handleNotFound() {
  s_server.send(404, "text/plain", "not found");
}

static void startServer() {
  if (!s_routes) {
    s_server.on("/", HTTP_GET, handleRoot);
    s_server.on("/fb", HTTP_GET, handleFb);
    s_server.on("/key", HTTP_GET, handleKey);
    s_server.on("/upload", HTTP_POST, handleUploadDone, handleUploadData);
    s_server.onNotFound(handleNotFound);
    s_routes = true;
  }
  s_server.begin();
  const IPAddress ip = WiFi.localIP();
  snprintf(s_url, sizeof(s_url), "http://%u.%u.%u.%u/", ip[0], ip[1], ip[2], ip[3]);
  s_running = true;
  s_lastReq = 0;
  Serial.printf("Web mirror: %s\n", s_url);
}

static void stopServer() {
  s_server.stop();
  s_running = false;
  s_url[0] = '\0';
  if (s_awake) {
    WiFi.setSleep(true);
    s_awake = false;
  }
  Serial.println("Web mirror: stopped (Wi-Fi down)");
}

void web_begin(DisplayStrip& display, Keypad165& keypad, DrawFn draw) {
  s_disp = &display;
  s_kp = &keypad;
  s_draw = draw;
}

void web_frameChanged() { s_seq++; }

bool web_running() { return s_running; }
const char* web_url() { return s_url; }

void web_update(uint32_t now) {
  const bool want = (gShared.wifiConnected != 0) && sys_prefs().mirrorOn;
  if (want && !s_running) startServer();
  else if (!want && s_running) stopServer();
  if (!s_running) return;

  s_server.handleClient();

  (void)now;
  const bool active = (s_lastReq != 0) && ((uint32_t)(millis() - s_lastReq) < WEB_IDLE_SLEEP_MS);
  if (active && !s_awake) {
    WiFi.setSleep(false);
    s_awake = true;
  } else if (!active && s_awake) {
    WiFi.setSleep(true);
    s_awake = false;
  }
}
#endif  // BASEOS_NET
