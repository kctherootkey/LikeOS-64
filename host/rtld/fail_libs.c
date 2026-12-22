/*
 * Libraries for t_fail.c (dlopen failure paths), one source built under
 * several names:
 *   GONE   the dependency that is missing at first
 *   B      needs GONE
 *   A      needs B, and has a dynamic TLS block (takes a module id)
 *   OK     stands alone
 *   TD     stands alone, dynamic TLS
 *   IEBIG  initial-exec TLS larger than the whole surplus
 *   IEDEP  initial-exec TLS that fits, needs GONE
 *   IEOK   initial-exec TLS that fits
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifdef GONE
int gone_fn(void)
{
	return 7;
}
#endif
#ifdef B
int gone_fn(void);
int b_value(void)
{
	return gone_fn() + 1;
}
#endif
#ifdef A
int b_value(void);
__thread int a_tls = 0;
int a_value(void)
{
	return b_value() * 10 + a_tls;
}
#endif
#ifdef OK
int ok_value(void)
{
	return 42;
}
#endif
#ifdef TD
__thread int td_tls = 5;
int td_get(void)
{
	return td_tls;
}
#endif
#ifdef IEBIG
__thread char big_tls[2048] __attribute__((tls_model("initial-exec")));
int big_get(void)
{
	return big_tls[2047];
}
#endif
#ifdef IEDEP
int gone_fn(void);
__thread char iedep_tls[600] __attribute__((tls_model("initial-exec")));
int iedep_get(void)
{
	return iedep_tls[599] + gone_fn();
}
#endif
#ifdef IEOK
__thread char ieok_tls[600] __attribute__((tls_model("initial-exec"))) = {
	[599] = 3
};
int ieok_get(void)
{
	return ieok_tls[599];
}
#endif
