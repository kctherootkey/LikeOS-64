/* LikeOS wireless compat layer -- module boilerplate (module.h,
 * moduleparam.h, export.h, init.h).
 *
 * Everything is built in.  module_init(fn) defines wl_init_<fn>, which
 * kernel/dev/nic/wireless/wl_drivers.c calls once the root filesystem is
 * mounted; module_exit(fn) defines wl_exit_<fn>.  Module parameters are
 * plain variables, settable on the boot command line as
 *     wifi.<module>.<param>=<value>
 * where <module> is the KBUILD_MODNAME the file is built with: each
 * module_param registers a descriptor in the "wl_params" section, read
 * by wl_params_apply() before the drivers start.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_MODULE_H
#define WL_MODULE_H

#include <wl/types.h>
#include <wl/printk.h>

#define MODULE_LICENSE(x)
#define MODULE_AUTHOR(x)
#define MODULE_DESCRIPTION(x)
#define MODULE_VERSION(x)
#define MODULE_FIRMWARE(x)
#define MODULE_ALIAS(x)
#define MODULE_ALIAS_GENL_FAMILY(x)
#define MODULE_ALIAS_RTNL_LINK(x)
#define MODULE_SOFTDEP(x)
#define MODULE_INFO(tag, info)
#define MODULE_DEVICE_TABLE(type, name)
#define MODULE_IMPORT_NS(ns)
#define MODULE_PARM_DESC(var, desc)
#define EXPORT_SYMBOL(sym)
#define EXPORT_SYMBOL_GPL(sym)
#define EXPORT_SYMBOL_NS(sym, ns)
#define EXPORT_SYMBOL_NS_GPL(sym, ns)
#define EXPORT_SYMBOL_IF_KUNIT(sym)
#define EXPORT_SYMBOL_IF_IWLWIFI_KUNIT(sym)
#define VISIBLE_IF_KUNIT static
#define VISIBLE_IF_IWLWIFI_KUNIT static
#define __module_get(m) do { (void)(m); } while (0)
#define try_module_get(m) ((void)(m), 1)
#define module_put(m) do { (void)(m); } while (0)
#define module_name(m) ((m) ? (m)->name : KBUILD_MODNAME)
#define request_module(...) ({ -ENOENT; })
#define request_module_nowait(...) ({ -ENOENT; })
#define module_is_live(m) 1

#define module_init(fn)                                                  \
	int wl_init_##fn(void);                                          \
	int wl_init_##fn(void)                                           \
	{                                                                \
		return fn();                                             \
	}
#define module_exit(fn)                                                  \
	void wl_exit_##fn(void);                                         \
	void wl_exit_##fn(void)                                          \
	{                                                                \
		fn();                                                    \
	}
#define late_initcall(fn) module_init(fn)
#define subsys_initcall(fn) module_init(fn)
#define device_initcall(fn) module_init(fn)
#define fs_initcall(fn) module_init(fn)
#define postcore_initcall(fn) module_init(fn)
/* A driver whose init/exit only register/unregister it with its bus:
 * wl_init_<driver>() / wl_exit_<driver>() (the driver table entry). */
