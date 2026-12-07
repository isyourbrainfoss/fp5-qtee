/* accept4, struct ucred (SO_PEERCRED) for the share socket. */
#define _GNU_SOURCE

#include "fp5_cmd.h"
#include "fp5_finger.h"
#include "fp5_image.h"
#include "fp5_fw.h"
#include "fp5_tee.h"
#include "fp5_wire.h"
#include "fp5_quiesce.h"
#include "fp5_quiesce_bus.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <scsi/sg.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdio_ext.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stddef.h>
#include <sched.h>
#include <sys/syscall.h>

/*
 * QTEE sendRequest returned MAXDATA (-95) for both 0x78000 and 8K/16K.
 * Stay under 4K per buffer until a larger size is shown to work.
 */
/* 1024/2048 is accepted. 2048/2048 is MAXDATA (-95). Config JSON is 1165 bytes. */
#define REQ_SZ 1536u
#define RSP_SZ 2048u
#define LID_GP 0x7000u
#define LID_RPMB 0x2000u
#define LID_TIME 11u
#define LID_SSD 0x3000u

struct listener {
	uint32_t id;
	struct fp5_shm shm;
};

struct svc {
	struct fp5_tee tee;
	pthread_t thr;
	volatile int ready;
	volatile int stop;
	pthread_mutex_t mu;
	struct listener ls[4];
	uint64_t listener_svc[4];
	int nls;
	int bsg;
	uint32_t last_rpmb_cmd;
	uint16_t last_rpmb_result;
	int last_rpmb_valid;
	int persist_write;
	int template_write;
	char template_name[256];
	unsigned rpmb_n;
	unsigned gp_n;
	uint8_t *req;
	uint8_t *rsp;
	uint8_t *req_out;
	uint8_t *rsp_out;
	uint64_t app;
	struct fp5_log last;
	int32_t last_rc;
	int cap_try;
};

static void sigusr1_nop(int sig)
{
	(void)sig;
}

static void logl(const char *s)
{
	flockfile(stdout);
	fputs(s, stdout);
	fputc('\n', stdout);
	fflush(stdout);
	funlockfile(stdout);
}

/* One per process. The bus thread and the command thread share it. */
static struct fp5_quiesce *qz;
static struct fp5_qz_bus *qbus;

static void qz_log(const char *s)
{
	logl(s);
}

static void logf(const char *fmt, ...)
{
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	logl(line);
}

/*
 * Monotonic ms since the session started, for TIME lines. The start line
 * also prints the wall clock, so a TIME line can be put next to the
 * watcher's unlock-watcher.log stamps.
 */
static struct timespec t_start;

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)(t.tv_sec - t_start.tv_sec) * 1000L +
	       (long)((t.tv_nsec - t_start.tv_nsec) / 1000000L);
}

static void tlog(int which, const char *event, const char *extra)
{
	char line[160];

	if (fp5_time_line(line, sizeof(line), which, event, now_ms(),
			  extra) > 0)
		logl(line);
}

/* Rescan policy. See fp5_wire.h. A root run may override it. */
static int auth_scans = FP5_AUTH_MAX_SCANS;
static long auth_rescan_ms = FP5_AUTH_RESCAN_MS;
static int auth_skip_falling = FP5_SKIP_FALLING;

static long env_long(const char *name, long def, long lo, long hi)
{
	const char *v = getenv(name);
	char *end = NULL;
	long x;

	if (!v || !*v)
		return def;
	x = strtol(v, &end, 10);
	if (!end || *end || x < lo || x > hi)
		return def;
	return x;
}

static void tune_init(void)
{
	char wall[64];
	struct timespec w;

	clock_gettime(CLOCK_MONOTONIC, &t_start);
	clock_gettime(CLOCK_REALTIME, &w);
	auth_scans = fp5_auth_scans_clamp(env_long("FP5_QTEE_AUTH_SCANS",
						   FP5_AUTH_MAX_SCANS, 1,
						   FP5_AUTH_SCANS_MAX));
	auth_rescan_ms = env_long("FP5_QTEE_RESCAN_MS", FP5_AUTH_RESCAN_MS,
				  0, 10000);
	auth_skip_falling = (int)env_long("FP5_QTEE_SKIP_FALLING",
					  FP5_SKIP_FALLING, 0, 1);
	snprintf(wall, sizeof(wall), "wall=%lld.%03ld",
		 (long long)w.tv_sec, (long)(w.tv_nsec / 1000000L));
	tlog(0, "start", wall);
	logf("TUNE scans=%d rescan_ms=%ld skip_falling=%d", auth_scans,
	     auth_rescan_ms, auth_skip_falling);
}

static int sysfs_write(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write(fd, text, strlen(text));
	close(fd);
	return n > 0 ? 0 : -1;
}

/*
 * Fast-tap tuning (2026-10-26). A press is IRQ -> QEV -> 3 CAP ->
 * REPORT; nearly all of it is trustlet time on the calling CPU, so the
 * calling thread is boosted for the press only: uclamp.min 1024 when the
 * kernel has it (schedutil then runs that CPU at max), else SCHED_FIFO 1
 * (schedutil also goes to max for an RT task), plus a cpu_dma_latency 0
 * hold so the CPU stays out of deep idle between commands. The hold and
 * the class end with the press. FP5_QTEE_BOOST=0 turns all of it off.
 */
static int wait_slice_ms = 100;
static int boost_on = 1;
static int boost_kind;	/* 0 none, 1 uclamp, 2 fifo */
static int boost_active;
static int dma_fd = -1;

struct fp5_sched_attr {
	uint32_t size;
	uint32_t sched_policy;
	uint64_t sched_flags;
	int32_t sched_nice;
	uint32_t sched_priority;
	uint64_t sched_runtime;
	uint64_t sched_deadline;
	uint64_t sched_period;
	uint32_t sched_util_min;
	uint32_t sched_util_max;
};

#define FP5_SCHED_KEEP_ALL 0x18ull
#define FP5_SCHED_UCLAMP_MIN 0x20ull

static int uclamp_min(uint32_t v)
{
#ifdef SYS_sched_setattr
	struct fp5_sched_attr a;

	memset(&a, 0, sizeof(a));
	a.size = sizeof(a);
	a.sched_flags = FP5_SCHED_KEEP_ALL | FP5_SCHED_UCLAMP_MIN;
	a.sched_util_min = v;
	return (int)syscall(SYS_sched_setattr, 0, &a, 0);
#else
	(void)v;
	errno = ENOSYS;
	return -1;
#endif
}

static void boost_init(void)
{
	boost_on = (int)env_long("FP5_QTEE_BOOST", 1, 0, 1);
	wait_slice_ms = (int)env_long("FP5_QTEE_WAIT_SLICE_MS", 100, 20, 1000);
	if (!boost_on) {
		logf("BOOST off slice=%d", wait_slice_ms);
		return;
	}
	if (uclamp_min(0) == 0) {
		boost_kind = 1;
	} else {
		int e = errno;
		struct sched_param sp = { .sched_priority = 0 };

		/* Probe: going to OTHER is always allowed for root. */
		boost_kind = sched_setscheduler(0, SCHED_OTHER, &sp) == 0 ? 2 : 0;
		logf("BOOST uclamp unavailable: %s", strerror(e));
	}
	logf("BOOST kind=%s slice=%d",
	     boost_kind == 1 ? "uclamp" : boost_kind == 2 ? "fifo" : "none",
	     wait_slice_ms);
}

static void boost_press(int on)
{
	if (!boost_on || on == boost_active)
		return;
	boost_active = on;
	if (on) {
		int32_t zero = 0;

		dma_fd = open("/dev/cpu_dma_latency", O_WRONLY | O_CLOEXEC);
		if (dma_fd >= 0 && write(dma_fd, &zero, sizeof(zero)) != sizeof(zero)) {
			close(dma_fd);
			dma_fd = -1;
		}
	} else if (dma_fd >= 0) {
		close(dma_fd);
		dma_fd = -1;
	}
	if (boost_kind == 1) {
		uclamp_min(on ? 1024u : 0u);
	} else if (boost_kind == 2) {
		struct sched_param sp = { .sched_priority = on ? 1 : 0 };

		sched_setscheduler(0, on ? SCHED_FIFO : SCHED_OTHER, &sp);
	}
}

/* BOOTTIME - MONOTONIC: grows by the time spent suspended. */
static long long suspend_gap_ms(void)
{
	struct timespec b, m;

	clock_gettime(CLOCK_BOOTTIME, &b);
	clock_gettime(CLOCK_MONOTONIC, &m);
	return ((long long)b.tv_sec - m.tv_sec) * 1000LL +
	       ((long long)b.tv_nsec - m.tv_nsec) / 1000000LL;
}

/* FP5_QTEE_DIAG_{FW,FIRM,ALG,ALG_LOG,TRUSTLET,NATIVE} override the SYNC
 * diagnosis block. Unset keeps the old values. avgv and the interrupt
 * type are read from the trustlet log, so the bench checks a level
 * still prints them before it is used. */
static void diag_from_env(struct fp5_diag *d)
{
	d->framework_log_level = (int)env_long("FP5_QTEE_DIAG_FW",
					       d->framework_log_level, 0, 5);
	d->firmware_log_level = (int)env_long("FP5_QTEE_DIAG_FIRM",
					      d->firmware_log_level, 0, 5);
	d->algorithm_log_level = (int)env_long("FP5_QTEE_DIAG_ALG",
					       d->algorithm_log_level, 0, 5);
	d->algorithm_log = (int)env_long("FP5_QTEE_DIAG_ALG_LOG",
					 d->algorithm_log, 0, 1);
	d->logcat_trustlet = (int)env_long("FP5_QTEE_DIAG_TRUSTLET",
					   d->logcat_trustlet, 0, 1);
	d->native_log = (int)env_long("FP5_QTEE_DIAG_NATIVE", d->native_log,
				      0, 1);
}

#define IRQ_COUNT "/sys/class/focaltech_fp/focaltech_fp/irq_count"

/*
 * Two sensor drivers, picked by what the running kernel offers (feature
 * checks, never the kernel version):
 *  - FP_BACKEND_MISC: the in-tree focaltech-fp driver (Marcus Ramberg,
 *    drivers/misc/focaltech-fp.c). Recognised by its firmware_name sysfs
 *    attribute. Events come from read()/poll() on /dev/focaltech_fp, which
 *    must stay open: the driver disarms the interrupt on the last close.
 *  - FP_BACKEND_LIFE: the old out-of-tree focaltech_fp_life.ko, with its
 *    sysfs irq_count/vdd/spiclk/listen and its own ioctl numbers.
 */
#define FP5_MISC_FWNAME "/sys/class/misc/focaltech_fp/device/firmware_name"
#define FP5_LIFE_BASE "/sys/class/focaltech_fp/focaltech_fp"
#define FF_IOC_RESET_DEVICE _IO('f', 0x02)
#define FF_IOC_ENABLE_IRQ _IO('f', 0x05)
enum { FP_BACKEND_NONE, FP_BACKEND_MISC, FP_BACKEND_LIFE };
static int fp_backend = FP_BACKEND_NONE;
static int fp_misc_fd = -1;
static unsigned fp_misc_seq;

static int fp_detect_backend(void)
{
	if (access(FP5_MISC_FWNAME, R_OK) == 0)
		return FP_BACKEND_MISC;
	if (access(FP5_LIFE_BASE, F_OK) == 0)
		return FP_BACKEND_LIFE;
	return FP_BACKEND_NONE;
}

/* Drain every event the misc driver has queued; it reports a sequence. */
static unsigned misc_read_seq(void)
{
	uint32_t v;

	if (fp_misc_fd < 0)
		return fp_misc_seq;
	while (read(fp_misc_fd, &v, sizeof(v)) == (ssize_t)sizeof(v))
		fp_misc_seq = v;
	return fp_misc_seq;
}

/*
 * serve mode keeps one session open and takes commands on stdin
 * (fp5_cmd.h). A wait for a finger also watches stdin, so "cancel"
 * ends it at once. irq_fd stays open there so the wait can poll it.
 * serve_att holds the running attempt: its irq baseline and whether it
 * was cancelled. stdin is read before every irq check and again after
 * capture, so a cancelled attempt never prints AUTH HIT.
 */
static int serve_on;
static int serve_quit;
static struct fp5_attempt serve_att;
static int irq_fd = -1;
static struct fp5_cmdbuf serve_in;

/*
 * Share socket: fp5-fprintd (root) verifies through this kept serve
 * session instead of making the watcher quit it, so no second 4 MiB
 * qcomtee buffer is needed (docs/fprintd-share.md). Only a serve session
 * whose stdin is the broker socket (the unlock watcher's) listens, on the
 * abstract name "@fp5-qtee-share". Only uid 0 is served, one client at a
 * time. A shared attempt prints to the client only; the watcher sees
 * nothing of it, and its own auth always wins (fp5_share_from_watcher).
 */
#define FP5_SHARE_NAME "fp5-qtee-share"
#ifdef FP5_SERVE_TEST
/* Host test (test_fp5_share.c): no TEE, the test user, its own name. */
static int test_set_group(struct svc *s);
static int test_auth_once(struct svc *s, int which);
#define SERVE_SET_GROUP(s) test_set_group(s)
#define SERVE_AUTH_ONCE(s, w) test_auth_once(s, w)
#define SHARE_UID getuid()
#define SHARE_NAME (getenv("FP5_TEST_SHARE_NAME") ? getenv("FP5_TEST_SHARE_NAME") : FP5_SHARE_NAME)
#else
#define SERVE_SET_GROUP(s) set_group(s, group_path())
#define SERVE_AUTH_ONCE(s, w) auth_once(s, w)
#define SHARE_UID 0
#define SHARE_NAME FP5_SHARE_NAME
#endif
static int share_lfd = -1;
static int share_cfd = -1;
static int share_active;	/* a shared attempt runs; stdout is the client */
static int share_pending_auth;	/* the watcher's auth came in meanwhile */
static int share_drop_req;	/* client said quit or went away */
static int share_n;
static struct fp5_cmdbuf share_in;
static void share_ep_unwatch(void);

static unsigned read_irq(void)
{
	char b[32];
	int fd, n;

	if (fp_backend == FP_BACKEND_MISC)
		return misc_read_seq();
	if (irq_fd >= 0) {
		/* pread also re-arms sysfs poll for the next change. */
		n = (int)pread(irq_fd, b, sizeof(b) - 1, 0);
	} else {
		fd = open(IRQ_COUNT, O_RDONLY);
		if (fd < 0)
			return 0;
		n = (int)read(fd, b, sizeof(b) - 1);
		close(fd);
	}
	if (n <= 0)
		return 0;
	b[n] = 0;
	return (unsigned)strtoul(b, NULL, 10);
}

/* Next command from stdin. FP5_CMD_NONE when timeout_ms passes first. */
static int serve_read_cmd(int timeout_ms)
{
	char line[FP5_CMD_LINE];
	char chunk[FP5_CMD_LINE];

	for (;;) {
		struct pollfd p = { .fd = 0, .events = POLLIN };
		ssize_t n;
		int r;

		if (fp5_cmd_next(&serve_in, line, sizeof(line)))
			return fp5_cmd_parse(line);
		r = poll(&p, 1, timeout_ms);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return FP5_CMD_QUIT;
		}
		if (r == 0)
			return FP5_CMD_NONE;
		n = read(0, chunk, sizeof(chunk));
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return FP5_CMD_QUIT;
		}
		if (n == 0)
			return FP5_CMD_QUIT;	/* the watcher went away */
		fp5_cmd_push(&serve_in, chunk, (size_t)n);
		/* Take any whole line now, but do not block on a partial one. */
		timeout_ms = 0;
	}
}

/*
 * Take every command already waiting on stdin, without blocking, and
 * apply it to the running attempt. An auth here is rejected out loud,
 * not dropped. Returns 1 once the attempt is cancelled.
 */
static int serve_poll_cmds(void)
{
	int guard;

	if (!serve_on)
		return 0;
	for (guard = 0; guard < 64; guard++) {
		int cmd = serve_read_cmd(0);
		int r;

		if (cmd == FP5_CMD_NONE && !memchr(serve_in.buf, '\n', serve_in.n))
			break;
		if (share_active) {
			/* The watcher's line during a shared attempt. */
			r = fp5_share_from_watcher(&serve_att, cmd,
						   &share_pending_auth);
			if (r == FP5_REPLY_UNKNOWN)
				fprintf(stderr, "fp5-qtee: SERVE reject unknown (watcher, shared attempt)\n");
			if (cmd == FP5_CMD_QUIT) {
				serve_quit = 1;
				break;
			}
			continue;
		}
		r = fp5_att_cmd(&serve_att, cmd);
		if (r == FP5_REPLY_BUSY)
			logl("SERVE reject auth busy");
		else if (r == FP5_REPLY_UNKNOWN)
			logl("SERVE reject unknown");
		if (cmd == FP5_CMD_QUIT) {
			serve_quit = 1;
			break;
		}
	}
	/* The client's lines during its shared attempt. */
	for (guard = 0; share_active && share_cfd >= 0 && !share_drop_req &&
	     guard < 64; guard++) {
		char line[FP5_CMD_LINE];
		char chunk[FP5_CMD_LINE];
		int cmd = FP5_CMD_NONE, r;

		if (fp5_cmd_next(&share_in, line, sizeof(line))) {
			cmd = fp5_cmd_parse(line);
		} else {
			ssize_t n = recv(share_cfd, chunk, sizeof(chunk),
					 MSG_DONTWAIT);

			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
				      errno == EINTR))
				break;
			if (n <= 0)
				cmd = FP5_CMD_QUIT;	/* client went away */
			else {
				fp5_cmd_push(&share_in, chunk, (size_t)n);
				continue;
			}
		}
		r = fp5_share_from_client(&serve_att, cmd, &share_drop_req);
		if (r == FP5_REPLY_BUSY)
			logl("SERVE reject auth busy");	/* stdout is the client */
		else if (r == FP5_REPLY_UNKNOWN)
			logl("SERVE reject unknown");
		if (share_drop_req)
			share_ep_unwatch();
	}
	return serve_att.cancelled;
}

/*
 * Finger waits block on the driver's interrupt. /dev/focaltech_fp wakes
 * its wait queue on every edge, but its poll is level (ready whenever
 * irq_count > 0), so it is registered edge-triggered with epoll: each
 * epoll_wait returns once per new wake. irq_count is still what decides;
 * the wake only ends the sleep early. In serve mode stdin is in the same
 * epoll set, so a command also ends it. Without the device, or after
 * FP5_IRQ_SPURIOUS wakes in a row that changed nothing, the wait falls
 * back to FP5_IRQ_POLL_MS polling of irq_count (20 ms before).
 */
