#include <stdio.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

#include "backend.h"
#include "mdns_beacon.h"
#include "venc_api.h"
#include "venc_config.h"
#include "venc_respawn.h"

/* Single-instance gate.  We walk /proc and reject startup if any
 * other userspace process has comm "waybeam".  An earlier flock-based
 * pidfile lock was tried as belt-and-suspenders against the TOCTOU
 * window here, but on Star6E the SIGHUP-respawn handoff hit a kernel
 * race where the new image's flock() saw the OFD as still locked past
 * 600 ms after parent reap, with no /proc/PID/fd entry referencing
 * the file.  The /proc walk on its own is sufficient: the only path
 * to a second instance is an external `/usr/bin/waybeam &` racing the
 * init script, and the TOCTOU window between scan and process-exit
 * is irrelevant because both processes would notice each other on
 * the walk anyway.  Comm is pinned via prctl(PR_SET_NAME) early in
 * main so the SIGHUP-respawn child (whose comm is "waybeam-resp"
 * until execv) is correctly distinguished from a fully-running peer. */

#if defined(__arm__)
#include <ucontext.h>
/* DEBUG (fork branch debug/cv610-crash-reporter, not for upstream): name a
 * crash in the daemon's own log.  CV610 venc sometimes segfaults right after
 * its first frame when started straight after the previous instance exits
 * (2 in 21 quick restarts, 2026-12-04), and no core was caught.  stderr is
 * unbuffered and goes to the backend log; everything here is
 * async-signal-safe (write/open/read/prctl).  To read a report: subtract the
 * executable's r-xp base (maps dump) from pc/lr and the stack words, then
 * addr2line -f -e <a -g build of the same commit> (-g does not change code). */
static void crash_puts(const char *s)
{
	ssize_t n = write(STDERR_FILENO, s, strlen(s));
	(void)n;
}

static void crash_hex(const char *label, unsigned long v)
{
	char b[11];
	int i;

	b[0] = '0';
	b[1] = 'x';
	for (i = 0; i < 8; i++)
		b[2 + i] = "0123456789abcdef"[(v >> (28 - 4 * i)) & 15u];
	b[10] = '\0';
	crash_puts(label);
	crash_puts(b);
}

static void crash_handler(int sig, siginfo_t *si, void *ctx)
{
	const ucontext_t *uc = ctx;
	const unsigned long *sp = (const unsigned long *)uc->uc_mcontext.arm_sp;
	char comm[17] = {0};
	char buf[512];
	ssize_t n;
	int fd, i;

	(void)prctl(PR_GET_NAME, comm, 0, 0, 0);
	crash_hex("\nCRASH: sig=", (unsigned long)sig);
	crash_hex(" addr=", (unsigned long)si->si_addr);
	crash_puts(" thread=");
	crash_puts(comm);
	crash_hex(" pc=", uc->uc_mcontext.arm_pc);
	crash_hex(" lr=", uc->uc_mcontext.arm_lr);
	crash_hex(" sp=", uc->uc_mcontext.arm_sp);
	crash_puts("\nCRASH stack:");
	for (i = 0; sp && i < 48; i++)
		crash_hex(" ", sp[i]);
	crash_puts("\nCRASH maps:\n");
	fd = open("/proc/self/maps", O_RDONLY);
	if (fd >= 0) {
		while ((n = read(fd, buf, sizeof(buf))) > 0) {
			ssize_t w = write(STDERR_FILENO, buf, (size_t)n);
			(void)w;
		}
		close(fd);
	}
	crash_puts("CRASH end\n");
	signal(sig, SIG_DFL);
	raise(sig);
}

static void crash_reporter_install(void)
{
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
	struct sigaction sa;
	size_t i;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = crash_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		(void)sigaction(sigs[i], &sa, NULL);
}
#else
static void crash_reporter_install(void) {}
#endif

