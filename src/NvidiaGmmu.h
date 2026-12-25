// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ampere GA10B 5-level ver2 GMMU page-table manager grounded in
// `nv-tegra/drivers/linux-nvgpu/drivers/gpu/nvgpu/hal/mm/gmmu/gmmu_ga10b_fusa.c`
// and `include/nvgpu/hw/ga10b/hw_gmmu_ga10b.h`.

#ifndef UNIXNU_NVIDIA_GMMU_H
#define UNIXNU_NVIDIA_GMMU_H

#include <stddef.h>
#include <stdint.h>

#include "../include/NativeNvidiaABI.h"

namespace unixnu::nv {

static inline void nvCleanInvalidateRangeNoBarrier(const void *ptr, size_t bytes) {
#if defined(__APPLE__) && defined(KERNEL) && (defined(__aarch64__) || defined(__arm64__))
	if (!ptr || bytes == 0U) {
		return;
	}
	uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63U);
	uintptr_t end   = (reinterpret_cast<uintptr_t>(ptr) + bytes + 63U) & ~static_cast<uintptr_t>(63U);
	for (uintptr_t addr = start; addr < end; addr += 64U) {
		__asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
	}
#else
	(void)ptr;
	(void)bytes;
#endif
}

static inline void nvCacheBarrier() {
#if defined(__APPLE__) && defined(KERNEL) && (defined(__aarch64__) || defined(__arm64__))
	__asm__ volatile("dsb sy" ::: "memory");
#endif
}

static inline void nvCleanInvalidateRange(const void *ptr, size_t bytes) {
	nvCleanInvalidateRangeNoBarrier(ptr, bytes);
	nvCacheBarrier();
}

// Exact `hw_gmmu_ga10b.h` encoding constants.
constexpr uint32_t GMMU_PDE_APERTURE_VIDMEM      = 0x2U;
constexpr uint32_t GMMU_PDE_APERTURE_SYSMEM_COH  = 0x4U;
constexpr uint32_t GMMU_PDE_APERTURE_SYSMEM_NCOH = 0x6U;
constexpr uint32_t GMMU_PDE_VOL_TRUE             = 0x8U;

constexpr uint32_t GMMU_PTE_VALID_TRUE           = 0x1U;
constexpr uint32_t GMMU_PTE_APERTURE_VIDMEM      = 0x0U;
constexpr uint32_t GMMU_PTE_APERTURE_SYSMEM_COH  = 0x4U;
constexpr uint32_t GMMU_PTE_APERTURE_SYSMEM_NCOH = 0x6U;
constexpr uint32_t GMMU_PTE_VOL_TRUE             = 0x8U;
constexpr uint32_t GMMU_PTE_PRIV_TRUE            = 0x20U;
constexpr uint32_t GMMU_PTE_READ_ONLY_TRUE       = 0x40U;

// Exact `hw_ram_ga10b.h` PDB word 128 flags.
constexpr uint32_t RAMIN_PDB_TARGET_SYSMEM_COH   = 0x2U;
constexpr uint32_t RAMIN_PDB_TARGET_SYSMEM_NCOH  = 0x3U;
constexpr uint32_t RAMIN_PDB_VOL_TRUE            = 0x4U;
constexpr uint32_t RAMIN_PDB_USE_VER2_PT_FORMAT  = 0x400U;
constexpr uint32_t RAMIN_PDB_BIG_PAGE_64KB       = 0x800U;

// Page table allocator callback (returns 4 KiB aligned zeroed DMA page).
struct GmmuPageAllocator {
	void *ctx;
	bool (*allocPage4K)(void *ctx, uint64_t *physOut, void **cpuOut);
	void (*freePage4K)(void *ctx, uint64_t phys, void *cpu);
};

// Decoded GA10B MMU fault buffer entry (32 bytes, `hw_gmmu_ga10b.h:87-118`).
struct GmmuFaultInfo {
	uint64_t instPtr;
	uint64_t faultAddr;
	uint64_t timestamp;
	uint32_t engineId;
	uint32_t faultType;
	uint32_t clientId;
	uint32_t clientType;
	uint32_t accessType;
	uint32_t gpcId;
	bool valid;
	bool replayable;
};

struct GmmuMapAttrs {
	bool coherent = true;
	bool readOnly = false;
	bool priv     = false;
	bool vol      = false;
	uint8_t kind  = 0U;
};

class NvidiaGmmu {
public:
	NvidiaGmmu() = default;
	~NvidiaGmmu();

	NvidiaGmmu(const NvidiaGmmu &) = delete;
	NvidiaGmmu &operator=(const NvidiaGmmu &) = delete;

