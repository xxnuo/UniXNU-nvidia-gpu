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
	int unmapRange(uint64_t gpuVa, uint64_t lengthBytes);

	// Simple monotonic/aligned VA bump allocator inside [vaStart, vaEnd).
	bool allocVa(uint64_t lengthBytes, uint64_t alignBytes, uint64_t *vaOut);

	// Walk the 5-level page tables to resolve `gpuVa` -> `physOut` (for tests & diagnostics).
	bool translate(uint64_t gpuVa, uint64_t *physOut, uint32_t *leafPageSizeOut = nullptr, bool *coherentOut = nullptr) const;

	// Program RAMIN words 128..129 with this GMMU's root PDB.
	void encodeRaminPdb(uint32_t *raminWords) const;

	static GmmuFaultInfo decodeFaultEntry(const uint32_t words[8]);

	uint64_t rootPdbPhys() const { return rootPhys_; }
	bool isIoCoherent() const { return ioCoherent_; }
	size_t allocatedTablePages() const { return tableCount_; }
	bool takeTlbDirty() {
		bool d = tlbDirty_;
		tlbDirty_ = false;
		return d;
	}

private:
	struct TableNode {
		uint64_t phys = 0ULL;
		void *cpu = nullptr;
		TableNode **children = nullptr;
		size_t childCount = 0U;
	};

	TableNode *allocNode(size_t childCount);
	void freeNode(TableNode *node);
	TableNode *ensureNextDir(TableNode *parent, uint32_t idx, uint32_t childCount);
	TableNode *ensurePteTable(TableNode *pde0Node, uint32_t pde0Idx, bool big64k);
	int mapSingleLeaf(uint64_t gpuVa, uint64_t physAddr, bool big64k, const GmmuMapAttrs &attrs, bool barrier = true);

	GmmuPageAllocator alloc_{};
	bool initialized_ = false;
	bool ioCoherent_ = false;
	uint64_t vaStart_ = 0ULL;
	uint64_t vaEnd_ = 0ULL;
	uint64_t vaCursor_ = 0ULL;
	TableNode *root_ = nullptr;
	uint64_t rootPhys_ = 0ULL;
	size_t tableCount_ = 0U;
	bool tlbDirty_ = false;
};

} // namespace unixnu::nv

#endif /* UNIXNU_NVIDIA_GMMU_H */
