#pragma once
#include <linux/of.h>
#include <linux/device.h>
const void *device_get_match_data(const struct device *);
static inline int of_dma_configure(struct device *d, struct device_node *n, bool force) { return -ENODEV; }
