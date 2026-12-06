/*
 * Just enough flattened-device-tree parsing to find what ABL put in
 * /chosen (initrd location). Big-endian, 4-byte aligned tokens.
 */
#include "fdt.h"

#define FDT_MAGIC	0xd00dfeed
#define FDT_BEGIN_NODE	1
#define FDT_END_NODE	2
#define FDT_PROP	3
#define FDT_NOP		4
#define FDT_END		9

static uint32_t be32(uintptr_t a)
{
	return __builtin_bswap32(*(volatile uint32_t *)a);
}

static int streq(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

static uintptr_t align4(uintptr_t a)
{
	return (a + 3) & ~3UL;
}

static uintptr_t skip_str(uintptr_t p)
{
	/* byte loads are fine on Device memory as long as they are aligned to 1 */
	while (*(volatile char *)p)
		p++;
	return p + 1;
}

/* The value of a /chosen property: address and length, or 0. */
static uintptr_t chosen_prop(uintptr_t fdt, const char *prop, uint32_t *len_out)
{
	if (!fdt || be32(fdt) != FDT_MAGIC)
		return 0;
	uintptr_t p = fdt + be32(fdt + 8);		/* off_dt_struct */
	uintptr_t strings = fdt + be32(fdt + 12);	/* off_dt_strings */
	int depth = 0, in_chosen = 0;

	for (;;) {
		uint32_t tok = be32(p);
		p += 4;
		switch (tok) {
		case FDT_BEGIN_NODE: {
			const char *name = (const char *)p;
			depth++;
			in_chosen = depth == 2 && streq(name, "chosen");
			p = align4(skip_str(p));
			break;
		}
		case FDT_END_NODE:
			if (in_chosen)
				return 0;
			depth--;
			break;
		case FDT_PROP: {
			uint32_t len = be32(p), nameoff = be32(p + 4);
			uintptr_t val = p + 8;
			if (in_chosen && streq((const char *)(strings + nameoff), prop)) {
				*len_out = len;
				return val;
			}
			p = align4(val + len);
			break;
		}
		case FDT_NOP:
			break;
		default:	/* FDT_END or garbage */
			return 0;
		}
	}
}

int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out)
{
	uint32_t len;
	uintptr_t val = chosen_prop(fdt, prop, &len);
	if (!val)
		return 0;
	if (len == 4)
		*out = be32(val);
	else if (len == 8)
		*out = (uint64_t)be32(val) << 32 | be32(val + 4);
	else
		return 0;
	return 1;
}

int fdt_chosen_set_u64(uintptr_t fdt, const char *prop, uint64_t v)
{
	uint32_t len;
	uintptr_t val = chosen_prop(fdt, prop, &len);
	if (!val)
		return 0;
	if (len == 4) {
		if (v >> 32)
			return 0;
		*(volatile uint32_t *)val = __builtin_bswap32((uint32_t)v);
	} else if (len == 8) {
		*(volatile uint32_t *)val = __builtin_bswap32((uint32_t)(v >> 32));
		*(volatile uint32_t *)(val + 4) = __builtin_bswap32((uint32_t)v);
	} else {
		return 0;
	}
	return 1;
}

int fdt_chosen_contains(uintptr_t fdt, const char *prop, const char *needle)
{
	uint32_t len;
	uintptr_t val = chosen_prop(fdt, prop, &len);
	if (!val)
		return 0;
	for (uint32_t i = 0; i < len; i++) {
		uint32_t j = 0;
		while (needle[j] && i + j < len && *(volatile const char *)(val + i + j) == needle[j])
			j++;
		if (!needle[j])
			return 1;
	}
	return 0;
}

uint32_t fdt_size(uintptr_t fdt)
{
	return fdt && be32(fdt) == FDT_MAGIC ? be32(fdt + 4) : 0;
}

static void put_be32(uintptr_t a, uint32_t v)
{
	*(volatile uint32_t *)a = __builtin_bswap32(v);
}

static void copy_bytes(uintptr_t dst, uintptr_t src, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		*(volatile uint8_t *)(dst + i) = *(volatile const uint8_t *)(src + i);
}

uint32_t fdt_copy_with_reserve(uintptr_t src, uintptr_t dst, uint64_t base, uint64_t size, uint32_t room)
{
	if (be32(src) != FDT_MAGIC || be32(src + 20) < 17)
		return 0;
	uint32_t rsv = be32(src + 16), st = be32(src + 8), st_size = be32(src + 36);
	uint32_t str = be32(src + 12), str_size = be32(src + 32);
	/* the old reserve map, up to its (0, 0) terminator */
	uint32_t n = 0;
	while (n < 64 && (be32(src + rsv + 16 * n) | be32(src + rsv + 16 * n + 4) |
			  be32(src + rsv + 16 * n + 8) | be32(src + rsv + 16 * n + 12)))
		n++;
	if (n == 64)
		return 0;
	uint32_t new_rsv = 40, new_st = new_rsv + 16 * (n + 2);
	uint32_t new_str = new_st + st_size, total = new_str + str_size;
	if (total > room)
		return 0;
	copy_bytes(dst, src, 40);
	copy_bytes(dst + new_rsv, src + rsv, 16 * n);
	uintptr_t e = dst + new_rsv + 16 * n;
	put_be32(e, (uint32_t)(base >> 32));
	put_be32(e + 4, (uint32_t)base);
	put_be32(e + 8, (uint32_t)(size >> 32));
	put_be32(e + 12, (uint32_t)size);
	for (int i = 16; i < 32; i += 4)
		put_be32(e + i, 0);
	copy_bytes(dst + new_st, src + st, st_size);
	copy_bytes(dst + new_str, src + str, str_size);
	put_be32(dst + 4, total);
	put_be32(dst + 8, new_st);
	put_be32(dst + 12, new_str);
	put_be32(dst + 16, new_rsv);
	return total;
}
