// SPDX-License-Identifier: BSD-2-Clause-Patent
// NGPUADD2 archive parser and zlib inflator (XNU <libkern/zlib.h> or host <zlib.h>).

#include "NvidiaGpuAddon.h"
#include "../include/NativeNvidiaABI.h"

#include <limits.h>
#include <string.h>

#if defined(__APPLE__) && defined(KERNEL)
#include <libkern/zlib.h>
#else
#include <zlib.h>
#endif

namespace unixnu::nv {

static inline uint32_t readLe32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) |
	       (static_cast<uint32_t>(p[1]) << 8U) |
	       (static_cast<uint32_t>(p[2]) << 16U) |
	       (static_cast<uint32_t>(p[3]) << 24U);
}

static inline uint64_t readLe64(const uint8_t *p) {
	return static_cast<uint64_t>(readLe32(p)) |
	       (static_cast<uint64_t>(readLe32(p + 4)) << 32U);
}

static int validateEntryTable(
	const uint8_t *blob,
	uint64_t bytes,
	uint32_t *countOut) {
	if (!blob || bytes < 24ULL || memcmp(blob, "NGPUADD2", 8) != 0) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t count = readLe32(blob + 8);
	uint64_t total = readLe64(blob + 16);
	if (total != bytes || count == 0U || count > 4096U) {
		return NNV_ERR_INVALID_ARG;
	}
	uint64_t at = 24ULL;
	for (uint32_t i = 0U; i < count; ++i) {
		if (bytes - at < 24ULL) {
			return NNV_ERR_INVALID_ARG;
		}
		uint32_t nameBytes = readLe32(blob + at);
		uint32_t mode      = readLe32(blob + at + 4);
		uint64_t rawSize   = readLe64(blob + at + 8);
		uint64_t packed    = readLe64(blob + at + 16);
		at += 24ULL;
		if (nameBytes < 2U || nameBytes > 160U ||
		    (mode & ~0777U) != 0U ||
		    rawSize > static_cast<uint64_t>(INT_MAX) ||
		    packed == 0ULL || packed > static_cast<uint64_t>(INT_MAX)) {
			return NNV_ERR_INVALID_ARG;
		}
		uint64_t namePad   = (static_cast<uint64_t>(nameBytes) + 7ULL) & ~7ULL;
		uint64_t packedPad = (packed + 7ULL) & ~7ULL;
		if (bytes - at < namePad || bytes - at - namePad < packedPad) {
			return NNV_ERR_INVALID_ARG;
		}
		const char *name = reinterpret_cast<const char *>(blob + at);
		if (name[nameBytes - 1U] != '\0' ||
		    strnlen(name, nameBytes) != nameBytes - 1U ||
		    name[0] == '/') {
			return NNV_ERR_INVALID_ARG;
		}
		for (uint32_t k = 0U; k + 1U < nameBytes - 1U; ++k) {
			if (name[k] == '.' && name[k + 1U] == '.') {
				return NNV_ERR_INVALID_ARG;
			}
		}
		at += namePad + packedPad;
	}
	if (at != bytes) {
		return NNV_ERR_INVALID_ARG;
	}
	if (countOut) {
		*countOut = count;
	}
	return NNV_OK;
}

int ngpuadd2Validate(const uint8_t *blob, uint64_t bytes, uint32_t *fileCountOut) {
	return validateEntryTable(blob, bytes, fileCountOut);
}

