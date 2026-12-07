#define _GNU_SOURCE

#include "fp5_quiesce_bus.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define DBUS_METHOD_CALL 1
#define DBUS_METHOD_RETURN 2
#define DBUS_ERROR 3
#define DBUS_SIGNAL 4

#define F_PATH 1
#define F_INTERFACE 2
#define F_MEMBER 3
#define F_ERROR_NAME 4
#define F_REPLY_SERIAL 5
#define F_DESTINATION 6
#define F_SIGNATURE 8
#define F_UNIX_FDS 9

struct fp5_qz_bus {
	struct fp5_quiesce *q;
	void (*log)(const char *line);
	pthread_t thr;
	pthread_mutex_t mu;
	pthread_cond_t cv;
	int ready;		/* 0 pending, 1 held, -1 failed */
	int stop;
	int wake;
	int inhibit_fd;
};

struct conn {
	int fd;
	uint8_t buf[16384];
	size_t len;
	int fds[16];
	int nfds;
	uint32_t serial;
};

struct dmsg {
	uint8_t type;
	uint32_t serial;
	uint32_t reply_serial;
	uint32_t unix_fds;
	char member[80];
	char error[160];
	char signature[40];
	char body_str[256];
	uint32_t u32;
	int have_u32;
	int fds[8];
	int nfds;
};

struct bld {
	uint8_t d[2048];
	size_t n;
};

