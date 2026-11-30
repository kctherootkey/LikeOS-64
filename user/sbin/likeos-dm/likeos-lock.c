/*
 * likeos-lock - lock a desktop the graphical login did not start.
 *
 * A desktop LightDM started is locked by LightDM (dm-tool lock): it shows
 * its greeter over the session until the session's user signs in again.  A
 * desktop started with startx -- from a console login, or after "Switch to
 * console" -- has no display manager behind it, so this program does the
 * same for it: it runs that greeter, with the same lock screen, over the
 * session on the session's display, speaks the greeter's protocol to it
 * (lockproto.h) and checks the password itself.  The session keeps running
 * underneath; nothing is ended.
 *
 *   /usr/libexec/likeos-lock      (setuid root; the taskbar starts it)
 *
 * Root is kept for one thing only: checking the password against
 * /etc/shadow (PAM, service "likeos-lock").  The greeter runs as the user
 * who started this program, with all privileges dropped, on the display
 * that user's environment names -- a local one (":N"), which is the only
 * kind taken.  Only that user can unlock: a greeter asking to sign anyone
 * else in is refused.
 *
 * The screen stays locked until that user's password is given: a greeter
 * that ends without it (it failed, or was killed) is replaced by a new one
 * -- at once a few times, then less often -- for as long as the display is
 * there.  Exits 0 when unlocked, when the display has gone, or when the
 * display is locked already (by another likeos-lock); 1 when it could not
 * lock at all (the taskbar then says so).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "lockproto.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#ifndef LOCK_HOST_TEST
#include <security/pam_appl.h>
#else
/* The build machine's test (tests/locktest.sh): no root, no password file;
 * the password is "pw", and the greeter is named by the environment. */
#define PAM_SUCCESS 0
#define PAM_AUTH_ERR 7
#define PAM_NEW_AUTHTOK_REQD 12
#define PAM_PROMPT_ECHO_OFF 1
#define PAM_PROMPT_ECHO_ON 2
#endif

#define GREETER_WRAPPER "/usr/libexec/likeos-greeter-session"
#define GREETER "/usr/bin/lightdm-webkit2-greeter"
#define LOCK_FILE_FMT "/run/likeos-lock-%u.lock"
#define X_SOCKET_FMT "/tmp/.X11-unix/X%u"
#define LOCK_PAM_SERVICE "likeos-lock"
#define FAIL_DELAY_USEC 2000000u

/* A greeter that has not connected in this long is taken for broken */
#define CONNECT_TIMEOUT_MS 60000

static struct {
	uid_t uid;
	gid_t gid;
	char *user;
	char *home;
	char *shell;
	unsigned int display_number;
	char *display;		/* DISPLAY as given (":N" or ":N.S") */
	char *xauthority;	/* XAUTHORITY as given, or NULL */
	char *lang;
	char *tz;
} me;

/* The greeter being served */
static struct {
	pid_t pid;
	int rfd, wfd;		/* from it, to it */
	int connected;
	int gone;		/* its end of the connection closed */
	int authenticated;	/* me.user signed in through it */
	int unlocked;		/* ... and asked to return to the session */
	/* A new AUTHENTICATE that arrived during a conversation */
	int have_pending;
	uint32_t pending_seq;
	char *pending_user;
	int cancelled;
	uint32_t seq;		/* the authentication being answered */
} g;

static volatile sig_atomic_t quit_requested;

static void on_quit(int sig)
{
	(void)sig;
	quit_requested = 1;
}

static void die(const char *what)
{
	fprintf(stderr, "likeos-lock: %s\n", what);
	exit(1);
}

static char *xstrdup(const char *s)
{
	char *d = s ? strdup(s) : NULL;

	if (s && !d)
		die("out of memory");
	return d;
}

/* ":N" or ":N.S" -- a display on this machine -- and its number. */
static int parse_display(const char *d, unsigned int *number)
{
	unsigned long n = 0;
	const char *p;

	if (!d || d[0] != ':' || d[1] < '0' || d[1] > '9')
		return -1;
	for (p = d + 1; *p >= '0' && *p <= '9'; p++) {
		n = n * 10 + (unsigned long)(*p - '0');
		if (n > 65535)
			return -1;
	}
	if (*p == '.') {
		p++;
		if (*p < '0' || *p > '9')
			return -1;
		while (*p >= '0' && *p <= '9')
			p++;
	}
	if (*p)
		return -1;
	*number = (unsigned int)n;
	return 0;
}

