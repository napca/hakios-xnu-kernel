#pragma once
#include <linux/device.h>
struct regulator { int unused; };
struct regulator_bulk_data { const char *supply; struct regulator *consumer; };
int devm_regulator_bulk_get(struct device *, int, struct regulator_bulk_data *);
static inline int regulator_bulk_enable(int n, struct regulator_bulk_data *r) { return 0; }
static inline int regulator_bulk_disable(int n, struct regulator_bulk_data *r) { return 0; }