/* Truncating copy. Log lines are bounded on purpose. */
static void copy_cap(char *dst, size_t n, const char *src)
{
	size_t i = 0;

	if (!n)
		return;
	while (src[i] && i + 1 < n) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static void why_pref(char *why, size_t n, const char *pref, const char *rest)
{
	size_t i = 0, j = 0;

	if (!n)
		return;
	while (pref[i] && i + 1 < n) {
		why[i] = pref[i];
		i++;
	}
	while (rest[j] && i + 1 < n)
		why[i++] = rest[j++];
	why[i] = '\0';
}

static void blog(struct fp5_qz_bus *b, const char *fmt, ...)
{
	char line[512];
	va_list ap;

	if (!b->log)
		return;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	b->log(line);
}

static void mark_ready(struct fp5_qz_bus *b, int ready)
{
	pthread_mutex_lock(&b->mu);
	b->ready = ready;
	pthread_cond_broadcast(&b->cv);
	pthread_mutex_unlock(&b->mu);
}

static int bput(struct bld *b, const void *p, size_t n)
{
	if (b->n + n > sizeof(b->d))
		return -1;
	memcpy(b->d + b->n, p, n);
	b->n += n;
	return 0;
}

static int balign(struct bld *b, size_t a)
{
	uint8_t z = 0;

	while (b->n & (a - 1)) {
		if (bput(b, &z, 1))
			return -1;
	}
	return 0;
}

static int b_u32(struct bld *b, uint32_t v)
{
	if (balign(b, 4))
		return -1;
	return bput(b, &v, 4);
}

static int b_str(struct bld *b, const char *s)
{
	uint32_t n = (uint32_t)strlen(s);
	uint8_t z = 0;

	if (b_u32(b, n) || bput(b, s, n) || bput(b, &z, 1))
		return -1;
	return 0;
}

static int b_sig(struct bld *b, const char *s)
{
	uint8_t n = (uint8_t)strlen(s);
	uint8_t z = 0;

	if (n != strlen(s))
		return -1;
	if (bput(b, &n, 1) || bput(b, s, n) || bput(b, &z, 1))
		return -1;
	return 0;
}

static int b_field_str(struct bld *b, uint8_t code, const char *s)
{
	uint8_t sig[3] = { 1, 's', 0 };

	if (code == F_PATH)
		sig[1] = 'o';
	if (balign(b, 8) || bput(b, &code, 1) || bput(b, sig, 3) || b_str(b, s))
		return -1;
	return 0;
}

static int b_field_sig(struct bld *b, const char *sig)
{
	uint8_t code = F_SIGNATURE;
	uint8_t vs[3] = { 1, 'g', 0 };

	if (balign(b, 8) || bput(b, &code, 1) || bput(b, vs, 3) || b_sig(b, sig))
		return -1;
	return 0;
}

/* Header fields, then body. Returns the serial used. */
static int dbus_send(struct conn *c, uint8_t type, const char *dest,
		     const char *path, const char *iface, const char *member,
		     const char *sig, const char *const *strs, int nstr)
{
	struct bld fields, body, msg;
	uint8_t fixed[16];
	uint32_t flen, blen, serial;
	int i;

	memset(&fields, 0, sizeof(fields));
	memset(&body, 0, sizeof(body));
	memset(&msg, 0, sizeof(msg));
	if (path && b_field_str(&fields, F_PATH, path))
		return -1;
	if (dest && b_field_str(&fields, F_DESTINATION, dest))
		return -1;
	if (iface && b_field_str(&fields, F_INTERFACE, iface))
		return -1;
	if (member && b_field_str(&fields, F_MEMBER, member))
		return -1;
	if (sig && *sig && b_field_sig(&fields, sig))
		return -1;
	for (i = 0; i < nstr; i++) {
		if (b_str(&body, strs[i]))
			return -1;
	}
	flen = (uint32_t)fields.n;
	blen = (uint32_t)body.n;
	serial = ++c->serial;
	fixed[0] = 'l';
	fixed[1] = type;
	fixed[2] = 0;
	fixed[3] = 1;
	memcpy(fixed + 4, &blen, 4);
	memcpy(fixed + 8, &serial, 4);
	memcpy(fixed + 12, &flen, 4);
	if (bput(&msg, fixed, 16) || bput(&msg, fields.d, fields.n))
		return -1;
	if (balign(&msg, 8))
		return -1;
	if (body.n && bput(&msg, body.d, body.n))
		return -1;
	if (write(c->fd, msg.d, msg.n) != (ssize_t)msg.n)
		return -1;
	return (int)serial;
}

static int rd_align(const uint8_t *buf, size_t len, size_t *pos, size_t a)
{
	size_t n = (*pos + (a - 1)) & ~(a - 1);

	if (n > len)
		return -1;
	*pos = n;
	return 0;
}

static int rd_u32(const uint8_t *buf, size_t len, size_t *pos, uint32_t *out)
{
	if (rd_align(buf, len, pos, 4) || *pos + 4 > len)
		return -1;
	memcpy(out, buf + *pos, 4);
	*pos += 4;
	return 0;
}

static int rd_str_full(const uint8_t *buf, size_t len, size_t *pos,
		       char *out, size_t cap)
{
	uint32_t n, copy;

	if (rd_u32(buf, len, pos, &n) || *pos + n + 1 > len)
		return -1;
	copy = n;
	if (copy >= cap)
		copy = (uint32_t)cap - 1;
	if (out) {
		memcpy(out, buf + *pos, copy);
		out[copy] = '\0';
	}
	*pos += (size_t)n + 1;
	return 0;
}

static void drop_fds(struct dmsg *m)
{
	int i;

	for (i = 0; i < m->nfds; i++) {
		if (m->fds[i] >= 0)
			close(m->fds[i]);
	}
	m->nfds = 0;
}

static int parse_one(struct conn *c, struct dmsg *m)
{
	size_t pos, end, body_at, blen, flen;
	uint32_t body_len, fields_len;
	const uint8_t *b;

	if (c->len < 16)
		return 0;
	b = c->buf;
	if (b[0] != 'l' || b[3] != 1)
		return -1;
	memcpy(&body_len, b + 4, 4);
	memcpy(&fields_len, b + 12, 4);
	blen = body_len;
	flen = fields_len;
	body_at = (16 + flen + 7) & ~(size_t)7;
	if (body_at + blen > sizeof(c->buf))
		return -1;
	if (c->len < body_at + blen)
		return 0;
	memset(m, 0, sizeof(*m));
	m->type = b[1];
	memcpy(&m->serial, b + 8, 4);
	pos = 16;
	end = 16 + flen;
	while (pos < end) {
		size_t aligned = (pos + 7) & ~(size_t)7;
		uint8_t code, slen;
		char sig[8];

		if (aligned >= end)
			break;
		pos = aligned;
		if (pos + 2 > end)
			return -1;
		code = b[pos++];
		slen = b[pos++];
		if (pos + slen + 1 > end || slen >= sizeof(sig))
			return -1;
		memcpy(sig, b + pos, slen);
		sig[slen] = '\0';
		pos += (size_t)slen + 1;
		if (sig[0] == 's' || sig[0] == 'o') {
			char tmp[160];

			if (rd_str_full(b, end, &pos, tmp, sizeof(tmp)))
				return -1;
			if (code == F_MEMBER)
				copy_cap(m->member, sizeof(m->member), tmp);
			else if (code == F_ERROR_NAME)
				copy_cap(m->error, sizeof(m->error), tmp);
			else if (code == F_SIGNATURE)
				copy_cap(m->signature, sizeof(m->signature), tmp);
		} else if (sig[0] == 'g') {
			if (pos >= end)
				return -1;
			slen = b[pos++];
			if (pos + slen + 1 > end)
				return -1;
			if (code == F_SIGNATURE && slen < sizeof(m->signature)) {
				memcpy(m->signature, b + pos, slen);
				m->signature[slen] = '\0';
			}
			pos += (size_t)slen + 1;
		} else if (sig[0] == 'u') {
			uint32_t v;

			if (rd_u32(b, end, &pos, &v))
				return -1;
			if (code == F_REPLY_SERIAL)
				m->reply_serial = v;
			else if (code == F_UNIX_FDS)
				m->unix_fds = v;
		} else {
			return -1;
		}
	}
	pos = body_at;
	end = body_at + blen;
	if (m->signature[0] == 'b' || m->signature[0] == 'h') {
		if (rd_u32(b, end, &pos, &m->u32))
			return -1;
		m->have_u32 = 1;
	} else if (m->signature[0] == 's' && !m->signature[1]) {
		if (rd_str_full(b, end, &pos, m->body_str, sizeof(m->body_str)))
			return -1;
	}
	if (m->unix_fds) {
		uint32_t i;

		if (m->unix_fds > c->nfds || m->unix_fds > 8)
			return -1;
		for (i = 0; i < m->unix_fds; i++)
			m->fds[i] = c->fds[i];
		m->nfds = (int)m->unix_fds;
		memmove(c->fds, c->fds + m->unix_fds,
			(size_t)(c->nfds - (int)m->unix_fds) * sizeof(c->fds[0]));
		c->nfds -= (int)m->unix_fds;
	}
	{
		size_t rest = c->len - (body_at + blen);

		memmove(c->buf, c->buf + body_at + blen, rest);
		c->len = rest;
	}
	return 1;
}

static int recv_more(struct conn *c)
{
	struct cmsghdr *cm;
	/* Room for SCM_RIGHTS plus a credential blob, so a fd is not truncated. */
	char cbuf[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof(int) * 8)];
	struct iovec iov;
	struct msghdr msg;
	ssize_t n;

	if (c->len >= sizeof(c->buf))
		return -1;
	iov.iov_base = c->buf + c->len;
	iov.iov_len = sizeof(c->buf) - c->len;
	memset(&msg, 0, sizeof(msg));
	memset(cbuf, 0, sizeof(cbuf));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf;
	msg.msg_controllen = sizeof(cbuf);
	n = recvmsg(c->fd, &msg, MSG_CMSG_CLOEXEC);
	if (n <= 0)
		return -1;
	if (msg.msg_flags & MSG_CTRUNC)
		return -1;
	c->len += (size_t)n;
	for (cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
		int *fds;
		size_t i, count;

		if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS)
			continue;
		if (cm->cmsg_len < CMSG_LEN(sizeof(int)))
			continue;
		fds = (int *)CMSG_DATA(cm);
		count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (i = 0; i < count; i++) {
			if (c->nfds >= (int)(sizeof(c->fds) / sizeof(c->fds[0]))) {
				close(fds[i]);
				continue;
			}
			c->fds[c->nfds++] = fds[i];
		}
	}
	return 0;
}

