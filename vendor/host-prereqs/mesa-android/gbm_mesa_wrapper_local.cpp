/*
 * Copyright (C) 2021-2022 Roman Stratiienko (r.stratiienko@gmail.com)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* LOCAL-GBM flavor of libgbm_mesa_wrapper.so (bd remora-ykhz.1 test artifact).
 *
 * Ported from android_external_minigbm @ 16844ba,
 * gbm_mesa_driver/gbm_mesa_wrapper.cpp — the SAME upstream and pin the in-tree
 * gralloc.minigbm_gbm_mesa backend was ported from, so the two halves of the
 * dlopen contract come from one commit. Allocates through the IN-IMAGE
 * libgbm.so.1 (Mesa 26, dri_gbm backend) on the fd minigbm hands us — the
 * AMD-local counterpart of the vtest wrapper that allocates host-side on the
 * NVIDIA path.
 *
 * Deviations from upstream, each forced:
 *  - compiled against the TREE's gbm_mesa_wrapper.h, whose alloc_args carries
 *    linear_required (bd remora-cq3) mid-struct — compiling against upstream's
 *    header would misread every field after it;
 *  - linear_required folds into GBM_BO_USE_LINEAR (the modifiers2 branch then
 *    pins DRM_FORMAT_MOD_LINEAR), which is the "linear outranks scanout"
 *    semantic the header comment specifies;
 *  - cutils/properties.h -> sys/system_properties.h: this builds with the NDK,
 *    which has no libcutils. The per-format modifier properties read below are
 *    never set in a Remora container, so the modifier list is empty and
 *    allocation takes the plain gbm_bo_create path either way.
 */

#define LOG_TAG "GBM-MESA-WRAPPER"

#include <gbm.h>

#include "gbm_mesa_wrapper.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <log/log.h>
#include <sys/mman.h>
#include <unistd.h>

#include <sys/system_properties.h>

#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#define ARRAY_SIZE(A) (sizeof(A) / sizeof(*(A)))
#define DRM_TO_GBM_FORMAT(A)                                                                       \
	{                                                                                          \
		DRM_##A, GBM_##A                                                                   \
	}

/* List of the formats that has mesa3d DRI_ equivalent, therefore can be allocated directly */
static const struct {
	uint32_t drm_format;
	uint32_t gbm_format;
} drm_to_gbm_image_formats[] = {
	DRM_TO_GBM_FORMAT(FORMAT_R8),
	DRM_TO_GBM_FORMAT(FORMAT_GR88),
	DRM_TO_GBM_FORMAT(FORMAT_ARGB1555),
	DRM_TO_GBM_FORMAT(FORMAT_RGB565),
	DRM_TO_GBM_FORMAT(FORMAT_XRGB8888),
	DRM_TO_GBM_FORMAT(FORMAT_ARGB8888),
	DRM_TO_GBM_FORMAT(FORMAT_XBGR8888),
	DRM_TO_GBM_FORMAT(FORMAT_ABGR8888),
	DRM_TO_GBM_FORMAT(FORMAT_XRGB2101010),
	DRM_TO_GBM_FORMAT(FORMAT_XBGR2101010),
	DRM_TO_GBM_FORMAT(FORMAT_ARGB2101010),
	DRM_TO_GBM_FORMAT(FORMAT_ABGR2101010),
	DRM_TO_GBM_FORMAT(FORMAT_XBGR16161616F),
	DRM_TO_GBM_FORMAT(FORMAT_ABGR16161616F),
};

static std::unordered_map<uint32_t, std::vector<uint64_t>> gbm_format_modifiers_map;

// Mesa's DRI backend shares a single mapping context between GBM BOs on a device.
// A second Binder thread must not enter it while the first is mapping or flushing.
static std::mutex gbm_context_mutex;

static int property_get_compat(const char *name, char *value)
{
	return __system_property_get(name, value);
}

static std::vector<uint64_t> get_supported_modifiers(struct gbm_device *gbm, uint32_t format)
{
	if (gbm_format_modifiers_map.find(format) != gbm_format_modifiers_map.end()) {
		return gbm_format_modifiers_map[format];
	}

	// Create empty default so we can match it next time
	std::vector<uint64_t> &modifiers = gbm_format_modifiers_map[format];

	std::stringstream prop_name_stream;
	prop_name_stream << "remora.modifiers." << std::hex << format << ".";
	std::string prop_name_base = prop_name_stream.str();
	char modifier_prop[PROP_VALUE_MAX];
	int i = 0;
	while (true) {
		std::string prop_name = (std::stringstream() << prop_name_base << i).str();
		if (property_get_compat(prop_name.c_str(), modifier_prop) < 1)
			break;
		std::stringstream ss(modifier_prop);
		uint64_t mod;
		ss >> std::hex >> mod;

		// Filter out multiplanar format-modifier combos
		if (gbm_device_get_format_modifier_plane_count(gbm, format, mod) < 2)
			modifiers.push_back(mod);
		i++;
	}

	return modifiers;
}