	bool init(const GmmuPageAllocator &alloc, bool ioCoherent, uint64_t vaStart, uint64_t vaEnd);
	void destroy();

	// Map a single physical page (4K, 16K XNU -> 4x4K GPU PTEs, 64K big page, or 2M contiguous).
	int mapRange(uint64_t gpuVa, uint64_t physAddr, uint64_t lengthBytes, uint32_t pageSizeBytes, const GmmuMapAttrs &attrs);
	// Map a scatter-gather list of 4 KiB physical pages starting at `gpuVa`.
	int mapPages(uint64_t gpuVa, const uint64_t *physPages4K, size_t pageCount, const GmmuMapAttrs &attrs);
	// Map a scatter-gather list of 64 KiB physical pages starting at 64 KiB-aligned `gpuVa`.
	int mapPagesBig64K(uint64_t gpuVa, const uint64_t *physPages64K, size_t pageCount64K, const GmmuMapAttrs &attrs);
	// Map 4 KiB physical pages, auto-promoting 2 MiB-aligned chunks whose 64 KiB sub-blocks are
	// physically aligned and contiguous to GA10B 64 KiB big pages (16x fewer TLB misses).
	int mapPagesAuto(uint64_t gpuVa, const uint64_t *physPages4K, size_t pageCount4K, const GmmuMapAttrs &attrs);
	int unmapRange(uint64_t gpuVa, uint64_t lengthBytes);

	// Coalescing free-list VA allocator inside [vaStart, vaEnd).
	bool allocVa(uint64_t lengthBytes, uint64_t alignBytes, uint64_t *vaOut);
	void freeVa(uint64_t gpuVa, uint64_t lengthBytes);

	// Walk the 5-level page tables to resolve `gpuVa` -> `physOut` (for tests & diagnostics).
	bool translate(uint64_t gpuVa, uint64_t *physOut, uint32_t *leafPageSizeOut = nullptr, bool *coherentOut = nullptr) const;

	// Program RAMIN words 128..129 with this GMMU's root PDB.
	void encodeRaminPdb(uint32_t *raminWords) const;

	static GmmuFaultInfo decodeFaultEntry(const uint32_t words[8]);

	uint64_t rootPdbPhys() const { return rootPhys_; }
	uint64_t vaStart() const { return vaStart_; }
	uint64_t vaEnd() const { return vaEnd_; }
	uint64_t vaSize() const { return (vaEnd_ > vaStart_) ? (vaEnd_ - vaStart_) : 0ULL; }
	bool isIoCoherent() const { return ioCoherent_; }
	size_t allocatedTablePages() const { return tableCount_; }
	size_t freeVaRangeCount() const { return vaFreeCount_; }
	uint64_t mappedBigPages64K() const { return mappedBigPages64K_; }
	bool hasTlbDirty() const {
		return __atomic_load_n(&tlbDirty_, __ATOMIC_ACQUIRE);
	}
	bool takeTlbDirty() {
		return __atomic_exchange_n(&tlbDirty_, false, __ATOMIC_ACQ_REL);
	}
	void markTlbDirty() {
		__atomic_store_n(&tlbDirty_, true, __ATOMIC_RELEASE);
	}

private:
	struct TableNode {
		uint64_t phys = 0ULL;
		void *cpu = nullptr;
		TableNode **children = nullptr;
		size_t childCount = 0U;
		uint16_t livePtes = 0U;
	};

	struct VaRange {
		uint64_t start = 0ULL;
		uint64_t end = 0ULL;
	};

	TableNode *allocNode(size_t childCount);
	void freeNode(TableNode *node);
	TableNode *ensureNextDir(TableNode *parent, uint32_t idx, uint32_t childCount);
	TableNode *ensurePteTable(TableNode *pde0Node, uint32_t pde0Idx, bool big64k);
	int mapSingleLeaf(uint64_t gpuVa, uint64_t physAddr, bool big64k, const GmmuMapAttrs &attrs, bool barrier = true);
	bool ensureVaFreeCap(size_t need);

	GmmuPageAllocator alloc_{};
	bool initialized_ = false;
	bool ioCoherent_ = false;
	uint64_t vaStart_ = 0ULL;
	uint64_t vaEnd_ = 0ULL;
	VaRange *vaFree_ = nullptr;
	size_t vaFreeCount_ = 0U;
	size_t vaFreeCap_ = 0U;
	TableNode *root_ = nullptr;
	uint64_t rootPhys_ = 0ULL;
	size_t tableCount_ = 0U;
	uint64_t mappedBigPages64K_ = 0ULL;
	bool tlbDirty_ = false;
};

} // namespace unixnu::nv

#endif /* UNIXNU_NVIDIA_GMMU_H */