#ifndef FP5_IRQ_POLL_MS
#define FP5_IRQ_POLL_MS 5
#endif
#ifndef FP5_IRQ_SPURIOUS
#define FP5_IRQ_SPURIOUS 64
#endif
#define FP5_IRQ_DEV "/dev/focaltech_fp"
static int irq_ep = -1;
static int irq_dev = -1;
static int irq_ep_stdin;
static int irq_ep_share;	/* share_cfd is in irq_ep */
static int irq_spurious;

static void irq_ep_close(const char *why)
{
	if (irq_ep >= 0)
		close(irq_ep);
	if (irq_dev >= 0)
		close(irq_dev);
	irq_ep = irq_dev = -1;
	irq_ep_stdin = 0;
	irq_ep_share = 0;
	if (why)
		logf("IRQWAIT poll %dms (%s)", FP5_IRQ_POLL_MS, why);
}

static void irq_ep_open(void)
{
	struct epoll_event ev, out[4];

	if (irq_ep >= 0)
		return;
	/*
	 * misc backend: wait on a dup of the fd that holds the line armed, so
	 * irq_ep_close() never drops the last reference (that would disarm).
	 */
	if (fp_backend == FP_BACKEND_MISC && fp_misc_fd >= 0)
		irq_dev = fcntl(fp_misc_fd, F_DUPFD_CLOEXEC, 3);
	else
		irq_dev = open(FP5_IRQ_DEV, O_RDONLY | O_CLOEXEC);
	if (irq_dev < 0) {
		logf("IRQWAIT poll %dms (open %s: %s)", FP5_IRQ_POLL_MS,
		     FP5_IRQ_DEV, strerror(errno));
		return;
	}
	irq_ep = epoll_create1(EPOLL_CLOEXEC);
	if (irq_ep < 0) {
		irq_ep_close("epoll_create1");
		return;
	}
	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN | EPOLLET;
	ev.data.fd = irq_dev;
	if (epoll_ctl(irq_ep, EPOLL_CTL_ADD, irq_dev, &ev)) {
		irq_ep_close("epoll_ctl");
		return;
	}
	/* The add reports a count > 0 once. Take it now. */
	while (epoll_wait(irq_ep, out, 4, 0) > 0)
		;
	irq_spurious = 0;
	logl("IRQWAIT epoll " FP5_IRQ_DEV);
}

static void irq_ep_watch_stdin(void)
{
	struct epoll_event ev;

	if (irq_ep < 0 || irq_ep_stdin)
		return;
	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.fd = 0;
	if (epoll_ctl(irq_ep, EPOLL_CTL_ADD, 0, &ev) == 0)
		irq_ep_stdin = 1;
	else
		irq_ep_close("stdin not pollable");
}

/* A command from the share client also ends a finger wait. */
static void share_ep_watch(void)
{
	struct epoll_event ev;

	if (irq_ep < 0 || irq_ep_share || share_cfd < 0)
		return;
	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN | EPOLLRDHUP;
	ev.data.fd = share_cfd;
	if (epoll_ctl(irq_ep, EPOLL_CTL_ADD, share_cfd, &ev) == 0)
		irq_ep_share = 1;
}

static void share_ep_unwatch(void)
{
	if (irq_ep >= 0 && irq_ep_share && share_cfd >= 0)
		epoll_ctl(irq_ep, EPOLL_CTL_DEL, share_cfd, NULL);
	irq_ep_share = 0;
}

/* Sleep at most ms. 2 when stdin (or the share client) has input (serve), 1 on a device wake, 0 else. */
static int irq_sleep(int ms)
{
	if (irq_ep >= 0) {
		struct epoll_event out[4];
		int n, i, r = 0;

		n = epoll_wait(irq_ep, out, 4, ms);
		for (i = 0; i < n; i++) {
			if (out[i].data.fd == 0 ||
			    (share_cfd >= 0 && out[i].data.fd == share_cfd))
				r = 2;
			else if (r == 0)
				r = 1;
		}
		return r;
	}
	if (serve_on) {
		struct pollfd p = { .fd = 0, .events = POLLIN };

		if (ms > FP5_IRQ_POLL_MS)
			ms = FP5_IRQ_POLL_MS;
		if (poll(&p, 1, ms) > 0 && (p.revents & (POLLIN | POLLHUP)))
			return 2;
		return 0;
	}
	if (ms > FP5_IRQ_POLL_MS)
		ms = FP5_IRQ_POLL_MS;
	usleep((useconds_t)ms * 1000);
	return 0;
}

static int irq_changed(unsigned *prev, unsigned now)
{
	if (serve_on)
		return fp5_att_irq(&serve_att, now);
	return now != *prev;
}

static int wait_irq(unsigned *prev, int ms)
{
	while (ms > 0) {
		unsigned now;
		long t0;
		int r;

		/* stdin first: a cancel that is already here wins over
		 * an irq change that is also already here. */
		if (serve_on && serve_poll_cmds())
			return 0;
		now = read_irq();
		if (irq_changed(prev, now)) {
			*prev = now;
			irq_spurious = 0;
			return 1;
		}
		t0 = now_ms();
		r = irq_sleep(ms);
		if (r == 2 && serve_poll_cmds())
			return 0;
		if (r == 1 && read_irq() == now &&
		    ++irq_spurious >= FP5_IRQ_SPURIOUS)
			irq_ep_close("spurious wakes");
		t0 = now_ms() - t0;
		ms -= t0 < 1 ? 1 : (int)t0;
	}
	return 0;
}

/* Wait at most slice ms. Subtract the time actually spent from left. */
static int wait_slice(unsigned *prev, int *left_ms, int slice)
{
	struct timespec a, b;
	long used;
	int budget, got;

	if (*left_ms <= 0)
		return 0;
	budget = slice;
	if (budget > *left_ms)
		budget = *left_ms;
	if (budget < 1)
		budget = 1;
	clock_gettime(CLOCK_MONOTONIC, &a);
	got = wait_irq(prev, budget);
	clock_gettime(CLOCK_MONOTONIC, &b);
	used = (b.tv_sec - a.tv_sec) * 1000L +
	       (b.tv_nsec - a.tv_nsec) / 1000000L;
	if (used < 1)
		used = 1;
	if (used >= *left_ms)
		*left_ms = 0;
	else
		*left_ms -= (int)used;
	return got;
}

static int mkdir_p(char *path)
{
	char *p;

	for (p = path + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = 0;
		if (mkdir(path, 0700) && errno != EEXIST) {
			*p = '/';
			return -1;
		}
		*p = '/';
	}
	return 0;
}

static int mount_persist(void)
{
	FILE *f;
	char line[256];
	int mounted = 0;

	f = fopen("/proc/mounts", "r");
	if (f) {
		while (fgets(line, sizeof(line), f)) {
			if (strstr(line, " /mnt/persist "))
				mounted = 1;
		}
		fclose(f);
	}
	if (mounted)
		return 0;
	/*
	 * BengalOS: persist is mounted by a unit (read-only until the owner
	 * decides otherwise, see fingerprint-prep.md). Never mount it here then.
	 */
	{
		const char *m = getenv("FP5_QTEE_MOUNT_PERSIST");

		if (m && !strcmp(m, "0")) {
			logl("persist not mounted (FP5_QTEE_MOUNT_PERSIST=0)");
			return -1;
		}
	}
	mkdir("/mnt/persist", 0755);
	if (mount("/dev/disk/by-partlabel/persist", "/mnt/persist", "ext4",
		  MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) &&
	    errno != EBUSY) {
		logf("persist mount: %s", strerror(errno));
		return -1;
	}
	logl("persist mounted");
	return 0;
}

static int sensor_on_misc(void)
{
	int rc;

	if (fp_misc_fd < 0)
		fp_misc_fd = open(FP5_IRQ_DEV, O_RDWR | O_CLOEXEC | O_NONBLOCK);
	if (fp_misc_fd < 0) {
		logf("open %s: %s", FP5_IRQ_DEV, strerror(errno));
		return -1;
	}
	/* The driver powers the sensor at probe; reset, then arm the line. */
	rc = ioctl(fp_misc_fd, FF_IOC_RESET_DEVICE, 0);
	if (ioctl(fp_misc_fd, FF_IOC_ENABLE_IRQ, 0))
		logf("focaltech-fp enable irq: %s", strerror(errno));
	logf("sensor (focaltech-fp) reset rc=%d irq=%u", rc, misc_read_seq());
	usleep(50 * 1000);
	return 0;
}

/* Load the old module by name (modprobe), or from $FP5_FP_LIFE_KO. */
static void life_load(void)
{
	const char *ko = getenv("FP5_FP_LIFE_KO");
	pid_t pid = fork();

	if (pid == 0) {
		sigset_t none;

		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		if (ko && *ko) {
			execl("/usr/sbin/insmod", "insmod", ko, "auto_spiclk=1",
			      (char *)NULL);
			execl("/sbin/insmod", "insmod", ko, "auto_spiclk=1",
			      (char *)NULL);
		} else {
			execl("/usr/sbin/modprobe", "modprobe", "focaltech_fp_life",
			      "auto_spiclk=1", (char *)NULL);
			execl("/sbin/modprobe", "modprobe", "focaltech_fp_life",
			      "auto_spiclk=1", (char *)NULL);
		}
		_exit(127);
	}
	if (pid > 0) {
		int st = 0;

		waitpid(pid, &st, 0);
		logf("load focaltech_fp_life (%s) status=%d",
		     ko && *ko ? ko : "modprobe", st);
	}
}

static int sensor_on_life(void)
{
	const char *base = FP5_LIFE_BASE;
	char path[128];

	snprintf(path, sizeof(path), "%s/vdd", base);
	sysfs_write(path, "1\n");
	snprintf(path, sizeof(path), "%s/spiclk", base);
	sysfs_write(path, "1\n");
	snprintf(path, sizeof(path), "%s/listen", base);
	sysfs_write(path, "1\n");
	{
		int fd = open("/dev/focaltech_fp", O_RDWR);
		int rc = -1;

		if (fd >= 0) {
			ioctl(fd, _IO('f', 0x07), 0);
			ioctl(fd, _IO('f', 0x05), 0);
			rc = ioctl(fd, _IO('f', 0x02), 0);
			ioctl(fd, _IO('f', 0x03), 0);
			close(fd);
		}
		logf("sensor (fp_life) reset rc=%d irq=%u", rc, read_irq());
		usleep(50 * 1000);
	}
	return 0;
}

static int sensor_on(void)
{
	fp_backend = fp_detect_backend();
	if (fp_backend == FP_BACKEND_NONE) {
		/* Neither driver is bound. Only the old module can be loaded on demand. */
		life_load();
		fp_backend = fp_detect_backend();
	}
	switch (fp_backend) {
	case FP_BACKEND_MISC:
		return sensor_on_misc();
	case FP_BACKEND_LIFE:
		return sensor_on_life();
	default:
		logl("no focaltech sensor driver (neither " FP5_MISC_FWNAME
		     " nor " FP5_LIFE_BASE ")");
		return -1;
	}
}

static int rpmb_xfer(int fd, void *buf, uint32_t len, int send)
{
	uint8_t cdb[12];
	uint8_t sense[32];
	sg_io_hdr_t io;
	int try;

	if (fd < 0 || len < 512 || len > 4096)
		return -1;
	for (try = 0; try < 4; try++) {
		memset(&io, 0, sizeof(io));
		memset(cdb, 0, sizeof(cdb));
		memset(sense, 0, sizeof(sense));
		cdb[0] = send ? 0xB5 : 0xA2;
		cdb[1] = 0xEC;
		cdb[3] = 0x01;
		cdb[6] = (uint8_t)((len >> 24) & 0xff);
		cdb[7] = (uint8_t)((len >> 16) & 0xff);
		cdb[8] = (uint8_t)((len >> 8) & 0xff);
		cdb[9] = (uint8_t)(len & 0xff);
		io.interface_id = 'S';
		io.dxfer_direction = send ? SG_DXFER_TO_DEV : SG_DXFER_FROM_DEV;
		io.cmd_len = 12;
		io.mx_sb_len = sizeof(sense);
		io.dxfer_len = len;
		io.dxferp = buf;
		io.cmdp = cdb;
		io.sbp = sense;
		io.timeout = 30000;
		if (ioctl(fd, SG_IO, &io) < 0)
			return -1;
		if (!io.status && !io.host_status && !io.driver_status)
			return 0;
		if ((sense[2] & 0x0f) == 6)
			continue;
		return -1;
	}
	return -1;
}

static struct listener *find_ls(struct svc *s, uint64_t id)
{
	int i;

	for (i = 0; i < s->nls; i++) {
		if (s->ls[i].id == (uint32_t)id)
			return &s->ls[i];
	}
	return NULL;
}

/*
 * list sets persist_ro before the trustlet is opened. Every GPFILE
 * write or unlink and every RPMB write the trustlet asks for is then
 * refused (EROFS) and counted, never performed, so a list cannot change
 * /mnt/persist/misc or the RPMB partition. Reads are served as usual.
 * Object names read are kept so list can say which ones the gallery
 * load touched.
 */
static int persist_ro;
static unsigned ro_refused;
#define GP_SEEN_MAX 16
static char gp_seen[GP_SEEN_MAX][320];
static unsigned gp_seen_size[GP_SEEN_MAX];
static int gp_nseen;

static void gp_note_read(const char *full, ssize_t n)
{
	int i;

	for (i = 0; i < gp_nseen; i++) {
		if (!strcmp(gp_seen[i], full)) {
			if (n > 0 && (unsigned)n > gp_seen_size[i])
				gp_seen_size[i] = (unsigned)n;
			return;
		}
	}
	if (gp_nseen >= GP_SEEN_MAX)
		return;
	snprintf(gp_seen[gp_nseen], sizeof(gp_seen[0]), "%s", full);
	gp_seen_size[gp_nseen] = n > 0 ? (unsigned)n : 0;
	gp_nseen++;
}

static void serve_gp(struct svc *s, uint8_t *sb, size_t len)
{
	struct fp5_gp gp;
	char full[320];
	const char *root;
	int fd, err = 0;
	uint32_t got = 0;

	s->gp_n++;
	if (fp5_gp_decode(sb, len, &gp)) {
		if (len >= 12)
			fp5_gp_reply(sb, 22, 0);
		logf("GPFILE decode fail op=%u", len >= 4 ? *(uint32_t *)sb : 0);
		return;
	}
	if (gp.init12) {
		fp5_gp_init_reply(sb);
		logl("GPFILE op 12 -> 2");
		return;
	}
	root = fp5_gp_root(gp.root);
	snprintf(full, sizeof(full), "/mnt/persist/%s/%s", root, gp.rel);
	if (persist_ro && (gp.act == FP5_GP_UNLINK || gp.act == FP5_GP_WRITE)) {
		__atomic_add_fetch(&ro_refused, 1, __ATOMIC_SEQ_CST);
		logf("GPFILE RO refuse %s '%s'",
		     gp.act == FP5_GP_WRITE ? "WRITE" : "UNLINK", full);
		fp5_gp_reply(sb, EROFS, 0);
		return;
	}
	if (gp.act == FP5_GP_UNLINK) {
		logf("GPFILE UNLINK '%s'", full);
		if (qz)
			fp5_quiesce_note_gp(qz, full);
		if (fp5_gp_unlink_performs())
			unlink(full);
		fp5_gp_reply(sb, 0, 0);
		return;
	}
	if (gp.act == FP5_GP_WRITE) {
		uint32_t nlen = gp.len;
		ssize_t n;

		if (0x110u + nlen > len)
			nlen = len > 0x110 ? (uint32_t)(len - 0x110) : 0;
		mkdir_p(full);
		fd = open(full, fp5_gp_write_oflags(), 0600);
		if (fd < 0) {
			err = errno;
			logf("GPFILE WRITE open '%s' err=%d", full, err);
			fp5_gp_reply(sb, (uint32_t)err, 0);
			return;
		}
		if (gp.off > 0 && lseek(fd, gp.off, SEEK_SET) < 0) {
			err = errno;
			close(fd);
			fp5_gp_reply(sb, (uint32_t)err, 0);
			return;
		}
		n = write(fd, sb + 0x110, nlen);
		close(fd);
		if (n < 0)
			err = errno;
		else
			got = (uint32_t)n;
		logf("GPFILE WRITE '%s' off=%d n=%zd", full, gp.off, n);
		if (n >= 0 && qz)
			fp5_quiesce_note_gp(qz, full);
		if (n >= 0 && (fp5_gp_is_template(gp.rel) ||
			       (gp.off == 0 &&
				fp5_gp_header_is_template(sb + 0x110, (size_t)n)))) {
			pthread_mutex_lock(&s->mu);
			s->template_write = 1;
			snprintf(s->template_name, sizeof(s->template_name), "%s", gp.rel);
			pthread_mutex_unlock(&s->mu);
		}
		fp5_gp_reply(sb, (uint32_t)err, got);
		return;
	}
	{
		uint32_t nlen = gp.len;
		ssize_t n;

		if (0x00cu + nlen > len)
			nlen = len > 0x00c ? (uint32_t)(len - 0x00c) : 0;
		fd = open(full, O_RDONLY);
		if (fd < 0) {
			fp5_gp_reply(sb, (uint32_t)errno, 0);
			logf("GPFILE READ miss '%s'", full);
			return;
		}
		if (gp.off > 0)
			lseek(fd, gp.off, SEEK_SET);
		n = read(fd, sb + 0x00c, nlen);
		close(fd);
		if (n < 0)
			err = errno;
		else
			got = (uint32_t)n;
		logf("GPFILE READ '%s' n=%zd", full, n);
		gp_note_read(full, n);
		fp5_gp_reply(sb, (uint32_t)err, got);
	}
}

static void note_rpmb(struct svc *s, uint32_t cmd, uint16_t result, int valid, int persist)
{
	pthread_mutex_lock(&s->mu);
	s->last_rpmb_cmd = cmd;
	s->last_rpmb_result = result;
	s->last_rpmb_valid = valid;
	if (persist)
		s->persist_write = 1;
	s->rpmb_n++;
	pthread_mutex_unlock(&s->mu);
}