static int next_msg(struct conn *c, struct dmsg *m)
{
	for (;;) {
		int got = parse_one(c, m);

		if (got == 1)
			return 0;
		if (got < 0)
			return -1;
		if (recv_more(c))
			return -1;
	}
}

static int wait_reply(struct conn *c, uint32_t serial, struct dmsg *out)
{
	for (;;) {
		struct dmsg m;

		if (next_msg(c, &m))
			return -1;
		if (m.type == DBUS_SIGNAL) {
			drop_fds(&m);
			continue;
		}
		if ((m.type == DBUS_METHOD_RETURN || m.type == DBUS_ERROR) &&
		    m.reply_serial == serial) {
			*out = m;
			return 0;
		}
		drop_fds(&m);
	}
}

static int send_all(int fd, const char *s)
{
	size_t n = strlen(s);

	return write(fd, s, n) == (ssize_t)n ? 0 : -1;
}

static int read_line(int fd, char *buf, size_t cap)
{
	size_t n = 0;

	while (n + 1 < cap) {
		char c;
		ssize_t r = recv(fd, &c, 1, 0);

		if (r <= 0)
			return -1;
		if (c == '\n') {
			if (n && buf[n - 1] == '\r')
				n--;
			buf[n] = '\0';
			return 0;
		}
		buf[n++] = c;
	}
	return -1;
}

