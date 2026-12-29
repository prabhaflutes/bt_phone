#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <strings.h>
#include <time.h>
#include <SD.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_heap_caps.h>
#include "app_runtime.h"
#include "sd_storage.h"
#include "wifi_manager.h"
#include "gps_nmea.h"
#include "notify.h"
#include "busy_pump.h"
#include "shared_state.h"
#include "app_registry.h"
#include "app_store.h"
#include "app_map.h"

// ---------------------------------------------------------------------
//  Limits (allocated on heap ONLY while a .bapp is open -> 0 RAM idle)
// ---------------------------------------------------------------------
static constexpr uint16_t RT_MAX_SRC   = 16384;
static constexpr uint16_t RT_MAX_LINES = 512;
static constexpr uint8_t  RT_MAX_FUNCS = 24;
static constexpr uint8_t  RT_MAX_VARS  = 40;
static constexpr uint16_t RT_STR_MAX   = 168;     // fits full HTTPS API URLs without truncation
static constexpr uint16_t RT_ARR_LEN   = 256;
static constexpr uint16_t RT_MAX_CMDS  = 180;
static constexpr uint16_t RT_STR_POOL  = 2048;
static constexpr uint16_t RT_HTTP_CAP  = 4096;
static constexpr uint32_t RT_MAX_STEPS = 8000;
static constexpr uint8_t  RT_MAX_DEPTH = 12;

struct Val {
  bool   isStr;
  double num;
  char   str[RT_STR_MAX];
};

static Val vNum(double x) {
  Val v;
  v.isStr = false;
  v.num = (isnan(x) || isinf(x)) ? 0.0 : x;
  v.str[0] = '\0';
  return v;
}

static Val vStr(const char* s) {
  Val v;
  v.isStr = true;
  v.num = 0.0;
  ui_copy(v.str, sizeof(v.str), s ? s : "");
  return v;
}

static void valToStr(const Val& v, char* out, size_t cap) {
  if (!out || cap == 0) return;
  if (v.isStr) { ui_copy(out, cap, v.str); return; }
  const double a = fabs(v.num);
  if (a < 1e12 && fabs(v.num - floor(v.num + 0.5)) < 1e-6) {
    snprintf(out, cap, "%lld", (long long)llround(v.num));
  } else {
    snprintf(out, cap, "%.2f", v.num);
    char* dot = strchr(out, '.');
    if (dot) {
      char* end = out + strlen(out) - 1;
      while (end > dot && *end == '0') *end-- = '\0';
      if (end == dot) *end = '\0';
    }
  }
}

static double valToNum(const Val& v) {
  if (!v.isStr) return v.num;
  return strtod(v.str, nullptr);
}

static bool valTruth(const Val& v) {
  if (v.isStr) return v.str[0] != '\0';
  return fabs(v.num) > 1e-9;
}

// ---------------------------------------------------------------------
//  Display list recorded once by func draw(), replayed cleanly per strip
// ---------------------------------------------------------------------
enum CmdType : uint8_t {
  CMD_BG = 0, CMD_BAR, CMD_SOFT, CMD_RECT, CMD_BOX, CMD_RRECT, CMD_LINE,
  CMD_CIRCLE, CMD_TEXT, CMD_CTEXT, CMD_LABEL, CMD_CLABEL, CMD_CARD,
  CMD_ROW, CMD_PROG
};

struct DrawCmd {
  uint8_t  type;
  int16_t  a, b, c, d, e;
  uint16_t col;
  uint16_t s1, s2, s3;
};

struct LineRef {
  const char* p;
  uint16_t    len;
  uint16_t    lineNo;
};

struct FuncDef {
  char     name[20];
  uint16_t startLine;
  uint16_t endLine;
};

struct VarSlot {
  char name[16];
  Val  val;
};

struct RuntimeState {
  char     appName[32];
  char     src[RT_MAX_SRC];
  LineRef  lines[RT_MAX_LINES];
  uint16_t lineCount;

  FuncDef  funcs[RT_MAX_FUNCS];
  uint8_t  funcCount;

  VarSlot  vars[RT_MAX_VARS];
  uint8_t  varCount;
  double   arr[RT_ARR_LEN];

  char     httpBuf[RT_HTTP_CAP];
  uint16_t httpLen;

  DrawCmd  cmds[RT_MAX_CMDS];
  uint16_t cmdCount;
  char     strPool[RT_STR_POOL];
  uint16_t strUsed;

  uint32_t keyMask;
  uint32_t tickMs;
  uint32_t lastTickAt;
  bool     wantExit;
  bool     wantRedraw;
  bool     httpBusy;
  uint32_t steps;
  char     err[64];
};

static RuntimeState* s_rt = nullptr;

// ---------------------------------------------------------------------
//  JSON mini-extractor for online APIs (e.g. Open-Meteo, REST APIs)
// ---------------------------------------------------------------------
static const char* findJsonKey(const char* start, const char* end, const char* key) {
  const size_t klen = strlen(key);
  if (klen == 0) return nullptr;
  const char* p = start;
  while (p < end) {
    if (*p != '"') { p++; continue; }
    p++;
    const char* ks = p;
    while (p < end && *p != '"') {
      if (*p == '\\' && p + 1 < end) p += 2;
      else p++;
    }
    const size_t n = (size_t)(p - ks);
    if (p < end) p++;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    if (p < end && *p == ':' && n == klen && memcmp(ks, key, klen) == 0) {
      p++;
      while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
      return p;
    }
  }
  return nullptr;
}

static Val extractJsonVal(const char* p, const char* end) {
  if (!p || p >= end) return vStr("");
  if (*p == '"') {
    p++;
    char out[RT_STR_MAX];
    size_t o = 0;
    while (p < end && *p != '"') {
      char ch = *p++;
      if (ch == '\\' && p < end) ch = *p++;
      if (o + 1 < sizeof(out)) out[o++] = ch;
    }
    out[o] = '\0';
    return vStr(out);
  }
  if (*p == '-' || (*p >= '0' && *p <= '9')) {
    char num[32];
    size_t o = 0;
    while (p < end && o + 1 < sizeof(num) &&
           (*p == '-' || *p == '+' || *p == '.' || *p == 'e' || *p == 'E' || (*p >= '0' && *p <= '9'))) {
      num[o++] = *p++;
    }
    num[o] = '\0';
    return vNum(strtod(num, nullptr));
  }
  if (end - p >= 4 && memcmp(p, "true", 4) == 0) return vNum(1);
  if (end - p >= 5 && memcmp(p, "false", 5) == 0) return vNum(0);
  return vStr("");
}

static Val jsonLookup(const char* buf, size_t len, const char* sec, const char* key) {
  const char* s = buf;
  const char* e = buf + len;
  if (sec && sec[0]) {
    const char* p = findJsonKey(s, e, sec);
    if (!p || p >= e || *p != '{') return vStr("");
    int depth = 0;
    bool inStr = false;
    const char* q = p;
    while (q < e) {
      if (*q == '"' && (q == p || q[-1] != '\\')) inStr = !inStr;
      else if (!inStr) {
        if (*q == '{') depth++;
        else if (*q == '}') { if (--depth == 0) { q++; break; } }
      }
      q++;
    }
    s = p + 1;
    e = q;
  }
  const char* vp = findJsonKey(s, e, key);
  return extractJsonVal(vp, e);
}

