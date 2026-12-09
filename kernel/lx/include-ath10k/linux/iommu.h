#pragma once
#include <linux/device.h>
#include <linux/err.h>
struct iommu_domain { int unused; };
#define IOMMU_READ 1
#define IOMMU_WRITE 2
/* There is no wifi-firmware child; fail closed if that contract changes. */
static inline struct iommu_domain *iommu_paging_domain_alloc(struct device *d) { return ERR_PTR(-ENODEV); }
static inline int iommu_attach_device(struct iommu_domain *d, struct device *v) { return -ENODEV; }
static inline void iommu_detach_device(struct iommu_domain *d, struct device *v) { }
static inline void iommu_domain_free(struct iommu_domain *d) { }
static inline int iommu_map(struct iommu_domain *d, unsigned long i, phys_addr_t p, size_t s, int prot, gfp_t g) { return -ENODEV; }
static inline size_t iommu_unmap(struct iommu_domain *d, unsigned long i, size_t s) { return 0; }
