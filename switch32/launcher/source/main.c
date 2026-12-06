/* Vita3K 32-bit launcher -- the 64-bit NRO. Started from its own HOME-menu
 * forwarder icon, it installs the 32-bit Vita3K core (romfs:/vita3k32.nsp) as
 * that icon's ExeFS override, atmosphere/contents/<icon>/exefs.nsp, copies the
 * core's assets (romfs:/assets) to sdmc:/switch/vista/assets, and restarts
 * into the core, as the 32-bit ports' launchers do. fwd_mine.h and
 * dcr_exefs.h are android32's. MIT.
 */
#include <dirent.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <switch.h>

#include "dcr_exefs.h"
#include "fwd_mine.h"
#include "vista_move.h"
#include "music.h"
#include "ui.h"

#define NSP_PATH "romfs:/vita3k32.nsp"
#define ASSETS_SRC "romfs:/assets"
#define DATA_DIR VISTA_DIR
#define ASSETS_DST DATA_DIR "/assets"
#define STAMP_NAME ".stamp"

static PadState g_pad;

/* One line in the core's start-up log, so it shows the launcher's part too. */
static void boot_note(const char *what) {
  FILE *f = fopen(DATA_DIR "/boot.log", "a");
  if (f) {
    fprintf(f, "---- launcher: %s\n", what);
    fclose(f);
  }
}

static void wait_exit(void) {
  ui_hint('+', "Exit");
  while (appletMainLoop()) {
    padUpdate(&g_pad);
    if (padGetButtonsDown(&g_pad) & HidNpadButton_Plus)
      break;
    svcSleepThread(16000000ll);
  }
}

static uint8_t *read_file(const char *path, size_t *len) {
  FILE *f = fopen(path, "rb");
  if (!f)
    return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *b = n > 0 ? malloc((size_t)n) : NULL;
  if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
    free(b);
    b = NULL;
  }
  fclose(f);
  *len = b ? (size_t)n : 0;
  return b;
}

static int write_file(const char *path, const uint8_t *d, size_t len) {
  char tmp[FS_MAX_PATH];
  snprintf(tmp, sizeof tmp, "%s.part", path);
  FILE *f = fopen(tmp, "wb");
  if (!f)
    return -1;
  int ok = fwrite(d, 1, len, f) == len;
  if (fclose(f) != 0)
    ok = 0;
  if (ok) {
    remove(path);
    ok = rename(tmp, path) == 0;
  }
  if (!ok)
    remove(tmp);
  return ok ? 0 : -1;
}

/* 1 if `path` holds exactly `len` bytes equal to `d`. */
static int same_file(const char *path, const uint8_t *d, size_t len) {
  size_t cur_len = 0;
  uint8_t *cur = read_file(path, &cur_len);
  int same = cur && cur_len == len && !memcmp(cur, d, len);
  free(cur);
  return same;
}

/* 0: installed or already current (*changed says which); -1: failed. */
static int install_core(uint64_t tid, int *changed) {
  size_t nsp_len = 0, out_len = 0;
  uint8_t *nsp = read_file(NSP_PATH, &nsp_len), *out = NULL;
  *changed = 0;
  if (!nsp || exefs_build_override(nsp, nsp_len, tid, &out, &out_len)) {
    ui_set("Vista could not start", "This launcher's copy of the core is missing or damaged. Copy vista.nro onto the SD card again.");
    free(nsp);
    return -1;
  }
  free(nsp);
  char dir[96], path[128];
  snprintf(dir, sizeof dir, "sdmc:/atmosphere/contents/%016" PRIX64, tid);
  snprintf(path, sizeof path, "%s/exefs.nsp", dir);
  if (same_file(path, out, out_len)) {
    free(out);
    return 0;
  }
  mkdir("sdmc:/atmosphere", 0777);
  mkdir("sdmc:/atmosphere/contents", 0777);
  mkdir(dir, 0777);
  int rc = write_file(path, out, out_len);
  free(out);
  if (rc) {
    char line[192];
    snprintf(line, sizeof line, "Could not write %s.", path);
    ui_set("Vista could not start", line);
    return -1;
  }
  *changed = 1;
  return 0;
}

