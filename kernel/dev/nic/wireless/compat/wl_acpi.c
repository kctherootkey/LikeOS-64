/* LikeOS wireless compat layer -- ACPI method evaluation with the
 * conventional object layout (see wl/misc.h), over the LikeOS ACPI device
 * layer (kernel/hal/acpi_dev.h).
 *
 * A result tree is converted into one allocation: the union acpi_object
 * array first, then the strings and buffers it points into, so ACPI_FREE
 * (kfree) of the top object frees everything, as drivers expect.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
/* The LikeOS ACPI layer first: some of its names are redefined by the
 * compat headers for driver code. */
#include <kernel/hal/acpi_dev.h>
#include <wl/compat.h>

void *wl_acpi_pci_handle(pci_device_t *native);

void *wl_acpi_pci_handle(pci_device_t *native)
{
	struct acpi_device *adev;
	void *h;

	if (!acpi_dev_ready())
		return NULL;
	adev = acpi_pci_find_companion(native);
	if (!adev)
		return NULL;
	h = adev->handle;
	acpi_dev_put(adev);
	return h;
}

/* Bytes the converted tree needs: objects and payloads. */
static int wl_acpi_measure(const struct acpi_value *v, size_t *objs,
			   size_t *data, int depth)
{
	if (depth > 8)
		return -EINVAL;
	(*objs)++;
	switch (v->type) {
	case ACPI_VALUE_STRING:
		*data += (size_t)v->length + 1;
		break;
	case ACPI_VALUE_BUFFER:
		*data += v->length;
		break;
	case ACPI_VALUE_PACKAGE:
		for (u32 i = 0; i < v->length; i++)
			if (wl_acpi_measure(&v->elements[i], objs, data,
					    depth + 1))
				return -EINVAL;
		break;
	default:
		break;
	}
	return 0;
}

struct wl_acpi_fill {
	union acpi_object *next_obj;
	u8 *next_data;
};

/* Fill `o' from `v'; package elements are laid out contiguously. */
static void wl_acpi_fill_one(struct wl_acpi_fill *f, union acpi_object *o,
			     const struct acpi_value *v)
{
	kmemset(o, 0, sizeof(*o));
	switch (v->type) {
	case ACPI_VALUE_INTEGER:
		o->integer.type = ACPI_TYPE_INTEGER;
		o->integer.value = v->integer;
		break;
	case ACPI_VALUE_STRING:
		o->string.type = ACPI_TYPE_STRING;
		o->string.length = v->length;
		o->string.pointer = (char *)f->next_data;
		kmemcpy(f->next_data, v->string, v->length);
		f->next_data[v->length] = 0;
		f->next_data += v->length + 1;
		break;
	case ACPI_VALUE_BUFFER:
		o->buffer.type = ACPI_TYPE_BUFFER;
		o->buffer.length = v->length;
		o->buffer.pointer = f->next_data;
		kmemcpy(f->next_data, v->buffer, v->length);
		f->next_data += v->length;
		break;
	case ACPI_VALUE_PACKAGE: {
		union acpi_object *elems = f->next_obj;

		o->package.type = ACPI_TYPE_PACKAGE;
		o->package.count = v->length;
		o->package.elements = elems;
		f->next_obj += v->length;
		for (u32 i = 0; i < v->length; i++)
			wl_acpi_fill_one(f, &elems[i], &v->elements[i]);
		break;
	}
	case ACPI_VALUE_REFERENCE:
		o->reference.type = ACPI_TYPE_LOCAL_REFERENCE;
		o->reference.actual_type = ACPI_TYPE_ANY;
		o->reference.handle = v->handle;
		break;
	default:
		o->type = ACPI_TYPE_ANY;
		break;
	}
}

static union acpi_object *wl_acpi_convert(const struct acpi_value *v)
{
	size_t objs = 0, data = 0, bytes;
	struct wl_acpi_fill f;
	union acpi_object *root;

	if (wl_acpi_measure(v, &objs, &data, 0))
		return NULL;
	bytes = objs * sizeof(union acpi_object) + data;
	root = wl_kmalloc(bytes, GFP_KERNEL | __GFP_ZERO);
	if (!root)
		return NULL;
	f.next_obj = root + 1;
	f.next_data = (u8 *)(root + objs);
	wl_acpi_fill_one(&f, root, v);
	return root;
}

/* The reverse, for arguments: conventional objects into acpi_value
 * (strings and buffers pointed to, not copied).  Depth-limited. */
static int wl_acpi_arg(const union acpi_object *o, struct acpi_value *v,
		       int depth)
{
	kmemset(v, 0, sizeof(*v));
	switch (o->type) {
	case ACPI_TYPE_INTEGER:
		v->type = ACPI_VALUE_INTEGER;
		v->integer = o->integer.value;
		return 0;
	case ACPI_TYPE_STRING:
		v->type = ACPI_VALUE_STRING;
		v->length = o->string.length;
		v->string = o->string.pointer;
		return 0;
	case ACPI_TYPE_BUFFER:
		v->type = ACPI_VALUE_BUFFER;
		v->length = o->buffer.length;
		v->buffer = o->buffer.pointer;
		return 0;
	case ACPI_TYPE_PACKAGE:
		if (depth > 4 || o->package.count > 64)
			return -EINVAL;
		v->type = ACPI_VALUE_PACKAGE;
		v->length = o->package.count;
		v->elements = o->package.count ?
				      wl_kmalloc(o->package.count * sizeof(*v),
						 GFP_KERNEL | __GFP_ZERO) :
				      NULL;
		if (o->package.count && !v->elements)
			return -ENOMEM;
		for (u32 i = 0; i < o->package.count; i++)
			if (wl_acpi_arg(&o->package.elements[i], &v->elements[i],
					depth + 1))
				return -EINVAL;
		return 0;
	default:
		return -EINVAL;
	}
}

