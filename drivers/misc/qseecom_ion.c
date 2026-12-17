// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal msm-4.9 ION interface for the QSEECOM driver, implemented on top
 * of dma-buf.
 *
 * The secure world only accepts physical addresses, so every buffer handed
 * to it has to be physically contiguous. Buffers allocated by the driver
 * come from the reserved memory region of the QSEECOM device, buffers passed
 * by userspace must come from a contiguous dma-buf heap; ion_phys() refuses
 * anything else, like ION did for non contiguous heaps.
 */

#define pr_fmt(fmt) "QSEECOM: %s: " fmt, __func__

#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/of_reserved_mem.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>

#include "qseecom_ion.h"

static struct device *qseecom_ion_dev;

/* There is a single, stateless client; it just has to be a valid pointer */
static struct {} qseecom_ion_client;

int qseecom_ion_init(struct device *dev)
{
	int ret;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;

	ret = of_reserved_mem_device_init(dev);
	if (ret && ret != -ENODEV)
		return ret;
	if (ret == -ENODEV)
		dev_warn(dev, "no reserved memory, using the default DMA pool\n");

	qseecom_ion_dev = dev;

	return 0;
}

struct ion_client *msm_ion_client_create(const char *name)
{
	if (!qseecom_ion_dev)
		return ERR_PTR(-EPROBE_DEFER);

	return (struct ion_client *)&qseecom_ion_client;
}

void ion_client_destroy(struct ion_client *client)
{
}

struct ion_handle *ion_alloc(struct ion_client *client, size_t len,
			     size_t align, unsigned int heap_id_mask,
			     unsigned int flags)
{
	struct ion_handle *handle;

	if (!len || align > PAGE_SIZE)
		return ERR_PTR(-EINVAL);

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return ERR_PTR(-ENOMEM);

	handle->size = PAGE_ALIGN(len);
	handle->cpu_addr = dma_alloc_coherent(qseecom_ion_dev, handle->size,
					      &handle->dma_addr, GFP_KERNEL);
	if (!handle->cpu_addr) {
		kfree(handle);
		return ERR_PTR(-ENOMEM);
	}

	return handle;
}

struct ion_handle *ion_import_dma_buf_fd(struct ion_client *client, int fd)
{
	struct ion_handle *handle;
	int ret;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return ERR_PTR(-ENOMEM);

	handle->dmabuf = dma_buf_get(fd);
	if (IS_ERR(handle->dmabuf)) {
		ret = PTR_ERR(handle->dmabuf);
		goto err_free;
	}
	handle->size = handle->dmabuf->size;

	handle->attach = dma_buf_attach(handle->dmabuf, qseecom_ion_dev);
	if (IS_ERR(handle->attach)) {
		ret = PTR_ERR(handle->attach);
		goto err_put;
	}

	handle->sgt = dma_buf_map_attachment_unlocked(handle->attach,
						      DMA_BIDIRECTIONAL);
	if (IS_ERR(handle->sgt)) {
		ret = PTR_ERR(handle->sgt);
		goto err_detach;
	}

	return handle;

err_detach:
	dma_buf_detach(handle->dmabuf, handle->attach);
err_put:
	dma_buf_put(handle->dmabuf);
err_free:
	kfree(handle);
	return ERR_PTR(ret);
}

void ion_free(struct ion_client *client, struct ion_handle *handle)
{
	if (IS_ERR_OR_NULL(handle))
		return;

	if (handle->dmabuf) {
		if (handle->vmap_count)
			dma_buf_vunmap_unlocked(handle->dmabuf, &handle->map);
		dma_buf_unmap_attachment_unlocked(handle->attach, handle->sgt,
						  DMA_BIDIRECTIONAL);
		dma_buf_detach(handle->dmabuf, handle->attach);
		dma_buf_put(handle->dmabuf);
	} else {
		dma_free_coherent(qseecom_ion_dev, handle->size,
				  handle->cpu_addr, handle->dma_addr);
	}

	kfree(handle);
}

int ion_phys(struct ion_client *client, struct ion_handle *handle,
	     ion_phys_addr_t *addr, size_t *len)
{
	struct scatterlist *sg;
	phys_addr_t start, next;
	unsigned int i;

	if (IS_ERR_OR_NULL(handle))
		return -EINVAL;

	if (!handle->dmabuf) {
		*addr = handle->dma_addr;
		*len = handle->size;
		return 0;
	}

	start = sg_phys(handle->sgt->sgl);
	next = start;
	for_each_sgtable_sg(handle->sgt, sg, i) {
		if (sg_phys(sg) != next) {
			pr_err("buffer is not physically contiguous\n");
			return -EINVAL;
		}
		next += sg->length;
	}

	*addr = start;
	*len = handle->size;

	return 0;
}

struct sg_table *ion_sg_table(struct ion_client *client,
			      struct ion_handle *handle)
{
	if (IS_ERR_OR_NULL(handle) || !handle->dmabuf)
		return ERR_PTR(-EINVAL);

	return handle->sgt;
}

void *ion_map_kernel(struct ion_client *client, struct ion_handle *handle)
{
	int ret;

	if (IS_ERR_OR_NULL(handle))
		return ERR_PTR(-EINVAL);

	if (!handle->dmabuf)
		return handle->cpu_addr;

	if (!handle->vmap_count) {
		ret = dma_buf_vmap_unlocked(handle->dmabuf, &handle->map);
		if (ret)
			return ERR_PTR(ret);
	}
	handle->vmap_count++;

	return handle->map.vaddr;
}

void ion_unmap_kernel(struct ion_client *client, struct ion_handle *handle)
{
	if (IS_ERR_OR_NULL(handle) || !handle->dmabuf || !handle->vmap_count)
		return;

	if (!--handle->vmap_count)
		dma_buf_vunmap_unlocked(handle->dmabuf, &handle->map);
}

int msm_ion_do_cache_op(struct ion_client *client, struct ion_handle *handle,
			void *vaddr, unsigned long len, unsigned int cmd)
{
	if (IS_ERR_OR_NULL(handle))
		return -EINVAL;

	/* The driver's own buffers are mapped uncached */
	if (!handle->dmabuf)
		return 0;

	switch (cmd) {
	case ION_IOC_CLEAN_CACHES:
		dma_sync_sgtable_for_device(qseecom_ion_dev, handle->sgt,
					    DMA_TO_DEVICE);
		break;
	case ION_IOC_INV_CACHES:
		dma_sync_sgtable_for_cpu(qseecom_ion_dev, handle->sgt,
					 DMA_FROM_DEVICE);
		break;
	case ION_IOC_CLEAN_INV_CACHES:
		dma_sync_sgtable_for_device(qseecom_ion_dev, handle->sgt,
					    DMA_BIDIRECTIONAL);
		dma_sync_sgtable_for_cpu(qseecom_ion_dev, handle->sgt,
					 DMA_BIDIRECTIONAL);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

MODULE_IMPORT_NS("DMA_BUF");
