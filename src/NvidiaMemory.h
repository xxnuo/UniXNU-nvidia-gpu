// SPDX-License-Identifier: BSD-2-Clause-Patent
// Buffer object manager, refcounted GMMU bindings, and RO shared fence page.

#ifndef UNIXNU_NVIDIA_MEMORY_H
#define UNIXNU_NVIDIA_MEMORY_H

#include <stddef.h>
#include <stdint.h>

#include "../include/NativeNvidiaABI.h"
#include "NvidiaGmmu.h"

namespace unixnu::nv {

constexpr uint32_t NNV_MAX_BOS      = 4096U;
constexpr uint32_t NNV_MAX_MAPPINGS = 4096U;
constexpr uint64_t NNV_AUTO_VA_GUARD_BYTES = 4ULL * NNV_PAGE_SIZE_4K;

struct NvidiaBoBackingOps {
	void *ctx;
	bool (*allocBo)(void *ctx, size_t bytes, size_t alignBytes, uint64_t *physOut, void **cpuOut);
	void (*freeBo)(void *ctx, uint64_t phys, void *cpu, size_t bytes);
	bool (*allocBoEx)(void *ctx, size_t bytes, size_t alignBytes, uint64_t *physOut, void **cpuOut, void **backingObjOut) = nullptr;
	bool (*getPhysPages4K)(void *ctx, void *backingObj, uint64_t offsetBytes, uint64_t lengthBytes, uint64_t *outPages4K, size_t maxPages) = nullptr;
};

struct NvidiaBoRecord {
	bool inUse = false;
	bool imported = false;
	bool nonContig = false;
	uint32_t handle = 0U;
	uint32_t ownerClientId = 0U;
	uint32_t mapCount = 0U;
	uint32_t memFlags = 0U;
	uint64_t physAddr = 0ULL;
	void *cpuVirt = nullptr;
	void *backingObj = nullptr;
	uint64_t sizeBytes = 0ULL;
	void *importCtx = nullptr;
	void (*importRelease)(void *importCtx, void *cpuVirt, uint64_t sizeBytes) = nullptr;
	uint32_t firstMapSlotPlus1 = 0U;
};

struct NvidiaMappingRecord {
	bool inUse = false;
	bool vaAutoAllocated = false;
	uint32_t boHandle = 0U;
	uint64_t gpuVa = 0ULL;
	uint64_t lengthBytes = 0ULL;
	uint64_t guardBytes = 0ULL;
	uint32_t prevMapSlotPlus1 = 0U;
	uint32_t nextMapSlotPlus1 = 0U;
};

class NvidiaMemoryManager {
public:
	using ExternalPageFetchFn = bool (*)(void *fetchCtx, uint64_t offsetBytes, uint64_t lengthBytes,
	                                     uint64_t *outPages4K, size_t maxPages);

	NvidiaMemoryManager() = default;
	~NvidiaMemoryManager();

	bool init(const NvidiaBoBackingOps &ops, NvidiaGmmu *gmmu);
	void shutdown();

	int allocBo(uint64_t sizeBytes, uint32_t memFlags, uint32_t alignBytes,
	            uint32_t *handleOut, uint64_t *allocBytesOut, uint64_t *physHintOut,
	            uint32_t ownerClientId = 0U);
	int importExternalPages(const uint64_t *physPages4K, size_t pageCount, void *cpuVirt,
	                        uint32_t memFlags, uint32_t ownerClientId,
	                        void *importCtx, void (*releaseCb)(void *importCtx, void *cpuVirt, uint64_t sizeBytes),
	                        uint32_t *handleOut, uint64_t *gpuVaOut, uint64_t *mappedBytesOut);
	int importExternalPagesStream(uint64_t sizeBytes, ExternalPageFetchFn fetchFn, void *fetchCtx,
	                              void *cpuVirt, uint32_t memFlags, uint32_t pageSizeHint,
	                              uint32_t ownerClientId,
	                              void *importCtx, void (*releaseCb)(void *importCtx, void *cpuVirt, uint64_t sizeBytes),
	                              uint32_t *handleOut, uint64_t *gpuVaOut, uint64_t *mappedBytesOut);
	int freeBo(uint32_t boHandle, uint32_t ownerClientId = 0U, bool enforceOwner = false);
	int mapBo(uint32_t boHandle, uint32_t pageSizeBytes, uint64_t requestedVa,
	          uint64_t offsetBytes, uint64_t lengthBytes, uint32_t mapFlags,
	          uint64_t *gpuVaOut, uint64_t *mappedBytesOut,
	          uint32_t ownerClientId = 0U, bool enforceOwner = false);
	int unmapBo(uint64_t gpuVa, uint64_t lengthBytes,
	            uint32_t ownerClientId = 0U, bool enforceOwner = false);
	int syncBo(uint32_t boHandle, uint32_t syncFlags, uint64_t offsetBytes, uint64_t lengthBytes,
	           uint32_t ownerClientId = 0U, bool enforceOwner = false);
	void freeAllForClient(uint32_t ownerClientId);

