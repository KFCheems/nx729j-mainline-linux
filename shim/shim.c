/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Bare-metal FDT swapper shim for Nubia RedMagic 8 Pro (NX729J).
 * Splices ABL's dynamic /memory and /chosen/linux,initrd-{start,end} from the
 * stock DTB (passed in x0) into our embedded mainline SM8550 DTB.
 */

#include <stddef.h>
#include <stdint.h>
#include "libfdt.h"

#define SRC_DTB_OFFSET   0x040000UL
#define DST_DTB_OFFSET   0x100000UL
#define DST_DTB_MAXSIZE  0x080000U   /* 512 KiB */

#ifndef SHIM_CMDLINE
#define SHIM_CMDLINE "rdinit=/nxinit nokaslr panic=0 clk_ignore_unused pd_ignore_unused loglevel=8"
#endif

/* Minimal freestanding string/mem helpers needed by libfdt */
#ifndef HOST_TEST
void *memcpy(void *dst, const void *src, size_t n)
{
	unsigned char *d = dst;
	const unsigned char *s = src;
	while (n--)
		*d++ = *s++;
	return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
	unsigned char *d = dst;
	const unsigned char *s = src;
	if (d < s) {
		while (n--)
			*d++ = *s++;
	} else if (d > s) {
		d += n;
		s += n;
		while (n--)
			*--d = *--s;
	}
	return dst;
}

void *memset(void *dst, int c, size_t n)
{
	unsigned char *d = dst;
	while (n--)
		*d++ = (unsigned char)c;
	return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
	const unsigned char *pa = a, *pb = b;
	while (n--) {
		if (*pa != *pb)
			return (int)*pa - (int)*pb;
		pa++;
		pb++;
	}
	return 0;
}

void *memchr(const void *s, int c, size_t n)
{
	const unsigned char *p = s;
	while (n--) {
		if (*p == (unsigned char)c)
			return (void *)p;
		p++;
	}
	return NULL;
}

size_t strlen(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

size_t strnlen(const char *s, size_t maxlen)
{
	size_t n = 0;
	while (n < maxlen && s[n])
		n++;
	return n;
}

char *strchr(const char *s, int c)
{
	while (*s) {
		if (*s == (char)c)
			return (char *)s;
		s++;
	}
	return (c == 0) ? (char *)s : NULL;
}

char *strrchr(const char *s, int c)
{
	const char *last = NULL;
	do {
		if (*s == (char)c)
			last = s;
	} while (*s++);
	return (char *)last;
}

int strcmp(const char *a, const char *b)
{
	while (*a && (*a == *b)) {
		a++;
		b++;
	}
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
	while (n--) {
		if (*a != *b || !*a)
			return (int)(unsigned char)*a - (int)(unsigned char)*b;
		a++;
		b++;
	}
	return 0;
}
#endif

static void copy_prop_if_present(const void *orig_fdt, int orig_node,
				 void *dst_fdt, int dst_node,
				 const char *prop_name)
{
	int len = 0;
	const void *val = fdt_getprop(orig_fdt, orig_node, prop_name, &len);
	if (val && len > 0)
		fdt_setprop(dst_fdt, dst_node, prop_name, val, len);
}

void *shim_merge_fdt(const void *orig_fdt, const void *src_fdt, void *dst_fdt)
{
	int ret;
	int orig_mem, dst_mem;
	int orig_chosen, dst_chosen;

	ret = fdt_open_into(src_fdt, dst_fdt, DST_DTB_MAXSIZE);
	if (ret < 0)
		return (void *)orig_fdt;

	/* 1. Copy /memory reg from ABL-patched stock DTB */
	if (orig_fdt && fdt_check_header(orig_fdt) == 0) {
		orig_mem = fdt_path_offset(orig_fdt, "/memory");
		if (orig_mem < 0)
			orig_mem = fdt_node_offset_by_prop_value(orig_fdt, -1, "device_type", "memory", 7);

		dst_mem = fdt_path_offset(dst_fdt, "/memory");
		if (dst_mem < 0)
			dst_mem = fdt_node_offset_by_prop_value(dst_fdt, -1, "device_type", "memory", 7);
		if (dst_mem < 0) {
			dst_mem = fdt_add_subnode(dst_fdt, 0, "memory");
			if (dst_mem >= 0)
				fdt_setprop_string(dst_fdt, dst_mem, "device_type", "memory");
		}

		if (orig_mem >= 0 && dst_mem >= 0) {
			copy_prop_if_present(orig_fdt, orig_mem, dst_fdt, dst_mem, "reg");
		}

		/* 2. Copy initrd start/end (and record orig_fdt address) into /chosen */
		orig_chosen = fdt_path_offset(orig_fdt, "/chosen");
		dst_chosen = fdt_path_offset(dst_fdt, "/chosen");
		if (dst_chosen < 0)
			dst_chosen = fdt_add_subnode(dst_fdt, 0, "chosen");

		if (dst_chosen >= 0) {
			if (orig_chosen >= 0) {
				copy_prop_if_present(orig_fdt, orig_chosen, dst_fdt, dst_chosen, "linux,initrd-start");
				copy_prop_if_present(orig_fdt, orig_chosen, dst_fdt, dst_chosen, "linux,initrd-end");
				/* Save original ABL bootargs under a debug property */
				int blen = 0;
				const void *bval = fdt_getprop(orig_fdt, orig_chosen, "bootargs", &blen);
				if (bval && blen > 0)
					fdt_setprop(dst_fdt, dst_chosen, "nx729j,abl-bootargs", bval, blen);
			}
			/* Always enforce clean mainline bootargs (avoids Android fw_devlink.strict=1 etc.) */
			fdt_setprop_string(dst_fdt, dst_chosen, "bootargs", SHIM_CMDLINE);
			fdt_setprop_u64(dst_fdt, dst_chosen, "nx729j,abl-fdt-addr", (uint64_t)(uintptr_t)orig_fdt);
		}
	}

	fdt_pack(dst_fdt);
	return dst_fdt;
}

void *shim_main(const void *orig_fdt, uintptr_t base)
{
	const void *src_fdt = (const void *)(base + SRC_DTB_OFFSET);
	void *dst_fdt = (void *)(base + DST_DTB_OFFSET);
	return shim_merge_fdt(orig_fdt, src_fdt, dst_fdt);
}
