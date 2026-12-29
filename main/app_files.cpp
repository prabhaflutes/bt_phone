#include <SD.h>
#include <strings.h>
#include "app_files.h"
#include "sd_storage.h"
#include "scratch.h"
#include "app_loader.h"
#include "app_launcher.h"
#include "keypad_165.h"
#include "gps_nmea.h"
#include "sys_ctrl.h"

enum FileMenu : uint8_t { M_NEWDIR = 1, M_NEWFILE, M_DELETE, M_RUN, M_FORCE, M_REFRESH, M_APPS, M_ROOT };
enum Prompt : uint8_t { P_NONE = 0, P_DIR, P_FILE };

static constexpr uint8_t RM_MAX_DEPTH = 6;      // recursive delete never goes deeper (bounded stack)

static char     s_cwd[48] = "/";
static uint8_t  s_sel = 0, s_top = 0;
static bool     s_trunc = false;
static bool     s_safe = false;
static UiMenu   s_menu;
static UiConfirm s_conf;
static T9Engine  s_t9;                         // name entry for New Folder / New File
static char      s_name[28];
static uint8_t   s_prompt = P_NONE;

void files_setSafeMode(bool safe) { s_safe = safe; }

static bool isBapp(const char* n) {
  const size_t l = strlen(n);
  return l > 5 && strcasecmp(n + l - 5, ".bapp") == 0;
}

static bool isBin(const char* n) {
  const size_t l = strlen(n);
  return (l > 4 && strcasecmp(n + l - 4, ".bin") == 0) || isBapp(n);
}

static void joinPath(char* out, size_t cap, const char* name) {
  if (strcmp(s_cwd, "/") == 0) snprintf(out, cap, "/%s", name);
  else                         snprintf(out, cap, "%s/%s", s_cwd, name);
}

static bool before(const FileEntry& a, const FileEntry& b) {      // folders first, then A-Z
  if (a.dir != b.dir) return a.dir;
  return strcasecmp(a.name, b.name) < 0;
}

// Directory read, INCREMENTAL: a few entries per loop pass (files_tick), so entering a huge folder
// (a map-tile cache with thousands of files) never freezes the screen or the keypad.
static File     s_dirH;
static bool     s_scanActive = false;
static uint16_t s_scanned = 0;
static char     s_wantSel[28] = "";                 // entry to highlight once it has been read (after New Folder / New File)

static void loadDir() {
  if (s_scanActive) s_dirH.close();
  s_scanActive = false;
  g_scratch.files.n = 0;
  s_trunc = false;
  if (!sd_ready()) return;
  s_dirH = SD.open(s_cwd);
  if (!s_dirH || !s_dirH.isDirectory()) {
    s_dirH.close();
    if (!sd_probe()) sd_markLost();
    return;
  }
  s_scanned = 0;
  s_scanActive = true;
}

static void selectByName(const char* nm);

static bool scanStep(uint8_t budget) {
  if (!s_scanActive) return false;
  bool changed = false;
  for (uint8_t k = 0; k < budget; k++) {
    File f = s_dirH.openNextFile();
    if (!f) {
      s_dirH.close();
      s_scanActive = false;
      changed = true;
      if (s_wantSel[0]) { selectByName(s_wantSel); s_wantSel[0] = '\0'; }
      break;
    }
    if (++s_scanned > 400) { s_trunc = true; s_dirH.close(); s_scanActive = false; changed = true; break; }
    const char* nm = sd_baseName(f.name());
    if (!nm[0] || nm[0] == '.') continue;
    if (strlen(nm) >= sizeof(g_scratch.files.e[0].name) || g_scratch.files.n >= FILES_MAX) { s_trunc = true; continue; }
    FileEntry e;
    ui_copy(e.name, sizeof(e.name), nm);
    e.dir = f.isDirectory();
    e.size = e.dir ? 0 : (uint32_t)f.size();
    uint8_t pos = g_scratch.files.n;
    while (pos > 0 && before(e, g_scratch.files.e[pos - 1])) {
      g_scratch.files.e[pos] = g_scratch.files.e[pos - 1];
      pos--;
    }
    g_scratch.files.e[pos] = e;
    g_scratch.files.n++;
    changed = true;
  }
  return changed;
}

