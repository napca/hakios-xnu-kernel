#pragma once
#include_next <linux/property.h>
static inline int device_property_read_u32(struct device *d, const char *p, u32 *out) { return -EINVAL; }