static int is_another_waybeam_running(void)
{
  pid_t my_pid = getpid();
  DIR* proc = opendir("/proc");
  if (!proc) {
    return 0;
  }

  struct dirent* ent;
  while ((ent = readdir(proc)) != NULL) {
    /* Skip non-numeric entries */
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
      continue;
    }

    long pid = strtol(ent->d_name, NULL, 10);
    if (pid <= 0 || pid == (long)my_pid) {
      continue;
    }

    /* Skip kernel threads (empty /proc/PID/cmdline).  Prevents a stale
     * "[waybeam]" MI_VENC kernel worker — left behind when MI_SYS_Exit
     * is bypassed by SIGKILL/OOM/panic — from blocking restart until
     * reboot.  Userspace processes always have argv[0]\0 in cmdline. */
    char cmdline_path[64];
    snprintf(cmdline_path, sizeof(cmdline_path), "/proc/%ld/cmdline", pid);
    FILE* cf = fopen(cmdline_path, "r");
    if (!cf) {
      continue;
    }
    int cmdline_empty = (fgetc(cf) == EOF);
    fclose(cf);
    if (cmdline_empty) {
      continue;
    }

    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/comm", pid);
    FILE* f = fopen(path, "r");
    if (!f) {
      continue;
    }

    char comm[32] = {0};
    if (fgets(comm, sizeof(comm), f)) {
      /* Strip trailing newline */
      size_t len = strlen(comm);
      if (len > 0 && comm[len - 1] == '\n') {
        comm[len - 1] = '\0';
      }
      if (strcmp(comm, "waybeam") == 0) {
        fclose(f);
        closedir(proc);
        return 1;
      }
    }
    fclose(f);
  }

  closedir(proc);
  return 0;
}

int main(int argc, char* argv[])
{
	const BackendOps *backend;
	VencConfig cfg;

  (void)argc;
  (void)argv;

  /* Pin /proc/self/comm to "waybeam" before is_another_waybeam_running().
   * The kernel derives comm from basename(argv[0]) on execve, so the
   * normal init-script start (/usr/bin/waybeam) and the SIGHUP-respawn
   * execv (argv[0]="waybeam" — see star6e_runtime_respawn_after_exit)
   * already produce comm="waybeam".  This prctl is defensive belt-and-
   * suspenders: it guarantees the scanner key regardless of what argv[0]
   * an external caller decides to pass. */
  (void)prctl(PR_SET_NAME, "waybeam", 0, 0, 0);
  crash_reporter_install();

  if (is_another_waybeam_running()) {
    printf("waybeam already running... exiting...\n");
    return 1;
  }

	backend = backend_get_selected();
	if (!backend || !backend->name) {
		fprintf(stderr, "ERROR: No backend compiled into this build.\n");
		return 1;
	}

	printf("> SoC backend build: %s\n", backend->name);

	/* The config file is a program-level input, so it is read exactly once
	 * here and the parsed value is handed to everything that needs it.  A
	 * module that opens it for itself is a second source of truth: the mDNS
	 * beacon used to load it separately, and a config write landing between
	 * that read and the backend's own left the device advertising a web_port
	 * the HTTP server never bound.  Loading before the beacon also fixes the
	 * ordering — a malformed config now exits without ever having announced,
	 * rather than announcing defaults and immediately sending a goodbye.
	 *
	 * venc_config_load() reports its own failures, and treats a missing file
	 * as "use defaults" (0); only an unreadable or malformed one returns
	 * non-zero. */
	venc_config_defaults(&cfg);
	if (venc_config_load(VENC_CONFIG_DEFAULT_PATH, &cfg) != 0)
		return 1;
	venc_api_set_config_path(VENC_CONFIG_DEFAULT_PATH);

	/* mDNS device beacon — announce-only, self-contained thread.  Makes
	 * the encoder discoverable as _waybeam-venc._tcp independent of the
	 * optional waybeam-hub.  Inert if discovery is disabled in the config
	 * or no usable interface exists; never blocks the encode path. */
	MdnsBeacon beacon;
	mdns_beacon_start_from_cfg(&beacon, &cfg);

	int rc = backend_execute(backend, &cfg);

	/* Multicast a goodbye and tear down before any SIGHUP-respawn exec so
	 * peers see the device leave; the successor re-announces on boot. */
	mdns_beacon_stop(&beacon);

	/* SIGHUP / /api/v1/restart / restart-required config exits cleanly
	 * here and forks a successor process for a true cold restart. SigmaStar
	 * needs this because in-process MI_SYS_Exit + MI_SYS_Init does not yield
	 * a clean kernel state; CV610 uses the same handoff for a fresh MPP graph.
	 * See include/venc_respawn.h. */
	if (venc_respawn_pending())
		venc_respawn_after_exit();
	return rc;
}
