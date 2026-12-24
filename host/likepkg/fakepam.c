/*
 * fakepam.c - PAM for the tests of likepkgd on the build machine
 *
 * Knows one user, root, whose password is $LIKEPKGD_TEST_PASSWORD.  Asks for
 * it with the program's conversation and waits after a wrong one, as the
 * library of LikeOS does.  When $LIKEPKGD_TEST_PAM is "crash" the check ends
 * by accident.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <security/pam_appl.h>

struct pam_handle {
	struct pam_conv conv;
	unsigned delay;
};

int pam_start(const char *service, const char *user,
	      const struct pam_conv *conv, pam_handle_t **pamh)
{
	if (strcmp(service, "likepkgd") || strcmp(user, "root"))
		return PAM_USER_UNKNOWN;
	*pamh = calloc(1, sizeof(**pamh));
	if (!*pamh)
		return PAM_BUF_ERR;
	(*pamh)->conv = *conv;
	return PAM_SUCCESS;
}

int pam_fail_delay(pam_handle_t *pamh, unsigned int usec)
{
	pamh->delay = usec;
	return PAM_SUCCESS;
}

int pam_authenticate(pam_handle_t *pamh, int flags)
{
	const struct pam_message m = { PAM_PROMPT_ECHO_OFF, "Password: " };
	const struct pam_message *msg = &m;
	const char *right = getenv("LIKEPKGD_TEST_PASSWORD");
	const char *how = getenv("LIKEPKGD_TEST_PAM");
	struct pam_response *r = NULL;
	int ok;

	(void)flags;
	if (how && !strcmp(how, "crash"))
		raise(SIGKILL);
	if (pamh->conv.conv(1, &msg, &r, pamh->conv.appdata_ptr) || !r ||
	    !r->resp)
		return PAM_CONV_ERR;
	ok = right && !strcmp(r->resp, right);
	explicit_bzero(r->resp, strlen(r->resp));
	free(r->resp);
	free(r);
	if (ok)
		return PAM_SUCCESS;
	usleep(pamh->delay);
	return PAM_AUTH_ERR;
}

int pam_acct_mgmt(pam_handle_t *pamh, int flags)
{
	(void)pamh;
	(void)flags;
	return PAM_SUCCESS;
}

int pam_end(pam_handle_t *pamh, int status)
{
	(void)status;
	free(pamh);
	return PAM_SUCCESS;
}
