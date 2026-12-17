/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Subset of the msm-4.9 SDE UAPI that the LineageOS userspace of the Xiaomi
 * SDM710 phones still uses with the upstream DPU driver.
 */

#ifndef _SDE_DRM_H_
#define _SDE_DRM_H_

/*
 * SurfaceFlinger ORs this flag into the z-order of the layer that shows the
 * pressed under-display fingerprint (FOD) icon. The display driver dims
 * everything below that layer and switches the panel to high brightness
 * mode in the same frame.
 */
#define FOD_PRESSED_LAYER_ZORDER	0x20000000u

#endif /* _SDE_DRM_H_ */
