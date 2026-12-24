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
	nvCleanInvalidateRange(fencePage_, sizeof(NativeNvidiaFencePage));

	uint64_t guardPhys = 0ULL;
	void *guardCpu = nullptr;
	void *guardBackingObj = nullptr;
	bool guardOk = ops_.allocBoEx
		? ops_.allocBoEx(ops_.ctx, NNV_PAGE_SIZE_4K, NNV_PAGE_SIZE_4K, &guardPhys, &guardCpu, &guardBackingObj)
		: ops_.allocBo(ops_.ctx, NNV_PAGE_SIZE_4K, NNV_PAGE_SIZE_4K, &guardPhys, &guardCpu);
	if (!guardOk || !guardCpu) {
		ops_.freeBo(ops_.ctx, fencePagePhys_, fencePage_, sizeof(NativeNvidiaFencePage));
		fencePage_           = nullptr;
		fencePagePhys_       = 0ULL;
		fencePageBackingObj_ = nullptr;
		return false;
	}
	memset(guardCpu, 0, NNV_PAGE_SIZE_4K);
	nvCleanInvalidateRange(guardCpu, NNV_PAGE_SIZE_4K);
	guardPageCpu_        = guardCpu;
	guardPagePhys_       = guardPhys;
	guardPageBackingObj_ = guardBackingObj;
	return true;
}