/* Whether the display still takes connections: its socket accepts one
 * (closed again at once, before the X protocol starts). */
static int display_alive(void)
{
	struct sockaddr_un sa;
	int fd, rc;

	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), X_SOCKET_FMT,
		 me.display_number);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return 1;	/* cannot tell: keep the lock */
	rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
	close(fd);
	return rc == 0;
}

/* ---- talking to the greeter ------------------------------------------- */

static int write_all(int fd, const uint8_t *p, size_t n)
{
	while (n) {
		ssize_t w = write(fd, p, n);

		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return -1;
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

static void send_msg(struct lp_out *o)
{
	if (lp_out_end(o) == 0 && !g.gone &&
	    write_all(g.wfd, o->data, o->len) < 0)
		g.gone = 1;
	lp_out_free(o);
}

/* Read exactly n bytes, waiting at most `timeout_ms' for the first (-1:
 * forever); 1 read, 0 timed out, -1 the greeter's end closed. */
static int read_exact(uint8_t *p, size_t n, int timeout_ms)
{
	int first = 1;

	while (n) {
		struct pollfd pfd = { .fd = g.rfd, .events = POLLIN };
		int r = poll(&pfd, 1, first ? timeout_ms : 10000);
		ssize_t got;

		if (r < 0 && errno == EINTR) {
			if (quit_requested)
				return -1;
			continue;
		}
		if (r < 0)
			return -1;
		if (r == 0) {
			if (first)
				return 0;
			return -1;	/* half a message, then nothing */
		}
		got = read(g.rfd, p, n);
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			return -1;
		p += got;
		n -= (size_t)got;
		first = 0;
	}
	return 1;
}

/* The next message: 1 with *id and a heap body (len *blen; free with
 * lp_wipe + free), 0 on timeout, -1 when the greeter is gone. */
static int read_msg(uint32_t *id, uint8_t **body, uint32_t *blen,
		    int timeout_ms)
{
	uint8_t hdr[LP_HEADER_SIZE];
	int r = read_exact(hdr, sizeof(hdr), timeout_ms);

	*body = NULL;
	if (r <= 0) {
		if (r < 0)
			g.gone = 1;
		return r;
	}
	if (lp_parse_header(hdr, id, blen) < 0) {
		g.gone = 1;	/* nonsense: stop listening to it */
		return -1;
	}
	*body = malloc(*blen ? *blen : 1);
	if (!*body) {
		g.gone = 1;
		return -1;
	}
	if (*blen && read_exact(*body, *blen, 10000) != 1) {
		free(*body);
		*body = NULL;
		g.gone = 1;
		return -1;
	}
	return 1;
}

static void free_body(uint8_t *body, uint32_t blen)
{
	if (body) {
		lp_wipe(body, blen);
		free(body);
	}
}

static void send_connected(uint32_t api_version)
{
	struct lp_out o;
	static const char *const hints[][2] = {
		{ "lock-screen", "true" },
		{ "has-guest-account", "false" },
		{ "hide-users", "false" },
		{ "show-manual-login", "false" },
		{ "show-remote-login", "false" },
	};
	size_t n = sizeof(hints) / sizeof(hints[0]);

	if (api_version == 0) {
		lp_out_begin(&o, LP_SERVER_CONNECTED);
		lp_out_str(&o, "1.32.0");
	} else {
		lp_out_begin(&o, LP_SERVER_CONNECTED_V2);
		lp_out_u32(&o, api_version < LP_API_VERSION ? api_version :
							     LP_API_VERSION);
		lp_out_str(&o, "1.32.0");
		lp_out_u32(&o, (uint32_t)n + 1);
	}
	for (size_t i = 0; i < n; i++) {
		lp_out_str(&o, hints[i][0]);
		lp_out_str(&o, hints[i][1]);
	}
	lp_out_str(&o, "select-user");
	lp_out_str(&o, me.user);
	send_msg(&o);
}

static void send_end_authentication(uint32_t seq, const char *user, int result)
{
	struct lp_out o;

	lp_out_begin(&o, LP_SERVER_END_AUTHENTICATION);
	lp_out_u32(&o, seq);
	lp_out_str(&o, user);
	lp_out_u32(&o, (uint32_t)result);
	send_msg(&o);
}

static void send_session_result(int ok)
{
	struct lp_out o;

	lp_out_begin(&o, LP_SERVER_SESSION_RESULT);
	lp_out_u32(&o, ok ? 0 : 1);
	send_msg(&o);
}

static void send_shared_dir_result(void)
{
	struct lp_out o;

	lp_out_begin(&o, LP_SERVER_SHARED_DIR_RESULT);
	lp_out_str(&o, NULL);
	send_msg(&o);
}

/* Messages that need the same answer in and outside a conversation. */
static int handle_common(uint32_t id, struct lp_in *in)
{
	switch (id) {
	case LP_GREETER_CONNECT: {
		char *version = lp_in_str(in);
		uint32_t api = 0;

		if (lp_in_more(in))
			(void)lp_in_u32(in);	/* resettable: never reset */
		if (lp_in_more(in))
			api = lp_in_u32(in);
		free(version);
		send_connected(api);
		g.connected = 1;
		return 1;
	}
	case LP_GREETER_START_SESSION:
		if (g.authenticated) {
			send_session_result(1);
			g.unlocked = 1;
		} else {
			send_session_result(0);
		}
		return 1;
	case LP_GREETER_ENSURE_SHARED_DIR:
		send_shared_dir_result();
		return 1;
	case LP_GREETER_SET_LANGUAGE:
		return 1;	/* the session's language stays the session's */
	}
	return 0;
}

/* ---- authentication ----------------------------------------------------- */

struct conv_msg {
	int style;
	const char *msg;
};

/* Ask the greeter: send the messages, and when any is a prompt, wait for
 * its answers.  0 with the answers (one per message, NULL where nothing
 * was asked; free with lp_free_secret), or -1: cancelled, superseded by a
 * new authentication, or the greeter is gone. */
static int converse(const struct conv_msg *msgs, int n, const char *user,
		    char ***answers)
{
	struct lp_out o;
	int prompts = 0;

	*answers = NULL;
	lp_out_begin(&o, LP_SERVER_PROMPT_AUTHENTICATION);
	lp_out_u32(&o, g.seq);
	lp_out_str(&o, user);
	lp_out_u32(&o, (uint32_t)n);
	for (int i = 0; i < n; i++) {
		lp_out_u32(&o, (uint32_t)msgs[i].style);
		lp_out_str(&o, msgs[i].msg);
		if (msgs[i].style == PAM_PROMPT_ECHO_OFF ||
		    msgs[i].style == PAM_PROMPT_ECHO_ON)
			prompts++;
	}
	send_msg(&o);
	if (g.gone)
		return -1;

	*answers = calloc((size_t)n + 1, sizeof(char *));
	if (!*answers)
		return -1;
	if (!prompts)
		return 0;

	for (;;) {
		uint32_t id, blen;
		uint8_t *body;
		struct lp_in in;
		int r = read_msg(&id, &body, &blen, -1);

		if (r <= 0 || quit_requested)
			return -1;
		lp_in_init(&in, body, blen);
		if (id == LP_GREETER_CONTINUE_AUTHENTICATION) {
			uint32_t count = lp_in_u32(&in);
			int j = 0;

			for (uint32_t k = 0; k < count && !in.bad; k++) {
				char *secret = lp_in_str(&in);

				/* The k-th answer goes to the k-th prompt. */
				while (j < n &&
				       msgs[j].style != PAM_PROMPT_ECHO_OFF &&
				       msgs[j].style != PAM_PROMPT_ECHO_ON)
					j++;
				if (j < n && secret)
					(*answers)[j++] = secret;
				else
					lp_free_secret(secret);
			}
			free_body(body, blen);
			return 0;
		}
		if (id == LP_GREETER_CANCEL_AUTHENTICATION) {
			g.cancelled = 1;
			free_body(body, blen);
			return -1;
		}
		if (id == LP_GREETER_AUTHENTICATE) {
			g.pending_seq = lp_in_u32(&in);
			free(g.pending_user);
			g.pending_user = lp_in_str(&in);
			g.have_pending = !in.bad;
			free_body(body, blen);
			return -1;
		}
		handle_common(id, &in);
		free_body(body, blen);
	}
}

static void free_answers(char **answers, int n)
{
	if (!answers)
		return;
	for (int i = 0; i < n; i++)
		lp_free_secret(answers[i]);
	free(answers);
}

#ifndef LOCK_HOST_TEST
static int pam_conv_fn(int n, const struct pam_message **msg,
		       struct pam_response **resp, void *data)
{
	struct conv_msg *msgs;
	char **answers;
	struct pam_response *r;

	if (n <= 0 || n > 32)
		return PAM_CONV_ERR;
	msgs = calloc((size_t)n, sizeof(*msgs));
	if (!msgs)
		return PAM_BUF_ERR;
	for (int i = 0; i < n; i++) {
		msgs[i].style = msg[i]->msg_style;
		msgs[i].msg = msg[i]->msg;
	}
	if (converse(msgs, n, (const char *)data, &answers) < 0) {
		free(msgs);
		free_answers(answers, n);
		return PAM_CONV_ERR;
	}
	free(msgs);
	r = calloc((size_t)n, sizeof(*r));
	if (!r) {
		free_answers(answers, n);
		return PAM_BUF_ERR;
	}
	for (int i = 0; i < n; i++) {
		r[i].resp = answers[i];	/* handed over to PAM */
		answers[i] = NULL;
	}
	free(answers);
	*resp = r;
	return PAM_SUCCESS;
}

static int check_password(void)
{
	struct pam_conv conv = { pam_conv_fn, me.user };
	pam_handle_t *pamh = NULL;
	int rc = pam_start(LOCK_PAM_SERVICE, me.user, &conv, &pamh);

	if (rc != PAM_SUCCESS)
		return rc;
	pam_fail_delay(pamh, FAIL_DELAY_USEC);
	rc = pam_authenticate(pamh, 0);
	if (rc == PAM_SUCCESS) {
		rc = pam_acct_mgmt(pamh, 0);
		/* Signed in already: a password due for a change still is the
		 * user's password; it is changed at the next login, not here. */
		if (rc == PAM_NEW_AUTHTOK_REQD)
			rc = PAM_SUCCESS;
	}
	pam_end(pamh, rc);
	return rc;
}
#else
static int check_password(void)
{
	struct conv_msg m = { PAM_PROMPT_ECHO_OFF, "Password: " };
	char **answers;
	int rc;

	if (converse(&m, 1, me.user, &answers) < 0) {
		free_answers(answers, 1);
		return 19;	/* PAM_CONV_ERR */
	}
	rc = answers[0] && strcmp(answers[0], "pw") == 0 ? PAM_SUCCESS :
							     PAM_AUTH_ERR;
	free_answers(answers, 1);
	if (rc != PAM_SUCCESS)
		sleep(1);
	return rc;
}
#endif

/* AUTHENTICATE: only the user whose session this is. */
static void authenticate(uint32_t seq, char *user)
{
	for (;;) {
		int rc;

		g.authenticated = 0;
		g.cancelled = 0;
		g.seq = seq;
		if (!user || !*user || strcmp(user, me.user) != 0) {
			/* Answered like a wrong password, after the same
			 * pause, so it says nothing about the name. */
			sleep(FAIL_DELAY_USEC / 1000000u);
			send_end_authentication(seq, user, PAM_AUTH_ERR);
		} else {
			rc = check_password();
			if (rc == PAM_SUCCESS)
				g.authenticated = 1;
			if (!g.gone && !g.have_pending && !g.cancelled)
				send_end_authentication(seq, user, rc);
		}
		free(user);
		if (!g.have_pending || g.gone)
			return;
		/* A new authentication arrived during this one. */
		g.have_pending = 0;
		seq = g.pending_seq;
		user = g.pending_user;
		g.pending_user = NULL;
	}
}

/* Serve one greeter until it is gone or the session is unlocked. */
static void serve(void)
{
	while (!g.gone && !g.unlocked && !quit_requested) {
		uint32_t id, blen;
		uint8_t *body;
		struct lp_in in;
		int r = read_msg(&id, &body, &blen,
				 g.connected ? 1000 : CONNECT_TIMEOUT_MS);

		if (r < 0)
			break;
		if (r == 0) {
			if (!g.connected) {
				fprintf(stderr, "likeos-lock: the greeter did not connect\n");
				g.gone = 1;
			}
			continue;
		}
		lp_in_init(&in, body, blen);
		switch (id) {
		case LP_GREETER_AUTHENTICATE: {
			uint32_t seq = lp_in_u32(&in);
			char *user = lp_in_str(&in);

			free_body(body, blen);
			authenticate(seq, user);
			continue;
		}
		case LP_GREETER_AUTHENTICATE_AS_GUEST:
		case LP_GREETER_AUTHENTICATE_REMOTE:
			g.authenticated = 0;
			send_end_authentication(lp_in_u32(&in), NULL,
						PAM_AUTH_ERR);
			break;
		case LP_GREETER_CANCEL_AUTHENTICATION:
		case LP_GREETER_CONTINUE_AUTHENTICATION:
			g.authenticated = 0;	/* none under way */
			break;
		default:
			handle_common(id, &in);
			break;
		}
		free_body(body, blen);
	}
}

/* ---- the greeter process ------------------------------------------------- */

static void put_env(char **env, int *n, const char *name, const char *value)
{
	size_t len;
	char *s;

	if (!value)
		return;
	len = strlen(name) + strlen(value) + 2;
	s = malloc(len);
	if (!s)
		_exit(127);
	snprintf(s, len, "%s=%s", name, value);
	env[(*n)++] = s;
}

/* In the child: become the user, entirely, and run the greeter. */
static void run_greeter(int to_server, int from_server)
{
	char *env[48];
	int n = 0;
	char fd_to[16], fd_from[16];

	setpgid(0, 0);
	if (geteuid() == 0) {
		if (initgroups(me.user, me.gid) < 0 ||
		    setresgid((int)me.gid, (int)me.gid, (int)me.gid) < 0 ||
		    setresuid((int)me.uid, (int)me.uid, (int)me.uid) < 0)
			_exit(127);
	}
	if ((uid_t)getuid() != me.uid || (uid_t)geteuid() != me.uid ||
	    (gid_t)getgid() != me.gid || (gid_t)getegid() != me.gid)
		_exit(127);

	/* Only these two descriptors cross over (all others are close-on-exec
	 * or were never open here). */
	if (fcntl(to_server, F_SETFD, 0) < 0 || fcntl(from_server, F_SETFD, 0) < 0)
		_exit(127);
	snprintf(fd_to, sizeof(fd_to), "%d", to_server);
	snprintf(fd_from, sizeof(fd_from), "%d", from_server);

	put_env(env, &n, "PATH", "/usr/local/bin:/usr/bin:/bin");
#ifdef LOCK_HOST_TEST
	put_env(env, &n, "HOME", getenv("LIKEOS_LOCK_TEST_HOME"));
#else
	put_env(env, &n, "HOME", me.home);
#endif
	put_env(env, &n, "USER", me.user);
	put_env(env, &n, "LOGNAME", me.user);
	put_env(env, &n, "SHELL", me.shell);
	put_env(env, &n, "DISPLAY", me.display);
	put_env(env, &n, "XAUTHORITY", me.xauthority);
	put_env(env, &n, "LANG", me.lang);
	put_env(env, &n, "TZ", me.tz);
	put_env(env, &n, "XDG_SESSION_CLASS", "greeter");
	put_env(env, &n, "LIGHTDM_TO_SERVER_FD", fd_to);
	put_env(env, &n, "LIGHTDM_FROM_SERVER_FD", fd_from);
	put_env(env, &n, "LIGHTDM_GREETER_ON_SESSION_DISPLAY", "1");
	env[n] = NULL;

	if (chdir(me.home) < 0 && chdir("/") < 0)
		_exit(127);
#ifndef LOCK_HOST_TEST
	{
		char *argv[] = { (char *)GREETER_WRAPPER, (char *)GREETER, NULL };

		execve(argv[0], argv, env);
	}
#else
	{
		char *argv[] = { getenv("LIKEOS_LOCK_TEST_GREETER"), NULL };

		put_env(env, &n, "LD_PRELOAD", getenv("LIKEOS_LOCK_TEST_PRELOAD"));
		for (char **e = environ; *e && n < 47; e++)
			if (!strncmp(*e, "LD_", 3) ||
			    !strncmp(*e, "XDG_RUNTIME_DIR=", 16) ||
			    !strncmp(*e, "GSETTINGS_BACKEND=", 18))
				env[n++] = *e;
		env[n] = NULL;
		execve(argv[0], argv, env);
	}
#endif
	_exit(127);
}

static int start_greeter(void)
{
	int to_server[2], from_server[2];

	if (pipe(to_server) < 0)
		return -1;
	if (pipe(from_server) < 0) {
		close(to_server[0]);
		close(to_server[1]);
		return -1;
	}
	for (int i = 0; i < 2; i++) {
		fcntl(to_server[i], F_SETFD, FD_CLOEXEC);
		fcntl(from_server[i], F_SETFD, FD_CLOEXEC);
	}

	memset(&g, 0, sizeof(g));
	g.pid = fork();
	if (g.pid < 0) {
		for (int i = 0; i < 2; i++) {
			close(to_server[i]);
			close(from_server[i]);
		}
		return -1;
	}
	if (g.pid == 0) {
		close(to_server[0]);
		close(from_server[1]);
		run_greeter(to_server[1], from_server[0]);
	}
	close(to_server[1]);
	close(from_server[0]);
	g.rfd = to_server[0];
	g.wfd = from_server[1];
	return 0;
}

/* End the greeter (it is told to go, then made to) and reap it. */
static void stop_greeter(void)
{
	int status;

	free(g.pending_user);
	g.pending_user = NULL;
	if (g.rfd >= 0)
		close(g.rfd);
	if (g.wfd >= 0)
		close(g.wfd);
	g.rfd = g.wfd = -1;
	if (g.pid <= 0)
		return;
	kill(-g.pid, SIGTERM);
	for (int i = 0; i < 50; i++) {
		if (waitpid(g.pid, &status, WNOHANG) == g.pid) {
			kill(-g.pid, SIGKILL);	/* its helpers, if any linger */
			g.pid = 0;
			return;
		}
		usleep(100000);
	}
	kill(-g.pid, SIGKILL);
	waitpid(g.pid, &status, 0);
	g.pid = 0;
}

/* ---- main ------------------------------------------------------------------ */

static void take_identity(void)
{
	struct passwd *pw;
	const char *v;

	me.uid = getuid();
	pw = getpwuid(me.uid);
	if (!pw || !pw->pw_name || !*pw->pw_name)
		die("who is this?");
	me.gid = pw->pw_gid;
	me.user = xstrdup(pw->pw_name);
	me.home = xstrdup(pw->pw_dir && *pw->pw_dir ? pw->pw_dir : "/");
	me.shell = xstrdup(pw->pw_shell && *pw->pw_shell ? pw->pw_shell : "/bin/sh");

	v = getenv("DISPLAY");
	if (parse_display(v, &me.display_number) < 0)
		die("DISPLAY must name a display on this machine (\":N\")");
	me.display = xstrdup(v);
	v = getenv("XAUTHORITY");
	if (v && *v && strlen(v) < 4096)
		me.xauthority = xstrdup(v);
	v = getenv("LANG");
	if (v && *v && strlen(v) < 128 && !strchr(v, '/'))
		me.lang = xstrdup(v);
	v = getenv("TZ");
	if (v && *v && strlen(v) < 128 && !strchr(v, '/'))
		me.tz = xstrdup(v);
}

/* One lock per display: a second request while it is locked is done.
 * Whether this one holds it (until it exits). */
static int take_lock_file(void)
{
#ifndef LOCK_HOST_TEST
	char path[64];
	struct flock fl;
	int fd;

	snprintf(path, sizeof(path), LOCK_FILE_FMT, me.display_number);
	fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		die("cannot open its lock file in /run");
	memset(&fl, 0, sizeof(fl));
	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;
	if (fcntl(fd, F_SETLK, &fl) < 0) {
		if (errno == EAGAIN || errno == EACCES)
			return 0;	/* locked already */
		die("cannot lock its lock file");
	}
	return 1;		/* held by `fd' until exit */
#else
	return 1;
#endif
}

int main(void)
{
	struct sigaction sa;
	unsigned int restarts = 0;
	time_t last_start = 0;
	int ever_connected = 0;

#ifndef LOCK_HOST_TEST
	if (geteuid() != 0)
		die("must be installed setuid root (it checks passwords)");
#endif
	take_identity();
#ifndef LOCK_HOST_TEST
	clearenv();
	setenv("PATH", "/usr/bin:/bin", 1);
#endif

	if (!take_lock_file())
		return 0;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_quit;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	for (;;) {
		if (start_greeter() < 0) {
			if (!ever_connected)
				die("cannot start the greeter");
		} else {
			last_start = time(NULL);
			serve();
			if (g.connected)
				ever_connected = 1;
			if (g.unlocked) {
				stop_greeter();
				return 0;
			}
			stop_greeter();
		}
		if (quit_requested)
			return 0;
		/* Never shown: the lock did not happen; say so. */
		if (!ever_connected)
			die("the greeter could not be started");
		if (!display_alive())
			return 0;	/* the session's display is gone */

		/* Still locked: a new greeter, at once a few times, then
		 * less and less often. */
		if (time(NULL) - last_start > 60)
			restarts = 0;
		restarts++;
		if (restarts > 3) {
			unsigned int delay = 5 * (restarts - 3);

			fprintf(stderr, "likeos-lock: the greeter keeps ending; another in %u s\n",
				delay > 60 ? 60 : delay);
			sleep(delay > 60 ? 60 : delay);
			if (quit_requested || !display_alive())
				return 0;
		}
	}
}
