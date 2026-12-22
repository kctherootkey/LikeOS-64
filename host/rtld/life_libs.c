/*
 * Libraries for t_life.c (object lifetime: constructor and destructor order,
 * unloading, bindings outside the dependency tree, DT_SYMBOLIC), one source
 * built under several names:
 *   LOG     the log every other one writes its tag to
 *   TAG=c   a constructor logging `c', a destructor logging it in lower case,
 *           and tag_<c>() returning it
 *   RDEF    defines r_fn()
 *   RUSE    calls r_fn(), which none of its DT_NEEDED entries defines
 *   SYM     sym_call() calls sym_probe(), which the program defines too
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifdef LOG
char life_log[256];
int life_n;

void life_put(char c)
{
	if (life_n < (int)sizeof(life_log) - 1)
		life_log[life_n++] = c;
}
#endif

#ifdef TAG
void life_put(char c);

__attribute__((constructor)) static void up(void)
{
	life_put(TAG);
}

__attribute__((destructor)) static void down(void)
{
	life_put((char)(TAG + 32));
}

#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
int CAT(tag_, TAGNAME)(void)
{
	return TAG;
}
#endif

#ifdef RDEF
int r_fn(void)
{
	return 77;
}
#endif

#ifdef RUSE
int r_fn(void);

int ru_call(void)
{
	return r_fn();
}
#endif

#ifdef SYM
int sym_probe(void)
{
	return 2;
}

int sym_call(void)
{
	return sym_probe();
}
#endif

#ifdef PRE
int pl_fn(void)
{
	return PLV;
}
#endif

#ifdef ALIGNED
int al_x = 5;
#endif
