/*
 * A STB_GNU_UNIQUE definition: a template's static data member, instantiated
 * in two libraries opened RTLD_LOCAL.  The process must end up with one.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
template <class T> struct Holder {
	static int value;
};
template <class T> int Holder<T>::value = 5;

extern "C" int *UFN(void)
{
	return &Holder<int>::value;
}
