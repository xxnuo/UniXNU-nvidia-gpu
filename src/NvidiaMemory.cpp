// SPDX-License-Identifier: BSD-2-Clause-Patent
// Buffer object manager implementation.

#include "NvidiaMemory.h"

#include <string.h>

namespace unixnu::nv {

static uint64_t alignUp(uint64_t v, uint64_t a) {
	return (v + a - 1ULL) & ~(a - 1ULL);
}

NvidiaMemoryManager::~NvidiaMemoryManager() {
	shutdown();
}

bool NvidiaMemoryManager::init(const NvidiaBoBackingOps &ops, NvidiaGmmu *gmmu) {
	shutdown();
	if (!ops.allocBo || !ops.freeBo || !gmmu) {
		return false;
	}
	ops_  = ops;
	gmmu_ = gmmu;

	uint64_t phys = 0ULL;
	void *cpu = nullptr;
	if (!ops_.allocBo(ops_.ctx, sizeof(NativeNvidiaFencePage), NNV_PAGE_SIZE_4K, &phys, &cpu) || !cpu) {
		return false;
	}
	memset(cpu, 0, sizeof(NativeNvidiaFencePage));
	fencePage_             = static_cast<NativeNvidiaFencePage *>(cpu);
	fencePagePhys_         = phys;
	fencePage_->magic      = NATIVE_NV_FENCE_MAGIC;
	fencePage_->abiVersion = NATIVE_NV_ABI_VERSION;
	return true;
}

void NvidiaMemoryManager::shutdown() {
	if (!ops_.freeBo) {
		return;
	}
	for (auto &m : maps_) {
		if (m.inUse && gmmu_) {
			(void)gmmu_->unmapRange(m.gpuVa, m.lengthBytes);
			m.inUse = false;
		}
	}
	for (auto &b : bos_) {
		if (b.inUse) {
			ops_.freeBo(ops_.ctx, b.physAddr, b.cpuVirt, static_cast<size_t>(b.sizeBytes));
			b = NvidiaBoRecord{};
		}
	}
	if (fencePage_) {
		ops_.freeBo(ops_.ctx, fencePagePhys_, fencePage_, sizeof(NativeNvidiaFencePage));
		fencePage_     = nullptr;
		fencePagePhys_ = 0ULL;
	}
	gmmu_ = nullptr;
}

int NvidiaMemoryManager::allocBo(
	uint64_t sizeBytes,
	uint32_t memFlags,
	uint32_t alignBytes,
	uint32_t *handleOut,
	uint64_t *allocBytesOut,
	uint64_t *physHintOut) {
	if (!ops_.allocBo || sizeBytes == 0ULL || sizeBytes > (256ULL << 20U) || !handleOut) {
		return NNV_ERR_INVALID_ARG;
	}
	uint64_t align = (alignBytes < NNV_PAGE_SIZE_4K) ? NNV_PAGE_SIZE_4K : alignBytes;
	if ((align & (align - 1ULL)) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	uint64_t allocSize = alignUp(sizeBytes, NNV_PAGE_SIZE_4K);
	NvidiaBoRecord *slot = nullptr;
	for (auto &b : bos_) {
		if (!b.inUse) {
			slot = &b;
			break;
		}
	}
	if (!slot) {
		return NNV_ERR_NO_MEMORY;
	}
	uint64_t phys = 0ULL;
	void *cpu = nullptr;
	if (!ops_.allocBo(ops_.ctx, static_cast<size_t>(allocSize), static_cast<size_t>(align), &phys, &cpu) || !cpu) {
		return NNV_ERR_NO_MEMORY;
	}
	memset(cpu, 0, static_cast<size_t>(allocSize));

	slot->inUse     = true;
	slot->handle    = nextHandle_++;
	slot->mapCount  = 0U;
	slot->memFlags  = memFlags;
	slot->physAddr  = phys;
	slot->cpuVirt   = cpu;
	slot->sizeBytes = allocSize;

	*handleOut = slot->handle;
	if (allocBytesOut) *allocBytesOut = allocSize;
	if (physHintOut)   *physHintOut   = phys;
	return NNV_OK;
}

const NvidiaBoRecord *NvidiaMemoryManager::findBo(uint32_t boHandle) const {
	if (boHandle == 0U) {
		return nullptr;
	}
	for (const auto &b : bos_) {
		if (b.inUse && b.handle == boHandle) {
			return &b;
		}
	}
	return nullptr;
}

int NvidiaMemoryManager::freeBo(uint32_t boHandle) {
	for (auto &b : bos_) {
		if (b.inUse && b.handle == boHandle) {
			if (b.mapCount != 0U) {
				return NNV_ERR_BUSY;
			}
			ops_.freeBo(ops_.ctx, b.physAddr, b.cpuVirt, static_cast<size_t>(b.sizeBytes));
			b = NvidiaBoRecord{};
			return NNV_OK;
		}
	}
	return NNV_ERR_NOT_FOUND;
}

int NvidiaMemoryManager::mapBo(
	uint32_t boHandle,
	uint32_t pageSizeBytes,
	uint64_t requestedVa,
	uint64_t offsetBytes,
	uint64_t lengthBytes,
	uint32_t mapFlags,
	uint64_t *gpuVaOut,
	uint64_t *mappedBytesOut) {
	if (!gmmu_ || !gpuVaOut) {
		return NNV_ERR_INVALID_ARG;
	}
	NvidiaBoRecord *bo = nullptr;
	for (auto &b : bos_) {
		if (b.inUse && b.handle == boHandle) {
			bo = &b;
			break;
		}
	}
	if (!bo) {
		return NNV_ERR_NOT_FOUND;
	}
	if (offsetBytes >= bo->sizeBytes) {
		return NNV_ERR_INVALID_ARG;
	}
	uint64_t len = (lengthBytes == 0ULL) ? (bo->sizeBytes - offsetBytes) : lengthBytes;
	if (len > bo->sizeBytes - offsetBytes) {
		return NNV_ERR_INVALID_ARG;
	}
	uint32_t pgSz = (pageSizeBytes == 0U) ? NNV_PAGE_SIZE_4K : pageSizeBytes;

	NvidiaMappingRecord *mslot = nullptr;
	for (auto &m : maps_) {
		if (!m.inUse) {
			mslot = &m;
			break;
		}
	}
	if (!mslot) {
		return NNV_ERR_NO_MEMORY;
	}

	uint64_t va = requestedVa;
	if (va == 0ULL) {
		uint64_t align = (pgSz == NNV_PAGE_SIZE_2M) ? NNV_PAGE_SIZE_2M : pgSz;
		if (!gmmu_->allocVa(len, align, &va)) {
			return NNV_ERR_NO_MEMORY;
		}
	}

	GmmuMapAttrs attrs{};
	attrs.coherent = ((bo->memFlags | mapFlags) & NNV_MEM_FLAG_COHERENT) != 0U || gmmu_->isIoCoherent();
	attrs.readOnly = (mapFlags & NNV_MEM_FLAG_READ_ONLY) != 0U;
	attrs.priv     = (mapFlags & NNV_MEM_FLAG_PRIVILEGED) != 0U;
	attrs.vol      = ((mapFlags & NNV_MEM_FLAG_VOLATILE) != 0U) || attrs.coherent;

	int rc = gmmu_->mapRange(va, bo->physAddr + offsetBytes, len, pgSz, attrs);
	if (rc != NNV_OK) {
		return rc;
	}
	mslot->inUse       = true;
	mslot->boHandle    = boHandle;
	mslot->gpuVa       = va;
	mslot->lengthBytes = len;
	bo->mapCount++;

	*gpuVaOut = va;
	if (mappedBytesOut) *mappedBytesOut = len;
	return NNV_OK;
}

int NvidiaMemoryManager::unmapBo(uint64_t gpuVa, uint64_t lengthBytes) {
	if (!gmmu_ || gpuVa == 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	for (auto &m : maps_) {
		if (m.inUse && m.gpuVa == gpuVa && (lengthBytes == 0ULL || m.lengthBytes == lengthBytes)) {
			int rc = gmmu_->unmapRange(m.gpuVa, m.lengthBytes);
			if (rc != NNV_OK) {
				return rc;
			}
			for (auto &b : bos_) {
				if (b.inUse && b.handle == m.boHandle && b.mapCount > 0U) {
					b.mapCount--;
					break;
				}
			}
			m = NvidiaMappingRecord{};
			return NNV_OK;
		}
	}
	return NNV_ERR_NOT_FOUND;
}

uint32_t NvidiaMemoryManager::liveBoCount() const {
	uint32_t n = 0U;
	for (const auto &b : bos_) {
		if (b.inUse) ++n;
	}
	return n;
}

uint32_t NvidiaMemoryManager::liveMappingCount() const {
	uint32_t n = 0U;
	for (const auto &m : maps_) {
		if (m.inUse) ++n;
	}
	return n;
}

} // namespace unixnu::nv
