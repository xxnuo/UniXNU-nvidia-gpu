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
	if ((!ops.allocBo && !ops.allocBoEx) || !ops.freeBo || !gmmu) {
		return false;
	}
	ops_  = ops;
	gmmu_ = gmmu;

	uint64_t phys = 0ULL;
	void *cpu = nullptr;
	void *backingObj = nullptr;
	bool ok = ops_.allocBoEx
		? ops_.allocBoEx(ops_.ctx, sizeof(NativeNvidiaFencePage), NNV_PAGE_SIZE_4K, &phys, &cpu, &backingObj)
		: ops_.allocBo(ops_.ctx, sizeof(NativeNvidiaFencePage), NNV_PAGE_SIZE_4K, &phys, &cpu);
	if (!ok || !cpu) {
		return false;
	}
	memset(cpu, 0, sizeof(NativeNvidiaFencePage));
	fencePage_             = static_cast<NativeNvidiaFencePage *>(cpu);
	fencePagePhys_         = phys;
	fencePageBackingObj_   = backingObj;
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
			if (b.imported) {
				if (b.importRelease) {
					b.importRelease(b.importCtx, b.cpuVirt, b.sizeBytes);
				}
			} else {
				ops_.freeBo(ops_.ctx, b.physAddr, b.cpuVirt, static_cast<size_t>(b.sizeBytes));
			}
			b = NvidiaBoRecord{};
		}
	}
	if (fencePage_) {
		ops_.freeBo(ops_.ctx, fencePagePhys_, fencePage_, sizeof(NativeNvidiaFencePage));
		fencePage_           = nullptr;
		fencePagePhys_       = 0ULL;
		fencePageBackingObj_ = nullptr;
	}
	gmmu_ = nullptr;
}