static int send_cred0(int fd)
{
	struct ucred cred;
	struct iovec iov;
	struct msghdr msg;
	char nul = 0;
	char cbuf[CMSG_SPACE(sizeof(cred))];
	struct cmsghdr *cm;
	int on = 1;

	memset(&cred, 0, sizeof(cred));
	cred.pid = getpid();
	cred.uid = getuid();
	cred.gid = getgid();
	memset(&msg, 0, sizeof(msg));
	memset(cbuf, 0, sizeof(cbuf));
	iov.iov_base = &nul;
	iov.iov_len = 1;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf;
	msg.msg_controllen = sizeof(cbuf);
	cm = CMSG_FIRSTHDR(&msg);
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type = SCM_CREDENTIALS;
	cm->cmsg_len = CMSG_LEN(sizeof(cred));
	memcpy(CMSG_DATA(cm), &cred, sizeof(cred));
	setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on));
	if (sendmsg(fd, &msg, 0) != 1)
		return -1;
	/* Later reads carry inhibitor fds. Leaving SO_PASSCRED on attaches a
	 * credential cmsg to every recv and can truncate SCM_RIGHTS. */
	on = 0;
	setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on));
	return 0;
}

static int copy_token(const char *s, char *out, size_t cap)
{
	size_t i = 0;

	while (s[i] && s[i] != ',') {
		if (i + 1 >= cap)
			return -1;
		out[i] = s[i];
		i++;
	}
	out[i] = '\0';
	return i ? 0 : -1;
}

static int dial_unix(const char *addr)
{
	struct sockaddr_un un;
	const char *p;
	char token[sizeof(un.sun_path)];
	int fd, rc;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&un, 0, sizeof(un));
	un.sun_family = AF_UNIX;
	p = strstr(addr, "path=");
	if (p) {
		if (copy_token(p + 5, token, sizeof(token))) {
			close(fd);
			return -1;
		}
		memcpy(un.sun_path, token, strlen(token) + 1);
		rc = connect(fd, (struct sockaddr *)&un, sizeof(un));
	} else if ((p = strstr(addr, "abstract=")) != NULL) {
		socklen_t len;

		if (copy_token(p + 9, token, sizeof(un.sun_path) - 1)) {
			close(fd);
			return -1;
		}
		memcpy(un.sun_path + 1, token, strlen(token));
		len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 +
				  strlen(token));
		rc = connect(fd, (struct sockaddr *)&un, len);
	} else {
		close(fd);
		return -1;
	}
	if (rc) {
		close(fd);
		return -1;
	}
	return fd;
}

