// SPDX-License-Identifier: GPL-2.0-only

#include <linux/iommu.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/version.h>
#include <linux/xarray.h>

#include "nvmev.h"
#include "pci.h"
#include "nvmev_iommu.h"

struct nvmev_iommu_domain {
	struct iommu_domain domain;
	struct xarray mappings;
};

static struct iommu_device nvmev_iommu_dev;
static struct platform_device *nvmev_iommu_pdev;

static struct nvmev_iommu_domain *__to_nvmev_domain(struct iommu_domain *dom)
{
	return container_of(dom, struct nvmev_iommu_domain, domain);
}

static int __nvmev_domain_attach(struct iommu_domain *domain, struct device *dev
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
				 , struct iommu_domain *old
#endif
				 )
{
	return 0;
}

static const struct iommu_domain_ops nvmev_blocking_domain_ops = {
	.attach_dev = __nvmev_domain_attach,
};

static struct iommu_domain nvmev_blocking_domain = {
	.type = IOMMU_DOMAIN_BLOCKED,
	.ops = &nvmev_blocking_domain_ops,
};

static void __nvmev_domain_free(struct iommu_domain *domain)
{
	struct nvmev_iommu_domain *nvmev_dom = __to_nvmev_domain(domain);

	xa_destroy(&nvmev_dom->mappings);
	kfree(nvmev_dom);
}

static int __nvmev_domain_map_pages(struct iommu_domain *domain,
				    unsigned long iova, phys_addr_t paddr,
				    size_t pgsize, size_t pgcount, int prot,
				    gfp_t gfp, size_t *mapped)
{
	struct nvmev_iommu_domain *nvmev_dom = __to_nvmev_domain(domain);
	unsigned long iova_pfn = iova >> PAGE_SHIFT;
	unsigned long pfn = paddr >> PAGE_SHIFT;
	size_t total = pgsize * pgcount;
	size_t npages = total >> PAGE_SHIFT;
	size_t i;
	int ret;

	*mapped = 0;

	if (!IS_ALIGNED(iova, PAGE_SIZE) || !IS_ALIGNED(paddr, PAGE_SIZE) ||
	    !IS_ALIGNED(total, PAGE_SIZE))
		return -EINVAL;

	for (i = 0; i < npages; i++) {
		if (xa_load(&nvmev_dom->mappings, iova_pfn + i)) {
			ret = -EBUSY;
			goto err_unmap;
		}

		ret = xa_err(xa_store(&nvmev_dom->mappings, iova_pfn + i,
				      xa_mk_value(pfn + i), gfp));
		if (ret)
			goto err_unmap;

		*mapped += PAGE_SIZE;
	}

	return 0;

err_unmap:
	while (i--)
		xa_erase(&nvmev_dom->mappings, iova_pfn + i);
	*mapped = 0;
	return ret;
}

static size_t __nvmev_domain_unmap_pages(struct iommu_domain *domain,
					 unsigned long iova, size_t pgsize,
					 size_t pgcount,
					 struct iommu_iotlb_gather *gather)
{
	struct nvmev_iommu_domain *nvmev_dom = __to_nvmev_domain(domain);
	unsigned long iova_pfn = iova >> PAGE_SHIFT;
	size_t total = pgsize * pgcount;
	size_t npages = total >> PAGE_SHIFT;
	size_t unmapped = 0;

	if (!IS_ALIGNED(iova, PAGE_SIZE) || !IS_ALIGNED(total, PAGE_SIZE))
		return 0;

	while (unmapped < npages) {
		if (!xa_erase(&nvmev_dom->mappings, iova_pfn + unmapped))
			break;
		unmapped++;
	}

	return unmapped << PAGE_SHIFT;
}

static phys_addr_t __nvmev_domain_iova_to_phys(struct iommu_domain *domain,
						dma_addr_t iova)
{
	struct nvmev_iommu_domain *nvmev_dom = __to_nvmev_domain(domain);
	void *entry;

	entry = xa_load(&nvmev_dom->mappings, iova >> PAGE_SHIFT);
	if (!entry || !xa_is_value(entry))
		return 0;

	return ((phys_addr_t)xa_to_value(entry) << PAGE_SHIFT) |
	       (iova & ~PAGE_MASK);
}

static const struct iommu_domain_ops nvmev_paging_domain_ops = {
	.attach_dev	= __nvmev_domain_attach,
	.free		= __nvmev_domain_free,
	.map_pages	= __nvmev_domain_map_pages,
	.unmap_pages	= __nvmev_domain_unmap_pages,
	.iova_to_phys	= __nvmev_domain_iova_to_phys,
};