static void serve_rpmb(struct svc *s, uint8_t *sb, size_t len)
{
	struct fp5_rpmb plan;
	uint8_t tmp[4096];
	uint8_t rrq[512];
	uint8_t resp[512];
	int ret;

	if (fp5_rpmb_plan(sb, len, &plan)) {
		fp5_rpmb_reply_err(sb, (uint32_t)-EIO);
		return;
	}
	if (plan.kind == FP5_RPMB_REFUSE) {
		if (plan.cmd == 0x101) {
			logl("RPMB refuse PROVISION (key program)");
			fp5_rpmb_reply_err(sb, (uint32_t)(-EPERM));
		} else {
			logl("RPMB refuse key-program req_resp=1");
			fp5_rpmb_reply_err(sb, (uint32_t)(-EIO));
		}
		note_rpmb(s, plan.cmd, 0xffff, 0, 0);
		return;
	}
	if (plan.kind == FP5_RPMB_GET_INFO) {
		uint32_t wc = 0;

		fp5_rpmb_get_wc_frame(tmp);
		ret = rpmb_xfer(s->bsg, tmp, 512, 1);
		if (!ret)
			ret = rpmb_xfer(s->bsg, tmp, 512, 0);
		if (ret) {
			fp5_rpmb_reply_err(sb, (uint32_t)(-EIO));
			logf("RPMB GET_INFO xfer fail");
			note_rpmb(s, 0x104, 0xffff, 0, 0);
			return;
		}
		wc = fp5_rpmb_frame_wc(tmp);
		fp5_rpmb_fill_info(sb, wc);
		logf("RPMB GET_INFO wc=%u result=0x%x", wc, fp5_rpmb_frame_result(tmp));
		note_rpmb(s, 0x104, fp5_rpmb_frame_result(tmp), 1, 0);
		return;
	}
	if (plan.kind == FP5_RPMB_FAIL) {
		fp5_rpmb_reply_err(sb, (uint32_t)(-EIO));
		logf("RPMB cmd=0x%x no frame", plan.cmd);
		note_rpmb(s, plan.cmd, 0xffff, 0, 0);
		return;
	}
	if (persist_ro && (plan.cmd == 0x103 ||
			   plan.kind == FP5_RPMB_MULTI_WRITE ||
			   plan.single_rr3_persist)) {
		__atomic_add_fetch(&ro_refused, 1, __ATOMIC_SEQ_CST);
		logf("RPMB RO refuse write cmd=0x%x", plan.cmd);
		fp5_rpmb_reply_err(sb, (uint32_t)(-EROFS));
		note_rpmb(s, plan.cmd, 0xffff, 0, 0);
		return;
	}
	fp5_rpmb_arm_frame(sb + plan.off, plan.cmd);
	if (plan.kind == FP5_RPMB_MULTI_WRITE) {
		uint32_t nbytes = plan.out_n * 512;
		uint16_t result;

		ret = rpmb_xfer(s->bsg, sb + plan.off, nbytes, 1);
		if (!ret) {
			fp5_rpmb_result_read_frame(rrq);
			ret = rpmb_xfer(s->bsg, rrq, 512, 1);
		}
		if (!ret)
			ret = rpmb_xfer(s->bsg, resp, 512, 0);
		if (ret) {
			fp5_rpmb_reply_err(sb, (uint32_t)(-EIO));
			logf("RPMB cmd=0x%x multi-write xfer fail", plan.cmd);
			note_rpmb(s, plan.cmd, 0xffff, 0, 0);
			return;
		}
		fp5_rpmb_place_multi_write(sb, resp);
		result = fp5_rpmb_frame_result(resp);
		logf("RPMB cmd=0x%x result=0x%x wc=%u", plan.cmd, result,
		     fp5_rpmb_frame_wc(resp));
		note_rpmb(s, plan.cmd, result, 1,
			  plan.persist_on_result0 && result == 0);
		return;
	}
	if (plan.single_rr3_persist) {
		pthread_mutex_lock(&s->mu);
		s->persist_write = 1;
		pthread_mutex_unlock(&s->mu);
	}
	ret = rpmb_xfer(s->bsg, sb + plan.off, 512, 1);
	if (ret) {
		fp5_rpmb_reply_err(sb, (uint32_t)(-EIO));
		logf("RPMB cmd=0x%x OUT fail", plan.cmd);
		note_rpmb(s, plan.cmd, 0xffff, 0, 0);
		return;
	}
	if (plan.kind == FP5_RPMB_MULTI_READ) {
		uint32_t nbytes = plan.out_n * 512;

		if (nbytes > sizeof(tmp))
			nbytes = sizeof(tmp);
		ret = rpmb_xfer(s->bsg, tmp, nbytes, 0);
		if (ret) {
			fp5_rpmb_reply_err(sb, (uint32_t)(-EIO));
			note_rpmb(s, plan.cmd, 0xffff, 0, 0);
			return;
		}
		fp5_rpmb_place_multi_read(sb, plan.off, tmp, nbytes);
		logf("RPMB cmd=0x%x result=0x%x read n=%u off=0x%x", plan.cmd,
		     fp5_rpmb_frame_result(tmp), nbytes, plan.off);
		note_rpmb(s, plan.cmd, fp5_rpmb_frame_result(tmp), 1, 0);
		return;
	}
	ret = rpmb_xfer(s->bsg, sb + plan.off, 512, 0);
	if (ret) {
		fp5_rpmb_reply_err(sb, (uint32_t)(-EIO));
		note_rpmb(s, plan.cmd, 0xffff, 0, 0);
		return;
	}
	fp5_rpmb_place_single_ok(sb);
	logf("RPMB cmd=0x%x result=0x%x", plan.cmd,
	     fp5_rpmb_frame_result(sb + plan.off));
	note_rpmb(s, plan.cmd, fp5_rpmb_frame_result(sb + plan.off), 1, 0);
}

static void serve_one(struct svc *s, uint64_t id)
{
	struct listener *ls = find_ls(s, id);
	struct timespec ts;
	uint8_t *sb;
	int during = 0;

	if (!ls || !ls->shm.mem)
		return;
	/* The gate is at command start. A listener call means QTEE is
	 * already inside that command; not answering it would wedge QTEE.
	 * Count it so drain can wait, including ones that arrive after
	 * the gate has closed. */
	if (qz)
		fp5_quiesce_enter_listen(qz, &during);
	if (during)
		logf("quiesce: listener 0x%llx served while quiesced (n=%u)",
		     (unsigned long long)id, fp5_quiesce_listen_during(qz));
	sb = ls->shm.mem;
	if (id == LID_GP)
		serve_gp(s, sb, ls->shm.size);
	else if (id == LID_RPMB)
		serve_rpmb(s, sb, ls->shm.size);
	else if (id == LID_TIME) {
		clock_gettime(CLOCK_REALTIME, &ts);
		fp5_time_apply(sb, ls->shm.size, (int64_t)ts.tv_sec, (int32_t)ts.tv_nsec);
		logf("TIME cmd served");
	} else if (id == LID_SSD) {
		fp5_ssd_apply(sb, ls->shm.size);
		logl("SSD status 0");
	}
	if (qz)
		fp5_quiesce_leave_listen(qz);
}

static void *supp_main(void *arg)
{
	struct svc *s = arg;
	uint8_t *ubuf;
	uint8_t *obuf[8] = { 0 };

	ubuf = calloc(1, 65536);
	if (!ubuf) {
		s->ready = 1;
		return NULL;
	}
	s->ready = 1;
	while (!s->stop) {
		struct fp5_supp_req req;
		uint32_t i, n;
		uint32_t req_id;

		if (fp5_tee_supp_recv(&s->tee, ubuf, 65536, &req)) {
			if (errno == EINTR && !s->stop)
				continue;
			if (!s->stop)
				logf("supp recv: %s", strerror(errno));
			break;
		}
		req_id = req.req_id;
		n = req.num_params ? req.num_params : 1;
		if (n > 8)
			n = 8;
		req.params[0].attr = 2u | 0x100u;
		req.params[0].a = req_id;
		req.params[0].b = 0;
		req.params[0].c = 0;
		for (i = 1; i < n; i++) {
			uint32_t ty = (uint32_t)(req.params[i].attr & 0xffu);

			logf("supp p%u ty=%u b=%llu", i, ty,
			     (unsigned long long)req.params[i].b);
			if (ty == 8 && req.params[i].a && req.params[i].b) {
				const uint8_t *ib = (const uint8_t *)(uintptr_t)req.params[i].a;
				size_t nb = req.params[i].b > 12 ? 12 : (size_t)req.params[i].b;
				char hex[40];
				size_t k;

				hex[0] = 0;
				for (k = 0; k < nb; k++)
					snprintf(hex + k * 3, 4, "%02x ", ib[k]);
				logf("supp p%u ib %s", i, hex);
			}
			if (ty == 9 || ty == 10) {
				size_t want = (size_t)req.params[i].b;

				if (want > 65536)
					want = 65536;
				free(obuf[i]);
				obuf[i] = calloc(1, want ? want : 1);
				req.params[i].a = (uint64_t)(uintptr_t)obuf[i];
				req.params[i].b = want;
			} else if (ty == 12 || ty == 13) {
				req.params[i].a = (uint64_t)-1;
				req.params[i].b = 0;
			}
		}
		if (req.func == 0xffffu) {
			/* select() already freed this ureq. SUPPL_SEND is EINVAL. */
			logf("supp release obj=%llu",
			     (unsigned long long)req.object_id);
			continue;
		}
		{
			struct listener *ls = find_ls(s, req.object_id);
			uint32_t w0 = 0;

			if (ls && ls->shm.mem && ls->shm.size >= 4)
				memcpy(&w0, ls->shm.mem, 4);
			logf("supp obj=%llu op=%u n=%u shm0=0x%x",
			     (unsigned long long)req.object_id, req.func, n, w0);
			serve_one(s, req.object_id);
			/*
			 * Command 12's answer is 12 bytes (opcode plus the u64).
			 * A full-size zero output buffer hides that from QTEE.
			 */
			if (ls && ls->id == LID_GP && w0 == 12 && ls->shm.mem) {
				size_t resp = fp5_gp_init_resp_len();
				int published = 0;

				if (resp > ls->shm.size)
					resp = ls->shm.size;
				for (i = 1; i < n; i++) {
					uint32_t ty = (uint32_t)(req.params[i].attr & 0xffu);
					uint8_t *dst;
					size_t cap;

					if (ty != 9 && ty != 10)
						continue;
					dst = (uint8_t *)(uintptr_t)req.params[i].a;
					cap = (size_t)req.params[i].b;
					if (!dst || cap == 0)
						continue;
					if (cap >= resp) {
						memcpy(dst, ls->shm.mem, resp);
						if (cap > resp)
							memset(dst + resp, 0, cap - resp);
						req.params[i].b = resp;
						logf("supp ob%u resp=%zu cap=%zu", i, resp, cap);
					} else {
						/* Short output is a status word, not the opcode. */
						memset(dst, 0, cap);
						logf("supp ob%u status0 cap=%zu", i, cap);
					}
					published = 1;
				}
				if (!published)
					logl("supp op12 no output buffer");
			}
		}
		if (fp5_tee_supp_send(&s->tee, 0, req.params, n)) {
			logf("supp send: %s", strerror(errno));
			break;
		}
	}
	for (int i = 0; i < 8; i++)
		free(obuf[i]);
	free(ubuf);
	return NULL;
}

static int hex_run(const char *s)
{
	int run = 0;

	for (; *s; s++) {
		int hex = (*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f') ||
			  (*s >= 'A' && *s <= 'F');

		if (hex) {
			if (++run >= 20)
				return 1;
		} else {
			run = 0;
		}
	}
	return 0;
}

static int interesting(const char *s)
{
	static const char *keys[] = {
		"interrupt type", "avgv", "frame raw", "ff_file_open", " leave.",
		"SFS_ERROR", "qsee_sfs_open", "ft_fp_serial", "ff_template_",
		"auth success", "identify", "new fid", "enrolled", "error at",
		"enrollment", "template", "challenge", "Base update",
		"Null pointer", "shared memory", "sensor raw", "image buffer",
		"Out of memory", "interrupt", NULL
	};
	int i;

	if (strstr(s, "serial is") || hex_run(s))
		return 0;
	for (i = 0; keys[i]; i++) {
		if (strstr(s, keys[i]))
			return 1;
	}
	return 0;
}

static void print_marks(const char *tag, const uint8_t *buf, size_t n)
{
	size_t i = 0;

	while (i < n) {
		size_t j = i;
		char line[160];

		while (j < n && j - i < 140) {
			unsigned char c = buf[j];

			if (c == '\n' || c == 0 || c < 0x20 || c >= 0x7f)
				break;
			j++;
		}
		if (j - i >= 12) {
			memcpy(line, buf + i, j - i);
			line[j - i] = 0;
			if (interesting(line))
				logf("%s ta: %s", tag, line);
		}
		i = (j > i) ? j + 1 : i + 1;
	}
}

static void dump_runs(const char *tag, const uint8_t *buf, size_t n)
{
	size_t i = 0, shown = 0, k;
	unsigned nz = 0;

	for (k = 0; k < n; k++) {
		if (buf[k])
			nz++;
	}
	logf("%s nz=%u/%zu", tag, nz, n);
	while (i < n && shown < 20) {
		size_t j = i;
		char line[120];

		while (j < n && j - i < 100) {
			unsigned char c = buf[j];

			if (c < 0x20 || c >= 0x7f)
				break;
			j++;
		}
		if (j - i >= 16) {
			memcpy(line, buf + i, j - i);
			line[j - i] = 0;
			if (!strstr(line, "identify") && !strstr(line, "focaltech") &&
			    !strstr(line, "framework_log") &&
			    !strstr(line, "enrolling_overlap")) {
				logf("%s str@%zu %s", tag, i, line);
				shown++;
			}
		}
		i = (j > i) ? j + 1 : i + 1;
	}
}

static void qsee_log_apply(const char *tag, struct fp5_log *dst);
static void qsee_dump_delta(const char *tag);

/* Microseconds spent inside the TEE invoke and in all of send_cmd. */
static long long cmd_tee_us, cmd_all_us;

static long long mono_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

static int send_cmd_inner(struct svc *s, uint32_t cmd, uint32_t plen,
			  const void *pay, const char *tag);

static int send_cmd(struct svc *s, uint32_t cmd, uint32_t plen, const void *pay,
		    const char *tag)
{
	int queued = 0, held = 0, rc;
	long long t0;

	/* New trustlet commands wait out suspend. The wait is not part of
	 * the command time: bench numbers stay the work inside the TA. */
	if (qz) {
		if (fp5_quiesce_enter_invoke(qz, &queued) == 0)
			held = 1;
		if (queued)
			logf("quiesce: %s ran after resume", tag);
	}
	t0 = mono_us();
	rc = send_cmd_inner(s, cmd, plen, pay, tag);
	cmd_all_us += mono_us() - t0;
	if (held)
		fp5_quiesce_leave_invoke(qz);
	return rc;
}

static int send_cmd_inner(struct svc *s, uint32_t cmd, uint32_t plen,
			  const void *pay, const char *tag)
{
	long long t_inv;
	struct tee_param_view p[10];
	struct fp5_shm capmem;
	uint32_t qret = 0, is64 = 0, i, cap_off = FP5_PAY_OFF;
	int rc, have_cap = 0;

	memset(&capmem, 0, sizeof(capmem));
	capmem.fd = -1;

	if ((uint64_t)FP5_PAY_OFF + plen > REQ_SZ) {
		logf("%s plen %u does not fit", tag, plen);
		return -1;
	}
	fp5_req_set(s->req, cmd, plen);
	if (pay)
		fp5_req_pay(s->req, pay, plen);
	memset(s->rsp, 0, RSP_SZ);
	memset(s->req_out, 0, REQ_SZ);
	memset(s->rsp_out, 0, RSP_SZ);
	memset(p, 0, sizeof(p));
	p[0].attr = 8;
	p[0].a = (uint64_t)(uintptr_t)s->req;
	p[0].b = REQ_SZ;
	p[1].attr = 8;
	p[1].a = (uint64_t)(uintptr_t)s->rsp;
	p[1].b = RSP_SZ;
	p[2].attr = 8;
	p[3].attr = 8;
	p[3].a = (uint64_t)(uintptr_t)&is64;
	p[3].b = sizeof(is64);
	p[4].attr = 9;
	p[4].a = (uint64_t)(uintptr_t)s->req_out;
	p[4].b = REQ_SZ;
	p[5].attr = 9;
	p[5].a = (uint64_t)(uintptr_t)s->rsp_out;
	p[5].b = RSP_SZ;
	for (i = 6; i < 10; i++) {
		p[i].attr = 11;
		p[i].a = (uint64_t)-1;
	}
	/*
	 * focal64 names a capture region at request+0x10. focal32's HAL
	 * leaves that word 0 (enable_hw_reset). Try it only when cap_try
	 * is set, after the 32 KiB shm bridge exists. A rejected region
	 * must not be attached on the enroll path.
	 */
	/* cap_try: 1 offset+object, 2 object only, 3 offset only. */
	if (s->cap_try && cmd == fp5_op_capture()) {
		if (s->cap_try == 1 || s->cap_try == 2) {
			if (fp5_tee_shm_alloc(&s->tee, 32768, &capmem)) {
				logf("%s capture shm: %s", tag, strerror(errno));
				return -1;
			}
			memset(capmem.mem, 0, capmem.size);
			have_cap = 1;
			p[6].a = capmem.id;
			p[6].b = FP5_OBJ_MEM;
			logf("%s capmem id=%u bytes=%zu", tag, capmem.id, capmem.size);
		}
		if (s->cap_try == 1 || s->cap_try == 3) {
			p[2].a = (uint64_t)(uintptr_t)&cap_off;
			p[2].b = sizeof(cap_off);
			logf("%s embed off=0x%x", tag, cap_off);
		}
	}
	t_inv = mono_us();
	rc = fp5_tee_invoke(&s->tee, s->app, 0, p, 10, &qret);
	cmd_tee_us += mono_us() - t_inv;
	if (rc || qret) {
		logf("%s invoke rc=%d qret=0x%x errno=%d", tag, rc, qret, errno);
		if (have_cap)
			fp5_tee_shm_free(&capmem);
		qsee_log_apply(tag, &s->last);
		qsee_dump_delta(tag);
		return -1;
	}
	if (have_cap) {
		uint8_t *b = capmem.mem;
		size_t k, nz = 0;

		for (k = 0; k < capmem.size; k++) {
			if (b[k])
				nz++;
		}
		logf("%s capmem nz=%zu/%zu", tag, nz, capmem.size);
		fp5_tee_shm_free(&capmem);
	}
	memcpy(s->req, s->req_out, REQ_SZ);
	fp5_scan_log(s->rsp_out, RSP_SZ, &s->last);
	if (!s->last.saw_itype) {
		struct fp5_log reqlog;

		fp5_scan_log(s->req, REQ_SZ, &reqlog);
		if (reqlog.saw_itype) {
			s->last.itype = reqlog.itype;
			s->last.saw_itype = 1;
			s->last.esd = reqlog.esd;
		}
		if (reqlog.saw_avgv && !s->last.saw_avgv) {
			s->last.avgv = reqlog.avgv;
			s->last.saw_avgv = 1;
		}
	}
	qsee_log_apply(tag, &s->last);
	s->last_rc = fp5_req_rc(s->req);
	if (cmd == fp5_op_query() && fp5_qev_fill(&s->last, s->last_rc))
		logf("%s type from rc=%d (log line missing)", tag,
		     (int)s->last_rc);
	logf("%s cmd=0x%x rc=%d itype=0x%x esd=%d avgv=%u req_b=%llu rsp_b=%llu",
	     tag, cmd, (int)s->last_rc, s->last.itype, s->last.esd, s->last.avgv,
	     (unsigned long long)p[4].b, (unsigned long long)p[5].b);
	print_marks(tag, s->rsp_out, RSP_SZ);
	print_marks(tag, s->req, REQ_SZ);
	return 0;
}

/*
 * QSEE REGISTER_LOG_BUFFER lives in the kernel as /dev/qsee_log.
 * The trustlet writes "avgv =" and, on query, "interrupt type" there.
 * The ring cursor is the first two little-endian words. Score only the
 * bytes written since the previous command so an older sample cannot
 * satisfy this one.
 */
#define QSEE_LOG_CAP (128u * 1024u)
/* 1: scan the whole ring on every command (full_avg/full_ity). */
#ifndef FP5_QSEE_FULL
#define FP5_QSEE_FULL 0
#endif
/* 1: run the 30 ms /tmp/fp5-qtee/watch.txt reader in unlock mode too. */
#ifndef FP5_QSEE_WATCH
#define FP5_QSEE_WATCH 0
#endif
#define QSEE_LOG_HDR 8u

static uint8_t *qsee_buf;
static uint8_t *qsee_delta;
static uint32_t qsee_wrap, qsee_off;
static size_t qsee_len;
static size_t qsee_delta_len;
static int qsee_armed;
static int qsee_log_warned;
#define WATCH_DIR "/tmp/fp5-qtee"
static int watch_stop;
static int watch_on;
static pthread_t watch_thr;

static void watch_keep(const char *line, FILE *out)
{
	int hex = 0, k;

	if (strlen(line) < 24)
		return;
	if (strstr(line, "sn num") || strstr(line, "fullduplex") ||
	    strstr(line, "ISPI"))
		return;
	for (k = 0; line[k]; k++) {
		char c = line[k];

		if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
		    (c >= 'A' && c <= 'F'))
			hex++;
		else
			hex = 0;
		if (hex >= 20)
			return;
	}
	if (!strstr(line, "device.c") && !strstr(line, "file.c") &&
	    !strstr(line, "serial") && !strstr(line, "efc") &&
	    !strstr(line, "error at") && !strstr(line, "Null") &&
	    !strstr(line, "exist") && !strstr(line, "SFS") &&
	    !strstr(line, "template") && !strstr(line, "qsee_sfs") &&
	    !strstr(line, "ff_file") && !strstr(line, "ff_device") &&
	    !strstr(line, "initializing") && !strstr(line, "replaced"))
		return;
	fprintf(out, "%s\n", line);
	fflush(out);
}

