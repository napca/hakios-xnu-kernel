#pragma once
#include <linux/notifier.h>
struct qcom_ssr_notify_data { bool crashed; };
enum { QCOM_SSR_BEFORE_POWERUP, QCOM_SSR_AFTER_POWERUP, QCOM_SSR_BEFORE_SHUTDOWN, QCOM_SSR_AFTER_SHUTDOWN };
/* The kernel owns the modem; this layer never subscribes to or controls it. */
static inline void *qcom_register_ssr_notifier(const char *name, struct notifier_block *nb) { return nb; }
static inline int qcom_unregister_ssr_notifier(void *cookie, struct notifier_block *nb) { return 0; }
