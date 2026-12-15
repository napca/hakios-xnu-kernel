#pragma once
#include <linux/device.h>
struct clk { int unused; };
struct clk_bulk_data { const char *id; struct clk *clk; };
int devm_clk_bulk_get_optional(struct device *, int, struct clk_bulk_data *);
static inline int clk_bulk_prepare_enable(int n, struct clk_bulk_data *c) { return 0; }
static inline void clk_bulk_disable_unprepare(int n, struct clk_bulk_data *c) { }
