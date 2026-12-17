/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal msm-4.9 ION interface for the QSEECOM driver, implemented on top
 * of dma-buf. ION is gone from this kernel: buffers passed by userspace are
 * dma-bufs (e.g. from the "qseecom" CMA heap) and the driver's own buffers
 * are allocated from the device's reserved memory region.
 */
#ifndef __QSEECOM_ION_H
#define __QSEECOM_ION_H

#include <linux/dma-buf.h>
#include <linux/iosys-map.h>
#include <linux/types.h>

typedef dma_addr_t ion_phys_addr_t;

#define ION_HEAP(bit)			(1 << (bit))
#define ION_QSECOM_TA_HEAP_ID		19
#define ION_QSECOM_HEAP_ID		27
#define ION_FLAG_CACHED			1

enum {
	ION_IOC_CLEAN_CACHES,
	ION_IOC_INV_CACHES,
	ION_IOC_CLEAN_INV_CACHES,
};

struct ion_client;

struct ion_handle {
	/* buffers imported from userspace */
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	struct iosys_map map;
	unsigned int vmap_count;

	/* buffers allocated by the driver */
	void *cpu_addr;
	dma_addr_t dma_addr;

	size_t size;
};

int qseecom_ion_init(struct device *dev);

struct ion_client *msm_ion_client_create(const char *name);
void ion_client_destroy(struct ion_client *client);

struct ion_handle *ion_alloc(struct ion_client *client, size_t len,
			     size_t align, unsigned int heap_id_mask,
			     unsigned int flags);
struct ion_handle *ion_import_dma_buf_fd(struct ion_client *client, int fd);
void ion_free(struct ion_client *client, struct ion_handle *handle);

int ion_phys(struct ion_client *client, struct ion_handle *handle,
	     ion_phys_addr_t *addr, size_t *len);
struct sg_table *ion_sg_table(struct ion_client *client,
			      struct ion_handle *handle);
void *ion_map_kernel(struct ion_client *client, struct ion_handle *handle);
void ion_unmap_kernel(struct ion_client *client, struct ion_handle *handle);

int msm_ion_do_cache_op(struct ion_client *client, struct ion_handle *handle,
			void *vaddr, unsigned long len, unsigned int cmd);

#endif /* __QSEECOM_ION_H */
