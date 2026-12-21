// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounds-checked NGPUADD2 archive parser for /chosen/memory-map/GpuAddon.
// Matches UniXNU/patches/xnu-12377/zzy-native-gpu-addon-mount.patch verbatim.

#ifndef UNIXNU_NVIDIA_GPU_ADDON_H
#define UNIXNU_NVIDIA_GPU_ADDON_H

#include <stddef.h>
#include <stdint.h>

namespace unixnu::nv {

using GpuAddonAllocFn = void *(*)(void *ctx, size_t bytes);
using GpuAddonFreeFn  = void (*)(void *ctx, void *ptr, size_t bytes);

// Validate header + every entry table boundary before reading any payload.
int ngpuadd2Validate(const uint8_t *blob, uint64_t bytes, uint32_t *fileCountOut);

// Locate an entry by exact relative path (e.g. "firmware/nvidia/ga10b/acr-gsp.text.encrypt.bin.prod").
int ngpuadd2FindEntry(
	const uint8_t *blob,
	uint64_t bytes,
	const char *relPath,
	const uint8_t **packedOut,
	uint64_t *packedSizeOut,
	uint64_t *rawSizeOut);

// Inflate a zlib-packed entry body into caller-supplied outBuf[rawSize].
int ngpuadd2InflateEntry(
	const uint8_t *packed,
	uint64_t packedSize,
	uint8_t *outBuf,
	uint64_t rawSize,
	GpuAddonAllocFn allocFn,
	GpuAddonFreeFn freeFn,
	void *allocCtx);

} // namespace unixnu::nv

#endif /* UNIXNU_NVIDIA_GPU_ADDON_H */
