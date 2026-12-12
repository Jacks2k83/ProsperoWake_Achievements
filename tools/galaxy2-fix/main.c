/*
 * prepara-galaxy2.elf: PS5 payload (send it to elfldr on port 9021).
 *
 * Workaround for Super Mario Galaxy 2 (SB4P01) hanging on every boot after
 * the first one in Porpoise: with Porpoise CLOSED, move these three Wii NAND
 * files out of the way, all together (Dolphin recreates them on boot):
 *   saves/User/Wii/fst.bin
 *   saves/User/Wii/sys/uid.sys
 *   saves/User/Wii/title/00010000/53423450/content/title.tmd
 * plus Porpoise's "failed start" marker for SB4P01, if present.
 * The save (GameData.bin) is never touched. The last copy of each moved file
 * is kept in /data/porpoise/saves/smg2-test/auto/ (overwritten each run).
 * See github.com/elripalda/Porpoise-Dolphin-Emulator-for-PS5/issues/50
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ROOT   "/data/porpoise/saves"
#define WII    ROOT "/User/Wii"
#define BACKUP ROOT "/smg2-test/auto"
#define LOG    BACKUP "/prepara-galaxy2.log"

typedef struct notify_request {
  char useless1[45];
  char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

static FILE *logf;

static void say(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  if (logf) {
    va_start(ap, fmt);
    vfprintf(logf, fmt, ap);
    va_end(ap);
  }
}

static void notify(const char *msg) {
  notify_request_t req;
  memset(&req, 0, sizeof(req));
  strncpy(req.message, msg, sizeof(req.message) - 1);
  sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static void mkdirs(const char *path) {
  char buf[512];
  strncpy(buf, path, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  for (char *p = buf + 1; *p; p++) {
    if (*p == '/') {
      *p = 0;
      mkdir(buf, 0777);
      *p = '/';
    }
  }
  mkdir(buf, 0777);
}

/* 1 = moved, 0 = was not there, -1 = error */
static int move_out(const char *src, const char *name) {
  struct stat st;
  char dst[512];
  if (stat(src, &st) != 0) {
    say("  no estaba: %s\n", name);
    return 0;
  }
  if (!S_ISREG(st.st_mode)) {
    say("  ERROR: %s no es un archivo normal, no lo toco\n", name);
    return -1;
  }
  snprintf(dst, sizeof(dst), "%s/%s", BACKUP, name);
  unlink(dst);
  if (rename(src, dst) == 0) {
    say("  apartado: %s\n", name);
    return 1;
  }
  /* rename failed (should not happen on the same FS): try a plain delete */
  if (unlink(src) == 0) {
    say("  borrado: %s (rename fallo, errno %d)\n", name, errno);
    return 1;
  }
  say("  ERROR: no pude quitar %s (errno %d)\n", name, errno);
  return -1;
}

int main(void) {
  struct stat st;
  int moved = 0, errors = 0, r;
  char msg[256];

  if (stat(ROOT, &st) != 0) {
    notify("Galaxy 2: no encuentro /data/porpoise/saves. No he tocado nada.");
    return 1;
  }
  mkdirs(BACKUP);
  logf = fopen(LOG, "a");
  time_t now = time(NULL);
  say("== prepara-galaxy2 %s", ctime(&now));

  struct { const char *path, *name; } files[] = {
    {WII "/fst.bin", "fst.bin"},
    {WII "/sys/uid.sys", "uid.sys"},
    {WII "/title/00010000/53423450/content/title.tmd", "title.tmd"},
    {ROOT "/User/Cache/SB4P01.porpoise-starting", "SB4P01.porpoise-starting"},
  };
  for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
    r = move_out(files[i].path, files[i].name);
    if (r > 0 && i < 3) moved++;
    if (r < 0) errors++;
  }

  if (errors)
    snprintf(msg, sizeof(msg),
             "Galaxy 2: %d error(es). Mira %s", errors, LOG);
  else if (moved)
    snprintf(msg, sizeof(msg),
             "Galaxy 2 listo (%d de 3 archivos apartados). Ya puedes abrir Porpoise.",
             moved);
  else
    snprintf(msg, sizeof(msg),
             "Galaxy 2 ya estaba listo (no habia nada que apartar).");
  say("%s\n", msg);
  notify(msg);
  if (logf) fclose(logf);
  return errors ? 1 : 0;
}