static uint32_t get_gbm_mesa_format(uint32_t drm_format)
{
	uint32_t i;
	for (i = 0; i < ARRAY_SIZE(drm_to_gbm_image_formats); i++) {
		if (drm_to_gbm_image_formats[i].drm_format == drm_format)
			return drm_to_gbm_image_formats[i].gbm_format;
	}

	return 0;
}

static struct gbm_device *gbm_mesa_dev_create(int fd)
{
	struct gbm_device *gbm = gbm_create_device(fd);
	if (!gbm)
		ALOGE("Unable to create gbm device");

	return gbm;
}

static void gbm_mesa_dev_destroy(struct gbm_device *gbm)
{
	gbm_device_destroy(gbm);
}

// ALLOCATOR_ONLY!
static int gbm_mesa_alloc(struct alloc_args *args)
{
	std::lock_guard<std::mutex> lock(gbm_context_mutex);
	struct gbm_bo *bo = NULL;

	uint32_t gbm_format = get_gbm_mesa_format(args->drm_format);
	int usage = 0;
	if (args->force_linear)
		usage |= GBM_BO_USE_LINEAR;

	/* linear_required outranks scanout (bd remora-cq3): a second GPU imports
	 * this buffer, and linear is the only layout both sides understand. The
	 * modifiers2 branch below turns LINEAR usage into a pinned
	 * DRM_FORMAT_MOD_LINEAR list, so this is a hard guarantee, not a hint. */
	if (args->linear_required)
		usage |= GBM_BO_USE_LINEAR;

	if (args->use_scanout)
		usage |= GBM_BO_USE_SCANOUT;

	std::vector<uint64_t> modifiers = get_supported_modifiers(args->gbm, args->drm_format);
	if (modifiers.size() > 0) {
		int usage2 = usage;
		if (usage2 & GBM_BO_USE_LINEAR) {
			usage2 &= ~GBM_BO_USE_LINEAR;
			modifiers = { DRM_FORMAT_MOD_LINEAR };
		}
		bo = gbm_bo_create_with_modifiers2(args->gbm, args->width, args->height, gbm_format,
						   modifiers.data(), modifiers.size(), usage2);
	}
	if (!bo) {
		ALOGV("fallback to gbm_bo_create without modifiers");
		bo = gbm_bo_create(args->gbm, args->width, args->height, gbm_format, usage);
	}

	if (!bo) {
		ALOGE("Unable to create BO, size=%dx%d, fmt=%d", args->width, args->height,
		      args->drm_format);
		return -EINVAL;
	}

	/* gbm_mesa will create new fd, therefore it's our responsibility to close it once we don't
	 * need the buffer */
	args->out_fd = gbm_bo_get_fd(bo);
	if (args->out_fd < 0) {
		gbm_bo_destroy(bo);
		return -EIO;
	}

	args->out_stride = gbm_bo_get_stride(bo);
	args->out_modifier = gbm_bo_get_modifier(bo);

	/* Buffer is now handled through the system via out_fd, we can now destroy gbm_mesa bo */
	gbm_bo_destroy(bo);

	if (args->needs_map_stride) {
		/* At least on Intel and nouveau map_stride after gbm_create is different from
		 * map_stride after gbm_import, We care only about map_stride after importing. */
		struct gbm_import_fd_modifier_data data = {
			.width = args->width,
			.height = args->height,
			.format = gbm_format,
			.num_fds = 1,
			.fds[0] = args->out_fd,
			.strides[0] = (int)args->out_stride,
			.modifier = args->out_modifier,
		};
		void *addr = NULL;
		void *map_data = NULL;

		bo = gbm_bo_import(args->gbm, GBM_BO_IMPORT_FD_MODIFIER, &data, 0);
		if (!bo) {
			close(args->out_fd);
			args->out_fd = -1;
			return -EIO;
		}

		int flags = GBM_BO_TRANSFER_READ | GBM_BO_TRANSFER_WRITE;
		// VirGL computes the transfer pitch from the row width. Probing one full
		// row avoids a readback and upload of every pixel in a new mirror buffer.
		char mirror[PROP_VALUE_MAX]{};
		property_get_compat("ro.boot.remora_mirror_only", mirror);
		const uint32_t rows = args->linear_required && mirror[0] == '1' && mirror[1] == '\0'
				? 1 : args->height;
		addr = gbm_bo_map(bo, 0, 0, args->width, rows, flags, &args->out_map_stride,
				  &map_data);
		if (addr == NULL || addr == MAP_FAILED) {
			ALOGE("Failed to map the buffer at %s:%d", __FILE__, __LINE__);
			gbm_bo_destroy(bo);
			close(args->out_fd);
			args->out_fd = -1;
			return -EIO;
		}
		gbm_bo_unmap(bo, map_data);
		gbm_bo_destroy(bo);
	}

	return 0;
}