static void fixScroll() {
  if (s_sel < s_top) s_top = s_sel;
  if (s_sel >= s_top + UI_LIST_ROWS) s_top = (uint8_t)(s_sel - UI_LIST_ROWS + 1);
}

void files_enter() {
  ui_menuClear(s_menu);
  s_conf.active = false;
  s_prompt = P_NONE;
  s_sel = s_top = 0;
  loadDir();
}

static void goUp() {
  if (strcmp(s_cwd, "/") == 0) return;
  char* sl = strrchr(s_cwd, '/');
  if (sl == s_cwd) s_cwd[1] = '\0';
  else if (sl) *sl = '\0';
  s_sel = s_top = 0;
  loadDir();
}

static void enterDir(const char* name) {
  char p[48];
  joinPath(p, sizeof(p), name);
  if (strlen(p) >= sizeof(s_cwd)) { ui_toast("Path too long", Theme::ERR); return; }
  ui_copy(s_cwd, sizeof(s_cwd), p);
  s_sel = s_top = 0;
  loadDir();
}

// ---------------------------------------------------------------------
//  Create (T9 prompt) and delete (recursive, depth-capped)
// ---------------------------------------------------------------------
// Removes characters FAT / the SD library cannot store, trims spaces and trailing dots.
static void sanitizeName(const char* in, char* out, size_t cap) {
  size_t o = 0;
  for (size_t i = 0; in[i] && o + 1 < cap; i++) {
    const unsigned char ch = (unsigned char)in[i];
    if (ch < 32 || ch == 127 || strchr("\\/:*?\"<>|", ch)) continue;
    if (ch == ' ' && o == 0) continue;                          // no leading spaces
    out[o++] = (char)ch;
  }
  while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.')) o--;   // no trailing spaces / dots
  out[o] = '\0';
  if (strcmp(out, ".") == 0 || strcmp(out, "..") == 0) out[0] = '\0';
}

static void beginPrompt(uint8_t kind) {
  s_prompt = kind;
  s_t9.begin(s_name, sizeof(s_name));
  s_t9.clear();
  s_t9.setMode(T9_LOWER);
  if (kind == P_FILE) s_t9.setText("new.txt");                  // edit it, or just press CREATE
}

static void selectByName(const char* nm) {
  for (uint8_t i = 0; i < g_scratch.files.n; i++) {
    if (strcmp(g_scratch.files.e[i].name, nm) == 0) { s_sel = i; fixScroll(); return; }
  }
}

static void commitPrompt() {
  char nm[28];
  sanitizeName(s_t9.text(), nm, sizeof(nm));
  if (!nm[0]) { ui_toast("Type a name first", Theme::WARN, 1500); return; }
  char p[48];
  joinPath(p, sizeof(p), nm);
  if (strlen(p) > 46) { ui_toast("Path too long", Theme::ERR); return; }
  if (SD.exists(p)) { ui_toast("Already exists", Theme::WARN, 1800); return; }

  bool ok = false;
  if (s_prompt == P_DIR) {
    ok = SD.mkdir(p);
  } else {
    File f = SD.open(p, FILE_WRITE);
    ok = (bool)f;
    if (f) f.close();
  }
  if (!ok) {
    ui_toast(s_prompt == P_DIR ? "Could not create folder" : "Could not create file", Theme::ERR, 2500);
    if (!sd_probe()) sd_markLost();
    return;
  }
  ui_toast(s_prompt == P_DIR ? "Folder created" : "File created", Theme::OK, 1500);
  s_prompt = P_NONE;
  ui_copy(s_wantSel, sizeof(s_wantSel), nm);                    // highlighted as soon as the re-read reaches it
  loadDir();
}