// ---------------------------------------------------------------------
//  Variables & string pool
// ---------------------------------------------------------------------
static void rtError(uint16_t lineNo, const char* msg) {
  if (!s_rt || s_rt->err[0]) return;
  if (lineNo > 0) snprintf(s_rt->err, sizeof(s_rt->err), "L%u: %.50s", (unsigned)lineNo, msg);
  else            ui_copy(s_rt->err, sizeof(s_rt->err), msg);
}

static uint16_t poolStr(const char* s) {
  if (!s_rt || !s || !s[0]) return 0;
  const size_t n = strlen(s) + 1;
  if ((size_t)s_rt->strUsed + n > RT_STR_POOL) return 0;
  const uint16_t off = s_rt->strUsed;
  memcpy(s_rt->strPool + off, s, n);
  s_rt->strUsed = (uint16_t)(s_rt->strUsed + n);
  return off;
}

static void pushCmd(const DrawCmd& c) {
  if (!s_rt || s_rt->cmdCount >= RT_MAX_CMDS) return;
  s_rt->cmds[s_rt->cmdCount++] = c;
}

static bool getBuiltinConst(const char* name, Val& out) {
  if (!strcmp(name, "C_BG"))     { out = vNum(Theme::BG); return true; }
  if (!strcmp(name, "C_BAR"))    { out = vNum(Theme::BAR); return true; }
  if (!strcmp(name, "C_CARD"))   { out = vNum(Theme::SURFACE); return true; }
  if (!strcmp(name, "C_SEL"))    { out = vNum(Theme::SEL); return true; }
  if (!strcmp(name, "C_BORDER")) { out = vNum(Theme::BORDER); return true; }
  if (!strcmp(name, "C_TEXT"))   { out = vNum(Theme::TEXT); return true; }
  if (!strcmp(name, "C_DIM"))    { out = vNum(Theme::TEXT_DIM); return true; }
  if (!strcmp(name, "C_ACCENT")) { out = vNum(Theme::ACCENT); return true; }
  if (!strcmp(name, "C_OK"))     { out = vNum(Theme::OK); return true; }
  if (!strcmp(name, "C_WARN"))   { out = vNum(Theme::WARN); return true; }
  if (!strcmp(name, "C_ERR"))    { out = vNum(Theme::ERR); return true; }
  if (!strcmp(name, "C_VIOLET")) { out = vNum(Theme::VIOLET); return true; }
  if (!strcmp(name, "C_TEAL"))   { out = vNum(Theme::TEAL); return true; }
  if (!strcmp(name, "C_PINK"))   { out = vNum(Theme::PINK); return true; }
  if (!strcmp(name, "C_WHITE"))  { out = vNum(0xFFFF); return true; }
  if (!strcmp(name, "C_BLACK"))  { out = vNum(0x0000); return true; }

  const uint32_t km = s_rt ? s_rt->keyMask : 0;
  if (!strcmp(name, "k_up"))    { out = vNum((km & KEY_UP)     ? 1 : 0); return true; }
  if (!strcmp(name, "k_down"))  { out = vNum((km & KEY_DOWN)   ? 1 : 0); return true; }
  if (!strcmp(name, "k_left"))  { out = vNum((km & KEY_LEFT)   ? 1 : 0); return true; }
  if (!strcmp(name, "k_right")) { out = vNum((km & KEY_RIGHT)  ? 1 : 0); return true; }
  if (!strcmp(name, "k_ok"))    { out = vNum((km & (KEY_SELECT | KEY_ACTION)) ? 1 : 0); return true; }
  if (!strcmp(name, "k_back"))  { out = vNum((km & KEY_BACK)   ? 1 : 0); return true; }
  if (!strcmp(name, "k_menu"))  { out = vNum((km & KEY_MENU)   ? 1 : 0); return true; }
  if (!strcmp(name, "k_act"))   { out = vNum((km & KEY_ACTION) ? 1 : 0); return true; }
  if (!strcmp(name, "k_star"))  { out = vNum((km & KEY_STAR)   ? 1 : 0); return true; }
  if (!strcmp(name, "k_hash"))  { out = vNum((km & KEY_HASH)   ? 1 : 0); return true; }
  if (!strcmp(name, "k_0"))     { out = vNum((km & KEY_0)      ? 1 : 0); return true; }
  if (name[0] == 'k' && name[1] == '_' && name[2] >= '1' && name[2] <= '9' && name[3] == '\0') {
    const uint32_t bit = KBIT((uint8_t)(KB_T9_FIRST + (name[2] - '1')));
    out = vNum((km & bit) ? 1 : 0);
    return true;
  }
  if (!strcmp(name, "k_digit")) {
    int d = -1;
    if (km & KEY_0) d = 0;
    for (int i = 1; i <= 9; i++) {
      if (km & KBIT((uint8_t)(KB_T9_FIRST + i - 1))) { d = i; break; }
    }
    out = vNum(d);
    return true;
  }
  return false;
}

static Val getVar(const char* name) {
  Val c;
  if (getBuiltinConst(name, c)) return c;
  if (!s_rt) return vNum(0);
  for (uint8_t i = 0; i < s_rt->varCount; i++) {
    if (strcmp(s_rt->vars[i].name, name) == 0) return s_rt->vars[i].val;
  }
  return vNum(0);
}

static void setVar(const char* name, const Val& v, uint16_t lineNo) {
  if (!s_rt) return;
  for (uint8_t i = 0; i < s_rt->varCount; i++) {
    if (strcmp(s_rt->vars[i].name, name) == 0) {
      s_rt->vars[i].val = v;
      return;
    }
  }
  if (s_rt->varCount >= RT_MAX_VARS) { rtError(lineNo, "Too many vars"); return; }
  ui_copy(s_rt->vars[s_rt->varCount].name, sizeof(s_rt->vars[0].name), name);
  s_rt->vars[s_rt->varCount].val = v;
  s_rt->varCount++;
}

