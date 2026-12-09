#pragma once
#include_next <linux/of.h>
static inline int of_property_read_u8_array(const struct device_node *n, const char *s, u8 *out, size_t count) { return -EINVAL; }
static inline int of_property_read_u8(const struct device_node *n, const char *s, u8 *out) { return -EINVAL; }
static inline int of_property_read_string_index(const struct device_node *n, const char *s, int i, const char **out) { return -EINVAL; }
