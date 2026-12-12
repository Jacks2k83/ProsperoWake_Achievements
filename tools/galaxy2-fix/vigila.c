/*
 * vigila-galaxy2.elf: resident PS5 payload (load it at boot, or send it to
 * elfldr on port 9021 once per boot).
 *
 * Every few seconds it checks whether Porpoise (PPSA99764) is running. When
 * Porpoise has just closed, and Super Mario Galaxy 2 was booted since the
 * last cleanup (its title.tmd exists again), it moves aside, never deletes:
 *   saves/User/Wii/fst.bin
 *   saves/User/Wii/sys/uid.sys
 *   saves/User/Wii/title/00010000/53423450/content/title.tmd
 *   saves/User/Cache/SB4P01.porpoise-starting
 * into /data/porpoise/saves/smg2-test/auto/ (last copy only). Saves are never
 * touched. Only one copy runs at a time (it holds 127.0.0.1:9566 as a lock).
 */
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>

#define PORPOISE "PPSA99764"
#define ROOT     "/data/porpoise/saves"
#define WII      ROOT "/User/Wii"
#define TMD      WII "/title/00010000/53423450/content/title.tmd"
#define BACKUP   ROOT "/smg2-test/auto"
#define LOG      BACKUP "/vigila-galaxy2.log"
#define LOCKPORT 9566
#define POLL_S   4
#define SETTLE_S 5

typedef struct notify_request {
  char useless1[45];
  char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

typedef struct app_info {
  uint32_t app_id;
  uint64_t unknown1;
  char title_id[14];
  char unknown2[0x3c];
} app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

static void logmsg(const char *fmt, ...) {
  FILE *f = fopen(LOG, "a");
  if (!f) return;
  /* keep the log small: start over past 64 KiB */
  fseek(f, 0, SEEK_END);
  if (ftell(f) > 65536) {
    fclose(f);
    f = fopen(LOG, "w");
    if (!f) return;
  }
  char ts[32];
  time_t now = time(NULL);
  strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
  fprintf(f, "%s ", ts);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(f, fmt, ap);
  va_end(ap);
  fputc('\n', f);
  fclose(f);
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
  for (char *p = buf + 1; *p; p++)
    if (*p == '/') { *p = 0; mkdir(buf, 0777); *p = '/'; }
  mkdir(buf, 0777);
}

/* 1 if a process of Porpoise exists, 0 if not, -1 if the list failed */
static int porpoise_running(void) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  size_t len = 0;
  if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0 || len == 0) return -1;
  len += len / 4;
  char *buf = malloc(len);
  if (!buf) return -1;
  if (sysctl(mib, 3, buf, &len, NULL, 0) != 0) { free(buf); return -1; }
  int found = 0;
  for (char *p = buf; p < buf + len;) {
    struct kinfo_proc *kp = (struct kinfo_proc *)p;
    if (kp->ki_structsize <= 0) break;
    app_info_t ai;
    memset(&ai, 0, sizeof(ai));
    if (sceKernelGetAppInfo(kp->ki_pid, &ai) == 0 &&
        strncmp(ai.title_id, PORPOISE, 9) == 0) { found = 1; break; }
    p += kp->ki_structsize;
  }
  free(buf);
  return found;
}

static int move_out(const char *src, const char *name) {
  struct stat st;
  char dst[512];
  if (stat(src, &st) != 0) return 0;
  if (!S_ISREG(st.st_mode)) { logmsg("ERROR %s no es un archivo normal", name); return -1; }
  snprintf(dst, sizeof(dst), "%s/%s", BACKUP, name);
  unlink(dst);
  if (rename(src, dst) == 0) { logmsg("apartado %s", name); return 1; }
  logmsg("ERROR no pude apartar %s (errno %d)", name, errno);
  return -1;
}

static void cleanup(void) {
  struct stat st;
  if (stat(TMD, &st) != 0) return; /* Galaxy 2 not booted since last time */
  int moved = 0, errors = 0, r;
  const char *src[] = {WII "/fst.bin", WII "/sys/uid.sys", TMD,
                       ROOT "/User/Cache/SB4P01.porpoise-starting"};
  const char *name[] = {"fst.bin", "uid.sys", "title.tmd", "SB4P01.porpoise-starting"};
  for (int i = 0; i < 4; i++) {
    r = move_out(src[i], name[i]);
    if (r > 0 && i < 3) moved++;
    if (r < 0) errors++;
  }
  char msg[160];
  if (errors) snprintf(msg, sizeof(msg), "Galaxy 2: %d error(es) al preparar. Mira %s", errors, LOG);
  else snprintf(msg, sizeof(msg), "Galaxy 2 preparado para la proxima vez (%d de 3).", moved);
  logmsg("%s", msg);
  notify(msg);
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);
  /* single instance */
  int s = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons(LOCKPORT);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) return 0;

  mkdirs(BACKUP);
  int was = porpoise_running();
  logmsg("arranca (Porpoise %s)", was == 1 ? "abierto" : was == 0 ? "cerrado" : "desconocido");
  if (was < 0) {
    notify("vigila-galaxy2: no puedo ver los procesos. No hago nada.");
    logmsg("ERROR sysctl kern.proc fallo (errno %d); salgo", errno);
    return 1;
  }
  if (was == 0) cleanup(); /* e.g. the PS5 was switched off with Porpoise open */
  notify("Vigilando Galaxy 2 en Porpoise.");

  for (;;) {
    sleep(POLL_S);
    int now = porpoise_running();
    if (now < 0) continue;
    if (now != was) logmsg("Porpoise %s", now ? "abierto" : "cerrado");
    if (was == 1 && now == 0) {
      sleep(SETTLE_S);
      if (porpoise_running() == 0) cleanup();
      else { logmsg("Porpoise abierto de nuevo"); now = 1; }
    }
    was = now;
  }
}
