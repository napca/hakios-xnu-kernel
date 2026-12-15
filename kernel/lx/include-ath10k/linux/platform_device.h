#ifndef _LX_ATH10K_PLATFORM_DEVICE_H_
#define _LX_ATH10K_PLATFORM_DEVICE_H_
#include <linux/device.h>
#include <linux/ioport.h>
#include <linux/module.h>

struct platform_device {
	const char *name;
	int id;
	struct device dev;
};
struct platform_driver {
	int (*probe)(struct platform_device *);
	void (*remove)(struct platform_device *);
	void (*shutdown)(struct platform_device *);
	struct device_driver driver;
};
#define to_platform_device(d) container_of(d, struct platform_device, dev)
static inline void platform_set_drvdata(struct platform_device *p, void *v) { dev_set_drvdata(&p->dev, v); }
static inline void *platform_get_drvdata(struct platform_device *p) { return dev_get_drvdata(&p->dev); }
struct resource *platform_get_resource_byname(struct platform_device *, unsigned int, const char *);
int platform_get_irq(struct platform_device *, unsigned int);
int platform_get_irq_byname(struct platform_device *, const char *);
int platform_driver_register(struct platform_driver *);
void platform_driver_unregister(struct platform_driver *);

struct platform_device_info {
 struct fwnode_handle *fwnode;
 struct device *parent;
 const char *name;
 u64 dma_mask;
};
static inline struct platform_device *platform_device_register_full(const struct platform_device_info *i) { return ERR_PTR(-ENODEV); }
static inline void platform_device_unregister(struct platform_device *p) { }
/* The normal Linux initcall section is not executed by XNU. */
#undef module_platform_driver
#define module_platform_driver(drv) \
	int lx_ath10k_platform_start(void) { return platform_driver_register(&(drv)); } \
	void lx_ath10k_platform_stop(void) { platform_driver_unregister(&(drv)); }
int lx_ath10k_platform_start(void);
void lx_ath10k_platform_stop(void);
#endif