static int dial(char *why, size_t why_len)
{
	const char *env = getenv("DBUS_SYSTEM_BUS_ADDRESS");
	int fd;

	if (env && *env) {
		if (strncmp(env, "unix:", 5)) {
			snprintf(why, why_len, "bus address is not unix");
			return -1;
		}
		fd = dial_unix(env);
		if (fd < 0)
			snprintf(why, why_len, "connect %s: %s", env, strerror(errno));
		return fd;
	}
	fd = dial_unix("unix:path=/run/dbus/system_bus_socket");
	if (fd < 0)
		fd = dial_unix("unix:path=/var/run/dbus/system_bus_socket");
	if (fd < 0)
		snprintf(why, why_len, "no system bus socket");
	return fd;
}

static int handshake(struct conn *c, char *why, size_t why_len)
{
	char uid[32], hex[80], line[256], cmd[128];
	size_t i;
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };

	setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (send_cred0(c->fd)) {
		snprintf(why, why_len, "credentials: %s", strerror(errno));
		return -1;
	}
	snprintf(uid, sizeof(uid), "%u", (unsigned)getuid());
	hex[0] = '\0';
	for (i = 0; uid[i] && i * 2 + 2 < sizeof(hex); i++)
		sprintf(hex + i * 2, "%02x", (unsigned char)uid[i]);
	snprintf(cmd, sizeof(cmd), "AUTH EXTERNAL %s\r\n", hex);
	if (send_all(c->fd, cmd) || read_line(c->fd, line, sizeof(line))) {
		snprintf(why, why_len, "auth: %s", strerror(errno));
		return -1;
	}
	if (strncmp(line, "OK", 2)) {
		why_pref(why, why_len, "auth: ", line);
		return -1;
	}
	if (send_all(c->fd, "NEGOTIATE_UNIX_FD\r\n") ||
	    read_line(c->fd, line, sizeof(line))) {
		snprintf(why, why_len, "unix fd: %s", strerror(errno));
		return -1;
	}
	if (strncmp(line, "AGREE_UNIX_FD", 13)) {
		why_pref(why, why_len, "unix fd: ", line);
		return -1;
	}
	if (send_all(c->fd, "BEGIN\r\n")) {
		snprintf(why, why_len, "begin: %s", strerror(errno));
		return -1;
	}
	return 0;
}

static int method(struct conn *c, const char *dest, const char *path,
		  const char *iface, const char *member, const char *sig,
		  const char *const *strs, int nstr, struct dmsg *reply,
		  char *why, size_t why_len)
{
	int serial;

	serial = dbus_send(c, DBUS_METHOD_CALL, dest, path, iface, member, sig,
			   strs, nstr);
	if (serial < 0) {
		snprintf(why, why_len, "%s send failed", member);
		return -1;
	}
	if (wait_reply(c, (uint32_t)serial, reply)) {
		snprintf(why, why_len, "%s: no reply", member);
		return -1;
	}
	if (reply->type == DBUS_ERROR) {
		why_pref(why, why_len, member, ": ");
		why_pref(why + strlen(why), why_len - strlen(why),
			 reply->error[0] ? reply->error : "error",
			 reply->body_str[0] ? " " : "");
		if (reply->body_str[0] && strlen(why) + 1 < why_len)
			why_pref(why + strlen(why), why_len - strlen(why),
				 reply->body_str, "");
		drop_fds(reply);
		return -1;
	}
	return 0;
}

static int take_inhibit(struct conn *c, int *fd, char *why, size_t why_len)
{
	static const char *args[] = {
		"sleep", "fp5-qtee", "flush RPMB before suspend", "delay"
	};
	struct dmsg reply;
	uint32_t idx;

	*fd = -1;
	if (method(c, "org.freedesktop.login1", "/org/freedesktop/login1",
		   "org.freedesktop.login1.Manager", "Inhibit", "ssss",
		   args, 4, &reply, why, why_len))
		return -1;
	idx = reply.u32;
	if (!reply.have_u32 || reply.signature[0] != 'h' ||
	    idx >= (uint32_t)reply.nfds) {
		snprintf(why, why_len, "Inhibit: no fd");
		drop_fds(&reply);
		return -1;
	}
	*fd = reply.fds[idx];
	reply.fds[idx] = -1;
	drop_fds(&reply);
	return 0;
}