static void *qsee_watch_main(void *arg)
{
	uint8_t *buf;
	uint32_t off = 0, wrap = 0;
	int armed = 0;
	int fd;
	FILE *out = NULL;
	(void)arg;

	buf = calloc(1, 65536);
	if (!buf) {
		logl("qsee watch: out of memory");
		return NULL;
	}
	/* 0755, not 0700: the app looks for the session binary in this
	 * directory as the desktop user, and this runs as root. */
	if (mkdir(WATCH_DIR, 0755) && errno != EEXIST) {
		logf("qsee watch: mkdir %s: %s", WATCH_DIR, strerror(errno));
		free(buf);
		return NULL;
	}
	/* Root writes here, so do not follow a planted symlink in /tmp. */
	fd = open(WATCH_DIR "/watch.txt",
		  O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd >= 0)
		out = fdopen(fd, "w");
	if (!out) {
		logf("qsee watch: open %s/watch.txt: %s", WATCH_DIR, strerror(errno));
		if (fd >= 0)
			close(fd);
		free(buf);
		return NULL;
	}
	while (!watch_stop) {
		int fd;
		ssize_t n;
		uint32_t w, o;

		fd = open("/dev/qsee_log", O_RDONLY);
		if (fd < 0) {
			usleep(50 * 1000);
			continue;
		}
		n = read(fd, buf, 65536);
		close(fd);
		if (n < 8) {
			usleep(30 * 1000);
			continue;
		}
		memcpy(&w, buf, 4);
		memcpy(&o, buf + 4, 4);
		if (!armed) {
			armed = 1;
			wrap = w;
			off = o;
		} else if (w != wrap || o != off) {
			size_t a = off < (size_t)n ? off : 8;
			size_t b = o < (size_t)n ? o : (size_t)n;
			size_t i = 0;
			uint8_t *delta = calloc(1, 65536);
			size_t dn = 0;

			if (delta) {
				if (b >= a) {
					dn = b - a;
					memcpy(delta, buf + a, dn);
				} else {
					if (a < (size_t)n) {
						dn = (size_t)n - a;
						memcpy(delta, buf + a, dn);
					}
					if (b > 8) {
						memcpy(delta + dn, buf + 8, b - 8);
						dn += b - 8;
					}
				}
				while (i < dn) {
					size_t s, e;
					char line[200];

					while (i < dn && (delta[i] < 32 || delta[i] >= 127))
						i++;
					s = i;
					while (i < dn && delta[i] >= 32 && delta[i] < 127)
						i++;
					e = i - s;
					if (e < 24)
						continue;
					if (e > sizeof(line) - 1)
						e = sizeof(line) - 1;
					memcpy(line, delta + s, e);
					line[e] = 0;
					watch_keep(line, out);
				}
				free(delta);
			}
			wrap = w;
			off = o;
		}
		usleep(30 * 1000);
	}
	fclose(out);
	free(buf);
	return NULL;
}

static ssize_t qsee_log_load(void)
{
	int fd;
	ssize_t n;

	if (!qsee_buf || !qsee_delta) {
		/* Both or neither: qsee_copy_new writes qsee_delta whenever
		 * qsee_buf is set. */
		uint8_t *b = calloc(1, QSEE_LOG_CAP);
		uint8_t *d = calloc(1, QSEE_LOG_CAP);

		if (!b || !d) {
			free(b);
			free(d);
			return -1;
		}
		free(qsee_buf);
		free(qsee_delta);
		qsee_buf = b;
		qsee_delta = d;
	}
	fd = open("/dev/qsee_log", O_RDONLY);
	if (fd < 0) {
		if (!qsee_log_warned) {
			logf("qsee_log open: %s", strerror(errno));
			qsee_log_warned = 1;
		}
		return -1;
	}
	n = read(fd, qsee_buf, QSEE_LOG_CAP);
	close(fd);
	if (n > 0)
		qsee_len = (size_t)n;
	return n;
}

static size_t qsee_copy_new(size_t n, uint32_t old_off, uint32_t new_off)
{
	size_t w = 0;

	if (old_off > n)
		old_off = 0;
	if (new_off > n)
		new_off = 0;
	if (new_off >= old_off) {
		w = new_off - old_off;
		if (w > QSEE_LOG_CAP)
			w = QSEE_LOG_CAP;
		memcpy(qsee_delta, qsee_buf + old_off, w);
		return w;
	}
	if (old_off < n) {
		w = n - old_off;
		if (w > QSEE_LOG_CAP)
			w = QSEE_LOG_CAP;
		memcpy(qsee_delta, qsee_buf + old_off, w);
	}
	if (new_off > QSEE_LOG_HDR && w < QSEE_LOG_CAP) {
		size_t len = new_off - QSEE_LOG_HDR;

		if (w + len > QSEE_LOG_CAP)
			len = QSEE_LOG_CAP - w;
		memcpy(qsee_delta + w, qsee_buf + QSEE_LOG_HDR, len);
		w += len;
	}
	return w;
}

static void qsee_log_apply(const char *tag, struct fp5_log *dst)
{
	ssize_t n;
	uint32_t wrap = 0, off = 0, prev_w, prev_o;
	size_t bytes = 0;
	struct fp5_log got;
	struct fp5_log full;

	memset(&got, 0, sizeof(got));
	memset(&full, 0, sizeof(full));
	n = qsee_log_load();
	if (n < (ssize_t)QSEE_LOG_HDR)
		return;
	memcpy(&wrap, qsee_buf, 4);
	memcpy(&off, qsee_buf + 4, 4);
	/* The whole 128 KiB ring only feeds the log line. Commands need
	   the delta. */
	if (FP5_QSEE_FULL || !qsee_armed)
		fp5_scan_log(qsee_buf, (size_t)n, &full);
	prev_w = qsee_wrap;
	prev_o = qsee_off;
	if (!qsee_armed) {
		qsee_wrap = wrap;
		qsee_off = off;
		qsee_armed = 1;
		logf("%s qsee baseline wrap=%u off=%u full_avg=%u full_ity=0x%x",
		     tag, wrap, off, full.avgv, full.itype);
		return;
	}
	if (wrap != prev_w || off != prev_o)
		bytes = qsee_copy_new((size_t)n, prev_o, off);
	qsee_delta_len = bytes;
	qsee_wrap = wrap;
	qsee_off = off;
	if (bytes)
		fp5_scan_log(qsee_delta, bytes, &got);
	if (got.saw_itype) {
		dst->itype = got.itype;
		dst->saw_itype = 1;
		dst->esd = got.esd;
	}
	if (got.saw_avgv) {
		dst->avgv = got.avgv;
		dst->saw_avgv = 1;
	}
	logf("%s qsee off %u->%u bytes=%zu d_avg=%u saw_avg=%d d_ity=0x%x saw_ity=%d full_avg=%u full_ity=0x%x",
	     tag, prev_o, off, bytes, got.avgv, got.saw_avgv, got.itype,
	     got.saw_itype, full.avgv, full.itype);
}

static void qsee_dump_delta(const char *tag)
{
	size_t i = 0, shown = 0;
	int printed = 0;
	char last[180];

	last[0] = 0;
	if (!qsee_delta || !qsee_delta_len) {
		logf("%s qsee text: none", tag);
		return;
	}
	while (i < qsee_delta_len) {
		size_t a, run;
		char line[180];
		int score;

		while (i < qsee_delta_len &&
		       (qsee_delta[i] < 32 || qsee_delta[i] >= 127))
			i++;
		a = i;
		while (i < qsee_delta_len &&
		       qsee_delta[i] >= 32 && qsee_delta[i] < 127)
			i++;
		run = i - a;
		if (run < 12)
			continue;
		if (run > sizeof(line) - 1)
			run = sizeof(line) - 1;
		memcpy(line, qsee_delta + a, run);
		line[run] = 0;
		memcpy(last, line, run + 1);
		score = fp5_log_is_score(line);
		if (!score && shown >= 40)
			continue;
		if (!fp5_log_keep(line))
			continue;
		logf("%s qsee: %s", tag, line);
		printed++;
		if (!score)
			shown++;
	}
	if (!printed && last[0])
		logf("%s qsee last: %s", tag, last);
}

static int buf_has(const uint8_t *buf, size_t n, const char *s)
{
	return memmem(buf, n, s, strlen(s)) != NULL;
}

static void note_serial(struct svc *s)
{
	int phrase = memmem(s->rsp_out, RSP_SZ, "qsee_sfs_open", 13) != NULL ||
		     memmem(s->req, REQ_SZ, "qsee_sfs_open", 13) != NULL ||
		     (qsee_len && memmem(qsee_buf, qsee_len, "qsee_sfs_open", 13));
	int ff_open = memmem(s->rsp_out, RSP_SZ, "ff_file_open", 12) != NULL ||
		      memmem(s->req, REQ_SZ, "ff_file_open", 12) != NULL ||
		      (qsee_len && memmem(qsee_buf, qsee_len, "ff_file_open", 12));
	int err = memmem(s->rsp_out, RSP_SZ, "SFS_ERROR", 9) != NULL ||
		  memmem(s->req, REQ_SZ, "SFS_ERROR", 9) != NULL ||
		  (qsee_len && memmem(qsee_buf, qsee_len, "SFS_ERROR", 9));

	logf("qsee_sfs_open phrase: %s", phrase ? "present" : "absent");
	logf("ff_file_open phrase: %s", ff_open ? "present" : "absent");
	logf("module_serial phrase: %s",
	     (qsee_len && buf_has(qsee_buf, qsee_len, "__module_serial_sync")) ?
	     "present" : "absent");
	logf("not_exist phrase: %s",
	     (qsee_len && buf_has(qsee_buf, qsee_len, "not exist")) ?
	     "present" : "absent");
	logf("null_pointer phrase: %s",
	     (qsee_len && buf_has(qsee_buf, qsee_len, "Null pointer")) ?
	     "present" : "absent");
	logf("efc phrase: %s",
	     (qsee_len && buf_has(qsee_buf, qsee_len, "efc data")) ?
	     "present" : "absent");
	logf("init_chip phrase: %s",
	     (qsee_len && buf_has(qsee_buf, qsee_len, "init_chip")) ?
	     "present" : "absent");
	logf("get_serial phrase: %s",
	     (qsee_len && buf_has(qsee_buf, qsee_len, "get serial from chip")) ?
	     "present" : "absent");
	logf("synchronized phrase: %s",
	     (qsee_len && buf_has(qsee_buf, qsee_len, "synchronized")) ?
	     "present" : "absent");
	logf("initializing phrase: %s",
	     (qsee_len && buf_has(qsee_buf, qsee_len, "initializing the device")) ?
	     "present" : "absent");
	logf("replaced phrase: %s",
	     (qsee_len && buf_has(qsee_buf, qsee_len, "module has been replaced")) ?
	     "present" : "absent");
	if (qsee_delta && qsee_delta_len) {
		size_t i = 0, shown = 0;

		logf("INIT_DEV qsee delta=%zu", qsee_delta_len);
		while (i < qsee_delta_len && shown < 120) {
			size_t a, b, run;
			char line[180];
			int hex = 0, k;

			while (i < qsee_delta_len &&
			       (qsee_delta[i] < 32 || qsee_delta[i] >= 127))
				i++;
			a = i;
			while (i < qsee_delta_len &&
			       qsee_delta[i] >= 32 && qsee_delta[i] < 127)
				i++;
			b = i;
			run = b - a;
			if (run < 24)
				continue;
			if (run > sizeof(line) - 1)
				run = sizeof(line) - 1;
			memcpy(line, qsee_delta + a, run);
			line[run] = '\0';
			for (k = 0; line[k]; k++) {
				char c = line[k];

				if ((c >= '0' && c <= '9') ||
				    (c >= 'a' && c <= 'f') ||
				    (c >= 'A' && c <= 'F'))
					hex++;
				else
					hex = 0;
				if (hex >= 20)
					break;
			}
			if (hex >= 20 || strstr(line, "sn num"))
				continue;
			logf("INIT_DEV qsee: %s", line);
			shown++;
		}
	}
	dump_runs("INIT_DEV rsp", s->rsp_out, RSP_SZ);
	dump_runs("INIT_DEV req", s->req, REQ_SZ);
	if (err)
		logl("SFS_ERROR present");
	print_marks("INIT_DEV", s->rsp_out, RSP_SZ);
	print_marks("INIT_DEV", s->req, REQ_SZ);
}

static int reg_listener(struct svc *s, uint64_t env, uint32_t id, size_t sz)
{
	struct listener *ls;
	struct tee_param_view p[3];
	uint64_t sobj = 0;
	uint32_t qret = 0, lid = id;

	if (s->nls >= 4)
		return -1;
	ls = &s->ls[s->nls];
	if (fp5_tee_open_service(&s->tee, env, 87, &sobj, &qret)) {
		logf("listener svc 87 qret=%u errno=%d", qret, errno);
		return -1;
	}
	if (fp5_tee_shm_alloc(&s->tee, sz, &ls->shm)) {
		logf("listener 0x%x shm: %s", id, strerror(errno));
		return -1;
	}
	memset(ls->shm.mem, 0, ls->shm.size);
	ls->id = id;
	memset(p, 0, sizeof(p));
	p[0].attr = 8;
	p[0].a = (uint64_t)(uintptr_t)&lid;
	p[0].b = sizeof(lid);
	p[1].attr = 11;
	p[1].a = id;
	p[1].b = FP5_OBJ_USER;
	p[2].attr = 11;
	p[2].a = ls->shm.id;
	p[2].b = FP5_OBJ_MEM;
	if (fp5_tee_invoke(&s->tee, sobj, 0, p, 3, &qret)) {
		logf("listener 0x%x invoke errno=%d qret=%u", id, errno, qret);
		fp5_tee_shm_free(&ls->shm);
		return -1;
	}
	logf("listener 0x%x bytes=%zu qret=%u", id, ls->shm.size, qret);
	if (qret && qret != 99) {
		/* The next registration reuses this slot. Do not leak the map. */
		fp5_tee_shm_free(&ls->shm);
		return -1;
	}
	/* Releasing this service object drops the callback. Keep it. */
	s->listener_svc[s->nls] = sobj;
	s->nls++;
	return 0;
}

static const char *verdict_name(uint32_t r)
{
	switch (r) {
	case 0: return "success";
	case 11: return "PIL_ROLLBACK";
	case 12: return "ELF_SIGNATURE";
	case 13: return "METADATA_INVALID";
	case 16: return "ALREADY_LOADED";
	case 28: return "ELF_LOADING";
	default: return "";
	}
}

static int load_once(struct svc *s, uint64_t loader, const char *dir, uint64_t *app,
		     uint32_t *qret_out)
{
	uint8_t *img = NULL;
	size_t img_len = 0;
	char used[512];
	char dist[128];
	uint32_t qret = 0;
	int rc;

	/* A prebuilt focal32.mbn (droid-juicer) first, then .mdt + .bNN. */
	rc = fp5_fw_load(dir, "focal32", &img, &img_len, used, sizeof(used));
	if (rc) {
		logf("focal32 not found in %s (.mbn or .mdt+.bNN) rc=%d", dir, rc);
		return -1;
	}
	logf("image bytes=%zu from %s", img_len, used);
	memset(dist, 0, sizeof(dist));
	rc = fp5_tee_load_buffer(&s->tee, loader, img, img_len, "focal32", 7, dist,
				 sizeof(dist), app, &qret);
	logf("loadFromBuffer ioctl_rc=%d qret=%u %s dist='%s' app=%llu errno=%d",
	     rc ? -1 : 0, qret, verdict_name(qret), dist,
	     (unsigned long long)(rc ? 0 : *app), rc ? errno : 0);
	if (qret_out)
		*qret_out = qret;
	if (rc || qret)
		rc = qret == 16 ? 16 : -1;
	else
		rc = 0;
	free(img);
	return rc;
}