// Empties a folder, then removes it. Entries are re-read from the start after every delete (deleting
// while iterating a FAT directory is unreliable), and recursion stops at RM_MAX_DEPTH levels.
static bool rmTree(const char* path, uint8_t depth) {
  if (depth > RM_MAX_DEPTH) return false;
  uint16_t guard = 0;
  for (;;) {
    char child[80];
    bool isDir = false, found = false;
    {
      File dir = SD.open(path);
      if (!dir || !dir.isDirectory()) { dir.close(); return false; }
      File e = dir.openNextFile();
      if (e) {
        const int n = snprintf(child, sizeof(child), "%s/%s", path, sd_baseName(e.name()));
        isDir = e.isDirectory();
        e.close();
        if (n <= 0 || (size_t)n >= sizeof(child)) { dir.close(); return false; }
        found = true;
      }
      dir.close();
    }
    if (!found) break;
    if (++guard > 2000) return false;
    gps_poll();                                                  // keep the GPS UART drained during long deletes
    if (isDir) { if (!rmTree(child, (uint8_t)(depth + 1))) return false; }
    else if (!SD.remove(child)) return false;
  }
  return SD.rmdir(path);
}

static void askDelete() {
  if (g_scratch.files.n == 0 || s_sel >= g_scratch.files.n) return;
  const FileEntry& e = g_scratch.files.e[s_sel];
  char l1[40], p[48];
  joinPath(p, sizeof(p), e.name);
  snprintf(l1, sizeof(l1), "Delete %.26s?", e.name);
  const char* l2 = "OK = Yes     BACK = No";
  if (e.dir) l2 = (strcmp(p, APPS_DIR) == 0) ? "Removes ALL apps! OK=Yes  BACK=No" : "Folder + contents. OK=Yes BACK=No";
  ui_confirmOpen(s_conf, e.dir ? "Delete folder" : "Delete file", l1, l2, "YES", "NO", true);
}

static void doDelete() {
  if (g_scratch.files.n == 0 || s_sel >= g_scratch.files.n) return;
  const FileEntry e = g_scratch.files.e[s_sel];                 // copy: loadDir() rewrites the scratch block
  char p[48];
  joinPath(p, sizeof(p), e.name);
  const bool ok = e.dir ? rmTree(p, 0) : SD.remove(p);
  if (ok) {
    loader_forgetCache(p);
    launcher_appsChanged();                                      // /apps may have changed
    ui_toast("Deleted", Theme::OK, 1500);
  } else {
    ui_toast("Delete failed", Theme::ERR, 2500);
    if (!sd_probe()) sd_markLost();
  }
  loadDir();
  if (s_sel >= g_scratch.files.n) s_sel = g_scratch.files.n ? (uint8_t)(g_scratch.files.n - 1) : 0;
  fixScroll();
}

static void requestRun(NavRequest& nav, bool force) {
  if (g_scratch.files.n == 0 || s_sel >= g_scratch.files.n) return;
  const FileEntry& e = g_scratch.files.e[s_sel];
  if (e.dir || !isBin(e.name)) return;
  if (s_safe) { ui_toast("Safe mode: apps disabled", Theme::WARN, 2500); return; }
  char p[NAV_PATH_MAX];
  joinPath(p, sizeof(p), e.name);
  if (strlen(p) >= NAV_PATH_MAX) { ui_toast("Path too long", Theme::ERR); return; }
  ui_copy(nav.path, sizeof(nav.path), p);
  nav.force = force;
  nav.target = isBapp(e.name) ? NAV_RUN_BAPP : NAV_LAUNCH_APP;
}

bool files_tick(uint32_t now) {
  (void)now;
  bool changed = scanStep(4);                                    // keep reading the folder in the background
  if (changed && g_scratch.files.n > 0 && s_sel >= g_scratch.files.n) s_sel = (uint8_t)(g_scratch.files.n - 1);
  if (s_prompt != P_NONE && s_t9.tick(millis())) changed = true;
  return changed;
}