int NvidiaMemoryManager::allocBo(
	uint64_t sizeBytes,
	uint32_t memFlags,
	uint32_t alignBytes,
	uint32_t *handleOut,
	uint64_t *allocBytesOut,
	uint64_t *physHintOut,
	uint32_t ownerClientId) {
	if ((!ops_.allocBo && !ops_.allocBoEx) || sizeBytes == 0ULL || sizeBytes > (256ULL << 20U) || !handleOut) {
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
	void *backingObj = nullptr;
	bool ok = ops_.allocBoEx
		? ops_.allocBoEx(ops_.ctx, static_cast<size_t>(allocSize), static_cast<size_t>(align), &phys, &cpu, &backingObj)
		: ops_.allocBo(ops_.ctx, static_cast<size_t>(allocSize), static_cast<size_t>(align), &phys, &cpu);
	if (!ok || !cpu) {
		return NNV_ERR_NO_MEMORY;
	}
	memset(cpu, 0, static_cast<size_t>(allocSize));

	slot->inUse         = true;
	slot->imported      = false;
	slot->handle        = nextHandle_++;
	slot->ownerClientId = ownerClientId;
	slot->mapCount      = 0U;
	slot->memFlags      = memFlags;
	slot->physAddr      = phys;
	slot->cpuVirt       = cpu;
	slot->backingObj    = backingObj;
	slot->sizeBytes     = allocSize;
	slot->importCtx     = nullptr;
	slot->importRelease = nullptr;

	*handleOut = slot->handle;
	if (allocBytesOut) *allocBytesOut = allocSize;
	if (physHintOut)   *physHintOut   = phys;
	return NNV_OK;
}

int NvidiaMemoryManager::importExternalPages(
	const uint64_t *physPages4K,
	size_t pageCount,
	void *cpuVirt,
	uint32_t memFlags,
	uint32_t ownerClientId,
	void *importCtx,
	void (*releaseCb)(void *importCtx, void *cpuVirt, uint64_t sizeBytes),
	uint32_t *handleOut,
	uint64_t *gpuVaOut,
	uint64_t *mappedBytesOut) {
	if (!gmmu_ || !physPages4K || pageCount == 0U || !handleOut || !gpuVaOut) {
		return NNV_ERR_INVALID_ARG;
	}
	if (pageCount > ((256ULL << 20U) / NNV_PAGE_SIZE_4K)) {
		return NNV_ERR_INVALID_ARG;
	}
	NvidiaBoRecord *bslot = nullptr;
	for (auto &b : bos_) {
		if (!b.inUse) {
			bslot = &b;
			break;
		}
	}
	NvidiaMappingRecord *mslot = nullptr;
	for (auto &m : maps_) {
		if (!m.inUse) {
			mslot = &m;
			break;
		}
	}
	if (!bslot || !mslot) {
		return NNV_ERR_NO_MEMORY;
	}
	uint64_t len = static_cast<uint64_t>(pageCount) * NNV_PAGE_SIZE_4K;
	uint64_t va = 0ULL;
	if (!gmmu_->allocVa(len, NNV_PAGE_SIZE_4K, &va)) {
		return NNV_ERR_NO_MEMORY;
	}
	GmmuMapAttrs attrs{};
	attrs.coherent = true;
	attrs.vol      = true;
	attrs.readOnly = (memFlags & NNV_MEM_FLAG_READ_ONLY) != 0U;
	attrs.priv     = (memFlags & NNV_MEM_FLAG_PRIVILEGED) != 0U;

	int rc = gmmu_->mapPages(va, physPages4K, pageCount, attrs);
	if (rc != NNV_OK) {
		return rc;
	}
	if (cpuVirt) {
		nvCleanInvalidateRange(cpuVirt, static_cast<size_t>(len));
	}

	bslot->inUse         = true;
	bslot->imported      = true;
	bslot->handle        = nextHandle_++;
	bslot->ownerClientId = ownerClientId;
	bslot->mapCount      = 1U;
	bslot->memFlags      = memFlags | NNV_MEM_FLAG_COHERENT | NNV_MEM_FLAG_VOLATILE;
	bslot->physAddr      = physPages4K[0];
	bslot->cpuVirt       = cpuVirt;
	bslot->backingObj    = nullptr;
	bslot->sizeBytes     = len;
	bslot->importCtx     = importCtx;
	bslot->importRelease = releaseCb;

	mslot->inUse       = true;
	mslot->boHandle    = bslot->handle;
	mslot->gpuVa       = va;
	mslot->lengthBytes = len;

	*handleOut = bslot->handle;
	*gpuVaOut  = va;
	if (mappedBytesOut) *mappedBytesOut = len;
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

int NvidiaMemoryManager::freeBo(uint32_t boHandle, uint32_t ownerClientId, bool enforceOwner) {
	for (auto &b : bos_) {
		if (b.inUse && b.handle == boHandle) {
			if (enforceOwner && b.ownerClientId != ownerClientId) {
				return NNV_ERR_NOT_FOUND;
			}
			if (b.imported && b.mapCount != 0U) {
				for (auto &m : maps_) {
					if (m.inUse && m.boHandle == b.handle) {
						if (gmmu_) {
							(void)gmmu_->unmapRange(m.gpuVa, m.lengthBytes);
						}
						m = NvidiaMappingRecord{};
						if (b.mapCount > 0U) b.mapCount--;
					}
				}
			}
			if (b.mapCount != 0U) {
				return NNV_ERR_BUSY;
			}
			if (b.imported) {
				if (b.importRelease) {
					b.importRelease(b.importCtx, b.cpuVirt, b.sizeBytes);
				}
			} else {
				ops_.freeBo(ops_.ctx, b.physAddr, b.cpuVirt, static_cast<size_t>(b.sizeBytes));
			}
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
	uint64_t *mappedBytesOut,
	uint32_t ownerClientId,
	bool enforceOwner) {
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
	if (enforceOwner && bo->ownerClientId != ownerClientId) {
		return NNV_ERR_NOT_FOUND;
	}
	if (bo->imported) {
		return NNV_ERR_UNSUPPORTED;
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

int NvidiaMemoryManager::unmapBo(uint64_t gpuVa, uint64_t lengthBytes, uint32_t ownerClientId, bool enforceOwner) {
	if (!gmmu_ || gpuVa == 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	for (auto &m : maps_) {
		if (m.inUse && m.gpuVa == gpuVa && (lengthBytes == 0ULL || m.lengthBytes == lengthBytes)) {
			if (enforceOwner) {
				const NvidiaBoRecord *bo = findBo(m.boHandle);
				if (!bo || bo->ownerClientId != ownerClientId) {
					return NNV_ERR_NOT_FOUND;
				}
			}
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

int NvidiaMemoryManager::syncBo(
	uint32_t boHandle,
	uint32_t syncFlags,
	uint64_t offsetBytes,
	uint64_t lengthBytes,
	uint32_t ownerClientId,
	bool enforceOwner) {
	if ((syncFlags & (NNV_SYNC_FLAG_FOR_GPU | NNV_SYNC_FLAG_FOR_CPU)) == 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	const NvidiaBoRecord *bo = findBo(boHandle);
	if (!bo) {
		return NNV_ERR_NOT_FOUND;
	}
	if (enforceOwner && bo->ownerClientId != ownerClientId) {
		return NNV_ERR_NOT_FOUND;
	}
	if (offsetBytes >= bo->sizeBytes) {
		return NNV_ERR_INVALID_ARG;
	}
	uint64_t len = (lengthBytes == 0ULL) ? (bo->sizeBytes - offsetBytes) : lengthBytes;
	if (len > bo->sizeBytes - offsetBytes) {
		return NNV_ERR_INVALID_ARG;
	}
	if (bo->cpuVirt) {
		nvCleanInvalidateRange(static_cast<const uint8_t *>(bo->cpuVirt) + offsetBytes, static_cast<size_t>(len));
	}
	return NNV_OK;
}

void NvidiaMemoryManager::freeAllForClient(uint32_t ownerClientId) {
	if (ownerClientId == 0U) {
		return;
	}
	for (auto &b : bos_) {
		if (!b.inUse || b.ownerClientId != ownerClientId) {
			continue;
		}
		for (auto &m : maps_) {
			if (m.inUse && m.boHandle == b.handle) {
				if (gmmu_) {
					(void)gmmu_->unmapRange(m.gpuVa, m.lengthBytes);
				}
				m = NvidiaMappingRecord{};
			}
		}
		b.mapCount = 0U;
		if (b.imported) {
			if (b.importRelease) {
				b.importRelease(b.importCtx, b.cpuVirt, b.sizeBytes);
			}
		} else {
			ops_.freeBo(ops_.ctx, b.physAddr, b.cpuVirt, static_cast<size_t>(b.sizeBytes));
		}
		b = NvidiaBoRecord{};
	}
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