/* Copies the tree at `src` into `dst` (directories created), skipping the
 * stamp, which is written last. -1 on the first failure. */
/* How many files are under `dir` (for the copy's progress). */
static int count_tree(const char *dir) {
  DIR *d = opendir(dir);
  if (!d)
    return 0;
  int n = 0;
  struct dirent *e;
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
      continue;
    char s[FS_MAX_PATH];
    snprintf(s, sizeof s, "%s/%s", dir, e->d_name);
    struct stat st;
    if (stat(s, &st) == 0)
      n += S_ISDIR(st.st_mode) ? count_tree(s) : 1;
  }
  closedir(d);
  return n;
}

static int g_total_files = 1;

static int copy_tree(const char *src, const char *dst, int *files) {
  DIR *d = opendir(src);
  if (!d)
    return -1;
  mkdir(dst, 0777);
  int rc = 0;
  struct dirent *e;
  while (rc == 0 && (e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, STAMP_NAME))
      continue;
    char s[FS_MAX_PATH], t[FS_MAX_PATH];
    snprintf(s, sizeof s, "%s/%s", src, e->d_name);
    snprintf(t, sizeof t, "%s/%s", dst, e->d_name);
    struct stat st;
    if (stat(s, &st) != 0) {
      rc = -1;
    } else if (S_ISDIR(st.st_mode)) {
      rc = copy_tree(s, t, files);
    } else {
      size_t len = 0;
      uint8_t *b = read_file(s, &len);
      /* an empty file reads back as NULL */
      rc = (b || st.st_size == 0) && write_file(t, b ? b : (const uint8_t *)"", len) == 0 ? 0 : -1;
      free(b);
      if (rc == 0) {
        (*files)++;
        char label[64];
        snprintf(label, sizeof label, "%d of %d files", *files, g_total_files);
        ui_progress((float)*files / (float)g_total_files, label);
      } else {
        char line[FS_MAX_PATH + 32];
        snprintf(line, sizeof line, "Could not copy %s.", t);
        ui_add(line);
      }
    }
  }
  closedir(d);
  return rc;
}

/* The core's static assets (builtin shaders, data, icons). Copied when the
 * stamp in the romfs differs from the SD card's. */
static int install_assets(void) {
  size_t stamp_len = 0;
  uint8_t *stamp = read_file(ASSETS_SRC "/" STAMP_NAME, &stamp_len);
  if (!stamp) {
    ui_set("Vista could not start", "This launcher's copy of the core's assets is missing. Copy vista.nro onto the SD card again.");
    return -1;
  }
  int rc = 0;
  if (!same_file(ASSETS_DST "/" STAMP_NAME, stamp, stamp_len)) {
    ui_set("Updating Vista", "Getting the new version ready. This takes a moment, once.");
    g_total_files = count_tree(ASSETS_SRC);
    if (g_total_files < 1)
      g_total_files = 1;
    ui_progress(0.f, "Copying files");
    music_start();
    int files = 0;
    remove(ASSETS_DST "/" STAMP_NAME);
    rc = copy_tree(ASSETS_SRC, ASSETS_DST, &files);
    if (rc == 0)
      rc = write_file(ASSETS_DST "/" STAMP_NAME, stamp, stamp_len);
    if (rc == 0)
      ui_progress(1.f, "Done");
    music_stop();
  }
  free(stamp);
  return rc;
}

/* 1 if the ExeFS at `path` is this core: its main.npdm is named "vita32k3". */
static int is_core_override(const char *path) {
  size_t len = 0;
  uint8_t *pfs = read_file(path, &len);
  const uint8_t *npdm;
  size_t npdm_len;
  int ours = pfs && exefs_find(pfs, len, "main.npdm", &npdm, &npdm_len) == 0 && npdm_len >= 0x30 &&
             !memcmp(npdm, "META", 4) && !strncmp((const char *)npdm + 0x20, "vita32k3", 16);
  free(pfs);
  return ours;
}

