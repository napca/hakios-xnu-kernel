#pragma once
#include <linux/err.h>
struct pwrseq_desc { int unused; };
static inline struct pwrseq_desc *devm_pwrseq_get(struct device *dev, const char *name) { return ERR_PTR(-EPROBE_DEFER); }
static inline int pwrseq_power_on(struct pwrseq_desc *p) { return 0; }
static inline int pwrseq_power_off(struct pwrseq_desc *p) { return 0; }
