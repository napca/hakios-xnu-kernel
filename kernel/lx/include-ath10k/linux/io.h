#pragma once
#include_next <linux/io.h>
#include <linux/err.h>
static inline void *devm_memremap(struct device *d, resource_size_t p, size_t n, unsigned long f) { return ERR_PTR(-ENODEV); }