// MAPPER ONLY!
static struct gbm_bo *gbm_import(struct gbm_device *gbm, int buf_fd, uint32_t width,
				 uint32_t height, uint32_t stride, uint64_t modifier,
				 uint32_t drm_format)
{
	struct gbm_bo *bo = NULL;

	/*
	 * A SPOOFED BUFFER IS IMPORTED IN THE SHAPE IT WAS ALLOCATED (bd remora-9roj). For a format gbm
	 * cannot express (planar YUV among them), minigbm's mapper imports the buffer as ONE R8 ROW that
	 * should span the whole buffer. It does not: it passes bo->meta.total_size before drv_bo_import
	 * has computed it, so the row arrives 0 px wide, with the real format's plane stride. And the
	 * allocator never stored such a row anyway: gbm_mesa_bo_create keeps those bytes as a 1024-px
	 * XBGR8888 2D texture, because one row that long is past any driver's texture width. So every
	 * CPU lock of a spoofed buffer failed — and with it every software decoder's output ("graphic
	 * view map failed 14") — on every host this wrapper serves. A genuine R8 row has a width and a
	 * stride of at least that width; a row without one or the other is the spoof, so take its size
	 * from the dma-buf itself and describe it as allocated: rows of exactly 4096 bytes, the same
	 * bytes in the same order as the row minigbm meant (see gbm_map).
	 *
	 * As ABGR8888, not the XBGR8888 it was allocated as: this view exists only to map it, and a
	 * driver that maps through a staging copy (radeonsi) need not keep an X byte. Every fourth
	 * byte of a software decoder's frame came back zero on AMD; with alpha every byte is a channel.
	 */
	if (drm_format == DRM_FORMAT_R8 && height == 1 && (width == 0 || stride < width)) {
		const off_t size = lseek(buf_fd, 0, SEEK_END);
		if (size >= 4096) {
			drm_format = DRM_FORMAT_ABGR8888;
			width = 1024;
			height = (uint32_t)(size / 4096);
			stride = 4096;
		}
	}
	struct gbm_import_fd_modifier_data data = {
		.width = width,
		.height = height,
		.format = get_gbm_mesa_format(drm_format),
		.num_fds = 1,
		.fds[0] = buf_fd,
		.strides[0] = (int)stride,
		.modifier = modifier,
	};

	bo = gbm_bo_import(gbm, GBM_BO_IMPORT_FD_MODIFIER, &data, 0);

	return bo;
}

static void gbm_free(struct gbm_bo *bo)
{
	gbm_bo_destroy(bo);
}

static void gbm_map(struct gbm_bo *bo, int w, int h, void **addr, void **map_data)
{
	std::lock_guard<std::mutex> lock(gbm_context_mutex);
	int flags = GBM_BO_TRANSFER_READ | GBM_BO_TRANSFER_WRITE;

	/* minigbm asks for the spoof's single row (total_size x 1); a spoofed bo was imported in its
	 * 2D shape (see gbm_import), so map all of it. Its caller walks the mapping as total_size
	 * contiguous bytes, which holds only while each row is exactly 4096 bytes. */
	const uint32_t bw = gbm_bo_get_width(bo), bh = gbm_bo_get_height(bo);
	const bool spoof = (uint32_t)w > bw || (uint32_t)h > bh;
	if (spoof) {
		w = (int)bw;
		h = (int)bh;
	}

	uint32_t stride = 0;
	*addr = gbm_bo_map(bo, 0, 0, w, h, flags, &stride, map_data);
	if (*addr == NULL) {
		*addr = MAP_FAILED;
		ALOGE("Failed to map the buffer at %s:%d", __FILE__, __LINE__);
	} else if (spoof && stride != bw * 4) {
		ALOGE("spoofed buffer mapped with a %u-byte stride, not %u: its bytes are not contiguous",
		      stride, bw * 4);
		gbm_bo_unmap(bo, *map_data);
		*addr = MAP_FAILED;
	}
}

static void gbm_unmap(struct gbm_bo *bo, void *map_data)
{
	std::lock_guard<std::mutex> lock(gbm_context_mutex);
	gbm_bo_unmap(bo, map_data);
}

extern "C" {

/*
 * Tells minigbm this is the LOCAL wrapper (Intel, AMD), not the vtest one (NVIDIA), so that it lays
 * spoofed YUV planes out tightly instead of re-stacking them on 64 KiB boundaries for NVIDIA's Vulkan:
 * Intel's VA driver writes NV12 chroma right after luma whatever offset it is given (bd remora-9roj).
 * Only its presence is read.
 */
__attribute__((visibility("default"))) int remora_gbm_wrapper_local(void)
{
	return 1;
}

struct gbm_ops gbm_ops = {
	.get_gbm_format = get_gbm_mesa_format,
	.dev_create = gbm_mesa_dev_create,
	.dev_destroy = gbm_mesa_dev_destroy,
	.alloc = gbm_mesa_alloc,
	.import = gbm_import,
	.free = gbm_free,
	.map = gbm_map,
	.unmap = gbm_unmap,
};

__attribute__((visibility("default"))) struct gbm_ops *get_gbm_ops()
{
	return &gbm_ops;
}

}