static void unload_stale(struct svc *s, uint64_t loader)
{
	struct tee_param_view p[3];
	uint8_t ob[4];
	uint32_t qret = 0;
	const char name[] = "focal32";

	memset(p, 0, sizeof(p));
	memset(ob, 0, sizeof(ob));
	p[0].attr = 8;
	p[0].a = (uint64_t)(uintptr_t)name;
	p[0].b = 7;
	p[1].attr = 9;
	p[1].a = (uint64_t)(uintptr_t)ob;
	p[1].b = sizeof(ob);
	p[2].attr = 12;
	if (fp5_tee_invoke(&s->tee, loader, 2, p, 3, &qret) || qret) {
		logf("lookupTA qret=%u errno=%d", qret, errno);
		return;
	}
	logf("lookupTA app=%llu", (unsigned long long)p[2].a);
	if (fp5_tee_invoke(&s->tee, p[2].a, 2, NULL, 0, &qret))
		logf("unload op2 errno=%d qret=%u", errno, qret);
	else
		logf("unload op2 qret=%u", qret);
	fp5_tee_invoke(&s->tee, p[2].a, 0xffff, NULL, 0, &qret);
}

static int open_and_load(struct svc *s, const char *dir)
{
	uint64_t env = 0, loader = 0;
	uint32_t qret = 0;
	int rc;

	if (fp5_tee_client_env(&s->tee, &env, &qret)) {
		logf("client_env errno=%d qret=%u", errno, qret);
		return -1;
	}
	logf("client_env qret=%u env=%llu", qret, (unsigned long long)env);
	if (reg_listener(s, env, LID_GP, 0x7e000))
		return -1;
	/*
	 * SCM REGISTER_LISTENER already owns id 0x2000 on a 64K tzmem
	 * buffer (mink then returns qret 12). Do not abort the load.
	 * Requests for that id are not delivered on this shm.
	 */
	if (reg_listener(s, env, LID_RPMB, 0x6400))
		logl("rpmb mink register failed; continue");
	if (reg_listener(s, env, LID_TIME, 0x5000) ||
	    reg_listener(s, env, LID_SSD, 0x1000))
		return -1;
	if (fp5_tee_open_service(&s->tee, env, 122, &loader, &qret)) {
		logf("open loader qret=%u errno=%d", qret, errno);
		return -1;
	}
	logf("open_loader qret=%u loader=%llu", qret, (unsigned long long)loader);
	rc = load_once(s, loader, dir, &s->app, &qret);
	if (rc == 16) {
		logl("deviation: lookupTA after ALREADY_LOADED");
		unload_stale(s, loader);
		rc = load_once(s, loader, dir, &s->app, &qret);
	}
	fp5_tee_invoke(&s->tee, loader, 0xffff, NULL, 0, &qret);
	fp5_tee_invoke(&s->tee, env, 0xffff, NULL, 0, &qret);
	return rc == 0 ? 0 : -1;
}

/* Set once INIT_SPI succeeds, so exit only hands back a bus it holds. */
static int spi_held;

static int setup_ta(struct svc *s, int native)
{
	uint8_t ver[4] = { 2, 0, 0, 0 };
	uint8_t zero[4] = { 0, 0, 0, 0 };
	uint32_t spd = 8030000;
	char cfg[2048];
	int n;

	logf("buffers req=%u rsp=%u", REQ_SZ, RSP_SZ);
	if (send_cmd(s, fp5_op_version(), 4, ver, "VERSION"))
		return -1;
	if (send_cmd(s, fp5_op_set_km(), 0, NULL, "SET_KM"))
		return -1;
	{
		struct fp5_diag d;

		fp5_diag_default(&d, native);
		diag_from_env(&d);
		logf("diag fw=%d firm=%d alg=%d alg_log=%d trustlet=%d native=%d",
		     d.framework_log_level, d.firmware_log_level,
		     d.algorithm_log_level, d.algorithm_log,
		     d.logcat_trustlet, d.native_log);
		n = fp5_sync_config_diag(cfg, sizeof(cfg), &d);
	}
	if (n < 0 || send_cmd(s, fp5_op_sync(), (uint32_t)n + 1, cfg, "SYNC"))
		return -1;
	if (send_cmd(s, fp5_op_init_spi(), 0, NULL, "INIT_SPI"))
		return -1;
	/*
	 * focal32 keeps the SPI bus it opened for as long as it stays
	 * loaded and answers a second INIT_SPI with -5. A serve session
	 * that was killed, or a TA that survived ALREADY_LOADED handling,
	 * leaves it held. Give it back and take it again rather than run
	 * on with a sensor that cannot be read. From Marcus Ramberg's
	 * focaltechqsee bring_up() (libfprint, LGPL-2.1+), reimplemented.
	 */
	if (s->last_rc != 0) {
		logf("INIT_SPI rc=%d: bus still held, FREE_SPI and retry",
		     (int)s->last_rc);
		if (send_cmd(s, fp5_op_free_spi(), 0, NULL, "FREE_SPI") ||
		    send_cmd(s, fp5_op_init_spi(), 0, NULL, "INIT_SPI2"))
			return -1;
		if (s->last_rc != 0) {
			logf("INIT_SPI retry rc=%d", (int)s->last_rc);
			return -1;
		}
	}
	spi_held = s->last_rc == 0;
	if (send_cmd(s, fp5_op_set_spi(), 4, &spd, "SET_SPI"))
		return -1;
	if (send_cmd(s, fp5_op_probe(), 1, zero, "PROBE"))
		return -1;
	if (send_cmd(s, fp5_op_probe(), 1, zero, "PROBE2"))
		return -1;
	if (send_cmd(s, fp5_op_init_dev(), 0, NULL, "INIT_DEV"))
		return -1;
	note_serial(s);
	if (send_cmd(s, fp5_op_chip(), 0, NULL, "CHIP"))
		return -1;
	if (send_cmd(s, fp5_op_init(), 0, NULL, "INIT"))
		return -1;
	if (send_cmd(s, fp5_op_calib(), 0, NULL, "CALIB"))
		return -1;
	/*
	 * 0x100e copies 0x230 bytes into the stats object and publishes
	 * it. do_enroll writes a timestamp through that pointer. Until
	 * this runs the pointer is NULL and REPORT event 5 drops the app.
	 */
	{
		uint8_t stats[0x230];

		memset(stats, 0, sizeof(stats));
		if (send_cmd(s, fp5_op_stats(), 0x230, stats, "SYNC_STATS"))
			return -1;
		qsee_dump_delta("SYNC_STATS");
	}
	if (send_cmd(s, fp5_op_health(), 4, zero, "HEALTH"))
		return -1;
	return 0;
}

static void arm_report(struct svc *s, uint32_t ev)
{
	/* A leftover word at +0x2dc makes dispatch add a second length. */
	memset(s->req + FP5_PAY_OFF, 0, 0x2e0);
	fp5_event_fill(s->req + FP5_PAY_OFF, ev, 4, 3, 0);
	fp5_poison_rem(s->req + FP5_PAY_OFF);
}

static int lift_rearm(struct svc *s, unsigned *irq)
{
	uint32_t mode = fp5_wmode_up();

	if (send_cmd(s, fp5_op_wmode(), 4, &mode, "WMODE_UP"))
		return -1;
	wait_irq(irq, 1500);
	arm_report(s, 6);
	if (send_cmd(s, fp5_op_report(), 0x2e0, NULL, "REPORT_EV6"))
		return -1;
	mode = fp5_wmode_detect();
	return send_cmd(s, fp5_op_wmode(), 4, &mode, "WMODE_DETECT");
}

/* Trustlet stores "%s/ff_template_%d_%d.bin". With no base the file is
 * /ff_template_<gid>_<fid % 10>.bin. Unlock loads this empty path.
 * Enroll has to load it before the fid is chosen: the new id's last
 * digit is the first empty RAM slot, and an empty gallery is always
 * slot 0, which replaces ff_template_0_0.bin.
 * /data/vendor_de/0/fpdata looks up a different object and drops the RAM copy.
 */
static const char *group_path(void)
{
	return "";
}

static int set_group(struct svc *s, const char *path)
{
	uint8_t g[FP5_GROUP_CAP];
	int n = fp5_build_group(g, sizeof(g), path);

	if (n < 0) {
		logf("SET_GROUP path too long (%zu bytes, max %zu)",
		     path ? strlen(path) : (size_t)0, sizeof(g) - 5);
		return -1;
	}
	/* send_cmd fails on the invoke, not on the trustlet status word.
	 * SET_GROUP rc -2 (no share template) still returns 0 here. */
	if (send_cmd(s, fp5_op_set_group(), (uint32_t)n, g, "SET_GROUP"))
		return -1;
	return send_cmd(s, fp5_op_enum(), 0, NULL, "ENUM");
}

static int open_enroll(struct svc *s)
{
	uint8_t hat[0x4a];
	uint64_t challenge = 0;
	uint32_t fid = 0;
	int nonzero = 0;
	int i;
	char cfg[2048];
	int n;

	/*
	 * focal32's enroll state is global and outlives the client. An
	 * enroll that was aborted (killed app, timeout) leaves it armed and
	 * the next PRE_ENROLL/ENROLL can be rejected or mixed up. CANCEL
	 * first; its rc is only logged. From Marcus Ramberg's
	 * focaltechqsee driver (libfprint commit e5912e8), reimplemented.
	 */
	if (send_cmd(s, fp5_op_cancel(), 0, NULL, "CANCEL_STALE"))
		return -1;
	n = fp5_sync_config(cfg, sizeof(cfg), 1);
	if (n > 0)
		send_cmd(s, fp5_op_sync(), (uint32_t)n + 1, cfg, "SYNC_ENROLL");
	logf("PRE_ENROLL opcode=0x%x", fp5_op_pre_enroll());
	if (send_cmd(s, fp5_op_pre_enroll(), 0, NULL, "PRE_ENROLL"))
		return -1;
	memcpy(&challenge, s->req + FP5_PAY_OFF, 8);
	for (i = 0; i < 8; i++)
		nonzero += ((uint8_t *)&challenge)[i] != 0;
	logf("PRE_ENROLL rc=%d challenge_bytes=%d", (int)s->last_rc, nonzero);
	fp5_hat_enroll(hat, challenge);
	logf("ENROLL opcode=0x%x", fp5_op_enroll());
	if (send_cmd(s, fp5_op_enroll(), 0x4a, hat, "ENROLL"))
		return -1;
	memcpy(&fid, s->req + FP5_PAY_OFF, 4);
	logf("ENROLL fid=%u rc=%d text rsp=%d req=%d", fid, (int)s->last_rc,
	     buf_has(s->rsp_out, RSP_SZ, "focaltech"),
	     buf_has(s->req, REQ_SZ, "focaltech"));
	return 0;
}

