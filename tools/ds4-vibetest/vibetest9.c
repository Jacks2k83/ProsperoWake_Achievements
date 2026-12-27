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


/* =====================================================================
 * v9: resident, DETACHED rumble thread injected into SceShellUI.
 * The stub below is position-independent: it uses no globals and calls
 * only through function pointers stored in the args struct (passed in
 * rdi). It is copied verbatim into the target and started with
 * pthread_create, then ptrace is detached so SceShellUI runs free.
 * ===================================================================== */

typedef struct {
    int64_t  fp_vibmode;   /* scePadSetVibrationMode(handle, mode)      */
    int64_t  fp_vib;       /* scePadSetVibration(handle, ScePadVibParam*)*/
    int64_t  fp_usleep;    /* usleep(useconds_t)                        */
    int32_t  handle;       /* DS4 pad handle (owned by SceShellUI)      */
    uint32_t iters;        /* number of on/off cycles                   */
    uint32_t interval_us;  /* half-period of each pulse                 */
    volatile int32_t counter; /* heartbeat, written by the thread       */
    volatile int32_t done;    /* set to 1 just before the thread exits  */
} V9Args;

__attribute__((noinline, used, section(".text.v9stub")))
static void *
v9_stub(void *arg)
{
    V9Args *a = (V9Args *)arg;
    typedef int32_t (*vibmode_fn)(int32_t, int32_t);
    typedef int32_t (*vib_fn)(int32_t, const void *);
    typedef void    (*usleep_fn)(unsigned int);
    vibmode_fn set_mode = (vibmode_fn)(uintptr_t)a->fp_vibmode;
    vib_fn     set_vib  = (vib_fn)(uintptr_t)a->fp_vib;
    usleep_fn  nap      = (usleep_fn)(uintptr_t)a->fp_usleep;

    for (uint32_t i = 0; i < a->iters; i++) {
        unsigned char on[2];  on[0] = 255; on[1] = 255;
        unsigned char off[2]; off[0] = 0;  off[1] = 0;
        if (set_mode) set_mode(a->handle, 1);
        set_vib(a->handle, on);
        nap(a->interval_us);
        set_vib(a->handle, off);
        nap(a->interval_us);
        a->counter = (int32_t)(i + 1);
    }
    {
        unsigned char off[2]; off[0] = 0; off[1] = 0;
        set_vib(a->handle, off);
    }
    a->done = 1;
    return (void *)0;
}

__attribute__((noinline, used, section(".text.v9stub")))
static void
v9_stub_end(void) { }

static int g_launched = 0;

