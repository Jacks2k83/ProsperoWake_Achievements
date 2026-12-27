/*
 * ds4-vibetest: experimental probe. Tries to make a DualShock 4 vibrate by
 * calling libScePad's scePadSetVibration from inside different system
 * processes. Each numbered test vibrates for ~2 s, then stops; a PS5
 * notification announces each test so the user can note which one buzzed.
 * Log: /data/ds4-vibetest/log.txt
 *
 * Helper routines (sys_ptrace, pt_call, find_pids, resolve_sym...) are
 * adapted from PoorDS4 (ItsBlurf/PoorDS4, GPL-3.0). This file is GPL-3.0.
 * Stop PoorDS4 before running: its reader holds a ptrace on SceRemotePlay.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <machine/reg.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>
#include <ps5/nid.h>

#define OUT_DIR  "/data/ds4-vibetest"
#define LOG_FILE OUT_DIR "/log.txt"

extern int32_t sceUserServiceInitialize(void *params);
extern int32_t sceUserServiceGetLoginUserIdList(int32_t out_user_ids[4]);
extern int32_t sceKernelSendNotificationRequest(int, void *, size_t, int);

typedef struct { char unknown[45]; char message[3075]; } NotifyRequest;

static int g_log = -1;

static void
logf_(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 1) n = sizeof buf - 1;
    if (g_log >= 0) (void)write(g_log, buf, (size_t)n);
    klog_puts(buf);
}

static void
notify(const char *fmt, ...)
{
    NotifyRequest req;
    memset(&req, 0, sizeof req);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof req.message, fmt, ap);
    va_end(ap);
    logf_("NOTIFY: %s\n", req.message);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}

/* ---- privileged syscalls (from PoorDS4) ---- */
static int
elevated_syscall(int which, long a, long b, long c, long d)
{
    uint8_t privcaps[16];
    memset(privcaps, 0xff, sizeof privcaps);
    pid_t me = getpid();
    uint8_t caps[16];
    uint64_t authid = kernel_get_ucred_authid(me);
    if (!authid || kernel_get_ucred_caps(me, caps)) return -1;
    if (kernel_set_ucred_authid(me, 0x4800000000010003l)) return -1;
    if (kernel_set_ucred_caps(me, privcaps)) {
        (void)kernel_set_ucred_authid(me, authid);
        return -1;
    }
    int ret = (int)__syscall(which, a, b, c, d);
    int err = errno;
    (void)kernel_set_ucred_caps(me, caps);
    (void)kernel_set_ucred_authid(me, authid);
    errno = err;
    return ret;
}
#define sys_ptrace(r, p, a, d) elevated_syscall(SYS_ptrace, (r), (p), (long)(a), (d))
#define sys_kill(p, s)         elevated_syscall(SYS_kill, (p), (s), 0, 0)

static int
pt_io_write(pid_t pid, intptr_t dst, const void *src, size_t len)
{
    struct ptrace_io_desc iod;
    iod.piod_op = PIOD_WRITE_D;
    iod.piod_offs = (void *)dst;
    iod.piod_addr = (void *)src;
    iod.piod_len = len;
    return sys_ptrace(PT_IO, pid, &iod, 0);
}

/* Wait until the tracee is stopped (by SIGSTOP or trap). 1 = stopped. */
static int
wait_stopped(pid_t pid, int ms)
{
    for (int t = 0; t < ms; t++) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            if (WIFSTOPPED(st)) return 1;
            return 0;
        }
        if (r < 0) return 0;
        usleep(1000);
    }
    return -1;
}