/* One capture after enroll, not scored and not reported. */
static int probe_capture(struct svc *s)
{
	uint32_t mode = fp5_wmode_detect();

	struct timespec t0, t1;
	long ms;

	if (s->last_rc != 0)
		return 2;
	if (send_cmd(s, fp5_op_wmode(), 4, &mode, "WMODE_DETECT"))
		return -1;
	{
		uint8_t z[4] = { 0 };

		if (send_cmd(s, fp5_op_query(), 4, z, "QEV_PROBE"))
			return -1;
		logf("QEV_PROBE itype=0x%x esd=%d saw=%d", s->last.itype,
		     s->last.esd, s->last.saw_itype);
	}
	fp5_capture_fill(s->req + FP5_PAY_OFF, 3, 0, fp5_hal_flag_enroll());
	clock_gettime(CLOCK_MONOTONIC, &t0);
	if (send_cmd(s, fp5_op_capture(), 0x24, NULL, "CAP_PROBE"))
		return -1;
	clock_gettime(CLOCK_MONOTONIC, &t1);
	ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	logf("CAP_PROBE ms=%ld", ms);
	dump_runs("CAP rsp", s->rsp_out, RSP_SZ);
	dump_runs("CAP req", s->req, REQ_SZ);
	{
		uint32_t w[16];
		int i;

		for (i = 0; i < 16; i++)
			memcpy(&w[i], s->req + FP5_PAY_OFF + (size_t)i * 4, 4);
		logf("CAP_PROBE pay %08x %08x %08x %08x %08x %08x %08x %08x",
		     w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
		logf("CAP_PROBE pay2 %08x %08x %08x %08x %08x %08x %08x %08x",
		     w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
	}
	logf("CAP_PROBE needles irq=%d frame=%d err=%d fid=%d avgv=%d",
	     buf_has(s->rsp_out, RSP_SZ, "interrupt") || buf_has(s->req, REQ_SZ, "interrupt"),
	     buf_has(s->rsp_out, RSP_SZ, "frame") || buf_has(s->req, REQ_SZ, "frame"),
	     buf_has(s->rsp_out, RSP_SZ, "error at") || buf_has(s->req, REQ_SZ, "error at"),
	     buf_has(s->rsp_out, RSP_SZ, "fid") || buf_has(s->req, REQ_SZ, "fid"),
	     buf_has(s->rsp_out, RSP_SZ, "avgv") || buf_has(s->req, REQ_SZ, "avgv"));
	return s->last_rc == 0 ? 0 : 2;
}

/* SET_GROUP on the unlock path, then the bytes from that command only.
 * The full qsee ring still holds older "there is 1 template loaded"
 * lines, which must not count. ENUM is sent only after a real load:
 * it returns -203 and does not remove a template.
 */
static int gallery_in_cmd(struct svc *s, int *count)
{
	if (qsee_delta && qsee_delta_len &&
	    fp5_gallery_loaded(qsee_delta, qsee_delta_len, count))
		return 1;
	if (s->rsp_out && fp5_gallery_loaded(s->rsp_out, RSP_SZ, count))
		return 1;
	if (s->req && fp5_gallery_loaded(s->req, REQ_SZ, count))
		return 1;
	return 0;
}

static int enroll_load_gallery(struct svc *s)
{
	uint8_t g[FP5_GROUP_CAP];
	int n = fp5_build_group(g, sizeof(g), group_path());
	int count = -1;

	if (n < 0)
		return -1;
	if (send_cmd(s, fp5_op_set_group(), (uint32_t)n, g, "SET_GROUP"))
		return -1;
	if (!gallery_in_cmd(s, &count) || count < 1) {
		/*
		 * The guard keeps a phone that has fingers from getting a new
		 * gallery that hides them. FP5_QTEE_ENROLL_EMPTY=1 is the owner
		 * saying there is nothing to keep (for example BengalOS with the
		 * templates on an SD copy of persist): enroll into whatever the
		 * trustlet has now, without the ENUM that needs a real load.
		 */
		const char *e = getenv("FP5_QTEE_ENROLL_EMPTY");

		if (e && !strcmp(e, "1")) {
			logf("enroll gallery loaded=%d; FP5_QTEE_ENROLL_EMPTY=1, enrolling anyway",
			     count);
			return 0;
		}
		if (count < 0) {
			logl("enroll refuse: trustlet did not report a template count");
			return 2;
		}
		logf("enroll refuse: loaded=%d; not minting a finger", count);
		return 2;
	}
	logf("enroll gallery loaded=%d", count);
	if (send_cmd(s, fp5_op_enum(), 0, NULL, "ENUM"))
		return -1;
	return 0;
}

/*
 * ENUMERATE (0x2005, see fp5_finger.h). The payload is cleared past
 * plen, because the trustlet answers in up to FP5_LIST_REPLY bytes and
 * the request buffer still holds the previous command's payload.
 * Returns the finger count, or -1.
 */
static int list_fingers(struct svc *s, struct fp5_finger *out, const char *tag)
{
	uint8_t *pay = s->req + FP5_PAY_OFF;
	uint32_t w[12];
	int n, i;

	fp5_build_list(pay, REQ_SZ - FP5_PAY_OFF, FP5_LIST_MAX);
	if (send_cmd(s, FP5_OP_LIST, FP5_LIST_PLEN, NULL, tag))
		return -1;
	for (i = 0; i < 12; i++)
		memcpy(&w[i], pay + (size_t)i * 4, 4);
	logf("%s raw status=%d pay %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
	     tag, (int)s->last_rc, w[0], w[1], w[2], w[3], w[4], w[5], w[6],
	     w[7], w[8], w[9], w[10]);
	n = fp5_parse_list(pay, REQ_SZ - FP5_PAY_OFF, s->last_rc, FP5_LIST_MAX,
			   out, FP5_LIST_MAX);
	if (n < 0)
		logf("%s not a finger list (status=%d word0=%u)", tag,
		     (int)s->last_rc, w[0]);
	return n;
}

/* SET_GROUP on the unlock path, without the 0x1028 that follows it
 * there. Writes the "there is N template loaded" count, or -1. */
static int load_gallery_only(struct svc *s, int *loaded)
{
	uint8_t g[FP5_GROUP_CAP];
	int n = fp5_build_group(g, sizeof(g), group_path());

	*loaded = -1;
	if (n < 0)
		return -1;
	if (send_cmd(s, fp5_op_set_group(), (uint32_t)n, g, "SET_GROUP"))
		return -1;
	if (!gallery_in_cmd(s, loaded))
		*loaded = -1;
	return 0;
}

static void print_fingers(const struct fp5_finger *f, int n, int loaded)
{
	int i;

	logf("FINGERS count=%d loaded_log=%d", n, loaded);
	for (i = 0; i < n; i++)
		logf("FINGER index=%d gid=%u fid=%u slot=%u", i, f[i].gid,
		     f[i].fid, f[i].fid % 10);
}

static int list_mode(struct svc *s)
{
	struct fp5_finger f[FP5_LIST_MAX];
	int loaded, n, i;

	if (load_gallery_only(s, &loaded))
		return 1;
	n = list_fingers(s, f, "LIST");
	if (n < 0)
		return 2;
	print_fingers(f, n, loaded);
	for (i = 0; i < gp_nseen; i++)
		logf("OBJECT read='%s' max_read=%u", gp_seen[i], gp_seen_size[i]);
	logf("LIST ro_refused=%u", __atomic_load_n(&ro_refused, __ATOMIC_SEQ_CST));
	if (loaded >= 0 && loaded != n)
		logf("LIST warning: SET_GROUP logged %d loaded, ENUMERATE %d",
		     loaded, n);
	return 0;
}

/*
 * remove <dir> <fid> --yes-really [--allow-last]. The arguments were
 * checked in main before anything was opened. Here: load the gallery,
 * list, require the id in that list, REMOVE {gid, fid}, SAVE with the
 * same flag enroll uses, and list again. Not run on the phone yet; it
 * needs a copy of /mnt/persist/misc first (see docs/finger-manage.md).
 */
static int remove_mode(struct svc *s, uint32_t fid, int allow_last)
{
	struct fp5_finger f[FP5_LIST_MAX];
	uint8_t pay[FP5_REMOVE_PLEN];
	uint32_t gid = 0, flag = fp5_save_flag();
	int loaded, n, gate;

	if (load_gallery_only(s, &loaded))
		return 1;
	n = list_fingers(s, f, "LIST_BEFORE");
	if (n < 0)
		return 2;
	print_fingers(f, n, loaded);
	gate = fp5_remove_check(f, n, fid, allow_last, &gid);
	if (gate != FP5_RM_OK) {
		logf("REMOVE refuse fid=%u: %s", fid, fp5_remove_reason(gate));
		return 2;
	}
	if (send_cmd(s, fp5_op_cancel(), 0, NULL, "CANCEL_STALE"))
		return 1;
	fp5_build_remove(pay, sizeof(pay), gid, fid);
	logf("REMOVE gid=%u fid=%u", gid, fid);
	if (send_cmd(s, FP5_OP_REMOVE, FP5_REMOVE_PLEN, pay, "REMOVE"))
		return 1;
	if (s->last_rc != 0) {
		logf("REMOVE status=%d; not saving", (int)s->last_rc);
		return 2;
	}
	memset(s->req + FP5_PAY_OFF, 0, 0x230);
	memcpy(s->req + FP5_PAY_OFF, &flag, 4);
	pthread_mutex_lock(&s->mu);
	s->template_write = 0;
	s->persist_write = 0;
	pthread_mutex_unlock(&s->mu);
	logf("SAVE opcode=0x%x flag=0x%x", fp5_op_save(), flag);
	if (send_cmd(s, fp5_op_save(), 4, NULL, "SAVE"))
		return 1;
	logf("SAVE status=%d template=%d persist=%d name=%s", (int)s->last_rc,
	     s->template_write, s->persist_write, s->template_name);
	n = list_fingers(s, f, "LIST_AFTER");
	if (n < 0)
		return 2;
	print_fingers(f, n, -1);
	if (!fp5_list_lacks(f, n, fid)) {
		logf("REMOVE fid=%u still listed", fid);
		return 2;
	}
	logf("REMOVE done fid=%u", fid);
	return 0;
}

static int enroll_finger(struct svc *s)
{
	unsigned irq = read_irq();
	uint32_t rem = 0xffffffffu;
	int sample;
	int wrote = 0;
	long save_ms = 0;
	int loaded;

	/* Fill RAM before PRE_ENROLL. The trustlet then gives the new
	 * finger the next free slot instead of replacing slot 0. A load
	 * that does not see the current finger stops here, before any
	 * fid is generated and before SAVE.
	 */
	loaded = enroll_load_gallery(s);
	if (loaded)
		return loaded;
	if (open_enroll(s))
		return -1;
	if (s->last_rc != 0) {
		logf("ENROLL rejected rc=%d", (int)s->last_rc);
		return 2;
	}
	for (sample = 0; sample < 24 && rem != 0; sample++) {
		uint32_t mode = fp5_wmode_detect();
		uint32_t av[3];
		int fi;
		int wait_ms = sample == 0 ? 90000 : 45000;

		if (send_cmd(s, fp5_op_wmode(), 4, &mode, "WMODE_DETECT"))
			return -1;
		logf("wait finger sample=%d irq=%u", sample, irq);
		if (!wait_irq(&irq, wait_ms)) {
			logf("no finger irq sample=%d", sample);
			break;
		}
		{
			uint8_t z[4] = { 0 };

			if (send_cmd(s, fp5_op_query(), 4, z, "QEV"))
				return -1;
		}
		if (!fp5_real_down(s->last.itype, s->last.esd)) {
			logf("skip leftover itype=0x%x esd=%d", s->last.itype, s->last.esd);
			continue;
		}
		logf("REAL DOWN itype=0x%x", s->last.itype);
		for (fi = 0; fi < 3; fi++) {
			fp5_capture_fill(s->req + FP5_PAY_OFF, 3, (uint32_t)fi,
					 fp5_hal_flag_enroll());
			if (send_cmd(s, fp5_op_capture(), 0x24, NULL, "CAP"))
				return -1;
			av[fi] = s->last.avgv;
			if ((uint32_t)s->last_rc == 0xffffff37u) {
				logl("CAP null — skip REPORT");
				av[fi] = 0;
				break;
			}
		}
		if (!fp5_burst_full(av, 3)) {
			logf("PRESS REJECT avgv=%u,%u,%u", av[0], av[1], av[2]);
			if (lift_rearm(s, &irq))
				return -1;
			continue;
		}
		arm_report(s, 5);
		if (send_cmd(s, fp5_op_report(), 0x2e0, NULL, "REPORT_EV5"))
			return -1;
		rem = fp5_req_rem(s->req);
		if (rem == 0xa5a5a5a5u || rem > 20) {
			logf("rem unread 0x%x", rem);
			rem = 0xffffffffu;
		} else {
			logf("rem=%u sample=%d", rem, sample);
		}
		if (rem == 0) {
			uint32_t flag = fp5_save_flag();
			struct timespec a, b;
			uint32_t cmd;
			uint16_t result;
			int valid, tmpl;

			memset(s->req + FP5_PAY_OFF, 0, 0x230);
			memcpy(s->req + FP5_PAY_OFF, &flag, 4);
			pthread_mutex_lock(&s->mu);
			s->last_rpmb_cmd = 0;
			s->last_rpmb_valid = 0;
			s->template_write = 0;
			s->persist_write = 0;
			pthread_mutex_unlock(&s->mu);
			clock_gettime(CLOCK_MONOTONIC, &a);
			logf("SAVE opcode=0x%x flag=0x%x", fp5_op_save(), flag);
			if (send_cmd(s, fp5_op_save(), 4, NULL, "SAVE"))
				return -1;
			clock_gettime(CLOCK_MONOTONIC, &b);
			save_ms = (b.tv_sec - a.tv_sec) * 1000 +
				  (b.tv_nsec - a.tv_nsec) / 1000000;
			pthread_mutex_lock(&s->mu);
			cmd = s->last_rpmb_cmd;
			result = s->last_rpmb_result;
			valid = s->last_rpmb_valid;
			tmpl = s->template_write;
			pthread_mutex_unlock(&s->mu);
			wrote = (valid && cmd == 0x103 && result == 0) || tmpl;
			logf("SAVE ms=%ld rpmb_cmd=0x%x rpmb_result=0x%x valid=%d template=%d name=%s",
			     save_ms, cmd, result, valid, tmpl, s->template_name);
			if (set_group(s, group_path()))
				return -1;
		}
		if (lift_rearm(s, &irq))
			return -1;
	}
	logf("enroll done rem=%u wrote=%d save_ms=%ld", rem, wrote, save_ms);
	if (rem == 0 && wrote && save_ms >= 30)
		return 0;
	return 2;
}

/*
 * 1 while the finger from this press is still down, 0 once it has lifted,
 * -1 if the interrupt query failed. An unchanged irq_count needs no query.
 * A new edge is classified with QEV and is not passed to fp5_att_irq, so a
 * lift cannot look like another finger-down of this attempt.
 */
static int finger_held(struct svc *s, unsigned *irq, int already)
{
	unsigned now = read_irq();
	unsigned base = *irq;
	int held;
	uint8_t z[4] = { 0 };

	if (now == base)
		return 1;
	if (send_cmd(s, fp5_op_query(), 4, z, "QEV"))
		return -1;
	held = fp5_held_for_retry(already, base, now, s->last.saw_itype,
				  s->last.itype, s->last.esd);
	if (held && !fp5_finger_held(base, now, s->last.saw_itype,
				     s->last.itype, s->last.esd))
		logf("still down after idle query itype=0x%x", s->last.itype);
	if (s->last.saw_itype)
		*irq = now;
	return held;
}

/*
 * Android's post-auth learning (see fp5_wire.h). One 0x1015 per press
 * result, hit or scored miss; the TA decides whether the template
 * changed. A change, or a report that asked for one, is saved at once
 * with 0x1014 and the HAL's mask. Android waits 5 s first and the watcher
 * quits a warm session within about a second of an unlock, so the save
 * runs here, after AUTH HIT is already on stdout.
 */
static uint32_t learn_pending;

/*
 * The watcher SIGTERMs a cold unlock process as soon as the seat
 * unlocks, which is while the learn save may be writing. A TERM that
 * comes in during learn_after waits for it to finish, then ends the
 * process the default way.
 */
static volatile sig_atomic_t learn_busy, term_pending;
static sigset_t term_set;

static void term_now(int sig)
{
	signal(sig, SIG_DFL);
	pthread_sigmask(SIG_UNBLOCK, &term_set, NULL);
	raise(sig);
}

/*
 * TERM, HUP and INT are blocked in every thread (main blocks them before
 * any thread starts) and taken here with sigwait, so no TEE ioctl ever
 * sees EINTR. Outside learn_after they end the process as before.
 */
static void *term_main(void *arg)
{
	(void)arg;
	for (;;) {
		int sig = 0;

		if (sigwait(&term_set, &sig))
			continue;
		if (learn_busy) {
			term_pending = sig;
			continue;
		}
		term_now(sig);
	}
	return NULL;
}

static void term_setup(void)
{
	pthread_t t;

	sigemptyset(&term_set);
	sigaddset(&term_set, SIGTERM);
	sigaddset(&term_set, SIGHUP);
	sigaddset(&term_set, SIGINT);
	if (pthread_sigmask(SIG_BLOCK, &term_set, NULL))
		return;
	if (pthread_create(&t, NULL, term_main, NULL)) {
		pthread_sigmask(SIG_UNBLOCK, &term_set, NULL);
		return;
	}
	pthread_detach(t);
}

static void learn_hold(void)
{
	learn_busy = 1;
}

static void learn_release(void)
{
	learn_busy = 0;
	if (term_pending) {
		logf("LEARN done; taking deferred signal %d", (int)term_pending);
		term_now(term_pending);
	}
}

static int learn_save(struct svc *s, int which, uint32_t mask)
{
	struct timespec a, b;
	long ms;
	uint32_t cmd;
	uint16_t result;
	int valid, tmpl, pers;

	memset(s->req + FP5_PAY_OFF, 0, 0x230);
	memcpy(s->req + FP5_PAY_OFF, &mask, 4);
	pthread_mutex_lock(&s->mu);
	s->last_rpmb_cmd = 0;
	s->last_rpmb_valid = 0;
	s->template_write = 0;
	s->persist_write = 0;
	pthread_mutex_unlock(&s->mu);
	clock_gettime(CLOCK_MONOTONIC, &a);
	if (send_cmd(s, fp5_op_save(), 4, NULL, "LEARN_SAVE"))
		return -1;
	clock_gettime(CLOCK_MONOTONIC, &b);
	ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
	pthread_mutex_lock(&s->mu);
	cmd = s->last_rpmb_cmd;
	result = s->last_rpmb_result;
	valid = s->last_rpmb_valid;
	tmpl = s->template_write;
	pers = s->persist_write;
	pthread_mutex_unlock(&s->mu);
	logf("LEARN %d save mask=0x%x rc=%d ms=%ld rpmb_cmd=0x%x rpmb_result=0x%x valid=%d template=%d persist=%d name=%s",
	     which, mask, (int)s->last_rc, ms, cmd, result, valid, tmpl, pers,
	     s->template_name);
	return 0;
}

static int learn_after_inner(struct svc *s, int which, int hit,
			     uint32_t w2c8, uint32_t w2d0);

static int learn_after(struct svc *s, int which, int hit, uint32_t w2c8,
		       uint32_t w2d0)
{
	int rc;

	if (!FP5_LEARN)
		return 0;
	learn_hold();
	rc = learn_after_inner(s, which, hit, w2c8, w2d0);
	learn_release();
	return rc;
}

static int learn_after_inner(struct svc *s, int which, int hit,
			     uint32_t w2c8, uint32_t w2d0)
{
	uint8_t *pay = s->req + FP5_PAY_OFF;
	int changed = 0;
	uint32_t stats = 0, mask;
	char ex[48];

	if (!FP5_LEARN)
		return 0;
	fp5_tpl_update_fill(pay, w2c8, w2d0);
	if (send_cmd(s, fp5_op_update_template(), FP5_TPL_PLEN, NULL,
		     "TPL_UPDATE"))
		return -1;
	if (s->last_rc == 0) {
		changed = fp5_tpl_update_changed(pay);
		stats = fp5_tpl_update_stats(pay);
	}
	logf("LEARN %d update hit=%d rc=%d changed=%d stats=%u in=%u,%u",
	     which, hit, (int)s->last_rc, changed, stats, w2c8, w2d0);
	if (changed)
		learn_pending |= FP5_LEARN_SAVE_MASK;
	mask = learn_pending;
	learn_pending = 0;
	snprintf(ex, sizeof(ex), "changed=%d mask=0x%x", changed, mask);
	tlog(which, "learn", ex);
	if (!mask)
		return 0;
	if (learn_save(s, which, mask))
		return -1;
	tlog(which, "learn-saved", NULL);
	return 0;
}

/*
 * Up to three 3-frame bursts while the finger stays down. The first hit
 * returns at once. Scored misses share one AUTH FAIL, so the watcher adds
 * one strike. Bursts with no in-range frame are not reported; if every
 * burst was like that, one AUTH empty is printed and it is not a strike.
 * Cancel before any scored report returns cancelled and prints no FAIL.
 */
static int auth_press(struct svc *s, int which, unsigned *irq,
		      uint32_t itype, int esd, int already)
{
	int burst, scored = 0, saw_empty = 0, cut = 0, nonzero = 0;
	int last_held = -1;
	uint32_t empty_av[3] = { 0, 0, 0 };
	uint32_t miss_avgv = 0, miss_fid = 0, first_level = 0;
	int miss_rc = 0;
	uint32_t rep_2c8 = 3, rep_2d0 = 0;
	long t_down = now_ms();
	char ex[80];

	tlog(which, "down", already ? "already=1" : NULL);
	for (burst = 0; burst < auth_scans && !cut; burst++) {
		long long tee0 = cmd_tee_us, all0 = cmd_all_us;
		uint32_t av[3] = { 0, 0, 0 };
		uint32_t fid = 0, level;
		int fi, matched, verdict, held;

		if (burst > 0) {
			if (serve_on && serve_poll_cmds()) {
				if (!scored) {
					logf("AUTH %d cancelled", which);
					return FP5_ATT_CANCELLED;
				}
				break;
			}
			held = finger_held(s, irq, already);
			if (held < 0)
				return -1;
			last_held = held;
			if (!fp5_rescan_more(burst, held, now_ms() - t_down,
					     auth_scans, auth_rescan_ms)) {
				snprintf(ex, sizeof(ex), "scan=%d held=%d",
					 burst, held);
				tlog(which, "rescan-stop", ex);
				break;
			}
		}
		for (fi = 0; fi < 3; fi++) {
			long long ftee = cmd_tee_us;

			fp5_capture_fill(s->req + FP5_PAY_OFF, 3, (uint32_t)fi,
					 fp5_hal_flag_enroll());
			if (send_cmd(s, fp5_op_capture(), 0x24, NULL, "CAP"))
				return -1;
			av[fi] = s->last.avgv;
			snprintf(ex, sizeof(ex), "scan=%d i=%d avgv=%u tee=%lld",
				 burst + 1, fi, av[fi],
				 (cmd_tee_us - ftee) / 1000);
			tlog(which, "frame", ex);
			if (serve_on && serve_poll_cmds()) {
				if (!scored) {
					logf("AUTH %d cancelled during capture", which);
					return FP5_ATT_CANCELLED;
				}
				cut = 1;
				break;
			}
		}
		if (cut)
			break;
		snprintf(ex, sizeof(ex), "scan=%d tee=%lld cmd=%lld", burst + 1,
			 (cmd_tee_us - tee0) / 1000, (cmd_all_us - all0) / 1000);
		tlog(which, "caps", ex);
		snprintf(ex, sizeof(ex), "scan=%d", burst + 1);
		if (!fp5_burst_ok(av, 3)) {
			saw_empty = 1;
			empty_av[0] = av[0];
			empty_av[1] = av[1];
			empty_av[2] = av[2];
			continue;
		}
		level = fp5_burst_level(av, 3);
		if (auth_skip_falling && fp5_burst_falling(first_level, level)) {
			logf("AUTH %d skip falling avgv=%u,%u,%u first=%u",
			     which, av[0], av[1], av[2], first_level);
			break;
		}
		if (first_level == 0)
			first_level = level;
		/*
		 * All three captures are already in the trustlet. Report the
		 * burst as a whole, including a frame with avgv >= 600.
		 */
		logf("AUTH %d burst avgv=%u,%u,%u", which, av[0], av[1], av[2]);
		arm_report(s, 5);
		if (send_cmd(s, fp5_op_report(), 0x2e0, NULL, "REPORT_EV5"))
			return -1;
		qsee_dump_delta("REPORT_EV5");
		if (qsee_delta && qsee_delta_len &&
		    fp5_log_nonzero_score(qsee_delta, qsee_delta_len))
			nonzero = 1;
		memcpy(&fid, s->req + FP5_PAY_OFF + 0x10, 4);
		memcpy(&rep_2c8, s->req + FP5_PAY_OFF + 0x2c8, 4);
		memcpy(&rep_2d0, s->req + FP5_PAY_OFF + 0x2d0, 4);
		if (FP5_LEARN && fp5_report_wants_save(s->req + FP5_PAY_OFF,
						       s->last_rc)) {
			learn_pending |= FP5_REPORT_SAVE_MASK;
			logf("AUTH %d report asks save 0x%x", which,
			     FP5_REPORT_SAVE_MASK);
		}
		tlog(which, "report", ex);
		logf("AUTH %d report rc=%d fid=%u", which, (int)s->last_rc, fid);
		if (serve_on)
			serve_poll_cmds();
		matched = fp5_auth_burst(itype, esd, av, 3, s->last_rc, fid);
		verdict = matched ? FP5_ATT_HIT : FP5_ATT_MISS;
		if (serve_on)
			verdict = fp5_att_finish(&serve_att, matched);
		if (verdict == FP5_ATT_HIT) {
			tlog(which, "hit", ex);
			logf("AUTH HIT %d itype=0x%x avgv=%u fid=%u rc=%d", which,
			     itype, fp5_burst_pick(av, 3), fid, (int)s->last_rc);
			if (learn_after(s, which, 1, rep_2c8, rep_2d0))
				return -1;
			return 0;
		}
		if (verdict == FP5_ATT_CANCELLED) {
			/* Matched, but the watcher cancelled. Never say HIT. */
			logf("AUTH %d cancelled after match", which);
			return FP5_ATT_CANCELLED;
		}
		scored++;
		miss_avgv = fp5_burst_pick(av, 3);
		miss_fid = fid;
		miss_rc = (int)s->last_rc;
	}
	if (fp5_press_strikes(scored)) {
		snprintf(ex, sizeof(ex), "scans=%d", scored);
		tlog(which, "fail", ex);
		logf("AUTH FAIL %d itype=0x%x esd=%d avgv=%u fid=%u rc=%d",
		     which, itype, esd, miss_avgv, miss_fid, miss_rc);
		if (learn_after(s, which, 0, rep_2c8, rep_2d0))
			return -1;
		if (fp5_miss_stays(scored, nonzero))
			return FP5_ATT_AGAIN;
		return FP5_ATT_MISS;
	}
	if (saw_empty) {
		if (last_held < 0) {
			last_held = finger_held(s, irq, already);
			if (last_held < 0)
				return -1;
		}
		if (fp5_too_fast(0, last_held)) {
			/* Down seen, no in-range frame, finger already gone:
			 * Android's "leaving too fast". The watcher buzzes. */
			snprintf(ex, sizeof(ex), "ms=%ld", now_ms() - t_down);
			tlog(which, "toofast", ex);
			logf("AUTH %d toofast avgv=%u,%u,%u", which, empty_av[0],
			     empty_av[1], empty_av[2]);
			return 2;
		}
		tlog(which, "empty", NULL);
		logf("AUTH %d empty avgv=%u,%u,%u", which, empty_av[0],
		     empty_av[1], empty_av[2]);
		return 2;
	}
	return 2;
}

/* DSI dpms "On". Missing sysfs is off. The path is cached. */
static int dsi_is_on(void)
{
	static char path[256];
	char buf[8];
	int fd, n;

	if (!path[0]) {
		DIR *dir = opendir("/sys/class/drm");
		struct dirent *ent;

		if (!dir)
			return 0;
		while ((ent = readdir(dir)) != NULL) {
			if (strncmp(ent->d_name, "card", 4) != 0)
				continue;
			if (strstr(ent->d_name, "-DSI-") == NULL)
				continue;
			n = snprintf(path, sizeof(path),
				     "/sys/class/drm/%s/dpms", ent->d_name);
			if (n < 0 || (size_t)n >= sizeof(path))
				path[0] = 0;
			break;
		}
		closedir(dir);
		if (!path[0])
			return 0;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n < 2)
		return 0;
	buf[n] = 0;
	return (buf[0] == 'O' || buf[0] == 'o') &&
	       (buf[1] == 'n' || buf[1] == 'N');
}

/* 1 when a query says a finger is down, 0 when it does not, -1 on invoke. */
static int query_held(struct svc *s, uint32_t *itype, int *esd)
{
	uint8_t z[4] = { 0 };

	if (send_cmd(s, fp5_op_query(), 4, z, "QEV"))
		return -1;
	if (!fp5_down_at_arm(s->last.saw_itype, s->last.itype, s->last.esd))
		return 0;
	*itype = s->last.itype;
	*esd = s->last.esd;
	return 1;
}

/*
 * Held-miss gate state (fp5_cmd.h). Kept across serve attempts: the
 * watcher sends the next auth right after a miss result.
 * FP5_QTEE_LIFT_GATE=0 turns it off (old behaviour).
 */
static int lift_gate_on = 1;
static int lift_wait;
static long lift_since;
static int lift_checks;

static void lift_clear(int which, const char *how)
{
	char ex[64];

	snprintf(ex, sizeof(ex), "how=%s ms=%ld checks=%d", how,
		 now_ms() - lift_since, lift_checks);
	tlog(which, "lift", ex);
	logf("AUTH %d lifted %s", which, ex);
	lift_wait = 0;
	lift_checks = 0;
}

/* Re-arm touch mode and ask whether a finger is on the sensor. The arm
 * itself raises irq for a finger that is down; that is absorbed into
 * the baseline. 1 held, 0 not, -1 on invoke. */
static int lift_probe(struct svc *s, unsigned *irq, uint32_t *itype,
		      int *esd)
{
	uint32_t mode = fp5_wmode_touch();
	uint8_t hat[0x4a];
	int held;

	lift_checks++;
	fp5_hat_auth(hat);
	if (send_cmd(s, fp5_op_auth(), fp5_auth_plen(), hat, "AUTH_ARM"))
		return -1;
	if (s->last_rc != 0) {
		logf("AUTH lift check: arm rc=%d, still waiting", (int)s->last_rc);
		return 1;
	}
	if (send_cmd(s, fp5_op_wmode(), 4, &mode, "WMODE_TOUCH"))
		return -1;
	held = query_held(s, itype, esd);
	*irq = read_irq();
	if (serve_on && !serve_att.cancelled)
		serve_att.irq = *irq;
	return held;
}

static int auth_once(struct svc *s, int which)
{
	unsigned irq = read_irq();
	/*
	 * Mode 1 is chip wait-touch. The trustlet names that FDT_DOWN_DETECT.
	 * Mode 9 only pokes an SPI sequence and returns 0, so a fresh Match
	 * never sees the pin move. Enroll still uses mode 9 because the
	 * enroll command already has the chip scanning.
	 */
	uint32_t mode = fp5_wmode_touch();
	uint32_t itype = 0;
	int esd = 0, down = 0, from_query = 0;
	int left = 90000;
	long t_arm, next_check = 0;
	uint8_t hat[0x4a];
	uint8_t z[4] = { 0 };
	static int lift_env;

	if (!lift_env) {
		lift_env = 1;
		lift_gate_on = (int)env_long("FP5_QTEE_LIFT_GATE", 1, 0, 1);
		logf("LIFTGATE %s edge=%d", lift_gate_on ? "on" : "off",
		     FP5_LIFT_EDGE_MS);
	}

	/*
	 * 0x2008 stores operation mode 2 (do_authenticate) and returns 0
	 * when that store works. The finger is compared later, inside the
	 * image report. A 0 from this command is not a match.
	 */
	fp5_hat_auth(hat);
	if (send_cmd(s, fp5_op_auth(), fp5_auth_plen(), hat, "AUTH_ARM"))
		return -1;
	if (s->last_rc != 0) {
		logf("AUTH FAIL %d itype=0x0 esd=0 avgv=0 rc=%d fid=0", which,
		     (int)s->last_rc);
		return 2;
	}
	if (serve_on) {
		/*
		 * Fresh attempt: the baseline is this arm's irq_count. An irq
		 * change while cancelled is ignored. A finger already down
		 * is the query below, and cancel still refuses the capture.
		 * Commands that came in with "auth" are applied now.
		 */
		fp5_att_begin(&serve_att, irq);
		if (serve_poll_cmds()) {
			logf("AUTH %d cancelled", which);
			return FP5_ATT_CANCELLED;
		}
	}
	tlog(which, "arm", NULL);
	logf("AUTH %d arm mode=%u irq=%u", which, mode, irq);
	if (send_cmd(s, fp5_op_wmode(), 4, &mode, "WMODE_TOUCH"))
		return -1;
	if (serve_on && serve_poll_cmds()) {
		logf("AUTH %d cancelled", which);
		return FP5_ATT_CANCELLED;
	}
	/*
	 * irq was sampled before AUTH_ARM. A finger already down sits
	 * inside that baseline, and wait_irq will not see it. Ask once.
	 * A mode-switch leftover is not a finger.
	 */
	t_arm = now_ms();
	{
		int held = query_held(s, &itype, &esd);

		if (held < 0)
			return -1;
		if (held && lift_wait) {
			/* Same finger as the last miss. Not a new try. */
			logf("AUTH %d held after miss: wait for lift itype=0x%x",
			     which, itype);
			tlog(which, "held", NULL);
			irq = read_irq();
			if (serve_on && !serve_att.cancelled)
				serve_att.irq = irq;
			next_check = now_ms() + fp5_lift_check_ms(now_ms() - lift_since);
		} else if (held) {
			down = 1;
			from_query = 1;
			boost_press(1);
			logf("AUTH %d already down itype=0x%x", which, itype);
		} else {
			if (lift_wait)
				lift_clear(which, "arm");
			if (s->last.saw_itype)
				logf("skip leftover itype=0x%x esd=%d",
				     s->last.itype, s->last.esd);
		}
	}
	{
		int panel = dsi_is_on();
		long long gap0 = suspend_gap_ms(), gap;
		int resumed;

		while (!down && left > 0) {
			int got = wait_slice(&irq, &left, wait_slice_ms);
			int now_panel;

			if (serve_on && serve_att.cancelled) {
				logf("AUTH %d cancelled", which);
				return FP5_ATT_CANCELLED;
			}
			if (got) {
				char ex[64];
				int ev;

				snprintf(ex, sizeof(ex), "count=%u", irq);
				tlog(which, "irq", ex);
				boost_press(1);
				if (send_cmd(s, fp5_op_query(), 4, z, "QEV"))
					return -1;
				itype = s->last.itype;
				esd = s->last.esd;
				ev = fp5_qev_event(s->last_rc, s->last.saw_itype,
						   itype, esd);
				snprintf(ex, sizeof(ex), "rc=%d itype=0x%x ev=%s",
					 (int)s->last_rc, itype, fp5_ev_name(ev));
				tlog(which, "qev", ex);
				if (fp5_real_down(itype, esd)) {
					if (fp5_lift_gate(lift_wait, 0, 1,
							  now_ms() - t_arm) ==
					    FP5_GATE_HELD) {
						boost_press(0);
						logf("AUTH %d still held itype=0x%x",
						     which, itype);
						continue;
					}
					if (lift_wait)
						lift_clear(which, "edge");
					down = 1;
					break;
				}
				boost_press(0);
				if (ev == FP5_EV_UP)
					tlog(which, "up-early", NULL);
				/* Keep the screen on PRESS. An AUTH-prefixed skip would say LIFT. */
				logf("skip leftover itype=0x%x esd=%d", itype, esd);
				continue;
			}
			if (lift_wait && now_ms() >= next_check) {
				int h = lift_probe(s, &irq, &itype, &esd);

				if (h < 0)
					return -1;
				t_arm = now_ms();
				if (h) {
					next_check = t_arm + fp5_lift_check_ms(t_arm - lift_since);
				} else {
					/* Re-armed with no finger: the next
					 * touch raises irq as usual. */
					lift_clear(which, "check");
				}
				panel = dsi_is_on();
				gap0 = suspend_gap_ms();
				continue;
			}
			/*
			 * The power key turned the panel on. The GPIO edge
			 * can be missing when the CPU was suspended. Ask
			 * once on that rise, and at once after any resume
			 * (a touch that woke the phone with the panel off).
			 */
			now_panel = dsi_is_on();
			gap = suspend_gap_ms();
			resumed = fp5_resumed(gap0, gap, 50);
			gap0 = gap;
			if (resumed)
				tlog(which, "resume", NULL);
			if (resumed || fp5_query_on_panel_rise(panel, now_panel)) {
				int held = query_held(s, &itype, &esd);

				if (held < 0)
					return -1;
				if (held && lift_wait) {
					logf("AUTH %d held after miss at %s itype=0x%x",
					     which, resumed ? "resume" : "panel",
					     itype);
				} else if (held) {
					down = 1;
					from_query = 1;
					boost_press(1);
					logf("AUTH %d held at %s itype=0x%x",
					     which, resumed ? "resume" : "panel",
					     itype);
				}
			}
			panel = now_panel;
		}
	}
	if (!down) {
		if (serve_on && serve_att.cancelled) {
			logf("AUTH %d cancelled", which);
			return FP5_ATT_CANCELLED;
		}
		logf("AUTH %d no finger", which);
		return FP5_ATT_NONE;
	}
	/* The QEV round trip takes time; a cancel may have come in. */
	if (serve_on && (serve_poll_cmds() || !fp5_att_down(&serve_att))) {
		logf("AUTH %d cancelled after down", which);
		return FP5_ATT_CANCELLED;
	}
	logf("AUTH %d REAL DOWN itype=0x%x", which, itype);
	{
		int r = auth_press(s, which, &irq, itype, esd, from_query);

		boost_press(0);
		if (lift_gate_on && fp5_lift_after(r)) {
			lift_wait = 1;
			lift_since = now_ms();
			lift_checks = 0;
		}
		return r;
	}
}

/* After an all-zero miss, do not capture the finger that is still down.
 * That would be the same press again. Wait until a query is not a real
 * down. The process timeout and a signal are what end a hold that never
 * lifts. Returns -1 if the query fails, 0 once the finger is up.
 */
static int wait_until_lift(struct svc *s)
{
	unsigned irq = read_irq();
	uint8_t z[4] = { 0 };

	if (send_cmd(s, fp5_op_query(), 4, z, "QEV"))
		return -1;
	if (!s->last.saw_itype || !fp5_real_down(s->last.itype, s->last.esd)) {
		logf("AUTH stay: finger up itype=0x%x", s->last.itype);
		return 0;
	}
	logf("AUTH stay: waiting for lift itype=0x%x", s->last.itype);
	for (;;) {
		if (!wait_irq(&irq, 1000))
			continue;
		if (send_cmd(s, fp5_op_query(), 4, z, "QEV"))
			return -1;
		if (!s->last.saw_itype ||
		    !fp5_real_down(s->last.itype, s->last.esd)) {
			logf("AUTH stay: finger up itype=0x%x", s->last.itype);
			return 0;
		}
	}
}

static void share_write(const char *msg)
{
	size_t len = strlen(msg);

	if (share_cfd >= 0)
		(void)!send(share_cfd, msg, len, MSG_NOSIGNAL | MSG_DONTWAIT);
}

static void share_open(void)
{
	struct stat st;
	struct sockaddr_un a;
	socklen_t len;
	const char *env = getenv("FP5_QTEE_SHARE");
	int fd;

	if (env && !strcmp(env, "0")) {
		logl("SHARE off (FP5_QTEE_SHARE=0)");
		return;
	}
	/* Only the broker-started session (the unlock watcher's). */
	if (fstat(0, &st) || !S_ISSOCK(st.st_mode)) {
		logl("SHARE off (stdin is not a socket)");
		return;
	}
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		logf("SHARE off (socket: %s)", strerror(errno));
		return;
	}
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	if (strlen(SHARE_NAME) > sizeof(a.sun_path) - 2) {
		logl("SHARE off (name too long)");
		close(fd);
		return;
	}
	memcpy(a.sun_path + 1, SHARE_NAME, strlen(SHARE_NAME));
	len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 +
			  strlen(SHARE_NAME));
	if (bind(fd, (struct sockaddr *)&a, len) || listen(fd, 2)) {
		logf("SHARE off (bind: %s)", strerror(errno));
		close(fd);
		return;
	}
	share_lfd = fd;
	logl("SHARE listen");
}