static int stopped(struct fp5_qz_bus *b)
{
	int s;

	pthread_mutex_lock(&b->mu);
	s = b->stop;
	pthread_mutex_unlock(&b->mu);
	return s;
}

static void on_sleep(struct fp5_qz_bus *b)
{
	struct fp5_qz_report rep;
	unsigned ms = fp5_quiesce_timeout_ms();

	blog(b, "quiesce: PrepareForSleep true, waiting up to %u ms", ms);
	fp5_quiesce_drain(b->q, ms, &rep);
	if (rep.aborted) {
		blog(b, "quiesce: drain aborted");
	} else {
		fp5_quiesce_fsync_gp(b->q, &rep);
		if (rep.timed_out)
			blog(b, "quiesce: TIMEOUT after %ld ms still_invoke=%u still_listen=%u listen_during=%u gp_fsync=%u gp_errors=%u; releasing inhibitor",
			     rep.waited_ms, rep.still_invoke, rep.still_listen,
			     rep.listen_during, rep.gp_fsynced, rep.gp_errors);
		else
			blog(b, "quiesce: drained in %ld ms invoke=%u listen=%u listen_during=%u gp_fsync=%u gp_errors=%u",
			     rep.waited_ms, rep.invoke_at_start, rep.listen_at_start,
			     rep.listen_during, rep.gp_fsynced, rep.gp_errors);
	}
	if (b->inhibit_fd >= 0) {
		close(b->inhibit_fd);
		b->inhibit_fd = -1;
		blog(b, "quiesce: inhibitor released");
	}
}

static void on_resume(struct fp5_qz_bus *b, struct conn *c)
{
	char why[160];
	int fd = -1;
	unsigned n;

	/* Re-arm the delay before queued commands run, so a second
	 * suspend still waits for the RPMB and GP writes they do. */
	if (!stopped(b) && take_inhibit(c, &fd, why, sizeof(why)) == 0) {
		if (b->inhibit_fd >= 0)
			close(b->inhibit_fd);
		b->inhibit_fd = fd;
		blog(b, "quiesce: inhibitor re-armed");
	} else if (!stopped(b)) {
		blog(b, "quiesce: inhibitor re-arm failed (%s); opening the gate anyway",
		     why);
	}
	n = fp5_quiesce_resume(b->q);
	blog(b, "quiesce: resume, queued=%u", n);
}

static void fail_start(struct fp5_qz_bus *b, const char *why)
{
	blog(b, "quiesce: logind unavailable (%s), RPMB not gated", why);
	mark_ready(b, -1);
}