int NvidiaMemoryManager::mapTrailingGuardPages(uint64_t endVa, uint64_t guardBytes) {
	if (guardBytes == 0ULL || guardPagePhys_ == 0ULL) {
		return NNV_OK;
	}
	if (!gmmu_ || (guardBytes & (NNV_PAGE_SIZE_4K - 1ULL)) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	GmmuMapAttrs guardAttrs{};
	guardAttrs.coherent = true;
	guardAttrs.readOnly = true;
	guardAttrs.priv     = false;
	guardAttrs.vol      = false;
	for (uint64_t off = 0ULL; off < guardBytes; off += NNV_PAGE_SIZE_4K) {
		int rc = gmmu_->mapRange(endVa + off, guardPagePhys_, NNV_PAGE_SIZE_4K, NNV_PAGE_SIZE_4K, guardAttrs);
		if (rc != NNV_OK) {
			if (off > 0ULL) {
				(void)gmmu_->unmapRange(endVa, off);
			}
			return rc;
		}
	}
	return NNV_OK;
}

void NvidiaMemoryManager::shutdown() {
	if (!ops_.freeBo) {
		return;
	}
	for (auto &m : maps_) {
		if (m.inUse && gmmu_) {
			(void)gmmu_->unmapRange(m.gpuVa, m.lengthBytes + m.guardBytes);
			if (m.vaAutoAllocated) {
				gmmu_->freeVa(m.gpuVa, m.lengthBytes + m.guardBytes);
			}
			m = NvidiaMappingRecord{};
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
	allocatedBoBytes_ = 0ULL;
	importedBoBytes_  = 0ULL;
	if (fencePage_) {
		ops_.freeBo(ops_.ctx, fencePagePhys_, fencePage_, sizeof(NativeNvidiaFencePage));
		fencePage_           = nullptr;
		fencePagePhys_       = 0ULL;
		fencePageBackingObj_ = nullptr;
	}
	if (guardPageCpu_) {
		ops_.freeBo(ops_.ctx, guardPagePhys_, guardPageCpu_, NNV_PAGE_SIZE_4K);
		guardPageCpu_        = nullptr;
		guardPagePhys_       = 0ULL;
		guardPageBackingObj_ = nullptr;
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
	uint64_t maxBo = NATIVE_NV_MAX_BO_BYTES;
	if (gmmu_ && gmmu_->vaSize() > 0ULL && gmmu_->vaSize() < maxBo) {
		maxBo = gmmu_->vaSize();
	}
	if ((!ops_.allocBo && !ops_.allocBoEx) || sizeBytes == 0ULL || sizeBytes > maxBo || !handleOut) {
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
	if (cpuCmoElided_) {
#if defined(__aarch64__) || defined(__arm64__)
		__asm__ volatile("dsb ish" ::: "memory");
#endif
	} else {
		nvCleanInvalidateRange(cpu, static_cast<size_t>(allocSize));
	}

	slot->inUse         = true;
	slot->imported      = false;
	slot->nonContig     = (ops_.getPhysPages4K != nullptr && backingObj != nullptr && allocSize > 16384ULL);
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
	allocatedBoBytes_  += allocSize;

	*handleOut = slot->handle;
	if (allocBytesOut) *allocBytesOut = allocSize;
	if (physHintOut)   *physHintOut   = phys;
	return NNV_OK;
}

int NvidiaMemoryManager::importExternalPagesStream(
	uint64_t sizeBytes,
	ExternalPageFetchFn fetchFn,
	void *fetchCtx,
	void *cpuVirt,
	uint32_t memFlags,
	uint32_t pageSizeHint,
	uint32_t ownerClientId,
	void *importCtx,
	void (*releaseCb)(void *importCtx, void *cpuVirt, uint64_t sizeBytes),
	uint32_t *handleOut,
	uint64_t *gpuVaOut,
	uint64_t *mappedBytesOut) {
	if (!gmmu_ || !fetchFn || sizeBytes == 0ULL || (sizeBytes & 0xFFFULL) != 0ULL || !handleOut || !gpuVaOut) {
		return NNV_ERR_INVALID_ARG;
	}
	uint64_t maxImport = NATIVE_NV_MAX_BO_BYTES;
	if (gmmu_->vaSize() > 0ULL && gmmu_->vaSize() < maxImport) {
		maxImport = gmmu_->vaSize();
	}
	if (sizeBytes > maxImport) {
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
	const uint64_t len = sizeBytes;
	const uint64_t guardBytes = (guardPagePhys_ != 0ULL) ? NNV_AUTO_VA_GUARD_BYTES : 0ULL;
	uint64_t vaAlign = NNV_PAGE_SIZE_4K;
	if (len >= NNV_PAGE_SIZE_2M || pageSizeHint == NNV_PAGE_SIZE_2M || pageSizeHint == NNV_PAGE_SIZE_64K) {
		vaAlign = NNV_PAGE_SIZE_2M;
	}
	uint64_t va = 0ULL;
	if (!gmmu_->allocVa(len + guardBytes, vaAlign, &va)) {
		if (vaAlign != NNV_PAGE_SIZE_4K && !gmmu_->allocVa(len + guardBytes, NNV_PAGE_SIZE_4K, &va)) {
			return NNV_ERR_NO_MEMORY;
		} else if (vaAlign == NNV_PAGE_SIZE_4K) {
			return NNV_ERR_NO_MEMORY;
		}
	}

	GmmuMapAttrs attrs{};
	attrs.coherent = (memFlags & NNV_MEM_FLAG_GOP_SCANOUT) == 0U;
	attrs.vol      = (memFlags & NNV_MEM_FLAG_VOLATILE) != 0U;
	attrs.readOnly = (memFlags & NNV_MEM_FLAG_READ_ONLY) != 0U;
	attrs.priv     = (memFlags & NNV_MEM_FLAG_PRIVILEGED) != 0U;
	attrs.kind     = static_cast<uint8_t>((memFlags >> NNV_MEM_FLAG_PTE_KIND_SHIFT) & NNV_MEM_FLAG_PTE_KIND_MASK);

	const uint64_t totalPages = len / NNV_PAGE_SIZE_4K;
	uint64_t mappedPages = 0ULL;
	uint64_t phys0 = 0ULL;
	int rc = NNV_OK;
	while (mappedPages < totalPages && rc == NNV_OK) {
		size_t batch = static_cast<size_t>(totalPages - mappedPages);
		if (batch > kMapChunkPages) {
			batch = kMapChunkPages;
		}
		const uint64_t chunkOff = mappedPages * NNV_PAGE_SIZE_4K;
		const uint64_t chunkLen = static_cast<uint64_t>(batch) * NNV_PAGE_SIZE_4K;
		if (!fetchFn(fetchCtx, chunkOff, chunkLen, chunkPages_, batch)) {
			rc = NNV_ERR_NO_MEMORY;
			break;
		}
		if (mappedPages == 0ULL) {
			phys0 = chunkPages_[0];
		}
		rc = gmmu_->mapPagesAuto(va + chunkOff, chunkPages_, batch, attrs);
		if (rc == NNV_OK) {
			mappedPages += static_cast<uint64_t>(batch);
		}
	}
	if (rc != NNV_OK) {
		if (mappedPages > 0ULL) {
			(void)gmmu_->unmapRange(va, mappedPages * NNV_PAGE_SIZE_4K);
		}
		gmmu_->freeVa(va, len + guardBytes);
		return rc;
	}
	if (guardBytes > 0ULL) {
		rc = mapTrailingGuardPages(va + len, guardBytes);
		if (rc != NNV_OK) {
			(void)gmmu_->unmapRange(va, len);
			gmmu_->freeVa(va, len + guardBytes);
			return rc;
		}
	}
	if (cpuVirt && !cpuCmoElided_) {
		nvCleanInvalidateRange(cpuVirt, static_cast<size_t>(len));
	}

	bslot->inUse         = true;
	bslot->imported      = true;
	bslot->nonContig     = true;
	bslot->handle        = nextHandle_++;
	bslot->ownerClientId = ownerClientId;
	bslot->mapCount      = 1U;
	bslot->memFlags      = ((memFlags & NNV_MEM_FLAG_GOP_SCANOUT) != 0U)
		? (memFlags & ~NNV_MEM_FLAG_COHERENT)
		: (memFlags | NNV_MEM_FLAG_COHERENT);
	bslot->physAddr      = phys0;
	bslot->cpuVirt       = cpuVirt;
	bslot->backingObj    = nullptr;
	bslot->sizeBytes     = len;
	bslot->importCtx     = importCtx;
	bslot->importRelease = releaseCb;
	importedBoBytes_    += len;

	mslot->inUse           = true;
	mslot->vaAutoAllocated = true;
	mslot->boHandle        = bslot->handle;
	mslot->gpuVa           = va;
	mslot->lengthBytes     = len;
	mslot->guardBytes      = guardBytes;

	*handleOut = bslot->handle;
	*gpuVaOut  = va;
	if (mappedBytesOut) *mappedBytesOut = len;
	return NNV_OK;
}

namespace {
struct SlicePageFetchCtx {
	const uint64_t *pages;
	size_t totalPages;
};
static bool fetchSlicePages(void *ctx, uint64_t offsetBytes, uint64_t lengthBytes,
                            uint64_t *outPages4K, size_t maxPages) {
	auto *sc = static_cast<const SlicePageFetchCtx *>(ctx);
	const size_t startIdx = static_cast<size_t>(offsetBytes / NNV_PAGE_SIZE_4K);
	const size_t count = static_cast<size_t>(lengthBytes / NNV_PAGE_SIZE_4K);
	if (!sc || !sc->pages || count > maxPages || startIdx > sc->totalPages || count > sc->totalPages - startIdx) {
		return false;
	}
	memcpy(outPages4K, sc->pages + startIdx, count * sizeof(uint64_t));
	return true;
}
} // namespace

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
	if (!physPages4K || pageCount == 0U || pageCount > (NATIVE_NV_MAX_BO_BYTES / NNV_PAGE_SIZE_4K)) {
		return NNV_ERR_INVALID_ARG;
	}
	SlicePageFetchCtx sc{physPages4K, pageCount};
	return importExternalPagesStream(
		static_cast<uint64_t>(pageCount) * NNV_PAGE_SIZE_4K,
		fetchSlicePages, &sc,
		cpuVirt, memFlags, NNV_PAGE_SIZE_4K,
		ownerClientId, importCtx, releaseCb,
		handleOut, gpuVaOut, mappedBytesOut);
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
							(void)gmmu_->unmapRange(m.gpuVa, m.lengthBytes + m.guardBytes);
							if (m.vaAutoAllocated) {
								gmmu_->freeVa(m.gpuVa, m.lengthBytes + m.guardBytes);
							}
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
				if (importedBoBytes_ >= b.sizeBytes) {
					importedBoBytes_ -= b.sizeBytes;
				} else {
					importedBoBytes_ = 0ULL;
				}
				if (b.importRelease) {
					b.importRelease(b.importCtx, b.cpuVirt, b.sizeBytes);
				}
			} else {
				if (allocatedBoBytes_ >= b.sizeBytes) {
					allocatedBoBytes_ -= b.sizeBytes;
				} else {
					allocatedBoBytes_ = 0ULL;
				}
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
	const bool vaAuto = (requestedVa == 0ULL);
	bool useGuard = vaAuto && (guardPagePhys_ != 0ULL) &&
	                (pgSz == NNV_PAGE_SIZE_4K || pgSz == NNV_PAGE_SIZE_16K_XNU);
	uint64_t guardBytes = useGuard ? NNV_AUTO_VA_GUARD_BYTES : 0ULL;
	if (vaAuto) {
		uint64_t align = (pgSz == NNV_PAGE_SIZE_2M) ? NNV_PAGE_SIZE_2M : pgSz;
		if (len >= NNV_PAGE_SIZE_2M && align < NNV_PAGE_SIZE_2M) {
			align = NNV_PAGE_SIZE_2M;
		}
		if (!gmmu_->allocVa(len + guardBytes, align, &va)) {
			if (align == NNV_PAGE_SIZE_2M && pgSz != NNV_PAGE_SIZE_2M) {
				if (!gmmu_->allocVa(len + guardBytes, pgSz, &va)) {
					return NNV_ERR_NO_MEMORY;
				}
			} else {
				return NNV_ERR_NO_MEMORY;
			}
		}
	}

	GmmuMapAttrs attrs{};
	attrs.coherent = ((bo->memFlags | mapFlags) & NNV_MEM_FLAG_COHERENT) != 0U || gmmu_->isIoCoherent();
	attrs.readOnly = (mapFlags & NNV_MEM_FLAG_READ_ONLY) != 0U;
	attrs.priv     = (mapFlags & NNV_MEM_FLAG_PRIVILEGED) != 0U;
	attrs.vol      = ((bo->memFlags | mapFlags) & NNV_MEM_FLAG_VOLATILE) != 0U;
	attrs.kind     = static_cast<uint8_t>((mapFlags >> NNV_MEM_FLAG_PTE_KIND_SHIFT) & NNV_MEM_FLAG_PTE_KIND_MASK);

	int rc = NNV_OK;
	if (ops_.getPhysPages4K && bo->backingObj && bo->nonContig &&
	    (pgSz == NNV_PAGE_SIZE_4K || pgSz == NNV_PAGE_SIZE_16K_XNU)) {
		uint64_t totalPages = len / NNV_PAGE_SIZE_4K;
		uint64_t mapped = 0ULL;
		while (mapped < totalPages && rc == NNV_OK) {
			size_t batch = static_cast<size_t>(totalPages - mapped);
			if (batch > kMapChunkPages) {
				batch = kMapChunkPages;
			}
			uint64_t chunkOff = mapped * NNV_PAGE_SIZE_4K;
			uint64_t chunkLen = static_cast<uint64_t>(batch) * NNV_PAGE_SIZE_4K;
			if (!ops_.getPhysPages4K(ops_.ctx, bo->backingObj, offsetBytes + chunkOff, chunkLen, chunkPages_, batch)) {
				rc = NNV_ERR_NO_MEMORY;
				break;
			}
			rc = gmmu_->mapPagesAuto(va + chunkOff, chunkPages_, batch, attrs);
			if (rc == NNV_OK) {
				mapped += static_cast<uint64_t>(batch);
			}
		}
		if (rc != NNV_OK && mapped > 0ULL) {
			(void)gmmu_->unmapRange(va, mapped * NNV_PAGE_SIZE_4K);
		}
	} else {
		rc = gmmu_->mapRange(va, bo->physAddr + offsetBytes, len, pgSz, attrs);
	}
	if (rc != NNV_OK) {
		if (vaAuto) {
			gmmu_->freeVa(va, len + guardBytes);
		}
		return rc;
	}
	if (guardBytes > 0ULL) {
		rc = mapTrailingGuardPages(va + len, guardBytes);
		if (rc != NNV_OK) {
			(void)gmmu_->unmapRange(va, len);
			if (vaAuto) {
				gmmu_->freeVa(va, len + guardBytes);
			}
			return rc;
		}
	}
	mslot->inUse           = true;
	mslot->vaAutoAllocated = vaAuto;
	mslot->boHandle        = boHandle;
	mslot->gpuVa           = va;
	mslot->lengthBytes     = len;
	mslot->guardBytes      = guardBytes;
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
			int rc = gmmu_->unmapRange(m.gpuVa, m.lengthBytes + m.guardBytes);
			if (rc != NNV_OK) {
				return rc;
			}
			if (m.vaAutoAllocated) {
				gmmu_->freeVa(m.gpuVa, m.lengthBytes + m.guardBytes);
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
	if (bo->cpuVirt && !cpuCmoElided_) {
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
					(void)gmmu_->unmapRange(m.gpuVa, m.lengthBytes + m.guardBytes);
					if (m.vaAutoAllocated) {
						gmmu_->freeVa(m.gpuVa, m.lengthBytes + m.guardBytes);
					}
				}
				m = NvidiaMappingRecord{};
			}
		}
		b.mapCount = 0U;
		if (b.imported) {
			if (importedBoBytes_ >= b.sizeBytes) {
				importedBoBytes_ -= b.sizeBytes;
			} else {
				importedBoBytes_ = 0ULL;
			}
			if (b.importRelease) {
				b.importRelease(b.importCtx, b.cpuVirt, b.sizeBytes);
			}
		} else {
			if (allocatedBoBytes_ >= b.sizeBytes) {
				allocatedBoBytes_ -= b.sizeBytes;
			} else {
				allocatedBoBytes_ = 0ULL;
			}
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

uint64_t NvidiaMemoryManager::allocatedBoBytes() const {
	return allocatedBoBytes_;
}

uint64_t NvidiaMemoryManager::inUseBoBytes() const {
	return allocatedBoBytes_ + importedBoBytes_;
}

} // namespace unixnu::nv