static void share_drop(void)
{
	share_ep_unwatch();
	if (share_cfd >= 0) {
		close(share_cfd);
		fprintf(stderr, "fp5-qtee: share client gone\n");
	}
	share_cfd = -1;
	share_drop_req = 0;
	memset(&share_in, 0, sizeof(share_in));
}

static void share_accept(void)
{
	struct ucred cr;
	socklen_t l = sizeof(cr);
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	int c = accept4(share_lfd, NULL, NULL, SOCK_CLOEXEC);

	if (c < 0)
		return;
	if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &l) || cr.uid != SHARE_UID) {
		fprintf(stderr, "fp5-qtee: share client refused (uid %d)\n",
			l == sizeof(cr) ? (int)cr.uid : -1);
		close(c);
		return;
	}
	if (share_cfd >= 0) {
		(void)!send(c, "SERVE reject busy\n", 18, MSG_NOSIGNAL | MSG_DONTWAIT);
		close(c);
		return;
	}
	/* A stuck client must not stall the session on a write. */
	setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	share_cfd = c;
	share_drop_req = 0;
	memset(&share_in, 0, sizeof(share_in));
	fprintf(stderr, "fp5-qtee: share client pid %d\n", (int)cr.pid);
	share_write("SERVE ready\nSERVE idle\n");
}

static void share_close(void)
{
	share_drop();
	if (share_lfd >= 0)
		close(share_lfd);
	share_lfd = -1;
}

/*
 * Next command while idle, from the watcher (*from_client 0) or the
 * share client (1). New share clients are accepted here. The watcher's
 * line always goes first. stdin EOF is the watcher's quit.
 */
static int serve_idle_next(int *from_client)
{
	char line[FP5_CMD_LINE];
	char chunk[FP5_CMD_LINE];

	for (;;) {
		struct pollfd p[3];
		int np = 0, il = -1, ic = -1, r;
		int w = memchr(serve_in.buf, '\n', serve_in.n) != NULL;
		int c = share_cfd >= 0 &&
			memchr(share_in.buf, '\n', share_in.n) != NULL;

		switch (fp5_share_pick(w, c)) {
		case 1:
			fp5_cmd_next(&serve_in, line, sizeof(line));
			*from_client = 0;
			return fp5_cmd_parse(line);
		case 2:
			fp5_cmd_next(&share_in, line, sizeof(line));
			*from_client = 1;
			return fp5_cmd_parse(line);
		}
		p[np].fd = 0;
		p[np].events = POLLIN;
		p[np++].revents = 0;
		if (share_lfd >= 0) {
			il = np;
			p[np].fd = share_lfd;
			p[np].events = POLLIN;
			p[np++].revents = 0;
		}
		if (share_cfd >= 0) {
			ic = np;
			p[np].fd = share_cfd;
			p[np].events = POLLIN;
			p[np++].revents = 0;
		}
		r = poll(p, (nfds_t)np, -1);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			*from_client = 0;
			return FP5_CMD_QUIT;
		}
		if (p[0].revents) {
			ssize_t n = read(0, chunk, sizeof(chunk));

			if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
				*from_client = 0;
				return FP5_CMD_QUIT;	/* the watcher went away */
			}
			if (n > 0)
				fp5_cmd_push(&serve_in, chunk, (size_t)n);
		}
		if (ic >= 0 && p[ic].revents) {
			ssize_t n = recv(share_cfd, chunk, sizeof(chunk), MSG_DONTWAIT);

			if (n > 0)
				fp5_cmd_push(&share_in, chunk, (size_t)n);
			else if (n == 0 || (errno != EINTR && errno != EAGAIN &&
					    errno != EWOULDBLOCK))
				share_drop();
		}
		if (il >= 0 && (p[il].revents & POLLIN))
			share_accept();
	}
}

/*
 * One attempt for the share client. stdout is the client while it runs,
 * so every AUTH line (and the learn save after a hit) goes there and the
 * watcher sees nothing. *pending is set when the watcher's auth cut it
 * short; that auth runs next. Returns auth_once's result.
 */
