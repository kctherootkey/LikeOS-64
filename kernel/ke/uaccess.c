// LikeOS -- user-memory access primitives.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/fs/icache.h>
#include <kernel/net/net.h>
#include <kernel/ke/uaccess_range.h>

/* The whole range [ptr, ptr + len) must be user memory: start above the
 * low guard, end at or below the top of the user half (overflow-safe, see
 * uaccess_range.h).  Checking only where a range starts let a long enough
 * length carry it into the kernel half. */
bool validate_user_ptr(uint64_t ptr, size_t len)
{
	/* An empty range touches nothing: any address of the user half is
	 * fine for it, the low guard (NULL) included -- read(fd, NULL, 0)
	 * and a zero-length datagram from a NULL buffer succeed, as they do
	 * everywhere. */
	if (!len)
		return ptr < UACCESS_USER_LIMIT;
	return user_range_ok(ptr, (uint64_t)len);
}

// SMAP-aware copy from user space to kernel space
// Returns 0 on success, -EFAULT on failure
int copy_from_user(void *kernel_dst, const void *user_src, size_t len)
{
	/* Destination must be a kernel address, not user space */
	WARN_ON((uint64_t)kernel_dst < 0x8000000000000000UL &&
		(uint64_t)kernel_dst >= 0x1000UL);
	/* Nothing to copy: nothing to fault on, whatever the pointers. */
	if (len == 0)
		return 0;
	if (!validate_user_ptr((uint64_t)user_src, len)) {
		return -EFAULT;
	}
	if (!kernel_dst) {
		return -EFAULT;
	}

	/* Same kill-mid-syscall safety net as in copy_to_user — see the long
     * comment there.  If the current task can't own user memory (zombied,
     * exited, or pml4 freed), CR3 holds the kernel-only PML4 and any
     * dereference of user_src would page-fault into kernel_oops.  Return
     * -EFAULT so the caller's normal error path runs instead. */
	{
		task_t *cur = sched_current();
		if (!cur || cur->privilege != TASK_USER || cur->pml4 == NULL ||
		    cur->has_exited || cur->state == TASK_ZOMBIE) {
			return -EFAULT;
		}
	}
	/* Every byte must be one the process could read itself: a PROT_NONE
	 * page is refused here, since the kernel's own access would not be,
	 * and a hole is an error rather than a fault mid-copy.  The
	 * destination is cleared then: a caller that does not look at the
	 * result must never go on with stale kernel bytes. */
	if (mm_user_access_prefix((uint64_t)user_src, len, 1) != len) {
		mm_memset(kernel_dst, 0, len);
		return -EFAULT;
	}

	// Temporarily allow supervisor access to user pages (SMAP bypass)
	smap_disable();
	mm_memcpy(kernel_dst, user_src, len);
	// Re-enable SMAP protection
	smap_enable();
	return 0;
}

// SMAP-aware copy from kernel space to user space
// Returns 0 on success, -EFAULT on failure
int copy_to_user(void *user_dst, const void *kernel_src, size_t len)
{
	/* Destination must be a user-space address */
	WARN_ON((uint64_t)user_dst >= 0x8000000000000000UL);
	/* Nothing to copy: nothing to fault on, whatever the pointers. */
	if (len == 0)
		return 0;
	if (!validate_user_ptr((uint64_t)user_dst, len)) {
		return -EFAULT;
	}
	if (!kernel_src) {
		return -EFAULT;
	}

	/* Safety net for the "task was killed mid-syscall" race:
     *
     * If a user task is SIGKILL'd (or otherwise zombied) while suspended
     * inside a syscall via sched_schedule(), its pml4 may have been freed
     * by mm_destroy_address_space() on the killer's CPU.  The scheduler's
     * switch_address_space() then falls back to g_kernel_pml4 on resume
     * (cur->pml4 ? cur->pml4 : g_kernel_pml4), so CR3 holds the kernel-only
     * PML4 with no user mappings.  The original syscall handler still has
     * the user pointer in registers and calls copy_to_user() — which would
     * page-fault in kernel mode on a user address (cr2 < kernel base),
     * with current_task pointing to a kernel-thread fallback so
     * exception_handler can't even route it to SIGSEGV: that path
     * matches "kernel-mode + user addr + current_task is kernel thread",
     * goes to kernel_oops, and we lose the whole system.
     *
     * sched_schedule()'s zombie self-check above is the primary guard;
     * this is a backstop for any path that somehow reaches us with a
     * current task that can't own user memory (no pml4, exited, or
     * zombied since the syscall began).  Fail with -EFAULT — the caller
     * just sees a normal copy failure instead of an oops. */
	{
		task_t *cur = sched_current();
		if (!cur || cur->privilege != TASK_USER || cur->pml4 == NULL ||
		    cur->has_exited || cur->state == TASK_ZOMBIE) {
			return -EFAULT;
		}
	}
	/* As in copy_from_user(): no byte into a PROT_NONE page or a hole. */
	if (mm_user_access_prefix((uint64_t)user_dst, len, 1) != len)
		return -EFAULT;
	/* Nor into a page the program cannot write: a read-only mapping is
	 * an error to report, not a fault that ends the process.  Programs
	 * rely on it -- a system call pointed at a page is how they check
	 * that the page really is read-only. */
	if (!mm_user_make_writable((uint64_t)user_dst, len))
		return -EFAULT;

	// Temporarily allow supervisor access to user pages (SMAP bypass)
	smap_disable();
	mm_memcpy(user_dst, kernel_src, len);
	// Re-enable SMAP protection
	smap_enable();
	return 0;
}