static int64_t
pt_call(pid_t pid, intptr_t fn, intptr_t trap,
        uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    struct reg regs, saved;
    int status;
    if (sys_ptrace(PT_GETREGS, pid, &regs, 0)) return -1;
    saved = regs;
    intptr_t rsp = ((regs.r_rsp - 256) & ~(intptr_t)0xf) - 8;
    if (pt_io_write(pid, rsp, &trap, 8)) return -1;
    regs.r_rsp = rsp; regs.r_rip = fn;
    regs.r_rdi = a1; regs.r_rsi = a2; regs.r_rdx = a3;
    regs.r_rcx = a4; regs.r_r8 = a5; regs.r_r9 = a6;
    if (sys_ptrace(PT_SETREGS, pid, &regs, 0)) return -1;
    if (sys_ptrace(PT_CONTINUE, pid, 1, 0)) {
        (void)sys_ptrace(PT_SETREGS, pid, &saved, 0);
        return -1;
    }
    int got = 0;
    for (int ms = 0; ms < 5000;) {
        int r = waitpid(pid, &status, WNOHANG);
        if (r < 0) break;
        if (r == 0) { usleep(1000); ms++; continue; }
        if (!WIFSTOPPED(status)) return -1;
        int sig = WSTOPSIG(status);
        if (sig == SIGTRAP) { got = 1; break; }
        if (sig == SIGBUS || sig == SIGSEGV) {
            logf_("  pt_call: fault sig=%d (suppressed)\n", sig);
            (void)sys_ptrace(PT_SETREGS, pid, &saved, 0);
            return -2;
        }
        int fwd = (sig == SIGCHLD || sig == SIGSTOP) ? 0 : sig;
        if (sys_ptrace(PT_CONTINUE, pid, 1, fwd)) {
            (void)sys_ptrace(PT_SETREGS, pid, &saved, 0);
            return -1;
        }
    }
    if (!got) {
        logf_("  pt_call: timeout fn=0x%lx, stopping tracee\n", (long)fn);
        (void)sys_kill(pid, SIGSTOP);
        if (wait_stopped(pid, 3000) == 1)
            (void)sys_ptrace(PT_SETREGS, pid, &saved, 0);
        return -1;
    }
    if (sys_ptrace(PT_GETREGS, pid, &regs, 0)) {
        (void)sys_ptrace(PT_SETREGS, pid, &saved, 0);
        return -1;
    }
    (void)sys_ptrace(PT_SETREGS, pid, &saved, 0);
    return (int64_t)regs.r_rax;
}

static size_t
find_pids(const char *name, pid_t *pids, size_t max)
{
    int mib[4] = {1, 14, 8, 0};
    size_t sz, n = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0)) return 0;
    uint8_t *buf = malloc(sz);
    if (!buf) return 0;
    if (sysctl(mib, 4, buf, &sz, NULL, 0)) { free(buf); return 0; }
    pid_t me = getpid();
    for (uint8_t *p = buf; p + sizeof(int) <= buf + sz;) {
        int ss; memcpy(&ss, p, sizeof ss);
        if (ss < 448 || (size_t)ss > (size_t)(buf + sz - p)) break;
        pid_t pid; memcpy(&pid, p + 72, sizeof pid);
        char td[64]; size_t lim = (size_t)ss - 447; if (lim > 63) lim = 63;
        memcpy(td, p + 447, lim); td[lim] = 0;
        p += ss;
        if (pid == me || strcmp(td, name)) continue;
        int seen = 0;
        for (size_t i = 0; i < n; i++) if (pids[i] == pid) seen = 1;
        if (!seen && n < max) pids[n++] = pid;
    }
    free(buf);
    return n;
}

static intptr_t
resolve_sym(pid_t pid, uint32_t lib, const char *sym)
{
    intptr_t a = kernel_dynlib_dlsym(pid, lib, sym);
    if (a) return a;
    char nid[12];
    nid_encode(sym, nid);
    return kernel_dynlib_resolve(pid, lib, nid);
}

static uint32_t
get_lib(pid_t pid, const char *name)
{
    uint32_t h = 0;
    if (kernel_dynlib_handle(pid, name, &h) || !h) {
        char s[64];
        snprintf(s, sizeof s, "%s.sprx", name);
        h = 0;
        (void)kernel_dynlib_handle(pid, s, &h);
    }
    return h;
}

