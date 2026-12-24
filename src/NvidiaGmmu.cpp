// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ampere GA10B 5-level ver2 GMMU page-table manager implementation.

#include "NvidiaGmmu.h"

#include <string.h>

#if defined(__APPLE__) && defined(KERNEL)
#include <IOKit/IOLib.h>
static inline void *gmmuZeroAlloc(size_t bytes) {
	void *p = IOMalloc(static_cast<vm_size_t>(bytes));
	if (p) memset(p, 0, bytes);
	return p;
}
static inline void gmmuFree(void *p, size_t bytes) {
	if (p) IOFree(p, static_cast<vm_size_t>(bytes));
}
#else
#include <stdlib.h>
static inline void *gmmuZeroAlloc(size_t bytes) {
	return calloc(1U, bytes);
}
static inline void gmmuFree(void *p, size_t) {
	free(p);
}
#endif

namespace unixnu::nv {

static inline uint32_t idxPde3(uint64_t va) { return static_cast<uint32_t>((va >> 47U) & 0x3ULL); }
static inline uint32_t idxPde2(uint64_t va) { return static_cast<uint32_t>((va >> 38U) & 0x1FFULL); }
static inline uint32_t idxPde1(uint64_t va) { return static_cast<uint32_t>((va >> 29U) & 0x1FFULL); }
static inline uint32_t idxPde0(uint64_t va) { return static_cast<uint32_t>((va >> 21U) & 0xFFULL); }
static inline uint32_t idxPteSmall(uint64_t va) { return static_cast<uint32_t>((va >> 12U) & 0x1FFULL); }
static inline uint32_t idxPteBig(uint64_t va)   { return static_cast<uint32_t>((va >> 16U) & 0x1FULL); }

static inline uint64_t alignUp(uint64_t v, uint64_t a) {
	return (v + a - 1ULL) & ~(a - 1ULL);
}

static inline uint32_t pdeAperture(bool coh) {
	return coh ? GMMU_PDE_APERTURE_SYSMEM_COH : GMMU_PDE_APERTURE_SYSMEM_NCOH;
}

static inline uint32_t pteAperture(bool coh) {
	return coh ? GMMU_PTE_APERTURE_SYSMEM_COH : GMMU_PTE_APERTURE_SYSMEM_NCOH;
}

NvidiaGmmu::~NvidiaGmmu() {
	destroy();
}

NvidiaGmmu::TableNode *NvidiaGmmu::allocNode(size_t childCount) {
	uint64_t phys = 0ULL;
	void *cpu = nullptr;
	if (!alloc_.allocPage4K(alloc_.ctx, &phys, &cpu) || !cpu || (phys & 0xFFFULL) != 0ULL) {
		return nullptr;
	}
	memset(cpu, 0, NNV_PAGE_SIZE_4K);
	nvCleanInvalidateRange(cpu, NNV_PAGE_SIZE_4K);
	auto *node = static_cast<TableNode *>(gmmuZeroAlloc(sizeof(TableNode)));
	if (!node) {
		if (alloc_.freePage4K) {
			alloc_.freePage4K(alloc_.ctx, phys, cpu);
		}
		return nullptr;
	}
	node->phys = phys;
	node->cpu  = cpu;
	if (childCount > 0U) {
		node->children = static_cast<TableNode **>(gmmuZeroAlloc(childCount * sizeof(TableNode *)));
		if (!node->children) {
			if (alloc_.freePage4K) {
				alloc_.freePage4K(alloc_.ctx, phys, cpu);
			}
			gmmuFree(node, sizeof(TableNode));
			return nullptr;
		}
		node->childCount = childCount;
	}
	++tableCount_;
	return node;
}

void NvidiaGmmu::freeNode(TableNode *node) {
	if (!node) {
		return;
	}
	if (node->children) {
		for (size_t i = 0U; i < node->childCount; ++i) {
			if (node->children[i]) {
				freeNode(node->children[i]);
			}
		}
		gmmuFree(node->children, node->childCount * sizeof(TableNode *));
	}
	if (alloc_.freePage4K) {
		alloc_.freePage4K(alloc_.ctx, node->phys, node->cpu);
	}
	gmmuFree(node, sizeof(TableNode));
	if (tableCount_ > 0U) {
		--tableCount_;
	}
}

bool NvidiaGmmu::ensureVaFreeCap(size_t need) {
	if (need <= vaFreeCap_) {
		return true;
	}
	size_t nextCap = (vaFreeCap_ == 0U) ? 64U : vaFreeCap_;
	while (nextCap < need) {
		if (nextCap > (SIZE_MAX / 2U / sizeof(VaRange))) {
			return false;
		}
		nextCap *= 2U;
	}
	auto *nextBuf = static_cast<VaRange *>(gmmuZeroAlloc(nextCap * sizeof(VaRange)));
	if (!nextBuf) {
		return false;
	}
	if (vaFree_ && vaFreeCount_ > 0U) {
		memcpy(nextBuf, vaFree_, vaFreeCount_ * sizeof(VaRange));
	}
	if (vaFree_) {
		gmmuFree(vaFree_, vaFreeCap_ * sizeof(VaRange));
	}
	vaFree_    = nextBuf;
	vaFreeCap_ = nextCap;
	return true;
}

bool NvidiaGmmu::init(const GmmuPageAllocator &alloc, bool ioCoherent, uint64_t vaStart, uint64_t vaEnd) {
	destroy();
	if (!alloc.allocPage4K || vaEnd <= vaStart || (vaStart & 0xFFFULL) != 0ULL || (vaEnd & 0xFFFULL) != 0ULL) {
		return false;
	}
	if (vaEnd > (1ULL << 49U)) {
		return false;
	}
	alloc_      = alloc;
	ioCoherent_ = ioCoherent;
	vaStart_    = vaStart;
	vaEnd_      = vaEnd;

	if (!ensureVaFreeCap(64U)) {
		return false;
	}
	vaFree_[0]   = {vaStart, vaEnd};
	vaFreeCount_ = 1U;

	root_ = allocNode(4U);
	if (!root_) {
		gmmuFree(vaFree_, vaFreeCap_ * sizeof(VaRange));
		vaFree_      = nullptr;
		vaFreeCount_ = 0U;
		vaFreeCap_   = 0U;
		return false;
	}
	rootPhys_          = root_->phys;
	mappedBigPages64K_ = 0ULL;
	initialized_       = true;
	return true;
}

void NvidiaGmmu::destroy() {
	if (root_) {
		freeNode(root_);
		root_ = nullptr;
	}
	if (vaFree_) {
		gmmuFree(vaFree_, vaFreeCap_ * sizeof(VaRange));
		vaFree_ = nullptr;
	}
	vaFreeCount_       = 0U;
	vaFreeCap_         = 0U;
	rootPhys_          = 0ULL;
	initialized_       = false;
	tableCount_        = 0U;
	mappedBigPages64K_ = 0ULL;
}

NvidiaGmmu::TableNode *NvidiaGmmu::ensureNextDir(TableNode *parent, uint32_t idx, uint32_t childCount) {
	if (idx >= parent->childCount) {
		return nullptr;
	}
	if (parent->children[idx]) {
		return parent->children[idx];
	}
	TableNode *child = allocNode(childCount);
	if (!child) {
		return nullptr;
	}
	parent->children[idx] = child;

	// Standard 8-byte PDE format (`gmmu_ga10b_fusa.c:62-97`).
	uint64_t shifted = child->phys >> 12U;
	uint32_t *words = static_cast<uint32_t *>(parent->cpu) + (idx * 2U);
	words[0] = pdeAperture(ioCoherent_) |
	           GMMU_PDE_VOL_TRUE |
	           ((static_cast<uint32_t>(shifted) & 0x00FFFFFFU) << 8U);
	words[1] = static_cast<uint32_t>(shifted >> 24U);
	nvCleanInvalidateRange(words, 8U);
	return child;
}

NvidiaGmmu::TableNode *NvidiaGmmu::ensurePteTable(TableNode *pde0Node, uint32_t pde0Idx, bool big64k) {
	if (pde0Idx >= pde0Node->childCount) {
		return nullptr;
	}
	uint32_t *words = static_cast<uint32_t *>(pde0Node->cpu) + (pde0Idx * 4U);
	bool hasBig   = (words[0] & (GMMU_PDE_APERTURE_VIDMEM | GMMU_PDE_APERTURE_SYSMEM_COH | GMMU_PDE_APERTURE_SYSMEM_NCOH)) != 0U;
	bool hasSmall = (words[2] & (GMMU_PDE_APERTURE_VIDMEM | GMMU_PDE_APERTURE_SYSMEM_COH | GMMU_PDE_APERTURE_SYSMEM_NCOH)) != 0U;

	// Guard against dual-page-size conflict on the same 2 MiB PDE0 slot (`gmmu_ga10b_fusa.c:321`).
	if ((big64k && hasSmall) || (!big64k && hasBig)) {
		return nullptr;
	}
	if (pde0Node->children[pde0Idx]) {
		return pde0Node->children[pde0Idx];
	}
	TableNode *pteTbl = allocNode(0U);
	if (!pteTbl) {
		return nullptr;
	}
	pde0Node->children[pde0Idx] = pteTbl;

	if (big64k) {
		uint64_t shifted = pteTbl->phys >> 8U;
		words[0] = pdeAperture(ioCoherent_) |
		           GMMU_PDE_VOL_TRUE |
		           ((static_cast<uint32_t>(shifted) & 0x0FFFFFFFU) << 4U);
		words[1] = static_cast<uint32_t>(shifted >> 28U);
		nvCleanInvalidateRange(words, 8U);
	} else {
		uint64_t shifted = pteTbl->phys >> 12U;
		words[2] = pdeAperture(ioCoherent_) |
		           GMMU_PDE_VOL_TRUE |
		           ((static_cast<uint32_t>(shifted) & 0x00FFFFFFU) << 8U);
		words[3] = static_cast<uint32_t>(shifted >> 24U);
		nvCleanInvalidateRange(words + 2U, 8U);
	}
	return pteTbl;
}

int NvidiaGmmu::mapSingleLeaf(uint64_t gpuVa, uint64_t physAddr, bool big64k, const GmmuMapAttrs &attrs, bool barrier) {
	TableNode *pde2 = ensureNextDir(root_, idxPde3(gpuVa), 512U);
	if (!pde2) return NNV_ERR_NO_MEMORY;
	TableNode *pde1 = ensureNextDir(pde2, idxPde2(gpuVa), 512U);
	if (!pde1) return NNV_ERR_NO_MEMORY;
	TableNode *pde0 = ensureNextDir(pde1, idxPde1(gpuVa), 256U);
	if (!pde0) return NNV_ERR_NO_MEMORY;
	TableNode *pteTbl = ensurePteTable(pde0, idxPde0(gpuVa), big64k);
	if (!pteTbl) return NNV_ERR_BUSY;

	bool effectiveCoh = ioCoherent_ && attrs.coherent;
	uint32_t pteIdx = big64k ? idxPteBig(gpuVa) : idxPteSmall(gpuVa);
	uint64_t shifted = physAddr >> 12U;
	uint32_t w0 = GMMU_PTE_VALID_TRUE |
	              pteAperture(effectiveCoh) |
	              ((static_cast<uint32_t>(shifted) & 0x00FFFFFFU) << 8U);
	if (attrs.priv)     w0 |= GMMU_PTE_PRIV_TRUE;
	if (attrs.readOnly) w0 |= GMMU_PTE_READ_ONLY_TRUE;
	if (attrs.vol)      w0 |= GMMU_PTE_VOL_TRUE;
	uint32_t w1 = static_cast<uint32_t>(shifted >> 24U) | (static_cast<uint32_t>(attrs.kind) << 24U);

	uint32_t *pte = static_cast<uint32_t *>(pteTbl->cpu) + (pteIdx * 2U);
	const bool wasValid = (pte[0] & GMMU_PTE_VALID_TRUE) != 0U;
	pte[0] = w0;
	pte[1] = w1;
	if (!wasValid) {
		++pteTbl->livePtes;
		if (big64k) {
			++mappedBigPages64K_;
		}
	}
	if (barrier) {
		nvCleanInvalidateRange(pte, 8U);
	} else if ((pteIdx & 7U) == 7U) {
		nvCleanInvalidateRangeNoBarrier(pte - 14U, 64U);
	}
	tlbDirty_ = true;
	return NNV_OK;
}

int NvidiaGmmu::mapRange(
	uint64_t gpuVa,
	uint64_t physAddr,
	uint64_t lengthBytes,
	uint32_t pageSizeBytes,
	const GmmuMapAttrs &attrs) {
	if (!initialized_ || lengthBytes == 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	if (gpuVa < vaStart_ || gpuVa >= vaEnd_ || lengthBytes > (vaEnd_ - gpuVa)) {
		return NNV_ERR_INVALID_ARG;
	}

	bool big64k = false;
	uint64_t hwStep = NNV_PAGE_SIZE_4K;
	switch (pageSizeBytes) {
	case NNV_PAGE_SIZE_4K:
		big64k = false;
		hwStep = NNV_PAGE_SIZE_4K;
		break;
	case NNV_PAGE_SIZE_16K_XNU:
		// Split every 16 KiB XNU host page into 4x 4 KiB GPU PTEs.
		big64k = false;
		hwStep = NNV_PAGE_SIZE_4K;
		if ((gpuVa & 0x3FFFULL) != 0ULL || (physAddr & 0x3FFFULL) != 0ULL || (lengthBytes & 0x3FFFULL) != 0ULL) {
			return NNV_ERR_INVALID_ARG;
		}
		break;
	case NNV_PAGE_SIZE_64K:
		big64k = true;
		hwStep = NNV_PAGE_SIZE_64K;
		break;
	case NNV_PAGE_SIZE_2M:
		// Populate all 32x 64 KiB big PTEs covering the aligned 2 MiB PDE0 slot.
		big64k = true;
		hwStep = NNV_PAGE_SIZE_64K;
		if ((gpuVa & (NNV_PAGE_SIZE_2M - 1ULL)) != 0ULL ||
		    (physAddr & (NNV_PAGE_SIZE_2M - 1ULL)) != 0ULL ||
		    (lengthBytes & (NNV_PAGE_SIZE_2M - 1ULL)) != 0ULL) {
			return NNV_ERR_INVALID_ARG;
		}
		break;
	default:
		return NNV_ERR_INVALID_ARG;
	}

	if ((gpuVa & (hwStep - 1ULL)) != 0ULL || (physAddr & (hwStep - 1ULL)) != 0ULL || (lengthBytes & (hwStep - 1ULL)) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}

	for (uint64_t off = 0ULL; off < lengthBytes; off += hwStep) {
		const bool isLast = (off + hwStep >= lengthBytes);
		int rc = mapSingleLeaf(gpuVa + off, physAddr + off, big64k, attrs, isLast);
		if (rc != NNV_OK) {
			nvCacheBarrier();
			return rc;
		}
	}
	return NNV_OK;
}

int NvidiaGmmu::mapPages(
	uint64_t gpuVa,
	const uint64_t *physPages4K,
	size_t pageCount,
	const GmmuMapAttrs &attrs) {
	if (!initialized_ || !physPages4K || pageCount == 0U || (gpuVa & 0xFFFULL) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	if (pageCount > (UINT64_MAX / NNV_PAGE_SIZE_4K)) {
		return NNV_ERR_INVALID_ARG;
	}
	uint64_t lengthBytes = static_cast<uint64_t>(pageCount) * NNV_PAGE_SIZE_4K;
	if (gpuVa < vaStart_ || gpuVa >= vaEnd_ || lengthBytes > (vaEnd_ - gpuVa)) {
		return NNV_ERR_INVALID_ARG;
	}
	for (size_t i = 0U; i < pageCount; ++i) {
		uint64_t pa = physPages4K[i];
		if (pa == 0ULL || (pa & 0xFFFULL) != 0ULL) {
			if (i > 0U) {
				(void)unmapRange(gpuVa, static_cast<uint64_t>(i) * NNV_PAGE_SIZE_4K);
			}
			return NNV_ERR_INVALID_ARG;
		}
		const bool isLast = (i + 1U == pageCount);
		int rc = mapSingleLeaf(gpuVa + static_cast<uint64_t>(i) * NNV_PAGE_SIZE_4K, pa, false, attrs, isLast);
		if (rc != NNV_OK) {
			nvCacheBarrier();
			if (i > 0U) {
				(void)unmapRange(gpuVa, static_cast<uint64_t>(i) * NNV_PAGE_SIZE_4K);
			}
			return rc;
		}
	}
	return NNV_OK;
}

int NvidiaGmmu::mapPagesBig64K(
	uint64_t gpuVa,
	const uint64_t *physPages64K,
	size_t pageCount64K,
	const GmmuMapAttrs &attrs) {
	if (!initialized_ || !physPages64K || pageCount64K == 0U || (gpuVa & 0xFFFFULL) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	if (pageCount64K > (UINT64_MAX / NNV_PAGE_SIZE_64K)) {
		return NNV_ERR_INVALID_ARG;
	}
	uint64_t lengthBytes = static_cast<uint64_t>(pageCount64K) * NNV_PAGE_SIZE_64K;
	if (gpuVa < vaStart_ || gpuVa >= vaEnd_ || lengthBytes > (vaEnd_ - gpuVa)) {
		return NNV_ERR_INVALID_ARG;
	}
	for (size_t i = 0U; i < pageCount64K; ++i) {
		uint64_t pa = physPages64K[i];
		if (pa == 0ULL || (pa & 0xFFFFULL) != 0ULL) {
			if (i > 0U) {
				(void)unmapRange(gpuVa, static_cast<uint64_t>(i) * NNV_PAGE_SIZE_64K);
			}
			return NNV_ERR_INVALID_ARG;
		}
		const bool isLast = (i + 1U == pageCount64K);
		int rc = mapSingleLeaf(gpuVa + static_cast<uint64_t>(i) * NNV_PAGE_SIZE_64K, pa, true, attrs, isLast);
		if (rc != NNV_OK) {
			nvCacheBarrier();
			if (i > 0U) {
				(void)unmapRange(gpuVa, static_cast<uint64_t>(i) * NNV_PAGE_SIZE_64K);
			}
			return rc;
		}
	}
	return NNV_OK;
}

int NvidiaGmmu::mapPagesAuto(
	uint64_t gpuVa,
	const uint64_t *physPages4K,
	size_t pageCount4K,
	const GmmuMapAttrs &attrs) {
	if (!initialized_ || !physPages4K || pageCount4K == 0U || (gpuVa & 0xFFFULL) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	if (pageCount4K > (UINT64_MAX / NNV_PAGE_SIZE_4K)) {
		return NNV_ERR_INVALID_ARG;
	}
	uint64_t lengthBytes = static_cast<uint64_t>(pageCount4K) * NNV_PAGE_SIZE_4K;
	if (gpuVa < vaStart_ || gpuVa >= vaEnd_ || lengthBytes > (vaEnd_ - gpuVa)) {
		return NNV_ERR_INVALID_ARG;
	}

	constexpr size_t kPagesPer2M  = NNV_PAGE_SIZE_2M / NNV_PAGE_SIZE_4K;  // 512
	constexpr size_t kPagesPer64K = NNV_PAGE_SIZE_64K / NNV_PAGE_SIZE_4K; // 16
	constexpr size_t kBigPer2M    = NNV_PAGE_SIZE_2M / NNV_PAGE_SIZE_64K; // 32

	size_t mapped = 0U;
	while (mapped < pageCount4K) {
		uint64_t va = gpuVa + static_cast<uint64_t>(mapped) * NNV_PAGE_SIZE_4K;
		size_t rem = pageCount4K - mapped;
		if ((va & (NNV_PAGE_SIZE_2M - 1ULL)) == 0ULL && rem >= kPagesPer2M) {
			uint64_t bigAddrs[kBigPer2M];
			bool allBigContig = true;
			for (size_t g = 0U; g < kBigPer2M && allBigContig; ++g) {
				size_t base = mapped + g * kPagesPer64K;
				uint64_t pa0 = physPages4K[base];
				if (pa0 == 0ULL || (pa0 & 0xFFFFULL) != 0ULL) {
					allBigContig = false;
					break;
				}
				for (size_t k = 1U; k < kPagesPer64K; ++k) {
					if (physPages4K[base + k] != pa0 + static_cast<uint64_t>(k) * NNV_PAGE_SIZE_4K) {
						allBigContig = false;
						break;
					}
				}
				bigAddrs[g] = pa0;
			}
			int rc = NNV_ERR_BUSY;
			if (allBigContig) {
				rc = mapPagesBig64K(va, bigAddrs, kBigPer2M, attrs);
			}
			if (rc == NNV_ERR_BUSY) {
				rc = mapPages(va, physPages4K + mapped, kPagesPer2M, attrs);
			}
			if (rc != NNV_OK) {
				if (mapped > 0U) {
					(void)unmapRange(gpuVa, static_cast<uint64_t>(mapped) * NNV_PAGE_SIZE_4K);
				}
				return rc;
			}
			mapped += kPagesPer2M;
			continue;
		}
		// Map up to the next 2 MiB boundary (or the remaining tail) with 4 KiB pages.
		uint64_t next2M = alignUp(va + NNV_PAGE_SIZE_4K, NNV_PAGE_SIZE_2M);
		size_t toBoundary = static_cast<size_t>((next2M - va) / NNV_PAGE_SIZE_4K);
		size_t batch = (rem < toBoundary) ? rem : toBoundary;
		int rc = mapPages(va, physPages4K + mapped, batch, attrs);
		if (rc != NNV_OK) {
			if (mapped > 0U) {
				(void)unmapRange(gpuVa, static_cast<uint64_t>(mapped) * NNV_PAGE_SIZE_4K);
			}
			return rc;
		}
		mapped += batch;
	}
	return NNV_OK;
}

int NvidiaGmmu::unmapRange(uint64_t gpuVa, uint64_t lengthBytes) {
	if (!initialized_ || lengthBytes == 0ULL || (gpuVa & 0xFFFULL) != 0ULL || (lengthBytes & 0xFFFULL) != 0ULL) {
		return NNV_ERR_INVALID_ARG;
	}
	if (gpuVa < vaStart_ || gpuVa >= vaEnd_ || lengthBytes > (vaEnd_ - gpuVa)) {
		return NNV_ERR_INVALID_ARG;
	}

	uint64_t off = 0ULL;
	while (off < lengthBytes) {
		uint64_t va = gpuVa + off;
		TableNode *pde2 = root_->children[idxPde3(va)];
		if (!pde2) {
			uint64_t next = ((va >> 47U) + 1ULL) << 47U;
			off = (next > gpuVa && (next - gpuVa) < lengthBytes) ? (next - gpuVa) : lengthBytes;
			continue;
		}
		TableNode *pde1 = pde2->children[idxPde2(va)];
		if (!pde1) {
			uint64_t next = ((va >> 38U) + 1ULL) << 38U;
			off = (next > gpuVa && (next - gpuVa) < lengthBytes) ? (next - gpuVa) : lengthBytes;
			continue;
		}
		TableNode *pde0 = pde1->children[idxPde1(va)];
		if (!pde0) {
			uint64_t next = ((va >> 29U) + 1ULL) << 29U;
			off = (next > gpuVa && (next - gpuVa) < lengthBytes) ? (next - gpuVa) : lengthBytes;
			continue;
		}
		uint32_t i0 = idxPde0(va);
		TableNode *pteTbl = pde0->children[i0];
		if (!pteTbl) {
			uint64_t next = ((va >> 21U) + 1ULL) << 21U;
			off = (next > gpuVa && (next - gpuVa) < lengthBytes) ? (next - gpuVa) : lengthBytes;
			continue;
		}
		uint32_t *dw = static_cast<uint32_t *>(pde0->cpu) + (i0 * 4U);
		bool isBig = (dw[0] & (GMMU_PDE_APERTURE_VIDMEM | GMMU_PDE_APERTURE_SYSMEM_COH | GMMU_PDE_APERTURE_SYSMEM_NCOH)) != 0U;
		if (isBig) {
			if ((va & 0xFFFFULL) != 0ULL || (lengthBytes - off) < NNV_PAGE_SIZE_64K) {
				nvCacheBarrier();
				return NNV_ERR_INVALID_ARG;
			}
			uint32_t *pte = static_cast<uint32_t *>(pteTbl->cpu) + (idxPteBig(va) * 2U);
			if ((pte[0] & GMMU_PTE_VALID_TRUE) != 0U) {
				if (pteTbl->livePtes > 0U) --pteTbl->livePtes;
				if (mappedBigPages64K_ > 0ULL) --mappedBigPages64K_;
			}
			pte[0] = 0U;
			pte[1] = 0U;
			nvCleanInvalidateRangeNoBarrier(pte, 8U);
			tlbDirty_ = true;
			off += NNV_PAGE_SIZE_64K;
		} else {
			const uint32_t sidx = idxPteSmall(va);
			uint32_t *pte = static_cast<uint32_t *>(pteTbl->cpu) + (sidx * 2U);
			if ((pte[0] & GMMU_PTE_VALID_TRUE) != 0U && pteTbl->livePtes > 0U) {
				--pteTbl->livePtes;
			}
			pte[0] = 0U;
			pte[1] = 0U;
			if ((sidx & 7U) == 7U || (off + NNV_PAGE_SIZE_4K) >= lengthBytes || pteTbl->livePtes == 0U) {
				nvCleanInvalidateRangeNoBarrier(pte, 8U);
			}
			tlbDirty_ = true;
			off += NNV_PAGE_SIZE_4K;
		}
		// Reclaim empty leaf PTE table and clear PDE0 slot so VA ranges can switch 4K <-> 64K cleanly.
		if (pteTbl->livePtes == 0U) {
			dw[0] = 0U;
			dw[1] = 0U;
			dw[2] = 0U;
			dw[3] = 0U;
			nvCleanInvalidateRangeNoBarrier(dw, 16U);
			pde0->children[i0] = nullptr;
			freeNode(pteTbl);
		}
	}
	nvCacheBarrier();
	return NNV_OK;
}

bool NvidiaGmmu::allocVa(uint64_t lengthBytes, uint64_t alignBytes, uint64_t *vaOut) {
	if (!initialized_ || !vaOut || lengthBytes == 0ULL) {
		return false;
	}
	uint64_t align = (alignBytes < NNV_PAGE_SIZE_4K) ? NNV_PAGE_SIZE_4K : alignBytes;
	if ((align & (align - 1ULL)) != 0ULL) {
		return false;
	}
	if (lengthBytes > (vaEnd_ - vaStart_)) {
		return false;
	}
	uint64_t alignedLen = alignUp(lengthBytes, NNV_PAGE_SIZE_4K);
	if (alignedLen < lengthBytes) {
		return false;
	}
	for (size_t i = 0U; i < vaFreeCount_; ++i) {
		const uint64_t rStart = vaFree_[i].start;
		const uint64_t rEnd   = vaFree_[i].end;
		const uint64_t cand   = alignUp(rStart, align);
		if (cand < rStart || cand > rEnd || alignedLen > (rEnd - cand)) {
			continue;
		}
		const uint64_t allocEnd = cand + alignedLen;
		const bool hasLeft  = (cand > rStart);
		const bool hasRight = (allocEnd < rEnd);
		if (hasLeft && hasRight) {
			if (!ensureVaFreeCap(vaFreeCount_ + 1U)) {
				return false;
			}
			memmove(vaFree_ + i + 2U, vaFree_ + i + 1U, (vaFreeCount_ - i - 1U) * sizeof(VaRange));
			vaFree_[i]      = {rStart, cand};
			vaFree_[i + 1U] = {allocEnd, rEnd};
			++vaFreeCount_;
		} else if (hasLeft) {
			vaFree_[i].end = cand;
		} else if (hasRight) {
			vaFree_[i].start = allocEnd;
		} else {
			memmove(vaFree_ + i, vaFree_ + i + 1U, (vaFreeCount_ - i - 1U) * sizeof(VaRange));
			--vaFreeCount_;
		}
		*vaOut = cand;
		return true;
	}
	return false;
}

void NvidiaGmmu::freeVa(uint64_t gpuVa, uint64_t lengthBytes) {
	if (!initialized_ || lengthBytes == 0ULL || gpuVa < vaStart_ || gpuVa >= vaEnd_) {
		return;
	}
	uint64_t alignedLen = alignUp(lengthBytes, NNV_PAGE_SIZE_4K);
	if (alignedLen < lengthBytes) {
		return;
	}
	uint64_t end = (alignedLen > (vaEnd_ - gpuVa)) ? vaEnd_ : (gpuVa + alignedLen);
	uint64_t start = gpuVa & ~0xFFFULL;
	if (start < vaStart_) start = vaStart_;
	if (end <= start) return;

	// Find sorted insertion index.
	size_t pos = 0U;
	while (pos < vaFreeCount_ && vaFree_[pos].start < start) {
		++pos;
	}
	// Merge with predecessor if overlapping or adjacent.
	if (pos > 0U && vaFree_[pos - 1U].end >= start) {
		--pos;
		if (end > vaFree_[pos].end) {
			vaFree_[pos].end = end;
		}
	} else {
		if (!ensureVaFreeCap(vaFreeCount_ + 1U)) {
			return;
		}
		memmove(vaFree_ + pos + 1U, vaFree_ + pos, (vaFreeCount_ - pos) * sizeof(VaRange));
		vaFree_[pos] = {start, end};
		++vaFreeCount_;
	}
	// Coalesce any subsequent overlapping or adjacent ranges.
	while (pos + 1U < vaFreeCount_ && vaFree_[pos].end >= vaFree_[pos + 1U].start) {
		if (vaFree_[pos + 1U].end > vaFree_[pos].end) {
			vaFree_[pos].end = vaFree_[pos + 1U].end;
		}
		memmove(vaFree_ + pos + 1U, vaFree_ + pos + 2U, (vaFreeCount_ - pos - 2U) * sizeof(VaRange));
		--vaFreeCount_;
	}
}

bool NvidiaGmmu::translate(
	uint64_t gpuVa,
	uint64_t *physOut,
	uint32_t *leafPageSizeOut,
	bool *coherentOut) const {
	if (!initialized_ || !root_) {
		return false;
	}
	TableNode *pde2 = root_->children[idxPde3(gpuVa)];
	if (!pde2) return false;
	TableNode *pde1 = pde2->children[idxPde2(gpuVa)];
	if (!pde1) return false;
	TableNode *pde0 = pde1->children[idxPde1(gpuVa)];
	if (!pde0) return false;
	uint32_t i0 = idxPde0(gpuVa);
	TableNode *pteTbl = pde0->children[i0];
	if (!pteTbl) return false;

	const uint32_t *dw = static_cast<const uint32_t *>(pde0->cpu) + (i0 * 4U);
	bool isBig = (dw[0] & (GMMU_PDE_APERTURE_VIDMEM | GMMU_PDE_APERTURE_SYSMEM_COH | GMMU_PDE_APERTURE_SYSMEM_NCOH)) != 0U;
	uint32_t pteIdx = isBig ? idxPteBig(gpuVa) : idxPteSmall(gpuVa);
	const uint32_t *pte = static_cast<const uint32_t *>(pteTbl->cpu) + (pteIdx * 2U);
	if ((pte[0] & GMMU_PTE_VALID_TRUE) == 0U) {
		return false;
	}
	uint64_t paBase = ((static_cast<uint64_t>(pte[1] & 0x00FFFFFFU) << 24U) |
	                   ((pte[0] >> 8U) & 0x00FFFFFFU)) << 12U;
	uint64_t pageMask = isBig ? 0xFFFFULL : 0xFFFULL;
	if (physOut) {
		*physOut = paBase | (gpuVa & pageMask);
	}
	if (leafPageSizeOut) {
		*leafPageSizeOut = isBig ? NNV_PAGE_SIZE_64K : NNV_PAGE_SIZE_4K;
	}
	if (coherentOut) {
		*coherentOut = (pte[0] & 0x6U) == GMMU_PTE_APERTURE_SYSMEM_COH;
	}
	return true;
}

void NvidiaGmmu::encodeRaminPdb(uint32_t *raminWords) const {
	uint32_t target = ioCoherent_ ? RAMIN_PDB_TARGET_SYSMEM_COH : RAMIN_PDB_TARGET_SYSMEM_NCOH;
	uint32_t lo = target |
	              RAMIN_PDB_VOL_TRUE |
	              RAMIN_PDB_USE_VER2_PT_FORMAT |
	              RAMIN_PDB_BIG_PAGE_64KB |
	              (static_cast<uint32_t>(rootPhys_ >> 12U) << 12U);
	uint32_t hi = static_cast<uint32_t>(rootPhys_ >> 32U);
	raminWords[128] = lo;
	raminWords[129] = hi;
	// Subcontext 0 PDB valid mask + entry (`ramin_gv11b_fusa.c:48-131`).
	raminWords[166] = 1U;
	raminWords[168] = lo;
	raminWords[169] = hi;
}

GmmuFaultInfo NvidiaGmmu::decodeFaultEntry(const uint32_t words[8]) {
	GmmuFaultInfo info{};
	info.instPtr    = (static_cast<uint64_t>(words[1]) << 32U) | (words[0] & 0xFFFFF000U);
	info.faultAddr  = (static_cast<uint64_t>(words[3]) << 32U) | (words[2] & 0xFFFFF000U);
	info.timestamp  = (static_cast<uint64_t>(words[5]) << 32U) | words[4];
	info.engineId   = words[6] & 0x1FFU;
	info.faultType  = words[7] & 0x1FU;
	info.replayable = ((words[7] >> 7U) & 0x1U) != 0U;
	info.clientId   = (words[7] >> 8U) & 0x7FU;
	info.clientType = (words[7] >> 20U) & 0x1U;
	info.accessType = (words[7] >> 16U) & 0xFU;
	info.gpcId      = (words[7] >> 24U) & 0x1FU;
	info.valid      = ((words[7] >> 31U) & 0x1U) != 0U;
	return info;
}

} // namespace unixnu::nv