static struct iommu_domain *__nvmev_domain_alloc_paging(void)
{
	struct nvmev_iommu_domain *nvmev_dom;

	nvmev_dom = kzalloc(sizeof(*nvmev_dom), GFP_KERNEL);
	if (!nvmev_dom)
		return ERR_PTR(-ENOMEM);

	nvmev_dom->domain.type = IOMMU_DOMAIN_UNMANAGED;
	nvmev_dom->domain.ops = &nvmev_paging_domain_ops;
	nvmev_dom->domain.pgsize_bitmap = PAGE_SIZE;
	nvmev_dom->domain.geometry.aperture_start = 0;
	nvmev_dom->domain.geometry.aperture_end = ~0UL;
	nvmev_dom->domain.geometry.force_aperture = true;
	xa_init(&nvmev_dom->mappings);

	return &nvmev_dom->domain;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
static struct iommu_domain *
__nvmev_domain_alloc_paging_flags(struct device *dev, u32 flags,
				  const struct iommu_user_data *user_data)
{
	if (flags & ~IOMMU_HWPT_ALLOC_PASID)
		return ERR_PTR(-EOPNOTSUPP);
	if (user_data)
		return ERR_PTR(-EOPNOTSUPP);

	return __nvmev_domain_alloc_paging();
}
#else
static struct iommu_domain *
__nvmev_domain_alloc_paging_dev(struct device *dev)
{
	return __nvmev_domain_alloc_paging();
}
#endif

static bool __nvmev_iommu_capable(struct device *dev, enum iommu_cap cap)
{
	switch (cap) {
	case IOMMU_CAP_CACHE_COHERENCY:
		return true;
	default:
		return false;
	}
}

static struct iommu_device *__nvmev_iommu_probe_device(struct device *dev)
{
	struct pci_dev *pdev;

	if (!dev_is_pci(dev))
		return ERR_PTR(-ENODEV);

	pdev = to_pci_dev(dev);
	if (pci_domain_nr(pdev->bus) == 0)
		return ERR_PTR(-ENODEV);

	return &nvmev_iommu_dev;
}

static void __nvmev_iommu_release_device(struct device *dev)
{
}

static struct iommu_group *__nvmev_iommu_device_group(struct device *dev)
{
	return generic_device_group(dev);
}

static const struct iommu_ops nvmev_iommu_ops = {
	.owner				= THIS_MODULE,
	.default_domain			= &nvmev_blocking_domain,
	.blocked_domain			= &nvmev_blocking_domain,
	.capable			= __nvmev_iommu_capable,
	.probe_device			= __nvmev_iommu_probe_device,
	.release_device			= __nvmev_iommu_release_device,
	.device_group			= __nvmev_iommu_device_group,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
	.domain_alloc_paging_flags	= __nvmev_domain_alloc_paging_flags,
#else
	.domain_alloc_paging		= __nvmev_domain_alloc_paging_dev,
#endif
};

bool NVMEV_IOMMU_INIT(void)
{
	int ret;

	nvmev_iommu_pdev = platform_device_register_simple("nvmev-iommu", -1,
							    NULL, 0);
	if (IS_ERR(nvmev_iommu_pdev)) {
		NVMEV_ERROR("Failed to register IOMMU platform device\n");
		return false;
	}

	ret = iommu_device_sysfs_add(&nvmev_iommu_dev, &nvmev_iommu_pdev->dev,
				     NULL, "nvmev-iommu");
	if (ret) {
		NVMEV_ERROR("Failed to add IOMMU sysfs: %d\n", ret);
		goto err_pdev;
	}

	ret = iommu_device_register(&nvmev_iommu_dev, &nvmev_iommu_ops,
				    &nvmev_iommu_pdev->dev);
	if (ret) {
		NVMEV_ERROR("Failed to register IOMMU device: %d\n", ret);
		goto err_sysfs;
	}

	NVMEV_INFO("IOMMU registered for PCI domain %#06x\n",
		   NVMEV_PCI_DOMAIN_NUM);
	return true;

err_sysfs:
	iommu_device_sysfs_remove(&nvmev_iommu_dev);
err_pdev:
	platform_device_unregister(nvmev_iommu_pdev);
	nvmev_iommu_pdev = NULL;
	return false;
}

void NVMEV_IOMMU_FINAL(void)
{
	if (!nvmev_iommu_pdev)
		return;

	iommu_device_unregister(&nvmev_iommu_dev);
	iommu_device_sysfs_remove(&nvmev_iommu_dev);
	platform_device_unregister(nvmev_iommu_pdev);
	nvmev_iommu_pdev = NULL;

	NVMEV_INFO("IOMMU unregistered\n");
}