	const NvidiaBoRecord *findBo(uint32_t boHandle) const;
	const NvidiaMappingRecord *findMap(uint64_t gpuVa, uint64_t lengthBytes = 0ULL) const;
	NativeNvidiaFencePage *fencePage() { return fencePage_; }
	const NativeNvidiaFencePage *fencePage() const { return fencePage_; }
	uint64_t fencePagePhys() const { return fencePagePhys_; }
	void *fencePageBackingObj() const { return fencePageBackingObj_; }
	uint32_t liveBoCount() const;
	uint32_t liveMappingCount() const;
	uint64_t allocatedBoBytes() const;
	uint64_t inUseBoBytes() const;
	// Tegra234 GA10B is dma-coherent: when set, CPU cache maintenance (dc civac) is elided
	// for BO alloc/import/sync because GPU SYS_MEM_COHERENT accesses snoop the CPU caches.
	void setCpuCmoElided(bool on) { cpuCmoElided_ = on; }
	bool cpuCmoElided() const { return cpuCmoElided_; }

private:
	static constexpr size_t kMapChunkPages = 512U; // 2 MiB chunk (exact GA10B PDE0 slot)
	static constexpr uint32_t kHashCap = 8192U;    // Power of 2, load factor <= 0.5 for 4096 entries
	static constexpr uint32_t kHashMask = kHashCap - 1U;

	static uint32_t hashBoHandle(uint32_t handle);
	static uint32_t hashGpuVa(uint64_t gpuVa);
	void resetIndices();
	int allocBoSlot();
	void releaseBoSlot(uint32_t slot);
	int allocMapSlot();
	void releaseMapSlot(uint32_t slot);
	int findBoSlot(uint32_t boHandle) const;
	void boHashInsert(uint32_t handle, uint32_t slot);
	void boHashRemove(uint32_t handle);
	int findMapSlot(uint64_t gpuVa, uint64_t lengthBytes) const;
	void mapHashInsert(uint64_t gpuVa, uint32_t slot);
	void mapHashRemove(uint64_t gpuVa, uint32_t slot);
	void linkMapToBo(uint32_t boSlot, uint32_t mapSlot);
	void unlinkMapFromBo(uint32_t boSlot, uint32_t mapSlot);
	uint32_t allocNextHandle();

	int mapTrailingGuardPages(uint64_t endVa, uint64_t guardBytes);

	NvidiaBoBackingOps ops_{};
	NvidiaGmmu *gmmu_ = nullptr;
	uint32_t nextHandle_ = 1U;
	NvidiaBoRecord bos_[NNV_MAX_BOS]{};
	NvidiaMappingRecord maps_[NNV_MAX_MAPPINGS]{};
	uint32_t boHash_[kHashCap]{};      // 0 = empty, else boSlot + 1
	uint32_t mapVaHash_[kHashCap]{};   // 0 = empty, else mapSlot + 1
	uint32_t freeBoSlots_[NNV_MAX_BOS]{};
	uint32_t freeBoTop_ = 0U;
	uint32_t freeMapSlots_[NNV_MAX_MAPPINGS]{};
	uint32_t freeMapTop_ = 0U;
	uint32_t liveBoCount_ = 0U;
	uint32_t liveMapCount_ = 0U;
	uint64_t chunkPages_[kMapChunkPages]{};
	NativeNvidiaFencePage *fencePage_ = nullptr;
	uint64_t fencePagePhys_ = 0ULL;
	void *fencePageBackingObj_ = nullptr;
	void *guardPageCpu_ = nullptr;
	uint64_t guardPagePhys_ = 0ULL;
	void *guardPageBackingObj_ = nullptr;
	uint64_t allocatedBoBytes_ = 0ULL;
	uint64_t importedBoBytes_ = 0ULL;
	bool cpuCmoElided_ = false;
};

} // namespace unixnu::nv

#endif /* UNIXNU_NVIDIA_MEMORY_H */