static void *bus_main(void *arg)
{
	struct fp5_qz_bus *b = arg;
	struct conn c;
	struct dmsg hello;
	char why[200];
	const char *match =
		"type='signal',sender='org.freedesktop.login1',"
		"path='/org/freedesktop/login1',"
		"interface='org.freedesktop.login1.Manager',"
		"member='PrepareForSleep'";
	const char *margs[1];
	int fd;

	memset(&c, 0, sizeof(c));
	c.fd = -1;
	why[0] = '\0';
	fd = dial(why, sizeof(why));
	if (fd < 0) {
		fail_start(b, why[0] ? why : "connect");
		return NULL;
	}
	c.fd = fd;
	if (handshake(&c, why, sizeof(why))) {
		close(fd);
		fail_start(b, why);
		return NULL;
	}
	if (method(&c, "org.freedesktop.DBus", "/org/freedesktop/DBus",
		   "org.freedesktop.DBus", "Hello", NULL, NULL, 0, &hello,
		   why, sizeof(why))) {
		close(fd);
		fail_start(b, why);
		return NULL;
	}
	drop_fds(&hello);
	margs[0] = match;
	if (method(&c, "org.freedesktop.DBus", "/org/freedesktop/DBus",
		   "org.freedesktop.DBus", "AddMatch", "s", margs, 1, &hello,
		   why, sizeof(why))) {
		close(fd);
		fail_start(b, why);
		return NULL;
	}
	drop_fds(&hello);
	if (take_inhibit(&c, &b->inhibit_fd, why, sizeof(why))) {
		close(fd);
		fail_start(b, why);
		return NULL;
	}
	blog(b, "quiesce: inhibitor held (delay sleep, timeout %u ms)",
	     fp5_quiesce_timeout_ms());
	mark_ready(b, 1);

	while (!stopped(b)) {
		struct pollfd p[2];
		struct dmsg m;
		int got, r;

		/* A previous recv may already hold the next message. */
		got = parse_one(&c, &m);
		if (got < 0) {
			blog(b, "quiesce: logind connection lost; opening the gate");
			fp5_quiesce_resume(b->q);
			break;
		}
		if (got == 1) {
			if (m.type == DBUS_SIGNAL &&
			    !strcmp(m.member, "PrepareForSleep") && m.have_u32) {
				int sleeping = m.u32 != 0;

				drop_fds(&m);
				if (sleeping)
					on_sleep(b);
				else
					on_resume(b, &c);
			} else {
				drop_fds(&m);
			}
			continue;
		}
		p[0].fd = c.fd;
		p[0].events = POLLIN;
		p[0].revents = 0;
		p[1].fd = b->wake;
		p[1].events = POLLIN;
		p[1].revents = 0;
		r = poll(p, 2, -1);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (p[1].revents) {
			uint64_t bit;

			if (read(b->wake, &bit, sizeof(bit)) < 0 && errno != EAGAIN)
				break;
		}
		if (stopped(b))
			break;
		if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			if (recv_more(&c)) {
				blog(b, "quiesce: logind connection lost; opening the gate");
				fp5_quiesce_resume(b->q);
				break;
			}
		}
	}
	if (b->inhibit_fd >= 0) {
		close(b->inhibit_fd);
		b->inhibit_fd = -1;
	}
	{
		int i;

		for (i = 0; i < c.nfds; i++)
			if (c.fds[i] >= 0)
				close(c.fds[i]);
	}
	close(c.fd);
	return NULL;
}

int fp5_qz_bus_start(struct fp5_quiesce *q, void (*log)(const char *line),
		     struct fp5_qz_bus **out)
{
	struct fp5_qz_bus *b;
	int ready;

	if (out)
		*out = NULL;
	if (!q)
		return -1;
	b = calloc(1, sizeof(*b));
	if (!b)
		return -1;
	b->q = q;
	b->log = log;
	b->wake = -1;
	b->inhibit_fd = -1;
	pthread_mutex_init(&b->mu, NULL);
	pthread_cond_init(&b->cv, NULL);
	b->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (b->wake < 0 || pthread_create(&b->thr, NULL, bus_main, b)) {
		if (log)
			log("quiesce: logind unavailable (thread), RPMB not gated");
		if (b->wake >= 0)
			close(b->wake);
		pthread_cond_destroy(&b->cv);
		pthread_mutex_destroy(&b->mu);
		free(b);
		return -1;
	}
	pthread_mutex_lock(&b->mu);
	while (!b->ready)
		pthread_cond_wait(&b->cv, &b->mu);
	ready = b->ready;
	pthread_mutex_unlock(&b->mu);
	if (ready < 0) {
		pthread_join(b->thr, NULL);
		close(b->wake);
		pthread_cond_destroy(&b->cv);
		pthread_mutex_destroy(&b->mu);
		free(b);
		return -1;
	}
	if (out)
		*out = b;
	return 0;
}

void fp5_qz_bus_stop(struct fp5_qz_bus *b)
{
	uint64_t one = 1;

	if (!b)
		return;
	/* Unblock a drain still waiting on in-flight work, and keep
	 * exit from sitting in enter_invoke. */
	fp5_quiesce_shutdown(b->q);
	pthread_mutex_lock(&b->mu);
	b->stop = 1;
	pthread_mutex_unlock(&b->mu);
	if (write(b->wake, &one, sizeof(one)) < 0 && errno != EAGAIN) {
		/* The thread also watches the quiesce cond via shutdown. */
	}
	pthread_join(b->thr, NULL);
	close(b->wake);
	pthread_cond_destroy(&b->cv);
	pthread_mutex_destroy(&b->mu);
	free(b);
}