int ngpuadd2FindEntry(
	const uint8_t *blob,
	uint64_t bytes,
	const char *relPath,
	const uint8_t **packedOut,
	uint64_t *packedSizeOut,
	uint64_t *rawSizeOut) {
	if (!relPath || !relPath[0] || !packedOut || !packedSizeOut || !rawSizeOut) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t count = 0U;
	int rc = validateEntryTable(blob, bytes, &count);
	if (rc != NNV_OK) {
		return rc;
	}
	size_t wantLen = strlen(relPath);
	uint64_t at = 24ULL;
	for (uint32_t i = 0U; i < count; ++i) {
		uint32_t nameBytes = readLe32(blob + at);
		uint64_t rawSize   = readLe64(blob + at + 8);
		uint64_t packed    = readLe64(blob + at + 16);
		at += 24ULL;
		uint64_t namePad   = (static_cast<uint64_t>(nameBytes) + 7ULL) & ~7ULL;
		uint64_t packedPad = (packed + 7ULL) & ~7ULL;
		const char *name   = reinterpret_cast<const char *>(blob + at);
		if (nameBytes - 1U == wantLen && memcmp(name, relPath, wantLen) == 0) {
			*packedOut     = blob + at + namePad;
			*packedSizeOut = packed;
			*rawSizeOut    = rawSize;
			return NNV_OK;
		}
		at += namePad + packedPad;
	}
	return NNV_ERR_NOT_FOUND;
}

struct ZlibAllocState {
	GpuAddonAllocFn allocFn;
	GpuAddonFreeFn freeFn;
	void *ctx;
};

static voidpf ngpuZalloc(voidpf opaque, uInt items, uInt size) {
	auto *st = static_cast<ZlibAllocState *>(opaque);
	if (!st || !st->allocFn || items == 0U || size == 0U) {
		return Z_NULL;
	}
	size_t payload = static_cast<size_t>(items) * static_cast<size_t>(size);
	if (payload / items != size || payload > static_cast<size_t>(-1) - 16U) {
		return Z_NULL;
	}
	size_t total = payload + 16U;
	auto *blk = static_cast<uint8_t *>(st->allocFn(st->ctx, total));
	if (!blk) {
		return Z_NULL;
	}
	memset(blk, 0, 16U);
	memcpy(blk, &total, sizeof(total));
	return blk + 16U;
}

static void ngpuZfree(voidpf opaque, voidpf address) {
	auto *st = static_cast<ZlibAllocState *>(opaque);
	if (!st || !st->freeFn || !address) {
		return;
	}
	auto *blk = static_cast<uint8_t *>(address) - 16U;
	size_t total = 0U;
	memcpy(&total, blk, sizeof(total));
	st->freeFn(st->ctx, blk, total);
}

int ngpuadd2InflateEntry(
	const uint8_t *packed,
	uint64_t packedSize,
	uint8_t *outBuf,
	uint64_t rawSize,
	GpuAddonAllocFn allocFn,
	GpuAddonFreeFn freeFn,
	void *allocCtx) {
	if (!packed || packedSize == 0ULL || packedSize > static_cast<uint64_t>(INT_MAX) ||
	    rawSize > static_cast<uint64_t>(INT_MAX) || (rawSize > 0ULL && !outBuf) ||
	    !allocFn || !freeFn) {
		return NNV_ERR_INVALID_ARG;
	}
	ZlibAllocState st{allocFn, freeFn, allocCtx};
	z_stream zs;
	memset(&zs, 0, sizeof(zs));
	zs.zalloc   = ngpuZalloc;
	zs.zfree    = ngpuZfree;
	zs.opaque   = &st;
	zs.next_in  = const_cast<Bytef *>(static_cast<const Bytef *>(packed));
	zs.avail_in = static_cast<uInt>(packedSize);
	zs.next_out = static_cast<Bytef *>(outBuf);
	zs.avail_out = static_cast<uInt>(rawSize);

	if (inflateInit(&zs) != Z_OK) {
		return NNV_ERR_NO_MEMORY;
	}
	int zrc = inflate(&zs, Z_FINISH);
	uLong totalOut = zs.total_out;
	uInt availIn = zs.avail_in;
	inflateEnd(&zs);
	if (zrc != Z_STREAM_END || totalOut != static_cast<uLong>(rawSize) || availIn != 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	return NNV_OK;
}

} // namespace unixnu::nv