static void
run_v9(const char *proc, const int32_t users[4])
{
    pid_t pids[4];
    size_t np = find_pids(proc, pids, 4);
    logf_("\n=== v9 target %s processes=%zu\n", proc, np);
    if (!np) { logf_("  not found\n"); return; }
    pid_t pid = pids[0];

    if (sys_ptrace(PT_ATTACH, pid, 0, 0)) {
        logf_("  PT_ATTACH pid=%d failed errno=%d\n", pid, errno);
        notify("Vibetest 9: no puedo entrar en %s", proc);
        return;
    }
    if (wait_stopped(pid, 5000) != 1) {
        logf_("  attach: tracee did not stop\n");
        (void)sys_ptrace(PT_DETACH, pid, 1, 0);
        return;
    }

    uint32_t lpad  = get_lib(pid, "libScePad");
    uint32_t llibc = get_lib(pid, "libSceLibcInternal");
    uint32_t lkern = get_lib(pid, "libkernel");
    if (!lkern) lkern = get_lib(pid, "libkernel_web");
    if (!lkern) lkern = get_lib(pid, "libkernel_sys");

    intptr_t f_gethandle = lpad  ? resolve_sym(pid, lpad,  "scePadGetHandle") : 0;
    intptr_t f_open      = lpad  ? resolve_sym(pid, lpad,  "scePadOpen") : 0;
    intptr_t f_close     = lpad  ? resolve_sym(pid, lpad,  "scePadClose") : 0;
    intptr_t f_isds4     = lpad  ? resolve_sym(pid, lpad,  "scePadIsDS4Connected") : 0;
    intptr_t f_vib       = lpad  ? resolve_sym(pid, lpad,  "scePadSetVibration") : 0;
    intptr_t f_vibmode   = lpad  ? resolve_sym(pid, lpad,  "scePadSetVibrationMode") : 0;
    intptr_t f_bcvib     = lpad  ? resolve_sym(pid, lpad,  "scePadSetPS4BcVibrationMode") : 0;
    intptr_t f_ps4compat = lpad  ? resolve_sym(pid, lpad,  "scePadEnablePs4CompatibleMode") : 0;
    intptr_t f_read      = lpad  ? resolve_sym(pid, lpad,  "scePadReadState") : 0;
    intptr_t f_devid     = lpad  ? resolve_sym(pid, lpad,  "scePadGetDeviceId") : 0;
    intptr_t f_devinfo   = lpad  ? resolve_sym(pid, lpad,  "scePadGetDeviceInfo") : 0;
    intptr_t f_malloc    = llibc ? resolve_sym(pid, llibc, "malloc") : 0;
    intptr_t f_free      = llibc ? resolve_sym(pid, llibc, "free") : 0;
    intptr_t f_usleep    = lkern ? resolve_sym(pid, lkern, "usleep") : 0;
    if (!f_usleep && llibc) f_usleep = resolve_sym(pid, llibc, "usleep");
    intptr_t f_pcreate   = lkern ? resolve_sym(pid, lkern, "pthread_create") : 0;
    if (!f_pcreate && lkern) f_pcreate = resolve_sym(pid, lkern, "scePthreadCreate");
    intptr_t f_pdetach   = lkern ? resolve_sym(pid, lkern, "pthread_detach") : 0;
    if (!f_pdetach && lkern) f_pdetach = resolve_sym(pid, lkern, "scePthreadDetach");

    intptr_t trap = lpad ? kernel_dynlib_fini_addr(pid, lpad) : 0;
    if (!trap && lpad) trap = kernel_dynlib_init_addr(pid, lpad);

    logf_("  pid=%d lpad=0x%x lkern=0x%x gethandle=%lx open=%lx vib=%lx vibmode=%lx\n",
          pid, lpad, lkern, (long)f_gethandle, (long)f_open, (long)f_vib, (long)f_vibmode);
    logf_("  bcvib=%lx ps4compat=%lx usleep=%lx pthread_create=%lx pthread_detach=%lx malloc=%lx trap=%lx\n",
          (long)f_bcvib, (long)f_ps4compat, (long)f_usleep, (long)f_pcreate, (long)f_pdetach,
          (long)f_malloc, (long)trap);

    if (!f_gethandle || !f_vib || !f_vibmode || !f_malloc || !f_usleep || !f_pcreate || !trap) {
        logf_("  missing required symbols, aborting\n");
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

    intptr_t scratch = (intptr_t)pt_call(pid, f_malloc, trap, 512, 0, 0, 0, 0, 0);
    if (scratch <= 0) { logf_("  scratch malloc failed\n"); goto restore; }

    /* --- locate the DS4 across all users/indices --- */
    int32_t ds4_handle = -1; int ds4_opened = 0;
    for (int u = 0; u < 4 && ds4_handle < 0; u++) {
        if (users[u] < 0) continue;
      for (int type = 0; type <= 2 && ds4_handle < 0; type += 2)
        for (int idx = 0; idx < 4 && ds4_handle < 0; idx++) {
            int opened = 0;
            int32_t h = (int32_t)pt_call(pid, f_gethandle, trap, (uint32_t)users[u], (uint32_t)type, (uint32_t)idx, 0, 0, 0);
            if (h < 0 && f_open) {
                h = (int32_t)pt_call(pid, f_open, trap, (uint32_t)users[u], (uint32_t)type, (uint32_t)idx, 0, 0, 0);
                opened = h >= 0;
            }
            if (h < 0) continue;
            /* prime the pad with a live read first (as v8 did): this
             * populates the device so GetDeviceId/Info return real data. */
            uint8_t data[120]; memset(data, 0, sizeof data);
            int32_t rr = -1; int connected = 0;
            if (f_read && pt_io_write(pid, scratch, data, sizeof data) == 0) {
                rr = (int32_t)pt_call(pid, f_read, trap, (uint32_t)h, (uint64_t)scratch, 0, 0, 0, 0);
                if (rr == 0 && mdbg_copyout(pid, scratch, data, sizeof data) == 0)
                    connected = data[76] != 0;
            }
            uint16_t vid = 0, pidp = 0; int32_t devid = -1, dr = -1, ir = -1;
            if (f_devid && pt_io_write(pid, scratch, &devid, 4) == 0) {
                dr = (int32_t)pt_call(pid, f_devid, trap, (uint32_t)h, (uint64_t)scratch, 0, 0, 0, 0);
                if (dr == 0) (void)mdbg_copyout(pid, scratch, &devid, 4);
            }
            if (dr == 0 && devid >= 0 && f_devinfo) {
                uint8_t info[256]; memset(info, 0, sizeof info);
                if (pt_io_write(pid, scratch, info, sizeof info) == 0) {
                    ir = (int32_t)pt_call(pid, f_devinfo, trap, (uint32_t)devid, (uint64_t)scratch, 0, 0, 0, 0);
                    if (ir == 0 && mdbg_copyout(pid, scratch, info, sizeof info) == 0) {
                        memcpy(&vid, info + 16, 2); memcpy(&pidp, info + 18, 2);
                    }
                }
            }
            int32_t isds4 = f_isds4 ? (int32_t)pt_call(pid, f_isds4, trap, (uint32_t)h, 0,0,0,0,0) : -1;
            int known_ds4 = (vid == 0x054c && (pidp == 0x05c4 || pidp == 0x09cc || pidp == 0x0ba0));
            logf_("  scan user=0x%x type=%d idx=%d handle=0x%x opened=%d read=0x%x connected=%d "
                  "devid=0x%x/0x%x info=0x%x vid=%04x pid=%04x isDS4=0x%x known=%d\n",
                  users[u], type, idx, h, opened, rr, connected, dr, devid, ir, vid, pidp, isds4, known_ds4);
            /* pick the DS4 only (by VID/PID, or isDS4 on a connected pad);
             * never grab the DualSense (054c/0ce6). */
            if (known_ds4 || (connected && isds4 > 0)) { ds4_handle = h; ds4_opened = opened; }
            else if (opened && f_close) (void)pt_call(pid, f_close, trap, (uint32_t)h, 0,0,0,0,0);
        }
    }
    if (ds4_handle < 0) {
        logf_("  no DS4 found\n");
        notify("Vibetest 9: no encontré ningún DS4. ¿Está conectado y asignado a tu usuario?");
        goto restore;
    }
    logf_("  DS4 handle=0x%x opened_here=%d\n", ds4_handle, ds4_opened);

    /* --- one-time recipe --- */
    int64_t ec = f_ps4compat ? pt_call(pid, f_ps4compat, trap, (uint32_t)ds4_handle, 0,0,0,0,0) : -99;
    int64_t bc = f_bcvib ? pt_call(pid, f_bcvib, trap, (uint32_t)ds4_handle, 1, 0,0,0,0) : -99;
    logf_("  recipe: ps4compat=0x%llx bcvib=0x%llx\n", (long long)ec, (long long)bc);

    /* --- lay out [stub][args][thread_id] in a fresh RWX block --- */
    size_t stub_len = (size_t)((uintptr_t)v9_stub_end - (uintptr_t)v9_stub);
    size_t stub_off = 16;
    size_t args_off = (stub_off + stub_len + 15) & ~(size_t)15;
    size_t tid_off  = (args_off + sizeof(V9Args) + 15) & ~(size_t)15;
    size_t alloc_sz = tid_off + 16;
    logf_("  stub_len=%zu alloc=%zu\n", stub_len, alloc_sz);

    intptr_t block = (intptr_t)pt_call(pid, f_malloc, trap, alloc_sz, 0, 0, 0, 0, 0);
    if (block <= 0) { logf_("  block malloc failed\n"); goto restore; }
    if (kernel_set_vmem_protection(pid, block, alloc_sz, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        logf_("  cannot make block RWX\n");
        (void)pt_call(pid, f_free, trap, (uint64_t)block, 0,0,0,0,0);
        goto restore;
    }
    intptr_t stub_addr = block + (intptr_t)stub_off;
    intptr_t args_addr = block + (intptr_t)args_off;
    intptr_t tid_addr  = block + (intptr_t)tid_off;

    if (pt_io_write(pid, stub_addr, (const void *)v9_stub, stub_len)) {
        logf_("  stub copy failed\n"); goto freeblock;
    }
    V9Args a; memset(&a, 0, sizeof a);
    a.fp_vibmode = f_vibmode;
    a.fp_vib = f_vib;
    a.fp_usleep = f_usleep;
    a.handle = ds4_handle;
    a.iters = 150;          /* 150 * (300ms + 300ms) = 90 s */
    a.interval_us = 300000;
    a.counter = 0; a.done = 0;
    if (pt_io_write(pid, args_addr, &a, sizeof a)) { logf_("  args write failed\n"); goto freeblock; }

    int64_t cr = pt_call(pid, f_pcreate, trap, (uint64_t)tid_addr, 0,
                         (uint64_t)stub_addr, (uint64_t)args_addr, 0, 0);
    logf_("  pthread_create=0x%llx tid_addr=0x%lx stub=0x%lx args=0x%lx\n",
          (long long)cr, (long)tid_addr, (long)stub_addr, (long)args_addr);
    if (cr != 0) { logf_("  pthread_create FAILED\n"); goto freeblock; }
    g_launched = 1;

    if (f_pdetach) {
        uint64_t tid = 0;
        int rd = mdbg_copyout(pid, tid_addr, &tid, sizeof tid);
        int64_t dr2 = (rd == 0 && tid) ? pt_call(pid, f_pdetach, trap, tid, 0,0,0,0,0) : -1;
        logf_("  detach tid=0x%llx result=0x%llx\n", (unsigned long long)tid, (long long)dr2);
    }
    /* leak block + handle on purpose: the detached thread owns them */
    goto restore;

freeblock:
    (void)pt_call(pid, f_free, trap, (uint64_t)block, 0,0,0,0,0);
    if (ds4_opened && f_close) (void)pt_call(pid, f_close, trap, (uint32_t)ds4_handle, 0,0,0,0,0);

restore:
    (void)pt_io_write(pid, trap, &orig, 1);
    if (prot >= 0) (void)kernel_set_vmem_protection(pid, trap, 16, prot);
    (void)sys_ptrace(PT_DETACH, pid, 1, 0);
    logf_("  detached from %s\n", proc);
}

int
main(void)
{
    mkdir(OUT_DIR, 0755);
    g_log = open(LOG_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    logf_("ds4-vibetest 9 (resident thread) fw=0x%08x\n", kernel_get_fw_version());

    int32_t users[4] = {-1, -1, -1, -1};
    (void)sceUserServiceInitialize(NULL);
    int ur = sceUserServiceGetLoginUserIdList(users);
    logf_("users rc=0x%x: %x %x %x %x\n", ur, users[0], users[1], users[2], users[3]);
    for (int i = 0; i < 4; i++) if (users[i] == -1 || users[i] == 0xff) users[i] = -1;

    notify("Vibetest 9: inyectando hilo residente en SceShellUI...");
    sleep(2);
    run_v9("SceShellUI", users);

    if (g_launched)
        notify("Vibetest 9: hilo lanzado. ABRE UN JUEGO DE EDEN y juega; el DS4 vibrará ~90 s. ¿Va fluido y vibra dentro del juego?");
    else
        notify("Vibetest 9: no se pudo lanzar el hilo. Mira el log.");
    logf_("done launched=%d\n", g_launched);
    if (g_log >= 0) close(g_log);
    return 0;
}
