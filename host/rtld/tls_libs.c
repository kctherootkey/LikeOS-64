/*
 * TLS libraries for t_tls.c:
 *   STATIC  linked by the program: a slice of the static block
 *   IE      opened later, initial-exec: a slice of the surplus
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifdef STATIC
__thread int sv = 42;
int ts_get(void)
{
	return sv;
}
#endif
#ifdef IE
__thread int iv __attribute__((tls_model("initial-exec"))) = 9;
int ie_get(void)
{
	return iv;
}
#endif