// Safe string length (bounded) from user space (SMAP-aware)
int user_strnlen(const char *user_str, size_t max_len, size_t *out_len)
{
	if (!user_str || !out_len) {
		return -EFAULT;
	}
	/* `max_len' is a limit, not the string's size: the scan stops at the
	 * NUL.  Only the part of it that is user address space is looked at;
	 * a string still unterminated where user space ends is a bad address,
	 * one longer than the limit is too long. */
	uint64_t room = user_range_room((uint64_t)user_str);
	if (room == 0)
		return -EFAULT;
	size_t scan = (uint64_t)max_len > room ? (size_t)room : max_len;
	size_t i = 0;

	/* A page at a time: each one the scan reaches must be one the process
	 * could read (no PROT_NONE page, no hole) -- and only those it
	 * reaches, since the string ends wherever its NUL is. */
	while (i < scan) {
		uint64_t at = (uint64_t)user_str + i;
		size_t stop = i + (size_t)(PAGE_SIZE - (at & (PAGE_SIZE - 1)));

		if (stop > scan)
			stop = scan;
		if (mm_user_access_prefix(at, 1, 1) != 1)
			return -EFAULT;
		// Temporarily allow user memory access
		smap_disable();
		for (; i < stop; i++) {
			if (user_str[i] == '\0') {
				smap_enable();
				*out_len = i;
				return 0;
			}
		}
		smap_enable();
	}
	return scan < max_len ? -EFAULT : -EINVAL; // Too long
}

bool user_access_ok(uint64_t ptr, size_t len)
{
	if (!validate_user_ptr(ptr, len))
		return false;
	return !len || mm_user_access_prefix(ptr, len, 1) == len;
}

int copy_user_string(const char *user_str, size_t max_len,
		     char **out_str, size_t *out_len)
{
	if (!user_str || !out_str) {
		return -EFAULT;
	}

	size_t len = 0;
	int ret = user_strnlen(user_str, max_len, &len);
	if (ret != 0) {
		return ret;
	}

	char *kstr = (char *)kalloc(len + 1);
	if (!kstr) {
		return -ENOMEM;
	}
	// Use copy_from_user for SMAP-aware copy
	if (copy_from_user(kstr, user_str, len) != 0) {
		kfree(kstr);
		return -EFAULT;
	}
	kstr[len] = '\0';

	*out_str = kstr;
	if (out_len) {
		*out_len = len;
	}
	return 0;
}

// Helper: Copy a user path string into a kernel buffer of `kbuf_size' bytes
// (a path buffer, PATHBUF_SIZE), terminating NUL included: a path of up to
// kbuf_size - 1 bytes fits.  No allocation.  0, -EFAULT, or -ENAMETOOLONG
// for a string that does not fit.
int copy_user_path(const char *user_path, char *kbuf, size_t kbuf_size)
{
	if (!kbuf || kbuf_size < 2) {
		return -EINVAL;
	}
	if (!user_path)
		return -EFAULT;
	size_t len = 0;
	int ret = user_strnlen(user_path, kbuf_size, &len);
	if (ret == -EINVAL)
		return -ENAMETOOLONG; /* no NUL in the first kbuf_size bytes */
	if (ret != 0)
		return ret;
	if (len >= kbuf_size)
		return -ENAMETOOLONG;
	if (copy_from_user(kbuf, user_path, len) != 0)
		return -EFAULT;
	kbuf[len] = '\0';
	return 0;
}

void free_user_string_array(char **arr)
{
	if (!arr) {
		return;
	}
	for (size_t i = 0; arr[i]; i++) {
		kfree(arr[i]);
	}
	kfree(arr);
}

int copy_user_string_array(const char *const *user_arr, size_t *count_left,
			   size_t *bytes_left, char ***out_arr)
{
	if (!out_arr || !count_left || !bytes_left) {
		return -EFAULT;
	}
	*out_arr = NULL;

	if (!user_arr) {
		return 0;
	}

	/* How many entries: the pointers up to the NULL, no more than the
	 * budget allows (a longer array is E2BIG before anything is
	 * allocated for it).  Element i is read only once its own address is
	 * known to be user memory: copy_from_user checks it first. */
	size_t n = 0;
	for (;;) {
		const char *user_str;

		if (copy_from_user(&user_str, &user_arr[n], sizeof(user_str)))
			return -EFAULT;
		if (!user_str)
			break;
		if (n >= *count_left)
			return -E2BIG;
		n++;
	}

	char **karr = (char **)kalloc((n + 1) * sizeof(char *));
	if (!karr) {
		return -ENOMEM;
	}
	mm_memset(karr, 0, (n + 1) * sizeof(char *));

	size_t bytes = *bytes_left;
	size_t i;
	for (i = 0; i < n; i++) {
		const char *user_str;
		if (copy_from_user(&user_str, &user_arr[i], sizeof(user_str))) {
			free_user_string_array(karr);
			return -EFAULT;
		}
		if (!user_str)
			break; /* shortened meanwhile: it ends here */

		/* The NUL has to come within what is left of the budget. */
		size_t len = 0;
		int ret = user_strnlen(user_str, bytes, &len);
		if (ret == -EINVAL || (ret == 0 && len + 1 > bytes)) {
			free_user_string_array(karr);
			return -E2BIG;
		}
		if (ret != 0) {
			free_user_string_array(karr);
			return ret;
		}
		char *kstr = (char *)kalloc(len + 1);
		if (!kstr) {
			free_user_string_array(karr);
			return -ENOMEM;
		}
		if (copy_from_user(kstr, user_str, len) != 0) {
			kfree(kstr);
			free_user_string_array(karr);
			return -EFAULT;
		}
		kstr[len] = '\0';
		karr[i] = kstr;
		bytes -= len + 1;
	}
	*count_left -= i;
	*bytes_left = bytes;
	*out_arr = karr;
	return 0;
}