// ---------------------------------------------------------------------
//  Safe HTTP GET + SD file helpers (using live OS Wi-Fi & SD!)
// ---------------------------------------------------------------------
static int rtHttpGet(const char* url) {
  if (!s_rt || !url || !url[0]) return -1;
  if (!wifi_connected()) return -2;
  for (const uint32_t w0 = millis(); (store_bgBusy() || map_busy()) && millis() - w0 < 8000;) { busy_pump(false); delay(10); }
  map_bgTick(millis());
  if (store_bgBusy() || map_busy()) return -4;
  const bool https = (strncasecmp(url, "https://", 8) == 0);
  if (https && heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 34UL * 1024UL) return -3;

  s_rt->httpLen = 0;
  s_rt->httpBuf[0] = '\0';
  s_rt->httpBusy = true;

  int code = -1;
  {
    WiFiClientSecure sec;
    WiFiClient plain;
    WiFiClient* cl = nullptr;
    if (https) { sec.setInsecure(); cl = &sec; }
    else       { cl = &plain; }

    HTTPClient http;
    http.setConnectTimeout(6000);
    http.setTimeout(6000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (http.begin(*cl, url)) {
      code = http.GET();
      if (code == 200) {
        WiFiClient* st = http.getStreamPtr();
        uint32_t last = millis();
        while (http.connected() && s_rt->httpLen < RT_HTTP_CAP - 1) {
          const size_t av = st->available();
          if (av) {
            size_t want = (size_t)(RT_HTTP_CAP - 1 - s_rt->httpLen);
            if (want > av) want = av;
            if (want > 512) want = 512;
            const int r = st->readBytes((uint8_t*)(s_rt->httpBuf + s_rt->httpLen), want);
            if (r > 0) {
              s_rt->httpLen = (uint16_t)(s_rt->httpLen + r);
              last = millis();
            }
          } else {
            if ((uint32_t)(millis() - last) > 2500) break;
            delay(2);
          }
          if (busy_pump(false)) break;
        }
        s_rt->httpBuf[s_rt->httpLen] = '\0';
      }
      http.end();
    }
  }
  s_rt->httpBusy = false;
  return code;
}

static bool safeAppDataPath(const char* in, char* out, size_t cap) {
  if (!in || !in[0] || strstr(in, "..")) return false;
  if (strncmp(in, "/apps/", 6) == 0) {
    ui_copy(out, cap, in);
    return true;
  }
  if (strchr(in, '/') || strchr(in, '\\')) return false;
  if (!SD.exists(APPS_DIR)) SD.mkdir(APPS_DIR);
  if (!SD.exists(APPS_DIR "/data")) SD.mkdir(APPS_DIR "/data");
  const int n = snprintf(out, cap, APPS_DIR "/data/%s", in);
  return n > 0 && (size_t)n < cap;
}

static Val rtSdRead(const char* name) {
  if (!sd_ready()) return vStr("");
  char p[64];
  if (!safeAppDataPath(name, p, sizeof(p))) return vStr("");
  File f = SD.open(p, FILE_READ);
  if (!f || f.isDirectory()) { if (f) f.close(); return vStr(""); }
  char buf[RT_STR_MAX];
  const size_t r = f.readBytes(buf, sizeof(buf) - 1);
  f.close();
  buf[r] = '\0';
  size_t len = strlen(buf);
  while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = '\0';
  return vStr(buf);
}

static void rtSdWrite(const char* name, const char* text) {
  if (!sd_ready()) return;
  char p[64];
  if (!safeAppDataPath(name, p, sizeof(p))) return;
  SD.remove(p);
  File f = SD.open(p, FILE_WRITE);
  if (!f) return;
  f.print(text ? text : "");
  f.close();
}

// ---------------------------------------------------------------------
//  Recursive-descent expression evaluator
// ---------------------------------------------------------------------
struct Expr {
  const char* p;
  const char* e;
  uint16_t    lineNo;
};

static void skipWs(Expr& x) {
  while (x.p < x.e && (*x.p == ' ' || *x.p == '\t')) x.p++;
}

static bool matchStr(Expr& x, const char* s) {
  skipWs(x);
  const size_t n = strlen(s);
  if ((size_t)(x.e - x.p) >= n && memcmp(x.p, s, n) == 0) {
    x.p += n;
    return true;
  }
  return false;
}

static bool matchCh(Expr& x, char c) {
  skipWs(x);
  if (x.p < x.e && *x.p == c) { x.p++; return true; }
  return false;
}

static Val parseOr(Expr& x);

static Val evalBuiltinFn(const char* fn, Val* args, uint8_t argc) {
  if (!strcmp(fn, "millis"))   return vNum((double)millis());
  if (!strcmp(fn, "wifi"))     return vNum(wifi_connected() ? 1 : 0);
  if (!strcmp(fn, "batt"))     return vNum(gShared.batteryPct);
  if (!strcmp(fn, "gps_fix"))  return vNum(gps_hasFix(millis()) ? 1 : 0);
  if (!strcmp(fn, "gps_lat"))  return vNum((double)gps_data().latE7 * 1e-7);
  if (!strcmp(fn, "gps_lon"))  return vNum((double)gps_data().lonE7 * 1e-7);
  if (!strcmp(fn, "gps_spd"))  return vNum(gps_data().speedKmh);
  if (!strcmp(fn, "gps_alt"))  return vNum(gps_data().altM);
  if (!strcmp(fn, "gps_sats")) return vNum(gps_data().sats);
  if (!strcmp(fn, "time_str")) {
    const time_t t = time(nullptr);
    char b[16];
    if (t > 1700000000L) {
      struct tm tmv;
      localtime_r(&t, &tmv);
      snprintf(b, sizeof(b), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    } else ui_copy(b, sizeof(b), "--:--:--");
    return vStr(b);
  }
  if (!strcmp(fn, "date_str")) {
    const time_t t = time(nullptr);
    char b[16];
    if (t > 1700000000L) {
      struct tm tmv;
      localtime_r(&t, &tmv);
      snprintf(b, sizeof(b), "%02d-%02d-%04d", tmv.tm_mday, tmv.tm_mon + 1, tmv.tm_year + 1900);
    } else ui_copy(b, sizeof(b), "--/--/----");
    return vStr(b);
  }
  if (!strcmp(fn, "abs") && argc >= 1)   return vNum(fabs(valToNum(args[0])));
  if (!strcmp(fn, "floor") && argc >= 1) return vNum(floor(valToNum(args[0])));
  if (!strcmp(fn, "round") && argc >= 1) return vNum(round(valToNum(args[0])));
  if (!strcmp(fn, "sqrt") && argc >= 1)  { const double d = valToNum(args[0]); return vNum(d > 0 ? sqrt(d) : 0); }
  if (!strcmp(fn, "sin") && argc >= 1)   return vNum(sin(valToNum(args[0])));
  if (!strcmp(fn, "cos") && argc >= 1)   return vNum(cos(valToNum(args[0])));
  if (!strcmp(fn, "min") && argc >= 2)   return vNum(valToNum(args[0]) < valToNum(args[1]) ? valToNum(args[0]) : valToNum(args[1]));
  if (!strcmp(fn, "max") && argc >= 2)   return vNum(valToNum(args[0]) > valToNum(args[1]) ? valToNum(args[0]) : valToNum(args[1]));
  if (!strcmp(fn, "rand") && argc >= 1)  {
    const long n = (long)valToNum(args[0]);
    return vNum(n > 0 ? (double)(rand() % n) : 0);
  }
  if (!strcmp(fn, "rgb") && argc >= 3) {
    return vNum(rgb565((uint8_t)valToNum(args[0]), (uint8_t)valToNum(args[1]), (uint8_t)valToNum(args[2])));
  }
  if (!strcmp(fn, "str") && argc >= 1) {
    char b[RT_STR_MAX];
    valToStr(args[0], b, sizeof(b));
    return vStr(b);
  }
  if (!strcmp(fn, "fmt") && argc >= 2) {
    char b[64];
    int dec = (int)valToNum(args[1]);
    if (dec < 0) dec = 0;
    if (dec > 6) dec = 6;
    snprintf(b, sizeof(b), "%.*f", dec, valToNum(args[0]));
    return vStr(b);
  }
  if (!strcmp(fn, "pad2") && argc >= 1) {
    char b[16];
    snprintf(b, sizeof(b), "%02ld", (long)valToNum(args[0]));
    return vStr(b);
  }
  if (!strcmp(fn, "num") && argc >= 1) return vNum(valToNum(args[0]));
  if (!strcmp(fn, "len") && argc >= 1) {
    char b[RT_STR_MAX];
    valToStr(args[0], b, sizeof(b));
    return vNum((double)strlen(b));
  }
  if (!strcmp(fn, "sub") && argc >= 3) {
    char b[RT_STR_MAX], out[RT_STR_MAX];
    valToStr(args[0], b, sizeof(b));
    const int sl = (int)strlen(b);
    int st = (int)valToNum(args[1]);
    int cn = (int)valToNum(args[2]);
    if (st < 0) st = 0;
    if (st >= sl || cn <= 0) return vStr("");
    if (st + cn > sl) cn = sl - st;
    if (cn >= (int)sizeof(out)) cn = (int)sizeof(out) - 1;
    memcpy(out, b + st, (size_t)cn);
    out[cn] = '\0';
    return vStr(out);
  }
  if (!strcmp(fn, "http_get") && argc >= 1) {
    char u[RT_STR_MAX];
    valToStr(args[0], u, sizeof(u));
    return vNum(rtHttpGet(u));
  }
  if (!strcmp(fn, "hget") && argc >= 1 && s_rt) {
    char k[32];
    valToStr(args[0], k, sizeof(k));
    return jsonLookup(s_rt->httpBuf, s_rt->httpLen, nullptr, k);
  }
  if (!strcmp(fn, "hget2") && argc >= 2 && s_rt) {
    char sec[32], k[32];
    valToStr(args[0], sec, sizeof(sec));
    valToStr(args[1], k, sizeof(k));
    return jsonLookup(s_rt->httpBuf, s_rt->httpLen, sec, k);
  }
  if (!strcmp(fn, "sd_read") && argc >= 1) {
    char p[64];
    valToStr(args[0], p, sizeof(p));
    return rtSdRead(p);
  }
  return vNum(0);
}

static Val parsePrimary(Expr& x) {
  skipWs(x);
  if (x.p >= x.e) return vNum(0);

  if (*x.p == '(') {
    x.p++;
    Val v = parseOr(x);
    matchCh(x, ')');
    return v;
  }

  if (*x.p == '"') {
    x.p++;
    char buf[RT_STR_MAX];
    size_t o = 0;
    while (x.p < x.e && *x.p != '"') {
      char ch = *x.p++;
      if (ch == '\\' && x.p < x.e) {
        const char n = *x.p++;
        ch = (n == 'n') ? ' ' : n;
      }
      if (o + 1 < sizeof(buf)) buf[o++] = ch;
    }
    if (x.p < x.e && *x.p == '"') x.p++;
    buf[o] = '\0';
    return vStr(buf);
  }

  if ((*x.p >= '0' && *x.p <= '9') || (*x.p == '.' && x.p + 1 < x.e && isdigit((unsigned char)x.p[1]))) {
    char num[32];
    size_t o = 0;
    while (x.p < x.e && o + 1 < sizeof(num) && (isdigit((unsigned char)*x.p) || *x.p == '.')) {
      num[o++] = *x.p++;
    }
    num[o] = '\0';
    return vNum(strtod(num, nullptr));
  }

  if (isalpha((unsigned char)*x.p) || *x.p == '_') {
    char id[20];
    size_t o = 0;
    while (x.p < x.e && (isalnum((unsigned char)*x.p) || *x.p == '_')) {
      if (o + 1 < sizeof(id)) id[o++] = *x.p;
      x.p++;
    }
    id[o] = '\0';

    skipWs(x);
    if (x.p < x.e && *x.p == '(') {
      x.p++;
      Val args[4];
      uint8_t argc = 0;
      if (!matchCh(x, ')')) {
        for (;;) {
          Val a = parseOr(x);
          if (argc < 4) args[argc++] = a;
          if (matchCh(x, ',')) continue;
          matchCh(x, ')');
          break;
        }
      }
      return evalBuiltinFn(id, args, argc);
    }
    if ((strcmp(id, "a") == 0 || strcmp(id, "arr") == 0) && x.p < x.e && *x.p == '[') {
      x.p++;
      const int idx = (int)valToNum(parseOr(x));
      matchCh(x, ']');
      if (s_rt && idx >= 0 && idx < (int)RT_ARR_LEN) return vNum(s_rt->arr[idx]);
      return vNum(0);
    }
    return getVar(id);
  }
  return vNum(0);
}

static Val parseUnary(Expr& x) {
  skipWs(x);
  if (matchCh(x, '-')) return vNum(-valToNum(parseUnary(x)));
  if (matchCh(x, '!')) return vNum(valTruth(parseUnary(x)) ? 0.0 : 1.0);
  return parsePrimary(x);
}

static Val parseMul(Expr& x) {
  Val l = parseUnary(x);
  for (;;) {
    skipWs(x);
    if (matchCh(x, '*')) {
      l = vNum(valToNum(l) * valToNum(parseUnary(x)));
    } else if (matchCh(x, '/')) {
      const double r = valToNum(parseUnary(x));
      l = vNum(fabs(r) > 1e-12 ? valToNum(l) / r : 0.0);
    } else if (matchCh(x, '%')) {
      const long r = (long)valToNum(parseUnary(x));
      l = vNum(r != 0 ? (double)((long)valToNum(l) % r) : 0.0);
    } else break;
  }
  return l;
}

static Val parseAdd(Expr& x) {
  Val l = parseMul(x);
  for (;;) {
    skipWs(x);
    if (matchCh(x, '+')) {
      Val r = parseMul(x);
      if (l.isStr || r.isStr) {
        char a[RT_STR_MAX], b[RT_STR_MAX], out[RT_STR_MAX];
        valToStr(l, a, sizeof(a));
        valToStr(r, b, sizeof(b));
        snprintf(out, sizeof(out), "%s%s", a, b);
        l = vStr(out);
      } else {
        l = vNum(l.num + r.num);
      }
    } else if (matchCh(x, '-')) {
      l = vNum(valToNum(l) - valToNum(parseMul(x)));
    } else break;
  }
  return l;
}

static Val parseCmp(Expr& x) {
  Val l = parseAdd(x);
  for (;;) {
    skipWs(x);
    if (matchStr(x, "==")) {
      Val r = parseAdd(x);
      if (l.isStr || r.isStr) {
        char a[RT_STR_MAX], b[RT_STR_MAX];
        valToStr(l, a, sizeof(a));
        valToStr(r, b, sizeof(b));
        l = vNum(strcmp(a, b) == 0 ? 1 : 0);
      } else l = vNum(fabs(l.num - r.num) < 1e-9 ? 1 : 0);
    } else if (matchStr(x, "!=")) {
      Val r = parseAdd(x);
      if (l.isStr || r.isStr) {
        char a[RT_STR_MAX], b[RT_STR_MAX];
        valToStr(l, a, sizeof(a));
        valToStr(r, b, sizeof(b));
        l = vNum(strcmp(a, b) != 0 ? 1 : 0);
      } else l = vNum(fabs(l.num - r.num) >= 1e-9 ? 1 : 0);
    } else if (matchStr(x, "<=")) {
      l = vNum(valToNum(l) <= valToNum(parseAdd(x)) ? 1 : 0);
    } else if (matchStr(x, ">=")) {
      l = vNum(valToNum(l) >= valToNum(parseAdd(x)) ? 1 : 0);
    } else if (matchCh(x, '<')) {
      l = vNum(valToNum(l) < valToNum(parseAdd(x)) ? 1 : 0);
    } else if (matchCh(x, '>')) {
      l = vNum(valToNum(l) > valToNum(parseAdd(x)) ? 1 : 0);
    } else break;
  }
  return l;
}

static Val parseAnd(Expr& x) {
  Val l = parseCmp(x);
  while (matchStr(x, "&&")) {
    Val r = parseCmp(x);
    l = vNum((valTruth(l) && valTruth(r)) ? 1 : 0);
  }
  return l;
}

static uint8_t s_nest = 0;
static Val parseOr(Expr& x) {
  if (s_nest >= 8) { rtError(x.lineNo, "Expression too deep"); return vNum(0); }
  struct Guard { Guard() { s_nest++; } ~Guard() { s_nest--; } } guard;
  Val l = parseAnd(x);
  while (matchStr(x, "||")) {
    Val r = parseAnd(x);
    l = vNum((valTruth(l) || valTruth(r)) ? 1 : 0);
  }
  return l;
}

static uint8_t parseArgList(Expr& x, Val* out, uint8_t maxArgs) {
  uint8_t n = 0;
  skipWs(x);
  if (x.p >= x.e) return 0;
  for (;;) {
    Val v = parseOr(x);
    if (n < maxArgs) out[n++] = v;
    if (!matchCh(x, ',')) break;
  }
  return n;
}

// ---------------------------------------------------------------------
//  Block matcher & executor
// ---------------------------------------------------------------------
static bool lineStartsKw(const LineRef& lr, const char* kw, const char** rest = nullptr) {
  const size_t n = strlen(kw);
  if (lr.len < n) return false;
  if (memcmp(lr.p, kw, n) != 0) return false;
  if (lr.len > n && (isalnum((unsigned char)lr.p[n]) || lr.p[n] == '_')) return false;
  if (rest) {
    const char* p = lr.p + n;
    while (p < lr.p + lr.len && (*p == ' ' || *p == '\t')) p++;
    *rest = p;
  }
  return true;
}

static bool isBlockOpener(const LineRef& lr) {
  return lineStartsKw(lr, "if") || lineStartsKw(lr, "while") ||
         lineStartsKw(lr, "for") || lineStartsKw(lr, "func");
}

static uint16_t findBlockEnd(uint16_t from, uint16_t limit) {
  int depth = 1;
  for (uint16_t i = from; i < limit; i++) {
    if (isBlockOpener(s_rt->lines[i])) depth++;
    else if (lineStartsKw(s_rt->lines[i], "end")) {
      if (--depth == 0) return i;
    }
  }
  return limit;
}

enum ExecFlow : uint8_t { FL_OK = 0, FL_RETURN, FL_BREAK, FL_EXIT, FL_ERR };

static ExecFlow execFunc(const char* name, uint8_t depth);

static ExecFlow execRange(uint16_t start, uint16_t end, uint8_t depth) {
  if (!s_rt || depth > RT_MAX_DEPTH) { rtError(0, "Stack overflow"); return FL_ERR; }

  for (uint16_t i = start; i < end; ) {
    if (++s_rt->steps > RT_MAX_STEPS) {
      rtError(s_rt->lines[i].lineNo, "App timeout (loop)");
      return FL_ERR;
    }
    const LineRef& lr = s_rt->lines[i];
    const char* rest = nullptr;
    const char* lineEnd = lr.p + lr.len;

    if (lineStartsKw(lr, "func")) {
      i = (uint16_t)(findBlockEnd((uint16_t)(i + 1), end) + 1);
      continue;
    }
    if (lineStartsKw(lr, "return")) return FL_RETURN;
    if (lineStartsKw(lr, "break"))  return FL_BREAK;
    if (lineStartsKw(lr, "exit"))   { s_rt->wantExit = true; return FL_EXIT; }

    if (lineStartsKw(lr, "if", &rest)) {
      const uint16_t endIdx = findBlockEnd((uint16_t)(i + 1), end);
      bool taken = false;
      int d = 0;
      uint16_t branchBodyStart = (uint16_t)(i + 1);
      Expr ex = {rest, lineEnd, lr.lineNo};
      bool curCond = valTruth(parseOr(ex));

      for (uint16_t j = (uint16_t)(i + 1); j <= endIdx; j++) {
        const bool atEnd = (j == endIdx);
        const char* erest = nullptr;
        const bool isElif = !atEnd && d == 0 && lineStartsKw(s_rt->lines[j], "elif", &erest);
        const bool isElse = !atEnd && d == 0 && lineStartsKw(s_rt->lines[j], "else");
        if (!atEnd) {
          if (isBlockOpener(s_rt->lines[j])) { d++; continue; }
          if (lineStartsKw(s_rt->lines[j], "end")) { d--; continue; }
        }
        if (atEnd || isElif || isElse) {
          if (!taken && curCond) {
            taken = true;
            const ExecFlow fl = execRange(branchBodyStart, j, (uint8_t)(depth + 1));
            if (fl != FL_OK) return fl;
          }
          if (isElif) {
            branchBodyStart = (uint16_t)(j + 1);
            if (!taken) {
              Expr e2 = {erest, s_rt->lines[j].p + s_rt->lines[j].len, s_rt->lines[j].lineNo};
              curCond = valTruth(parseOr(e2));
            } else curCond = false;
          } else if (isElse) {
            branchBodyStart = (uint16_t)(j + 1);
            curCond = !taken;
          }
        }
      }
      i = (uint16_t)(endIdx + 1);
      continue;
    }

    if (lineStartsKw(lr, "while", &rest)) {
      const uint16_t endIdx = findBlockEnd((uint16_t)(i + 1), end);
      for (;;) {
        if (++s_rt->steps > RT_MAX_STEPS) { rtError(lr.lineNo, "App timeout (while)"); return FL_ERR; }
        Expr ex = {rest, lineEnd, lr.lineNo};
        if (!valTruth(parseOr(ex))) break;
        const ExecFlow fl = execRange((uint16_t)(i + 1), endIdx, (uint8_t)(depth + 1));
        if (fl == FL_BREAK) break;
        if (fl != FL_OK) return fl;
      }
      i = (uint16_t)(endIdx + 1);
      continue;
    }

    if (lineStartsKw(lr, "for", &rest)) {
      const uint16_t endIdx = findBlockEnd((uint16_t)(i + 1), end);
      Expr ex = {rest, lineEnd, lr.lineNo};
      skipWs(ex);
      char vn[16];
      size_t o = 0;
      while (ex.p < ex.e && (isalnum((unsigned char)*ex.p) || *ex.p == '_')) {
        if (o + 1 < sizeof(vn)) vn[o++] = *ex.p;
        ex.p++;
      }
      vn[o] = '\0';
      if (!vn[0] || !matchCh(ex, '=')) { rtError(lr.lineNo, "Bad for syntax"); return FL_ERR; }
      const double startV = valToNum(parseOr(ex));
      skipWs(ex);
      if (!matchStr(ex, "to")) { rtError(lr.lineNo, "Missing 'to' in for"); return FL_ERR; }
      const double stopV = valToNum(parseOr(ex));
      double stepV = (stopV >= startV) ? 1.0 : -1.0;
      if (matchStr(ex, "step")) stepV = valToNum(parseOr(ex));
      if (fabs(stepV) < 1e-9) stepV = 1.0;

      for (double cur = startV; (stepV > 0 ? cur <= stopV + 1e-9 : cur >= stopV - 1e-9); cur += stepV) {
        if (++s_rt->steps > RT_MAX_STEPS) { rtError(lr.lineNo, "App timeout (for)"); return FL_ERR; }
        setVar(vn, vNum(cur), lr.lineNo);
        const ExecFlow fl = execRange((uint16_t)(i + 1), endIdx, (uint8_t)(depth + 1));
        if (fl == FL_BREAK) break;
        if (fl != FL_OK) return fl;
      }
      i = (uint16_t)(endIdx + 1);
      continue;
    }

    if (lineStartsKw(lr, "call", &rest)) {
      char fn[20];
      size_t o = 0;
      const char* p = rest;
      while (p < lineEnd && (isalnum((unsigned char)*p) || *p == '_')) {
        if (o + 1 < sizeof(fn)) fn[o++] = *p;
        p++;
      }
      fn[o] = '\0';
      const ExecFlow fl = execFunc(fn, (uint8_t)(depth + 1));
      if (fl == FL_EXIT || fl == FL_ERR) return fl;
      i++; continue;
    }

    if (lineStartsKw(lr, "set_tick", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      const long ms = (long)valToNum(parseOr(ex));
      s_rt->tickMs = ms <= 0 ? 0 : (uint32_t)(ms < 40 ? 40 : ms);
      s_rt->lastTickAt = millis();
      i++; continue;
    }
    if (lineStartsKw(lr, "redraw")) { s_rt->wantRedraw = true; i++; continue; }
    if (lineStartsKw(lr, "toast", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[2];
      const uint8_t n = parseArgList(ex, a, 2);
      if (n >= 1) {
        char m[64];
        valToStr(a[0], m, sizeof(m));
        ui_toast(m, n >= 2 ? (uint16_t)valToNum(a[1]) : Theme::TEXT, 2000);
      }
      i++; continue;
    }
    if (lineStartsKw(lr, "notify", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[2];
      const uint8_t n = parseArgList(ex, a, 2);
      if (n >= 1) {
        char t[64], b[64];
        valToStr(a[0], t, sizeof(t));
        if (n >= 2) valToStr(a[1], b, sizeof(b)); else b[0] = '\0';
        notify_push(t, b, NL_INFO);
      }
      i++; continue;
    }
    if (lineStartsKw(lr, "sd_write", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[2];
      if (parseArgList(ex, a, 2) >= 2) {
        char p[64], v[RT_STR_MAX];
        valToStr(a[0], p, sizeof(p));
        valToStr(a[1], v, sizeof(v));
        rtSdWrite(p, v);
      }
      i++; continue;
    }
    if (lineStartsKw(lr, "http_get", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[1];
      if (parseArgList(ex, a, 1) >= 1) {
        char u[RT_STR_MAX];
        valToStr(a[0], u, sizeof(u));
        setVar("http_code", vNum(rtHttpGet(u)), lr.lineNo);
      }
      i++; continue;
    }

    // ---- drawing commands ----
    if (lineStartsKw(lr, "bg", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      DrawCmd c = {}; c.type = CMD_BG; c.col = (uint16_t)valToNum(parseOr(ex));
      pushCmd(c); i++; continue;
    }
    if (lineStartsKw(lr, "bar", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      char t[64]; valToStr(parseOr(ex), t, sizeof(t));
      DrawCmd c = {}; c.type = CMD_BAR; c.s1 = poolStr(t);
      pushCmd(c); i++; continue;
    }
    if (lineStartsKw(lr, "soft", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[3]; const uint8_t n = parseArgList(ex, a, 3);
      char s1[24] = "", s2[24] = "", s3[24] = "";
      if (n >= 1) valToStr(a[0], s1, sizeof(s1));
      if (n >= 2) valToStr(a[1], s2, sizeof(s2));
      if (n >= 3) valToStr(a[2], s3, sizeof(s3));
      DrawCmd c = {}; c.type = CMD_SOFT; c.s1 = poolStr(s1); c.s2 = poolStr(s2); c.s3 = poolStr(s3);
      pushCmd(c); i++; continue;
    }
    if (lineStartsKw(lr, "rect", &rest) || lineStartsKw(lr, "box", &rest) || lineStartsKw(lr, "line", &rest)) {
      const uint8_t tp = lineStartsKw(lr, "rect") ? CMD_RECT : (lineStartsKw(lr, "box") ? CMD_BOX : CMD_LINE);
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[5];
      if (parseArgList(ex, a, 5) >= 5) {
        DrawCmd c = {}; c.type = tp;
        c.a = (int16_t)valToNum(a[0]); c.b = (int16_t)valToNum(a[1]);
        c.c = (int16_t)valToNum(a[2]); c.d = (int16_t)valToNum(a[3]);
        c.col = (uint16_t)valToNum(a[4]);
        pushCmd(c);
      }
      i++; continue;
    }
    if (lineStartsKw(lr, "rrect", &rest) || lineStartsKw(lr, "prog", &rest)) {
      const uint8_t tp = lineStartsKw(lr, "rrect") ? CMD_RRECT : CMD_PROG;
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[6];
      if (parseArgList(ex, a, 6) >= 6) {
        DrawCmd c = {}; c.type = tp;
        c.a = (int16_t)valToNum(a[0]); c.b = (int16_t)valToNum(a[1]);
        c.c = (int16_t)valToNum(a[2]); c.d = (int16_t)valToNum(a[3]);
        c.e = (int16_t)valToNum(a[4]); c.col = (uint16_t)valToNum(a[5]);
        pushCmd(c);
      }
      i++; continue;
    }
    if (lineStartsKw(lr, "circle", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[4];
      if (parseArgList(ex, a, 4) >= 4) {
        DrawCmd c = {}; c.type = CMD_CIRCLE;
        c.a = (int16_t)valToNum(a[0]); c.b = (int16_t)valToNum(a[1]);
        c.c = (int16_t)valToNum(a[2]); c.col = (uint16_t)valToNum(a[3]);
        pushCmd(c);
      }
      i++; continue;
    }
    if (lineStartsKw(lr, "text", &rest) || lineStartsKw(lr, "ctext", &rest)) {
      const uint8_t tp = lineStartsKw(lr, "text") ? CMD_TEXT : CMD_CTEXT;
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[5];
      if (parseArgList(ex, a, 5) >= 5) {
        char m[64]; valToStr(a[4], m, sizeof(m));
        DrawCmd c = {}; c.type = tp;
        c.a = (int16_t)valToNum(a[0]); c.b = (int16_t)valToNum(a[1]);
        c.c = (int16_t)valToNum(a[2]); c.col = (uint16_t)valToNum(a[3]);
        c.s1 = poolStr(m);
        pushCmd(c);
      }
      i++; continue;
    }
    if (lineStartsKw(lr, "label", &rest) || lineStartsKw(lr, "clabel", &rest)) {
      const uint8_t tp = lineStartsKw(lr, "label") ? CMD_LABEL : CMD_CLABEL;
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[4];
      if (parseArgList(ex, a, 4) >= 4) {
        char m[64]; valToStr(a[3], m, sizeof(m));
        DrawCmd c = {}; c.type = tp;
        c.a = (int16_t)valToNum(a[0]); c.b = (int16_t)valToNum(a[1]);
        c.col = (uint16_t)valToNum(a[2]);
        c.s1 = poolStr(m);
        pushCmd(c);
      }
      i++; continue;
    }
    if (lineStartsKw(lr, "card", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[5];
      if (parseArgList(ex, a, 5) >= 5) {
        DrawCmd c = {}; c.type = CMD_CARD;
        c.a = (int16_t)valToNum(a[0]); c.b = (int16_t)valToNum(a[1]);
        c.c = (int16_t)valToNum(a[2]); c.d = (int16_t)valToNum(a[3]);
        c.e = valTruth(a[4]) ? 1 : 0;
        pushCmd(c);
      }
      i++; continue;
    }
    if (lineStartsKw(lr, "row", &rest)) {
      Expr ex = {rest, lineEnd, lr.lineNo};
      Val a[4];
      if (parseArgList(ex, a, 4) >= 4) {
        char s1[40], s2[32];
        valToStr(a[1], s1, sizeof(s1));
        valToStr(a[2], s2, sizeof(s2));
        DrawCmd c = {}; c.type = CMD_ROW;
        c.a = (int16_t)valToNum(a[0]);
        c.e = valTruth(a[3]) ? 1 : 0;
        c.s1 = poolStr(s1); c.s2 = poolStr(s2);
        pushCmd(c);
      }
      i++; continue;
    }

    // ---- assignment: var = expr  or  a[idx] = expr ----
    {
      Expr ex = {lr.p, lineEnd, lr.lineNo};
      skipWs(ex);
      char id[20];
      size_t o = 0;
      while (ex.p < ex.e && (isalnum((unsigned char)*ex.p) || *ex.p == '_')) {
        if (o + 1 < sizeof(id)) id[o++] = *ex.p;
        ex.p++;
      }
      id[o] = '\0';
      skipWs(ex);
      if ((strcmp(id, "a") == 0 || strcmp(id, "arr") == 0) && matchCh(ex, '[')) {
        const int idx = (int)valToNum(parseOr(ex));
        if (!matchCh(ex, ']') || !matchCh(ex, '=')) { rtError(lr.lineNo, "Bad array assign"); return FL_ERR; }
        const double val = valToNum(parseOr(ex));
        if (idx >= 0 && idx < (int)RT_ARR_LEN) s_rt->arr[idx] = val;
      } else if (id[0] && matchCh(ex, '=')) {
        Val val = parseOr(ex);
        setVar(id, val, lr.lineNo);
      } else {
        rtError(lr.lineNo, "Unknown statement");
        return FL_ERR;
      }
    }
    i++;
  }
  return FL_OK;
}

static ExecFlow execFunc(const char* name, uint8_t depth) {
  if (!s_rt || !name || !name[0]) return FL_OK;
  for (uint8_t i = 0; i < s_rt->funcCount; i++) {
    if (strcmp(s_rt->funcs[i].name, name) == 0) {
      return execRange(s_rt->funcs[i].startLine, s_rt->funcs[i].endLine, depth);
    }
  }
  return FL_OK;
}

static void rebuildDisplayList() {
  if (!s_rt || s_rt->err[0]) return;
  s_rt->cmdCount = 0;
  s_rt->strUsed = 1;
  s_rt->strPool[0] = '\0';
  s_rt->steps = 0;
  execFunc("draw", 0);
}

static bool parseScript() {
  s_rt->lineCount = 0;
  s_rt->funcCount = 0;

  char* p = s_rt->src;
  uint16_t lineNo = 0;
  while (*p) {
    lineNo++;
    char* lineStart = p;
    while (*p && *p != '\n' && *p != '\r') p++;
    char* lineEnd = p;
    if (*p == '\r' && p[1] == '\n') p += 2;
    else if (*p) p++;

    while (lineStart < lineEnd && (*lineStart == ' ' || *lineStart == '\t')) lineStart++;
    if (lineStart >= lineEnd || *lineStart == '#') continue;

    bool inStr = false;
    char* scan = lineStart;
    while (scan < lineEnd) {
      if (*scan == '"' && (scan == lineStart || scan[-1] != '\\')) inStr = !inStr;
      else if (!inStr && *scan == '/' && scan + 1 < lineEnd && scan[1] == '/') {
        lineEnd = scan;
        break;
      }
      scan++;
    }
    while (lineEnd > lineStart && (lineEnd[-1] == ' ' || lineEnd[-1] == '\t')) lineEnd--;
    if (lineStart >= lineEnd) continue;

    if (s_rt->lineCount >= RT_MAX_LINES) { rtError(lineNo, "Script too many lines"); return false; }
    s_rt->lines[s_rt->lineCount++] = {lineStart, (uint16_t)(lineEnd - lineStart), lineNo};
  }

  for (uint16_t i = 0; i < s_rt->lineCount; ) {
    const char* rest = nullptr;
    if (lineStartsKw(s_rt->lines[i], "func", &rest)) {
      const uint16_t endIdx = findBlockEnd((uint16_t)(i + 1), s_rt->lineCount);
      if (endIdx >= s_rt->lineCount) { rtError(s_rt->lines[i].lineNo, "Unclosed func"); return false; }
      if (s_rt->funcCount < RT_MAX_FUNCS) {
        char fn[20];
        size_t o = 0;
        const char* q = rest;
        const char* qe = s_rt->lines[i].p + s_rt->lines[i].len;
        while (q < qe && (isalnum((unsigned char)*q) || *q == '_')) {
          if (o + 1 < sizeof(fn)) fn[o++] = *q;
          q++;
        }
        fn[o] = '\0';
        FuncDef& fd = s_rt->funcs[s_rt->funcCount++];
        ui_copy(fd.name, sizeof(fd.name), fn);
        fd.startLine = (uint16_t)(i + 1);
        fd.endLine = endIdx;
      }
      i = (uint16_t)(endIdx + 1);
    } else {
      i++;
    }
  }
  return true;
}

void runtime_close() {
  if (s_rt) {
    reg_reloadWeatherCache();
    free(s_rt);
    s_rt = nullptr;
  }
}

bool runtime_active() { return s_rt != nullptr; }
bool runtime_busy()   { return s_rt != nullptr && s_rt->httpBusy; }

bool runtime_open(const char* path) {
  runtime_close();
  if (!sd_ready() || !path || !path[0]) return false;

  File f = SD.open(path, FILE_READ);
  if (!f || f.isDirectory()) {
    if (f) f.close();
    ui_toast("Cannot open app", Theme::ERR, 2000);
    return false;
  }
  const size_t sz = f.size();
  if (sz == 0 || sz >= RT_MAX_SRC) {
    f.close();
    ui_toast(sz == 0 ? "Empty app file" : "App too big (max 16 KB)", Theme::ERR, 2500);
    return false;
  }

  s_rt = reinterpret_cast<RuntimeState*>(calloc(1, sizeof(RuntimeState)));
  if (!s_rt) {
    f.close();
    ui_toast("Out of RAM", Theme::ERR, 2500);
    return false;
  }
  const size_t got = f.readBytes(s_rt->src, sz);
  f.close();
  s_rt->src[got] = '\0';

  const char* bn = sd_baseName(path);
  ui_copy(s_rt->appName, sizeof(s_rt->appName), bn);
  char* dot = strrchr(s_rt->appName, '.');
  if (dot) *dot = '\0';

  srand((unsigned)(millis() ^ (uint32_t)ESP.getCycleCount()));
  if (parseScript()) {
    s_rt->steps = 0;
    execFunc("init", 0);
    if (!s_rt->wantExit) rebuildDisplayList();
  }
  return true;
}

bool runtime_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav) {
  (void)now;
  if (!s_rt) { nav.target = NAV_HOME; return true; }

  if (s_rt->err[0] || (lp & KEY_BACK)) {
    if ((jp & (KEY_BACK | KEY_SELECT | KEY_HOME)) || (lp & KEY_BACK)) {
      nav.target = NAV_HOME;
      return true;
    }
    return false;
  }

  const uint32_t km = jp | (jpr & KEY_NAV_MASK);
  if (!km) return false;

  bool hasKey = false;
  for (uint8_t i = 0; i < s_rt->funcCount; i++) {
    if (strcmp(s_rt->funcs[i].name, "key") == 0) { hasKey = true; break; }
  }
  if (!hasKey) {
    if (jp & KEY_BACK) { nav.target = NAV_HOME; return true; }
    return false;
  }

  s_rt->keyMask = km;
  s_rt->steps = 0;
  s_rt->wantRedraw = false;
  execFunc("key", 0);
  s_rt->keyMask = 0;

  if (s_rt->wantExit) {
    nav.target = NAV_HOME;
    return true;
  }
  rebuildDisplayList();
  return true;
}

bool runtime_tick(uint32_t now) {
  if (!s_rt) return false;
  static uint32_t s_sdChk = 0;
  if ((uint32_t)(now - s_sdChk) >= 2000UL) {
    s_sdChk = now;
    if (!sd_ready() || !sd_probe()) { sd_markLost(); runtime_close(); ui_toast("SD card removed", Theme::ERR, 2500); return true; }
  }
  if (s_rt->err[0] || s_rt->tickMs == 0) return false;
  if ((uint32_t)(now - s_rt->lastTickAt) < s_rt->tickMs) return false;
  s_rt->lastTickAt = now;
  s_rt->steps = 0;
  s_rt->wantRedraw = false;
  execFunc("tick", 0);
  if (s_rt->wantExit) return true;
  if (s_rt->wantRedraw || s_rt->err[0]) {
    rebuildDisplayList();
    return true;
  }
  return false;
}

void runtime_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  if (!s_rt) return;

  if (s_rt->err[0]) {
    ui_statusBar(c, s_rt->appName[0] ? s_rt->appName : "App error");
    if (c.intersects(64, 96)) ui_card(c, 10, 64, 220, 96, false);
    ui_labelCentered(c, TFT_W / 2, 76, Theme::ERR, "App stopped", true);
    char l1[36];
    ui_fitText(s_rt->err, l1, sizeof(l1), 32);
    ui_textCentered(c, TFT_W / 2, 106, 1, Theme::TEXT, l1);
    ui_textCentered(c, TFT_W / 2, 134, 1, Theme::TEXT_DIM, "Press BACK to return Home");
    ui_softkeys(c, "", "OK", "BACK");
    return;
  }

  const char* pool = s_rt->strPool;
  for (uint16_t i = 0; i < s_rt->cmdCount; i++) {
    const DrawCmd& d = s_rt->cmds[i];
    switch (d.type) {
      case CMD_BG:     c.fillScreen(d.col); break;
      case CMD_BAR:    ui_statusBar(c, pool + d.s1); break;
      case CMD_SOFT:   ui_softkeys(c, pool + d.s1, pool + d.s2, pool + d.s3); break;
      case CMD_RECT:   if (c.intersects(d.b, d.d)) c.fillRect(d.a, d.b, d.c, d.d, d.col); break;
      case CMD_BOX:    if (c.intersects(d.b, d.d)) c.drawRect(d.a, d.b, d.c, d.d, d.col); break;
      case CMD_RRECT:  if (c.intersects(d.b, d.d)) c.fillRoundRect(d.a, d.b, d.c, d.d, d.e, d.col); break;
      case CMD_LINE:   c.drawLine(d.a, d.b, d.c, d.d, d.col); break;
      case CMD_CIRCLE: if (c.intersects((int16_t)(d.b - d.c), (int16_t)(d.c * 2 + 1))) c.fillCircle(d.a, d.b, d.c, d.col); break;
      case CMD_TEXT:   ui_text(c, d.a, d.b, (uint8_t)(d.c < 1 ? 1 : d.c), d.col, pool + d.s1); break;
      case CMD_CTEXT:  ui_textCentered(c, d.a, d.b, (uint8_t)(d.c < 1 ? 1 : d.c), d.col, pool + d.s1); break;
      case CMD_LABEL:  ui_label(c, d.a, d.b, d.col, pool + d.s1); break;
      case CMD_CLABEL: ui_labelCentered(c, d.a, d.b, d.col, pool + d.s1); break;
      case CMD_CARD:   if (c.intersects(d.b, d.d)) ui_card(c, d.a, d.b, d.c, d.d, d.e != 0); break;
      case CMD_ROW:    ui_row(c, (uint8_t)d.a, pool + d.s1, pool + d.s2, d.e != 0); break;
      case CMD_PROG:   if (c.intersects(d.b, d.d)) ui_bar(c, d.a, d.b, d.c, d.d, (uint8_t)d.e, d.col); break;
    }
  }
}