/* ---- the test ---- */
static int g_test_no = 0;

static void
run_target(const char *proc, int use_context, const int32_t users[4])
{
    pid_t pids[4];
    size_t np = find_pids(proc, pids, 4);
    logf_("\n=== target %s context=%d processes=%zu\n", proc, use_context, np);
    if (!np) { logf_("  not found, skipped\n"); return; }
    pid_t pid = pids[0];

    if (sys_ptrace(PT_ATTACH, pid, 0, 0)) {
        logf_("  PT_ATTACH pid=%d failed errno=%d (is PoorDS4 running?)\n", pid, errno);
        notify("Vibetest: no puedo entrar en %s (¿PoorDS4 activo?)", proc);
        return;
    }
    if (wait_stopped(pid, 5000) != 1) {
        logf_("  attach: tracee did not stop\n");
        (void)sys_ptrace(PT_DETACH, pid, 1, 0);
        return;
    }

    uint32_t lpad = get_lib(pid, "libScePad");
    uint32_t llibc = get_lib(pid, "libSceLibcInternal");
    intptr_t f_gethandle = lpad ? resolve_sym(pid, lpad, "scePadGetHandle") : 0;
    intptr_t f_open      = lpad ? resolve_sym(pid, lpad, "scePadOpen") : 0;
    intptr_t f_close     = lpad ? resolve_sym(pid, lpad, "scePadClose") : 0;
    intptr_t f_isds4     = lpad ? resolve_sym(pid, lpad, "scePadIsDS4Connected") : 0;
    intptr_t f_vib       = lpad ? resolve_sym(pid, lpad, "scePadSetVibration") : 0;
    intptr_t f_vibmode   = lpad ? resolve_sym(pid, lpad, "scePadSetVibrationMode") : 0;
    intptr_t f_priv      = lpad ? resolve_sym(pid, lpad, "scePadSetProcessPrivilege") : 0;
    intptr_t f_login     = lpad ? resolve_sym(pid, lpad, "scePadSetLoginUserNumber") : 0;
    intptr_t f_focus     = lpad ? resolve_sym(pid, lpad, "scePadSetProcessFocus") : 0;
    intptr_t f_malloc    = llibc ? resolve_sym(pid, llibc, "malloc") : 0;
    intptr_t f_light     = lpad ? resolve_sym(pid, lpad, "scePadSetLightBar") : 0;
    intptr_t f_lightrst  = lpad ? resolve_sym(pid, lpad, "scePadResetLightBar") : 0;
    intptr_t f_bcvib     = lpad ? resolve_sym(pid, lpad, "scePadSetPS4BcVibrationMode") : 0;
    intptr_t f_ps4compat = lpad ? resolve_sym(pid, lpad, "scePadEnablePs4CompatibleMode") : 0;
    intptr_t f_vibforce  = lpad ? resolve_sym(pid, lpad, "scePadSetVibrationForce") : 0;
    intptr_t f_vibstr    = lpad ? resolve_sym(pid, lpad, "scePadSetVibrationStrength") : 0;
    intptr_t f_outrep    = lpad ? resolve_sym(pid, lpad, "scePadOutputReport") : 0;
    intptr_t f_read      = lpad ? resolve_sym(pid, lpad, "scePadReadState") : 0;
    intptr_t f_devid     = lpad ? resolve_sym(pid, lpad, "scePadGetDeviceId") : 0;
    intptr_t f_devinfo   = lpad ? resolve_sym(pid, lpad, "scePadGetDeviceInfo") : 0;
    intptr_t trap = lpad ? kernel_dynlib_fini_addr(pid, lpad) : 0;
    if (!trap && lpad) trap = kernel_dynlib_init_addr(pid, lpad);
    logf_("  pid=%d libScePad=0x%x gethandle=%lx open=%lx isds4=%lx vib=%lx vibmode=%lx "
          "priv=%lx login=%lx focus=%lx malloc=%lx trap=%lx\n",
          pid, lpad, (long)f_gethandle, (long)f_open, (long)f_isds4, (long)f_vib,
          (long)f_vibmode, (long)f_priv, (long)f_login, (long)f_focus, (long)f_malloc, (long)trap);
    logf_("  extra: bcvib=%lx ps4compat=%lx vibforce=%lx vibstr=%lx outrep=%lx\n",
          (long)f_bcvib, (long)f_ps4compat, (long)f_vibforce, (long)f_vibstr, (long)f_outrep);
    if (!f_gethandle || !f_isds4 || !f_vib || !f_malloc || !trap) {
        logf_("  missing symbols, skipped\n");
        (void)sys_ptrace(PT_DETACH, pid, 1, 0);
        return;
    }

    uint8_t orig = 0;
    int prot = kernel_get_vmem_protection(pid, trap, 1);
    if (mdbg_copyout(pid, trap, &orig, 1) ||
        kernel_set_vmem_protection(pid, trap, 16, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        logf_("  cannot prepare trap\n");
        (void)sys_ptrace(PT_DETACH, pid, 1, 0);
        return;
    }
    uint8_t int3 = 0xcc;
    if (pt_io_write(pid, trap, &int3, 1)) goto restore;

    if (use_context) {
        int64_t r1 = f_priv ? pt_call(pid, f_priv, trap, 1, 0, 0, 0, 0, 0) : -99;
        int64_t r2 = f_login ? pt_call(pid, f_login, trap, 1, 0, 0, 0, 0, 0) : -99;
        int64_t r3 = f_focus ? pt_call(pid, f_focus, trap, 1, 0, 0, 0, 0, 0) : -99;
        logf_("  context: privilege=0x%llx login=0x%llx focus=0x%llx\n",
              (long long)r1, (long long)r2, (long long)r3);
    }

    intptr_t param = (intptr_t)pt_call(pid, f_malloc, trap, 512, 0, 0, 0, 0, 0);
    if (param <= 0) { logf_("  malloc failed\n"); goto restore; }

    for (int u = 0; u < 4; u++) {
        if (users[u] < 0) continue;
      for (int type = 0; type <= 2; type += 2)
        for (int idx = 0; idx < 4; idx++) {
            int opened = 0;
            int32_t h = (int32_t)pt_call(pid, f_gethandle, trap, (uint32_t)users[u], (uint32_t)type, (uint32_t)idx, 0, 0, 0);
            if (h < 0 && f_open) {
                h = (int32_t)pt_call(pid, f_open, trap, (uint32_t)users[u], (uint32_t)type, (uint32_t)idx, 0, 0, 0);
                opened = h >= 0;
            }
            if (h < 0) continue;
            int32_t ds4 = (int32_t)pt_call(pid, f_isds4, trap, (uint32_t)h, 0, 0, 0, 0, 0);
            /* live state */
            uint8_t data[120]; memset(data, 0, sizeof data);
            int32_t rr = -1; int connected = 0;
            if (f_read && pt_io_write(pid, param, data, sizeof data) == 0) {
                rr = (int32_t)pt_call(pid, f_read, trap, (uint32_t)h, (uint64_t)param, 0, 0, 0, 0);
                if (rr == 0 && mdbg_copyout(pid, param, data, sizeof data) == 0)
                    connected = data[76] != 0;
            }
            /* identity */
            int32_t devid = -1, dr = -1, ir = -1; uint16_t vid = 0, pidp = 0;
            if (f_devid && pt_io_write(pid, param, &devid, 4) == 0) {
                dr = (int32_t)pt_call(pid, f_devid, trap, (uint32_t)h, (uint64_t)param, 0, 0, 0, 0);
                if (dr == 0) (void)mdbg_copyout(pid, param, &devid, 4);
            }
            if (dr == 0 && devid >= 0 && f_devinfo) {
                uint8_t info[256]; memset(info, 0, sizeof info);
                if (pt_io_write(pid, param, info, sizeof info) == 0) {
                    ir = (int32_t)pt_call(pid, f_devinfo, trap, (uint32_t)devid, (uint64_t)param, 0, 0, 0, 0);
                    if (ir == 0 && mdbg_copyout(pid, param, info, sizeof info) == 0) {
                        memcpy(&vid, info + 16, 2); memcpy(&pidp, info + 18, 2);
                    }
                }
            }
            int known_ds4 = vid == 0x054c && (pidp == 0x05c4 || pidp == 0x09cc || pidp == 0x0ba0);
            logf_("  user=0x%x type=%d index=%d handle=0x%x opened=%d isDS4=0x%x read=0x%x connected=%d "
                  "devid=0x%x/0x%x info=0x%x vid=%04x pid=%04x knownDS4=%d\n",
                  users[u], type, idx, h, opened, ds4, rr, connected, dr, devid, ir, vid, pidp, known_ds4);
            if (connected || ds4 > 0 || known_ds4) {
                const char *kind = known_ds4 || ds4 > 0 ? "DS4" :
                    (vid == 0x054c && (pidp == 0x0ce6 || pidp == 0x0df2)) ? "DualSense" : "mando";
                /* helper macro: run one labelled attempt then pause so motors can spin */
                #define SPIN(label) do { \
                    g_test_no++; \
                    notify("Vibetest %d: %s, %s. %s", g_test_no, proc, kind, label); \
                    sleep(3); \
                    uint8_t on[2] = {255, 255}; pt_io_write(pid, param, on, 2); \
                    int64_t _vr = pt_call(pid, f_vib, trap, (uint32_t)h, (uint64_t)param, 0, 0, 0, 0); \
                    logf_("  TEST %d (%s): vibrate=0x%llx\n", g_test_no, label, (long long)_vr); \
                    (void)sys_ptrace(PT_CONTINUE, pid, 1, 0); sleep(2); \
                    (void)sys_kill(pid, SIGSTOP); if (wait_stopped(pid, 5000) != 1) goto out_running; \
                    uint8_t off[2] = {0,0}; pt_io_write(pid, param, off, 2); \
                    (void)pt_call(pid, f_vib, trap, (uint32_t)h, (uint64_t)param, 0, 0, 0, 0); \
                    sleep(1); \
                } while (0)

                /* A: enable PS4 compatible mode, then PS4-BC vibration mode */
                int64_t ec = f_ps4compat ? pt_call(pid, f_ps4compat, trap, (uint32_t)h, 0,0,0,0,0) : -99;
                int64_t bc = f_bcvib ? pt_call(pid, f_bcvib, trap, (uint32_t)h, 1, 0,0,0,0) : -99;
                int64_t vm = f_vibmode ? pt_call(pid, f_vibmode, trap, (uint32_t)h, 1, 0,0,0,0) : -99;
                logf_("  setup: ps4compat(h)=0x%llx bcvib(h,1)=0x%llx vibmode(h,1)=0x%llx\n",
                      (long long)ec, (long long)bc, (long long)vm);
                SPIN("A: modo PS4 + vibrar");

                /* B: scePadSetVibrationForce(handle, param{255,255}) */
                if (f_vibforce) {
                    g_test_no++;
                    notify("Vibetest %d: %s, %s. B: VibrationForce", g_test_no, proc, kind);
                    sleep(3);
                    uint8_t on[2] = {255,255}; pt_io_write(pid, param, on, 2);
                    int64_t fr = pt_call(pid, f_vibforce, trap, (uint32_t)h, (uint64_t)param, 0,0,0,0);
                    logf_("  TEST %d (B VibrationForce): =0x%llx\n", g_test_no, (long long)fr);
                    (void)sys_ptrace(PT_CONTINUE, pid, 1, 0); sleep(2);
                    (void)sys_kill(pid, SIGSTOP); if (wait_stopped(pid, 5000) != 1) goto out_running;
                    uint8_t off[2]={0,0}; pt_io_write(pid, param, off, 2);
                    (void)pt_call(pid, f_vibforce, trap, (uint32_t)h, (uint64_t)param, 0,0,0,0);
                    sleep(1);
                }

                /* C: raw output report. DS4 BT report 0x11: offsets 4=rumble weak(small), 5=rumble strong(large),
                 * 6..8 = lightbar RGB. We build a 78-byte buffer and call scePadOutputReport(handle, buf, len).
                 * pt_call suppresses a SEGV/BUS in the target and restores registers, so a wrong signature
                 * returns -2 instead of hanging. */
                if (f_outrep) {
                    uint8_t rep[96]; memset(rep, 0, sizeof rep);
                    rep[0]=0x11; rep[1]=0xc0; rep[2]=0x20; rep[3]=0xf3; rep[4]=0x04;
                    rep[7]=255; rep[8]=255;          /* small + large motor */
                    rep[9]=0; rep[10]=255; rep[11]=0; /* lightbar green, to see it too */
                    pt_io_write(pid, param, rep, sizeof rep);
                    g_test_no++;
                    notify("Vibetest %d: %s, %s. C: paquete crudo (luz verde+rumble)", g_test_no, proc, kind);
                    sleep(3);
                    int64_t o1 = pt_call(pid, f_outrep, trap, (uint32_t)h, (uint64_t)param, 78, 0,0,0);
                    int64_t o2 = (o1==-2||o1<0) ? pt_call(pid, f_outrep, trap, (uint32_t)h, 0x11, (uint64_t)param, 78,0,0) : 0;
                    logf_("  TEST %d (C outputReport): a=0x%llx b=0x%llx\n", g_test_no, (long long)o1, (long long)o2);
                    (void)sys_ptrace(PT_CONTINUE, pid, 1, 0); sleep(2);
                    (void)sys_kill(pid, SIGSTOP); if (wait_stopped(pid, 5000) != 1) goto out_running;
                    sleep(1);
                }
                #undef SPIN
            }
            if (opened && f_close)
                (void)pt_call(pid, f_close, trap, (uint32_t)h, 0, 0, 0, 0, 0);
        }
    }

restore:
    (void)pt_io_write(pid, trap, &orig, 1);
    if (prot >= 0) (void)kernel_set_vmem_protection(pid, trap, 16, prot);
    (void)sys_ptrace(PT_DETACH, pid, 1, 0);
    logf_("  detached\n");
    return;
out_running:
    /* trap byte stays an int3 in a library fini; only hit at unload */
    (void)sys_ptrace(PT_DETACH, pid, 1, 0);
}

int
main(void)
{
    mkdir(OUT_DIR, 0755);
    g_log = open(LOG_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    logf_("ds4-vibetest 6 fw=0x%08x\n", kernel_get_fw_version());

    int32_t users[4] = {-1, -1, -1, -1};
    (void)sceUserServiceInitialize(NULL);
    int ur = sceUserServiceGetLoginUserIdList(users);
    logf_("users rc=0x%x: %x %x %x %x\n", ur, users[0], users[1], users[2], users[3]);
    for (int i = 0; i < 4; i++) if (users[i] == -1 || users[i] == 0xff) users[i] = -1;

    notify("Vibetest: empiezo. Ten el DS4 en la mano.");
    sleep(4);
    run_target("SceRemotePlay", 0, users);
    run_target("SceRemotePlay", 1, users);
    if (g_test_no == 0)
        notify("Vibetest: no encontré ningún mando conectado. Mira el log.");
    else
        notify("Vibetest: fin (%d pruebas). Dime cuáles vibraron.", g_test_no);
    logf_("done tests=%d\n", g_test_no);
    if (g_log >= 0) close(g_log);
    return 0;
}
