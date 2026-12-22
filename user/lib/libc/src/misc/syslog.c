/*
 * syslog(3): messages to the system log daemon over the /dev/log datagram
 * socket, in the traditional "<pri>Mmm dd hh:mm:ss ident[pid]: text" form.
 *
 * With no daemon listening the message is dropped without a word -- a
 * program must not fail, or stall, because nothing collects its log --
 * unless openlog() asked for LOG_CONS, which writes it to /dev/console
 * instead.  LOG_PERROR copies every message to standard error as well.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <syslog.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>

extern const char *__progname;

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static const char *log_ident;
static int log_option;
static int log_facility = LOG_USER;
static int log_mask = 0xff;
static int log_fd = -1;

/* Caller holds log_lock. */
static void log_connect(void)
{
	struct sockaddr_un sa;

	if (log_fd < 0) {
		log_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (log_fd < 0)
			return;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, _PATH_LOG, sizeof(sa.sun_path) - 1);
	if (connect(log_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(log_fd);
		log_fd = -1;
	}
}

static void log_close(void)
{
	if (log_fd >= 0) {
		close(log_fd);
		log_fd = -1;
	}
}

void openlog(const char *ident, int option, int facility)
{
	pthread_mutex_lock(&log_lock);
	log_ident = ident;
	log_option = option;
	if (facility != 0 && (facility & ~LOG_FACMASK) == 0)
		log_facility = facility;
	if ((option & LOG_NDELAY) && log_fd < 0)
		log_connect();
	pthread_mutex_unlock(&log_lock);
}

void closelog(void)
{
	pthread_mutex_lock(&log_lock);
	log_close();
	log_ident = NULL;
	pthread_mutex_unlock(&log_lock);
}

int setlogmask(int mask)
{
	int old;

	pthread_mutex_lock(&log_lock);
	old = log_mask;
	if (mask != 0)
		log_mask = mask;
	pthread_mutex_unlock(&log_lock);
	return old;
}

/* `fmt' with every %m replaced by the text of `err' (and %% kept as it is,
 * so that "%%m" stays a literal "%m"). */
static void expand_m(char *out, size_t cap, const char *fmt, int err)
{
	const char *es = strerror(err);
	size_t o = 0;

	while (*fmt && o + 1 < cap) {
		if (fmt[0] == '%' && fmt[1] == 'm') {
			for (const char *e = es; *e && o + 1 < cap; e++) {
				/* An error text is plain, but keep any '%'
				 * from being read as a conversion. */
				if (*e == '%') {
					if (o + 2 >= cap)
						break;
					out[o++] = '%';
				}
				out[o++] = *e;
			}
			fmt += 2;
			continue;
		}
		if (fmt[0] == '%' && fmt[1] == '%') {
			if (o + 2 >= cap)
				break;
			out[o++] = '%';
			out[o++] = '%';
			fmt += 2;
			continue;
		}
		out[o++] = *fmt++;
	}
	out[o] = '\0';
}

void vsyslog(int priority, const char *format, va_list ap)
{
	static const char months[12][4] = { "Jan", "Feb", "Mar", "Apr",
					    "May", "Jun", "Jul", "Aug",
					    "Sep", "Oct", "Nov", "Dec" };
	int saved_errno = errno;
	char fmt[512];
	char msg[2048];
	size_t hdr, body;
	struct tm tm;
	time_t now;
	const char *ident;
	int n;

	if (priority & ~(LOG_PRIMASK | LOG_FACMASK))
		priority &= LOG_PRIMASK | LOG_FACMASK;

	pthread_mutex_lock(&log_lock);
	if (!(log_mask & LOG_MASK(LOG_PRI(priority)))) {
		pthread_mutex_unlock(&log_lock);
		errno = saved_errno;
		return;
	}
	if ((priority & LOG_FACMASK) == 0)
		priority |= log_facility;
	ident = log_ident ? log_ident : __progname;

	now = time(NULL);
	localtime_r(&now, &tm);
	n = snprintf(msg, sizeof(msg), "<%d>%s %2d %02d:%02d:%02d ", priority,
		     months[tm.tm_mon % 12], tm.tm_mday, tm.tm_hour, tm.tm_min,
		     tm.tm_sec);
	if (n < 0)
		n = 0;
	hdr = (size_t)n;
	body = hdr;
	if (ident && *ident) {
		if (log_option & LOG_PID)
			n = snprintf(msg + body, sizeof(msg) - body, "%s[%d]: ",
				     ident, (int)getpid());
		else
			n = snprintf(msg + body, sizeof(msg) - body, "%s: ",
				     ident);
		if (n > 0)
			body += (size_t)n < sizeof(msg) - body ?
					(size_t)n :
					sizeof(msg) - body - 1;
	}
	expand_m(fmt, sizeof(fmt), format, saved_errno);
	n = vsnprintf(msg + body, sizeof(msg) - body, fmt, ap);
	{
		size_t len = body + (n > 0 ? ((size_t)n < sizeof(msg) - body ?
						      (size_t)n :
						      sizeof(msg) - body - 1) :
					     0);
		/* No trailing newline on the wire: the daemon adds its own. */
		while (len > body && msg[len - 1] == '\n')
			len--;
		msg[len] = '\0';

		if (log_option & LOG_PERROR) {
			const char *line = msg + hdr;
			size_t ln = len - hdr;
			if (write(STDERR_FILENO, line, ln) >= 0)
				(void)write(STDERR_FILENO, "\n", 1);
		}

		if (log_fd < 0)
			log_connect();
		if (log_fd >= 0 && send(log_fd, msg, len, MSG_NOSIGNAL) < 0) {
			/* The daemon may have restarted: reconnect once. */
			log_close();
			log_connect();
			if (log_fd >= 0 &&
			    send(log_fd, msg, len, MSG_NOSIGNAL) < 0)
				log_close();
		}
		if (log_fd < 0 && (log_option & LOG_CONS)) {
			int c = open("/dev/console",
				     O_WRONLY | O_NOCTTY | O_CLOEXEC);
			if (c >= 0) {
				const char *line = msg + hdr;
				if (write(c, line, len - hdr) >= 0)
					(void)write(c, "\r\n", 2);
				close(c);
			}
		}
	}
	pthread_mutex_unlock(&log_lock);
	errno = saved_errno;
}

void syslog(int priority, const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vsyslog(priority, format, ap);
	va_end(ap);
}
