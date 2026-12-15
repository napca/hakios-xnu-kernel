#pragma once
#include <linux/err.h>
struct nvmem_cell;
static inline struct nvmem_cell *devm_nvmem_cell_get(struct device *d, const char *n) { return ERR_PTR(-ENOENT); }
static inline void *nvmem_cell_read(struct nvmem_cell *c, size_t *n) { return ERR_PTR(-ENOENT); }