#define module_driver(__driver, __register, __unregister, ...)          \
	int wl_init_##__driver(void);                                    \
	int wl_init_##__driver(void)                                     \
	{                                                                \
		return __register(&(__driver), ##__VA_ARGS__);           \
	}                                                                \
	void wl_exit_##__driver(void);                                   \
	void wl_exit_##__driver(void)                                    \
	{                                                                \
		__unregister(&(__driver), ##__VA_ARGS__);                \
	}
#define arch_initcall(fn) module_init(fn)

/* ---- parameters ---- */
enum wl_param_type {
	WL_PARAM_BOOL,
	WL_PARAM_INT,
	WL_PARAM_UINT,
	WL_PARAM_LONG,
	WL_PARAM_ULONG,
	WL_PARAM_SHORT,
	WL_PARAM_USHORT,
	WL_PARAM_BYTE,
	WL_PARAM_CHARP,
	WL_PARAM_STRING, /* char array of `size' bytes */
	WL_PARAM_INT_ARRAY,
	WL_PARAM_UINT_ARRAY,
	WL_PARAM_HEXINT,
};
struct kernel_param;
struct kernel_param_ops {
	unsigned int flags;
	int (*set)(const char *val, const struct kernel_param *kp);
	int (*get)(char *buffer, const struct kernel_param *kp);
	void (*free)(void *arg);
};
struct wl_param {
	const char *module;
	const char *name;
	void *var;
	int type; /* enum wl_param_type, -1: custom ops */
	unsigned int size; /* STRING: bytes; arrays: elements */
	unsigned int *count; /* arrays: elements set */
	const struct kernel_param_ops *ops;
};
struct kernel_param {
	const char *name;
	struct module *mod;
	const struct kernel_param_ops *ops;
	unsigned short perm;
	union {
		void *arg;
		const struct kparam_string *str;
		const struct kparam_array *arr;
	};
};
struct kparam_string {
	unsigned int maxlen;
	char *string;
};
struct kparam_array {
	unsigned int max;
	unsigned int elemsize;
	unsigned int *num;
	const struct kernel_param_ops *ops;
	void *elem;
};
#define __WL_PARAM(_name, _var, _type, _size, _count, _ops)              \
	static const struct wl_param __used                              \
		__attribute__((section("wl_params"), aligned(8)))        \
		__UNIQUE_ID(wl_param_) = {                               \
			.module = KBUILD_MODNAME,                        \
			.name = #_name,                                  \
			.var = (void *)(_var),                           \
			.type = (_type),                                 \
			.size = (_size),                                 \
			.count = (_count),                               \
			.ops = (_ops),                                   \
		}
#define __wl_param_type_bool WL_PARAM_BOOL
#define __wl_param_type_invbool WL_PARAM_BOOL
#define __wl_param_type_int WL_PARAM_INT
#define __wl_param_type_uint WL_PARAM_UINT
#define __wl_param_type_long WL_PARAM_LONG
#define __wl_param_type_ulong WL_PARAM_ULONG
#define __wl_param_type_ullong WL_PARAM_ULONG /* both 64-bit here */
#define __wl_param_type_short WL_PARAM_SHORT
#define __wl_param_type_ushort WL_PARAM_USHORT
#define __wl_param_type_byte WL_PARAM_BYTE
#define __wl_param_type_charp WL_PARAM_CHARP
#define __wl_param_type_hexint WL_PARAM_HEXINT
#define __wl_param_type_bint WL_PARAM_INT
#define __wl_param_type__Bool WL_PARAM_BOOL
#define module_param_named(name, value, type, perm)                      \
	__WL_PARAM(name, &(value), __wl_param_type_##type, sizeof(value), NULL, NULL)
#define module_param(name, type, perm) module_param_named(name, name, type, perm)
#define module_param_unsafe(name, type, perm) module_param(name, type, perm)
#define module_param_named_unsafe(name, value, type, perm)               \
	module_param_named(name, value, type, perm)
#define module_param_string(name, string, len, perm)                     \
	__WL_PARAM(name, (string), WL_PARAM_STRING, (len), NULL, NULL)
#define module_param_array_named(name, array, type, nump, perm)          \
	__WL_PARAM(name, (array),                                        \
		   __wl_param_type_##type == WL_PARAM_INT ? WL_PARAM_INT_ARRAY : \
							   WL_PARAM_UINT_ARRAY, \
		   ARRAY_SIZE(array), (nump), NULL)
#define module_param_array(name, type, nump, perm)                       \
	module_param_array_named(name, name, type, nump, perm)
#define module_param_cb(name, ops, arg, perm)                            \
	__WL_PARAM(name, (arg), -1, 0, NULL, (ops))
#define module_param_cb_unsafe(name, ops, arg, perm) module_param_cb(name, ops, arg, perm)
#define core_param(name, var, type, perm) module_param_named(name, var, type, perm)
int param_set_bool(const char *val, const struct kernel_param *kp);
int param_get_bool(char *buffer, const struct kernel_param *kp);
int param_set_int(const char *val, const struct kernel_param *kp);
int param_get_int(char *buffer, const struct kernel_param *kp);
int param_set_uint(const char *val, const struct kernel_param *kp);
int param_get_uint(char *buffer, const struct kernel_param *kp);
extern const struct kernel_param_ops param_ops_bool;
extern const struct kernel_param_ops param_ops_int;
extern const struct kernel_param_ops param_ops_uint;
/* Apply wifi.<module>.<param>= settings from the boot command line to
 * every registered parameter.  Once, before the drivers start. */
void wl_params_apply(const char *cmdline);
/* Set one parameter by module and name (tests, the command line): 0,
 * -ENOENT, -EINVAL. */
int wl_param_set(const char *module, const char *name, const char *value);

#endif /* WL_MODULE_H */
