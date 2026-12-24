#pragma once
#include <stdint.h>

/* Minimal read-only flattened device tree lookups. */
int fdt_ok(uintptr_t dtb);
uint32_t fdt_size(uintptr_t dtb);
/* Find property `prop` of the node at `path` ("/", "/memory", "/chosen").
 * A path component matches a node name with or without its "@unit".
 * Returns a pointer to the value and sets *len, or 0. */
const void *fdt_prop(uintptr_t dtb, const char *path, const char *prop, uint32_t *len);
uint32_t fdt_be32(const void *p);
int fdt_reserved(uintptr_t dtb, void (*cb)(uint64_t base, uint64_t size, int nomap, void *ctx), void *ctx);