bool files_update(uint32_t jp, uint32_t jpr, uint32_t lp, uint32_t now, NavRequest& nav) {
  if (s_prompt != P_NONE) {                                      // T9 name entry
    const bool emptyBefore = (s_t9.length() == 0);               // BACK on an empty field leaves the prompt
    if ((jp & KEY_BACK) && emptyBefore && !(lp & KEY_BACK)) { s_prompt = P_NONE; return true; }
    bool d = s_t9.process(jp, lp, now);
    if (jp & KEY_MENU) { s_t9.cycleMode(); d = true; }
    if (jp & (KEY_SELECT | KEY_ACTION)) { commitPrompt(); d = true; }
    return d;
  }
  if (s_conf.active) {
    const uint8_t r = ui_confirmHandle(s_conf, jp);
    if (r == 1) doDelete();
    return jp != 0;
  }
  if (s_menu.active) {
    const int8_t r = ui_menuHandle(s_menu, jp);
    if (r == -3) { sys_lock(); return true; }
    if (r == -2) return jp != 0;
    if (r == M_RUN || r == M_FORCE) requestRun(nav, r == M_FORCE);
    else if (r == M_NEWDIR)  { if (sd_ready()) beginPrompt(P_DIR);  else ui_toast("No SD card", Theme::WARN); }
    else if (r == M_NEWFILE) { if (sd_ready()) beginPrompt(P_FILE); else ui_toast("No SD card", Theme::WARN); }
    else if (r == M_DELETE)  askDelete();
    else if (r == M_REFRESH) { if (!sd_ready()) sd_mount(); loadDir(); }
    else if (r == M_APPS) { ui_copy(s_cwd, sizeof(s_cwd), APPS_DIR); s_sel = s_top = 0; loadDir(); }
    else if (r == M_ROOT) { ui_copy(s_cwd, sizeof(s_cwd), "/"); s_sel = s_top = 0; loadDir(); }
    return true;
  }

  bool dirty = false;
  const uint8_t n = g_scratch.files.n;
  if (n > 0) {
    if (jpr & KEY_DOWN) {
      if (s_sel + 1 < n) { s_sel++; dirty = true; }
      else if (jp & KEY_DOWN) { s_sel = 0; dirty = true; }
    }
    if (jpr & KEY_UP) {
      if (s_sel > 0) { s_sel--; dirty = true; }
      else if (jp & KEY_UP) { s_sel = (uint8_t)(n - 1); dirty = true; }
    }
    fixScroll();
  }
  if (jp & (KEY_SELECT | KEY_ACTION)) {
    if (n > 0) {
      const FileEntry& e = g_scratch.files.e[s_sel];
      if (e.dir) enterDir(e.name);
      else if (isBin(e.name)) requestRun(nav, false);
      else {
        char m[40];
        snprintf(m, sizeof(m), "%.22s  %lu B", e.name, (unsigned long)e.size);
        ui_toast(m, Theme::ACCENT);
      }
    }
    dirty = true;
  }
  if (jp & KEY_MENU) {
    ui_menuClear(s_menu);
    ui_menuAdd(s_menu, M_NEWDIR, "New Folder");
    ui_menuAdd(s_menu, M_NEWFILE, "New File");
    if (n > 0) ui_menuAdd(s_menu, M_DELETE, "Delete Selected");
    if (n > 0 && !g_scratch.files.e[s_sel].dir && isBin(g_scratch.files.e[s_sel].name)) {
      ui_menuAdd(s_menu, M_RUN, "Run app");
      ui_menuAdd(s_menu, M_FORCE, "Force re-flash");
    }
    ui_menuAdd(s_menu, M_REFRESH, "Refresh");
    ui_menuAdd(s_menu, M_APPS, "Go to /apps");
    ui_menuAdd(s_menu, M_ROOT, "Go to /");
    ui_menuOpen(s_menu);
    dirty = true;
  }
  if (jp & KEY_BACK) {
    if (strcmp(s_cwd, "/") == 0) nav.target = NAV_HOME;
    else goUp();
    dirty = true;
  }
  return dirty;
}