static void wl_acpi_arg_free(struct acpi_value *v)
{
	if (v->type == ACPI_VALUE_PACKAGE && v->elements) {
		for (u32 i = 0; i < v->length; i++)
			wl_acpi_arg_free(&v->elements[i]);
		wl_kfree(v->elements);
		v->elements = NULL;
	}
}

static acpi_status wl_acpi_status(int rc)
{
	switch (rc) {
	case 0:
		return AE_OK;
	case -ENOENT:
		return AE_NOT_FOUND;
	case -ENOMEM:
		return AE_NO_MEMORY;
	case -EPROTO:
		return AE_TYPE;
	case -EINVAL:
		return AE_BAD_PARAMETER;
	default:
		return AE_ERROR;
	}
}

acpi_status acpi_evaluate_object_typed(acpi_handle handle,
				       acpi_string pathname,
				       struct acpi_object_list *args,
				       struct acpi_buffer *ret,
				       acpi_object_type type)
{
	struct acpi_value argv[7], *out = NULL;
	union acpi_object *obj;
	int nargs = 0, rc;

	might_sleep();
	if (!acpi_dev_ready())
		return AE_NOT_FOUND;
	if (args) {
		if (args->count > 7)
			return AE_BAD_PARAMETER;
		for (u32 i = 0; i < args->count; i++) {
			rc = wl_acpi_arg(&args->pointer[i], &argv[i], 0);
			nargs = (int)i + 1;
			if (rc)
				goto out_args;
		}
	}
	rc = acpi_evaluate(handle, pathname, nargs ? argv : NULL, nargs,
			   ret ? &out : NULL);
	if (rc)
		goto out_args;
	if (!ret) {
		acpi_value_free(out);
		goto out_args;
	}
	if (!out) {
		ret->length = 0;
		goto out_args;
	}
	obj = wl_acpi_convert(out);
	acpi_value_free(out);
	if (!obj) {
		rc = -ENOMEM;
		goto out_args;
	}
	if (type != ACPI_TYPE_ANY && obj->type != type) {
		wl_kfree(obj);
		rc = -EPROTO;
		goto out_args;
	}
	if (ret->length == ACPI_ALLOCATE_BUFFER) {
		ret->pointer = obj;
		ret->length = sizeof(*obj);
	} else {
		/* A caller buffer: only a flat object fits by value. */
		if (ret->length < sizeof(*obj) || !ret->pointer ||
		    obj->type == ACPI_TYPE_PACKAGE ||
		    obj->type == ACPI_TYPE_STRING ||
		    obj->type == ACPI_TYPE_BUFFER) {
			wl_kfree(obj);
			rc = -EINVAL;
			goto out_args;
		}
		kmemcpy(ret->pointer, obj, sizeof(*obj));
		wl_kfree(obj);
	}
out_args:
	for (int i = 0; i < nargs; i++)
		wl_acpi_arg_free(&argv[i]);
	return wl_acpi_status(rc);
}

acpi_status acpi_evaluate_object(acpi_handle handle, acpi_string pathname,
				 struct acpi_object_list *args,
				 struct acpi_buffer *ret)
{
	return acpi_evaluate_object_typed(handle, pathname, args, ret,
					  ACPI_TYPE_ANY);
}

acpi_status wl_acpi_evaluate_integer(acpi_handle handle, acpi_string pathname,
				     struct acpi_object_list *args,
				     unsigned long long *data)
{
	struct acpi_buffer buf = { .length = ACPI_ALLOCATE_BUFFER };
	union acpi_object *obj;
	acpi_status st;

	st = acpi_evaluate_object_typed(handle, pathname, args, &buf,
					ACPI_TYPE_INTEGER);
	if (ACPI_FAILURE(st))
		return st;
	obj = buf.pointer;
	*data = obj->integer.value;
	wl_kfree(obj);
	return AE_OK;
}

acpi_status acpi_get_handle(acpi_handle parent, acpi_string pathname,
			    acpi_handle *ret)
{
	void *h;

	if (!ret || !pathname || !acpi_dev_ready())
		return AE_BAD_PARAMETER;
	h = acpi_get_handle_by_path(parent, pathname);
	if (!h)
		return AE_NOT_FOUND;
	*ret = h;
	return AE_OK;
}

bool wl_acpi_has_method(acpi_handle handle, char *name)
{
	return acpi_dev_ready() && handle && (acpi_has_method)(handle, name);
}

union acpi_object *wl_acpi_evaluate_dsm(acpi_handle handle,
					const guid_t *guid, u64 rev, u64 func,
					union acpi_object *argv4)
{
	struct acpi_value arg, *out = NULL;
	union acpi_object *obj;
	int rc;

	might_sleep();
	if (!handle || !guid || !acpi_dev_ready())
		return NULL;
	if (argv4 && wl_acpi_arg(argv4, &arg, 0)) {
		wl_acpi_arg_free(&arg);
		return NULL;
	}
	rc = (acpi_evaluate_dsm)(handle, guid->b, rev, func,
				 argv4 ? &arg : NULL, &out);
	if (argv4)
		wl_acpi_arg_free(&arg);
	if (rc || !out) {
		acpi_value_free(out);
		return NULL;
	}
	obj = wl_acpi_convert(out);
	acpi_value_free(out);
	return obj;
}

bool wl_acpi_check_dsm(acpi_handle handle, const guid_t *guid, u64 rev,
		       u64 funcs)
{
	if (!handle || !guid || !acpi_dev_ready())
		return 0;
	return (acpi_check_dsm)(handle, guid->b, rev, funcs) != 0;
}