/* Started outside its icon: finds the core installed on forwarder icons
 * (atmosphere/contents/05.../exefs.nsp) and, on A, removes it, so launching
 * the icon runs this launcher again and installs its build. For when an
 * installed core cannot update itself. */
/* 1 when + was pressed (nothing left to wait for). */
static int repair(void) {
  char found[8][96];
  int n = 0;
  DIR *d = opendir("sdmc:/atmosphere/contents");
  struct dirent *e;
  while (d && n < 8 && (e = readdir(d))) {
    if (strlen(e->d_name) != 16 || strncmp(e->d_name, "05", 2))
      continue;
    snprintf(found[n], sizeof found[n], "sdmc:/atmosphere/contents/%s/exefs.nsp", e->d_name);
    if (is_core_override(found[n]))
      n++;
  }
  if (d)
    closedir(d);
  if (!n)
    return 0;
  ui_add("");
  ui_add("The core is installed on:");
  for (int i = 0; i < n; i++)
    ui_add(found[i]);
  ui_add("A removes it there, so that icon installs this build the next time it starts.");
  ui_hint('A', "Remove");
  while (appletMainLoop()) {
    padUpdate(&g_pad);
    u64 down = padGetButtonsDown(&g_pad);
    if (down & HidNpadButton_Plus)
      return 1;
    if (down & HidNpadButton_A) {
      ui_set("Removed", "");
      for (int i = 0; i < n; i++) {
        char line[160];
        snprintf(line, sizeof line, "%s %s", remove(found[i]) == 0 ? "Removed from" : "Could not remove it from", found[i]);
        ui_add(line);
      }
      ui_add("Now start Vista from its HOME Menu icon.");
      return 0;
    }
    svcSleepThread(16000000ll);
  }
  return 1;
}

int main(int argc, char **argv) {
  ui_init();
  padConfigureInput(8, HidNpadStyleSet_NpadStandard);
  padInitializeAny(&g_pad);
  romfsInit();
  ui_fade(1.f, 1.f, 16); /* it comes out of black, as Vista does */
  ui_set("Starting Vista", "");
  ui_fade(1.f, 0.f, 320);

  const char *self = argc > 0 && argv[0] ? argv[0] : "";
  u64 tid = 0;
  svcGetInfo(&tid, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
  const int in_05 = appletGetAppletType() == AppletType_Application && exefs_is_forwarder_tid(tid);
  int changed = 0;
  if (!in_05 || !(fwd_is_mine(self) || fwd_cfg_is_mine(self, tid))) {
    ui_set("Start Vista from its own icon",
           "In sphaira: Homebrew \xE2\x80\xBA Vista \xE2\x80\xBA Install Forwarder.\n"
           "Then start the new Vista icon on the HOME Menu: its first start sets it up.");
    if (!repair())
      wait_exit();
  } else if (vista_move_old_folder(self), mkdir("sdmc:/switch", 0777), mkdir(DATA_DIR, 0777), mkdir(DATA_DIR "/install", 0777),
             install_assets() != 0) {
    ui_add("The files could not be put on the SD card. Is it full, or locked?");
    wait_exit();
  } else if (install_core(tid, &changed) != 0) {
    wait_exit();
  } else if (!changed) {
    char line[192];
    snprintf(line, sizeof line, "Vista is installed for this icon (sdmc:/atmosphere/contents/%016" PRIX64 "/exefs.nsp), but Atmosphere started the launcher instead.", tid);
    ui_set("Vista could not start", line);
    ui_add("Restart the console, then start the icon again.");
    wait_exit();
  } else {
    boot_note("installed the core, restarting into it");
    ui_set("Starting Vista", "");
    svcSleepThread(250000000ll);
    /* Into black: Vista's home screen comes out of it (its entrance). */
    ui_fade(0.f, 1.f, 450);
    romfsExit();
    ui_exit();
    Result rc = appletRestartProgram(NULL, 0);
    ui_init();
    char line[128];
    snprintf(line, sizeof line, "Restarting did not work (0x%x): close this and start the icon again.", rc);
    ui_set("Vista could not start", line);
    wait_exit();
    ui_exit();
    return 0;
  }
  romfsExit();
  ui_exit();
  return 0;
}