static int share_attempt(struct svc *s, int which, int *pending)
{
	struct sigaction ign, old;
	int saved, a;

	*pending = 0;
	fflush(stdout);
	saved = fcntl(1, F_DUPFD_CLOEXEC, 3);
	if (saved < 0) {
		share_write("SERVE reject unknown\n");
		return 0;
	}
	memset(&ign, 0, sizeof(ign));
	ign.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &ign, &old);
	dup2(share_cfd, 1);
	share_active = 1;
	share_pending_auth = 0;
	share_drop_req = 0;
	share_ep_watch();
	a = SERVE_AUTH_ONCE(s, which);
	boost_press(0);
	logf("SERVE result %d", a);
	if (a >= 0 && !share_drop_req && !serve_quit)
		logl("SERVE idle");
	/* A line the client did not take (gone, or SO_SNDTIMEO) must not
	 * reach the watcher after the switch back: drop it. */
	if (fflush(stdout))
		__fpurge(stdout);
	clearerr(stdout);
	dup2(saved, 1);
	close(saved);
	share_ep_unwatch();
	sigaction(SIGPIPE, &old, NULL);
	share_active = 0;
	*pending = share_pending_auth;
	share_pending_auth = 0;
	fprintf(stderr, "fp5-qtee: shared attempt %d result %d%s\n", which, a,
		*pending ? " (watcher auth next)" : "");
	if (share_drop_req)
		share_drop();
	return a;
}

/*
 * Stay loaded and wait for commands, so a match does not pay for the
 * trustlet load and setup every time. Idle here is a blocking read on
 * stdin: no polling, no sensor commands.
 *
 *   in:  auth | cancel | quit   (EOF is quit)
 *   out: "SERVE ready" once, "SERVE idle" before each wait for a
 *        command, "SERVE result <auth_once rc>" after each auth. A
 *        cancelled auth prints "AUTH <n> cancelled..." and result 3,
 *        also when the finger was already down or had matched. An
 *        auth sent while one runs gets "SERVE reject auth busy"; an
 *        unknown line gets "SERVE reject unknown". cancel while idle
 *        does nothing.
 */
static int serve_loop(struct svc *s)
{
	int n = 0, rc = 0, say_idle = 1, pending_auth = 0;

	irq_fd = open(IRQ_COUNT, O_RDONLY | O_CLOEXEC);
	serve_on = 1;
	irq_ep_open();
	irq_ep_watch_stdin();
	if (SERVE_SET_GROUP(s)) {
		rc = 1;
		goto out;
	}
	share_open();
	logl("SERVE ready");
	while (!serve_quit) {
		int cmd, a, from_client = 0;

		/* "SERVE idle" goes to the watcher only after its own
		 * attempts; a shared attempt changes nothing it knows. */
		if (say_idle)
			logl("SERVE idle");
		say_idle = 0;
		if (pending_auth) {
			/* The watcher's auth that cut a shared attempt short,
			 * with its cancel if one followed (pending_auth 2). */
			if (pending_auth == 2 && !fp5_cmd_unshift(&serve_in, "cancel"))
				fprintf(stderr, "fp5-qtee: pending cancel did not fit\n");
			pending_auth = 0;
			cmd = FP5_CMD_AUTH;
		} else {
			for (;;) {
				cmd = serve_idle_next(&from_client);
				if (from_client) {
					if (cmd == FP5_CMD_AUTH)
						break;
					if (cmd == FP5_CMD_QUIT)
						share_drop();
					else if (cmd == FP5_CMD_UNKNOWN)
						share_write("SERVE reject unknown\n");
					continue;
				}
				if (cmd == FP5_CMD_AUTH || cmd == FP5_CMD_QUIT)
					break;
				if (cmd == FP5_CMD_UNKNOWN)
					logl("SERVE reject unknown");
			}
		}
		if (!from_client && cmd == FP5_CMD_QUIT)
			break;
		if (from_client) {
			a = share_attempt(s, FP5_SHARE_FIRST + ++share_n,
					  &pending_auth);
			if (a < 0) {
				rc = 1;
				break;
			}
			continue;
		}
		say_idle = 1;
		a = SERVE_AUTH_ONCE(s, ++n);
		/* Every exit of an attempt ends the press boost and the
		 * cpu_dma_latency hold, so an idle session never keeps the
		 * CPU out of deep idle. */
		boost_press(0);
		{
			char ex[24];

			snprintf(ex, sizeof(ex), "rc=%d", a);
			tlog(n, "result", ex);
		}
		logf("SERVE result %d", a);
		if (a < 0) {
			rc = 1;
			break;
		}
	}
out:
	share_close();
	serve_on = 0;
	if (irq_fd >= 0)
		close(irq_fd);
	irq_fd = -1;
	return rc;
}

static void free_bufs(struct svc *s)
{
	free(s->req);
	free(s->rsp);
	free(s->req_out);
	free(s->rsp_out);
	s->req = s->rsp = s->req_out = s->rsp_out = NULL;
	if (s->bsg >= 0)
		close(s->bsg);
	s->bsg = -1;
}

static int alloc_bufs(struct svc *s)
{
	s->req = calloc(1, REQ_SZ);
	s->rsp = calloc(1, RSP_SZ);
	s->req_out = calloc(1, REQ_SZ);
	s->rsp_out = calloc(1, RSP_SZ);
	if (!s->req || !s->rsp || !s->req_out || !s->rsp_out)
		return -1;
	s->bsg = open("/dev/bsg/0:0:0:49476", O_RDWR);
	if (s->bsg < 0)
		logf("bsg open: %s", strerror(errno));
	return 0;
}

/*
 * bench: no finger, no enroll, no storage writes. AUTH_ARM, detect
 * mode, then rounds of idle captures to time a CAP and see what one
 * call does: A is the HAL's three calls (count 1, frame 0..2), B is one
 * call with count 3. Each call logs tee ms, the qsee log bytes it wrote
 * and how many "avgv" lines were in them. FP5_QTEE_BENCH_FLAG picks the
 * capture flag (default factory 0xE0000240, which does not wait for a
 * finger), FP5_QTEE_BENCH_ROUNDS the rounds.
 */
static int bench_cap(struct svc *s, const char *tag, uint32_t count,
		     uint32_t frame, uint32_t flag)
{
	long long tee0 = cmd_tee_us, all0 = cmd_all_us;
	size_t nav;
	char ex[128];

	fp5_capture_fill_n(s->req + FP5_PAY_OFF, 3, count, frame, flag);
	if (send_cmd(s, fp5_op_capture(), 0x24, NULL, tag))
		return -1;
	nav = qsee_delta ? fp5_count_needle(qsee_delta, qsee_delta_len,
					    "avgv") : 0;
	snprintf(ex, sizeof(ex),
		 "%s count=%u frame=%u rc=%d tee_us=%lld all_us=%lld qbytes=%zu avgv_lines=%zu avgv=%u",
		 tag, count, frame, (int)s->last_rc, cmd_tee_us - tee0,
		 cmd_all_us - all0, qsee_delta_len, nav, s->last.avgv);
	tlog(0, "bench", ex);
	return 0;
}

static int bench_mode(struct svc *s)
{
	uint8_t hat[0x4a];
	uint32_t mode = fp5_wmode_detect();
	uint32_t flag = (uint32_t)env_long("FP5_QTEE_BENCH_FLAG",
					   (long)0xE0000240L, 0, 0xffffffffL);
	int rounds = (int)env_long("FP5_QTEE_BENCH_ROUNDS", 5, 1, 50);
	int r, fi;

	fp5_hat_auth(hat);
	if (send_cmd(s, fp5_op_auth(), fp5_auth_plen(), hat, "AUTH_ARM"))
		return -1;
	if (send_cmd(s, fp5_op_wmode(), 4, &mode, "WMODE_DETECT"))
		return -1;
	for (r = 0; r < rounds; r++) {
		long long a0 = cmd_all_us;
		char ex[64];

		boost_press(1);
		for (fi = 0; fi < 3; fi++)
			if (bench_cap(s, "A", 1, (uint32_t)fi, flag))
				return -1;
		boost_press(0);
		snprintf(ex, sizeof(ex), "A round=%d all_us=%lld", r,
			 cmd_all_us - a0);
		tlog(0, "bench-sum", ex);
		a0 = cmd_all_us;
		boost_press(1);
		if (bench_cap(s, "B", 3, 0, flag))
			return -1;
		boost_press(0);
		snprintf(ex, sizeof(ex), "B round=%d all_us=%lld", r,
			 cmd_all_us - a0);
		tlog(0, "bench-sum", ex);
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "enroll";
	const char *dir = fp5_fw_dir(argc > 2 ? argv[2] : NULL);
	struct svc s;
	int rc, i;
	uint32_t rm_fid = 0;
	int rm_last = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	tune_init();
	boost_init();
	{
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = sigusr1_nop;
		sigaction(SIGUSR1, &sa, NULL);
		if (FP5_LEARN)
			term_setup();
	}
	if (!strcmp(mode, "list")) {
		persist_ro = 1;
	} else if (!strcmp(mode, "remove")) {
		int g = fp5_remove_args(argc > 3 ? argc - 3 : 0, argv + 3,
					&rm_fid);

		for (i = 3; i < argc; i++)
			if (!strcmp(argv[i], "--allow-last"))
				rm_last = 1;
		if (g != FP5_RM_OK) {
			logf("remove: %s", fp5_remove_reason(g));
			logl("usage: fp5-qtee-session remove <fw-dir> <fid> --yes-really [--allow-last]");
			return 1;
		}
	}
	memset(&s, 0, sizeof(s));
	s.tee.fd = -1;
	s.bsg = -1;
	pthread_mutex_init(&s.mu, NULL);
	if (mount_persist() || sensor_on())
		return 1;
	if (fp5_tee_open(&s.tee, "/dev/tee0")) {
		logf("open /dev/tee0: %s", strerror(errno));
		return 1;
	}
	if (alloc_bufs(&s)) {
		logl("out of memory for session buffers");
		free_bufs(&s);
		fp5_tee_close(&s.tee);
		return 1;
	}
	if (pthread_create(&s.thr, NULL, supp_main, &s)) {
		logl("supp thread failed");
		free_bufs(&s);
		fp5_tee_close(&s.tee);
		return 1;
	}
	/* The watch thread reads /dev/qsee_log every 30 ms for a debug
	 * file. A serve session can idle for hours, so it goes without. */
	if (FP5_QSEE_WATCH && strcmp(mode, "serve"))
		watch_on = pthread_create(&watch_thr, NULL, qsee_watch_main, NULL) == 0;
	while (!s.ready)
		usleep(1000);
	usleep(20 * 1000);
	qz = fp5_quiesce_create();
	if (!qz)
		logl("quiesce: out of memory, RPMB not gated");
	else if (fp5_qz_bus_start(qz, qz_log, &qbus))
		qbus = NULL;
	if (open_and_load(&s, dir)) {
		rc = 1;
		goto done;
	}
	if (setup_ta(&s, 1)) {
		rc = 1;
		goto done;
	}
	if (!strcmp(mode, "init")) {
		rc = 0;
	} else if (!strcmp(mode, "reopen")) {
		/* setup_ta already read the segment into a new TA.
		 * argv[3] is the group path. Empty matches a save that
		 * stored /ff_template_0_0.bin via "%s/%s" with no base.
		 */
		const char *path = argc > 3 ? argv[3] : group_path();

		logf("reopen path '%s'", path);
		rc = set_group(&s, path) ? 1 : 0;
	} else if (!strcmp(mode, "begin")) {
		rc = open_enroll(&s);
		if (rc == 0 && s.last_rc != 0)
			rc = 2;
	} else if (!strcmp(mode, "probe") || !strcmp(mode, "probe-mem") ||
		   !strcmp(mode, "probe-obj") || !strcmp(mode, "probe-off")) {
		if (!strcmp(mode, "probe-mem"))
			s.cap_try = 1;
		else if (!strcmp(mode, "probe-obj"))
			s.cap_try = 2;
		else if (!strcmp(mode, "probe-off"))
			s.cap_try = 3;
		rc = open_enroll(&s);
		if (rc == 0)
			rc = probe_capture(&s);
	} else if (!strcmp(mode, "bench")) {
		rc = bench_mode(&s) ? 1 : 0;
	} else if (!strcmp(mode, "report-empty")) {
		/* No finger. One REPORT after enroll-open. Optional plen
		 * in argv[3] (default 0x2e0) to see which size kills the app.
		 */
		uint32_t plen = 0x2e0;

		if (argc > 3)
			plen = (uint32_t)strtoul(argv[3], NULL, 0);
		rc = open_enroll(&s);
		if (rc == 0 && s.last_rc != 0)
			rc = 2;
		if (rc == 0) {
			uint32_t w4 = 0, wc = 0, w30 = 0, w34 = 0;

			arm_report(&s, 5);
			memcpy(&w4, s.req + FP5_PAY_OFF + 4, 4);
			memcpy(&wc, s.req + FP5_PAY_OFF + 0xc, 4);
			memcpy(&w30, s.req + FP5_PAY_OFF + 0x30, 4);
			memcpy(&w34, s.req + FP5_PAY_OFF + 0x34, 4);
			logf("REPORT_EMPTY plen=0x%x pay+4=0x%x +0xc=0x%x +0x30=0x%x +0x34=0x%x",
			     plen, w4, wc, w30, w34);
			rc = send_cmd(&s, fp5_op_report(), plen, NULL, "REPORT_EMPTY");
			if (rc)
				rc = 2;
		}
	} else if (!strcmp(mode, "enroll")) {
		rc = enroll_finger(&s);
	} else if (!strcmp(mode, "arm1")) {
		/*
		 * No finger and no capture. Match was arming mode 9, which
		 * returns 0 after an SPI poke and leaves the pin quiet.
		 * Mode 1 is the chip wait-touch the Android event thread sends
		 * (the trustlet then logs FDT_DOWN_DETECT). Watch the GPIO
		 * for a short window, query once, and leave.
		 */
		unsigned irq0 = read_irq();
		unsigned irq = irq0;
		unsigned edges = 0;
		uint32_t wmode = fp5_wmode_touch();
		int ms;
		uint8_t z[4] = { 0 };

		if (set_group(&s, group_path())) {
			rc = 1;
			goto done;
		}
		logf("ARM1 before irq=%u mode=%u", irq0, wmode);
		if (send_cmd(&s, fp5_op_wmode(), 4, &wmode, "WMODE_TOUCH")) {
			rc = 1;
		} else {
			for (ms = 0; ms < 2500; ms += 20) {
				unsigned now = read_irq();

				if (now != irq) {
					edges++;
					logf("ARM1 edge irq=%u was=%u", now, irq);
					irq = now;
				}
				usleep(20 * 1000);
			}
			logf("ARM1 watch irq=%u delta=%u edges=%u", irq,
			     irq - irq0, edges);
			if (send_cmd(&s, fp5_op_query(), 4, z, "QEV_ARM1"))
				rc = 1;
			else {
				logf("ARM1 alive itype=0x%x esd=%d rc=%d edges=%u",
				     s.last.itype, s.last.esd, (int)s.last_rc,
				     edges);
				rc = 0;
			}
		}
	} else if (!strcmp(mode, "autharm")) {
		uint8_t hat[0x4a];

		fp5_hat_auth(hat);
		if (set_group(&s, group_path())) {
			rc = 1;
			goto done;
		}
		logf("AUTHARM plen=0x%x", fp5_auth_plen());
		if (send_cmd(&s, fp5_op_auth(), fp5_auth_plen(), hat, "AUTH_ARM"))
			rc = 1;
		else {
			logf("AUTHARM rc=%d", (int)s.last_rc);
			rc = s.last_rc == 0 ? 0 : 2;
		}
	} else if (!strcmp(mode, "auth")) {
		int a, b;

		if (set_group(&s, group_path())) {
			rc = 1;
			goto done;
		}
		a = auth_once(&s, 1);
		b = auth_once(&s, 2);
		logf("auth pair %d %d", a, b);
		rc = (a == 0 && b == 0) ? 0 : 2;
	} else if (!strcmp(mode, "unlock")) {
		/* One process for the Phosh lock screen. Setup and
		 * calibration run once. No finger arms again here. An
		 * all-zero miss stays: wait until the finger is up, then
		 * match the next press. A hit, or a miss with a nonzero
		 * score, ends it. The watcher starts the next process.
		 */
		int a = FP5_ATT_NONE, n = 0;

		irq_ep_open();
		if (set_group(&s, group_path())) {
			rc = 1;
			goto done;
		}
		for (;;) {
			if (a == FP5_ATT_AGAIN) {
				logl("AUTH stay: all-zero miss");
				if (wait_until_lift(&s)) {
					rc = 1;
					goto done;
				}
			}
			a = auth_once(&s, ++n);
			if (a != FP5_ATT_NONE && a != FP5_ATT_AGAIN)
				break;
		}
		logf("unlock once %d", a);
		rc = a == 0 ? 0 : (a < 0 ? 1 : 2);
	} else if (!strcmp(mode, "serve")) {
		rc = serve_loop(&s);
	} else if (!strcmp(mode, "list")) {
		rc = list_mode(&s);
	} else if (!strcmp(mode, "remove")) {
		rc = remove_mode(&s, rm_fid, rm_last);
	} else {
		logf("unknown mode %s", mode);
		rc = 1;
	}
done:
	/* Drop the inhibitor before FREE_SPI so exit cannot hold suspend,
	 * and so that last command is not stuck behind the gate. */
	if (qbus) {
		fp5_qz_bus_stop(qbus);
		qbus = NULL;
	} else if (qz) {
		fp5_quiesce_shutdown(qz);
	}
	/*
	 * Hand the SPI bus back before the session goes, as Marcus
	 * Ramberg's driver does on close: the TA can outlive us, and the
	 * next session's INIT_SPI would otherwise see -5.
	 */
	if (spi_held && !send_cmd(&s, fp5_op_free_spi(), 0, NULL, "FREE_SPI_EXIT"))
		spi_held = 0;
	s.stop = 1;
	watch_stop = 1;
	fp5_tee_close(&s.tee);
	pthread_kill(s.thr, SIGUSR1);
	pthread_join(s.thr, NULL);
	if (watch_on)
		pthread_join(watch_thr, NULL);
	for (i = 0; i < s.nls; i++)
		fp5_tee_shm_free(&s.ls[i].shm);
	free(qsee_buf);
	free(qsee_delta);
	qsee_buf = NULL;
	qsee_delta = NULL;
	free_bufs(&s);
	fp5_quiesce_destroy(qz);
	qz = NULL;
	logf("session_exit:%d", rc);
	return rc == 0 ? 0 : 1;
}