static void drawPrompt(StripCanvas& c) {
  ui_statusBar(c, nullptr);
  ui_header(c, s_prompt == P_DIR ? "New folder" : "New file", "Files");
  char b[44];
  ui_fitTail(s_cwd, b, sizeof(b), 30);
  ui_info(c, 32, "Create in:");
  ui_label(c, 12, 44, Theme::ACCENT, b);
  ui_info(c, 66, "Name");
  if (c.intersects(78, 36)) ui_card(c, 8, 78, 224, 36, true);
  char shown[32];
  snprintf(shown, sizeof(shown), "%s_", s_t9.text());                       // trailing "_" = cursor
  ui_fitTail(shown, b, sizeof(b), 22);
  ui_label(c, 18, 88, Theme::TEXT, b);
  snprintf(b, sizeof(b), "Mode %s     %u / %u characters", s_t9.modeLabel(), (unsigned)s_t9.length(), (unsigned)s_t9.maxLength());
  ui_info(c, 124, b);
  ui_info(c, 150, "1-9 0 type    BACK deletes a letter");
  ui_info(c, 162, "BACK on an empty name cancels");
  ui_info(c, 174, "MENU switches abc / ABC / 123");
  ui_softkeys(c, "MODE", "CREATE", "DEL");
}

void files_draw(StripCanvas& c) {
  c.fillScreen(Theme::BG);
  if (s_prompt != P_NONE) {
    drawPrompt(c);
    return;
  }
  if (s_conf.active) {
    ui_confirmDraw(c, s_conf);
    ui_softkeys(c, "", "OK", "BACK");
    return;
  }
  ui_statusBar(c, nullptr);
  ui_header(c, "Files", s_cwd);

  

  if (!sd_ready()) {
    ui_label(c, 14, (int16_t)(UI_LIST_Y + 2 * UI_ROW_H + 6), Theme::WARN, "No SD card");
    ui_info(c, (int16_t)(UI_LIST_Y + 3 * UI_ROW_H + 6), "MENU > Refresh to retry");
  } else if (g_scratch.files.n == 0) {
    ui_label(c, 14, (int16_t)(UI_LIST_Y + 2 * UI_ROW_H + 6), Theme::TEXT_DIM, s_scanActive ? "Reading..." : "Empty folder");
  }
  if (s_scanActive && g_scratch.files.n > 0) ui_text(c, 8, (int16_t)(UI_SOFTKEY_Y - 10), 1, Theme::ACCENT, "reading...");
  const uint8_t vis = UI_LIST_ROWS;
  for (uint8_t r = 0; r < vis; r++) {
    const uint8_t idx = (uint8_t)(s_top + r);
    if (idx >= g_scratch.files.n) break;
    const FileEntry& e = g_scratch.files.e[idx];
    char lab[34], sz[14] = "";
    snprintf(lab, sizeof(lab), "%s%s", e.name, e.dir ? "/" : "");
    if (!e.dir) {
      if (e.size >= 1048576UL) snprintf(sz, sizeof(sz), "%lu.%lu MB", (unsigned long)(e.size >> 20), (unsigned long)(((e.size & 0xFFFFF) * 10) >> 20));
      else if (e.size >= 1024) snprintf(sz, sizeof(sz), "%lu KB", (unsigned long)(e.size >> 10));
      else snprintf(sz, sizeof(sz), "%lu B", (unsigned long)e.size);
    }
    ui_rowAt(c, (int16_t)(40 + r * UI_ROW_H), lab, sz, idx == s_sel, e.dir ? Theme::ACCENT : Theme::TEXT_DIM, e.dir);
  }
  ui_scrollbar(c, 236, (int16_t)(UI_LIST_Y + UI_ROW_H), (int16_t)(vis * UI_ROW_H - 4), g_scratch.files.n, vis, s_top);
  if (s_trunc) ui_textRight(c, (int16_t)(TFT_W - 8), (int16_t)(UI_SOFTKEY_Y - 10), 1, Theme::WARN, "more...");

  const char* ctr = "OPEN";
  if (g_scratch.files.n > 0 && !g_scratch.files.e[s_sel].dir) ctr = isBin(g_scratch.files.e[s_sel].name) ? "RUN" : "INFO";
  ui_softkeys(c, "MENU", ctr, "BACK");
  if (s_menu.active) ui_menuDraw(c, s_menu);
}
