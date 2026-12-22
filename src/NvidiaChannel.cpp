// SPDX-License-Identifier: BSD-2-Clause-Patent
// Channel RAMIN/RAMFC/USERD/GPFIFO/Runlist implementation grounded in `hw_ram_ga10b.h`.

#include "NvidiaChannel.h"
#include "../hal/HalGa10b.h"

#include <string.h>

namespace unixnu::nv {

// Exact `hw_ram_ga10b.h` word offsets.
constexpr uint32_t kRamFcGpBaseLoW = 18U;
constexpr uint32_t kRamFcGpBaseHiW = 19U;
constexpr uint32_t kRamFcTargetW   = 43U;
constexpr uint32_t kRamFcConfigW   = 61U;
constexpr uint32_t kRamUserdGpGetW = 34U;
constexpr uint32_t kRamUserdGpPutW = 35U;

static bool isPowerOf2(uint32_t v) {
	return v >= 4U && (v & (v - 1U)) == 0U;
}

static uint32_t log2U32(uint32_t v) {
	uint32_t r = 0U;
	while ((v >>= 1U) != 0U) ++r;
	return r;
}

bool NvidiaChannelManager::init(
	NvidiaHal *hal,
	NvidiaGmmu *gmmu,
	NvidiaMemoryManager *mem,
	const NvidiaMmioOps &mmio) {
	if (!hal || !gmmu || !mem) {
		return false;
	}
	hal_  = hal;
	gmmu_ = gmmu;
	mem_  = mem;
	mmio_ = mmio;
	return true;
}

void NvidiaChannelManager::configureRunlistTargets(
	const NvidiaRunlistTarget &grTarget,
	const NvidiaRunlistTarget &ceTarget) {
	grTarget_ = grTarget;
	ceTarget_ = ceTarget;
}

void NvidiaChannelManager::setGrGoldenContext(
	const void *goldenCpu,
	uint32_t goldenBytes,
	uint64_t privAccessMapVa) {
	grGolden_.ready = (goldenCpu != nullptr && goldenBytes > 0U && privAccessMapVa != 0ULL);
	grGolden_.goldenCpu = goldenCpu;
	grGolden_.goldenBytes = goldenBytes;
	grGolden_.privAccessMapVa = privAccessMapVa;
}

void NvidiaChannelManager::setBar2EngMethodBufferPool(uint64_t baseGpuVa, uint32_t strideBytes) {
	bar2EngMethodBaseVa_ = baseGpuVa;
	bar2EngMethodStride_ = strideBytes;
}

bool NvidiaChannelManager::targetForClass(uint32_t engineClass, NvidiaRunlistTarget *out) const {
	if (!hal_ || !out) {
		return false;
	}
	const auto &c = hal_->caps();
	if ((engineClass == c.class3d || engineClass == c.classCompute) && grTarget_.configured) {
		*out = grTarget_;
		return true;
	}
	if (engineClass == c.classCopy && ceTarget_.configured) {
		*out = ceTarget_;
		return true;
	}
	return false;
}

int NvidiaChannelManager::rebuildAndSubmitRunlist(uint32_t runlistId) {
	if (!hal_ || !mem_ || !mmio_.write32 || hal_->caps().chipId != NATIVE_NV_CHIP_GA10B) {
		return NNV_OK;
	}
	const NvidiaRunlistTarget *tgt = nullptr;
	if (grTarget_.configured && grTarget_.runlistId == runlistId) {
		tgt = &grTarget_;
	} else if (ceTarget_.configured && ceTarget_.runlistId == runlistId) {
		tgt = &ceTarget_;
	}
	if (!tgt || tgt->rlPriBase == 0U) {
		return NNV_ERR_NOT_FOUND;
	}

	NvidiaRunlistBuffer *rb = nullptr;
	for (auto &b : runlistBufs_) {
		if (b.inUse && b.runlistId == runlistId) {
			rb = &b;
			break;
		}
	}
	if (!rb) {
		for (auto &b : runlistBufs_) {
			if (!b.inUse) {
				uint32_t bo0 = 0U, bo1 = 0U;
				if (mem_->allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &bo0, nullptr, nullptr) != NNV_OK) {
					return NNV_ERR_NO_MEMORY;
				}
				if (mem_->allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &bo1, nullptr, nullptr) != NNV_OK) {
					(void)mem_->freeBo(bo0);
					return NNV_ERR_NO_MEMORY;
				}
				b.runlistId = runlistId;
				b.boHandles[0] = bo0;
				b.boHandles[1] = bo1;
				b.activeIdx = 0U;
				b.capEntries = 4096U / NNV_RUNLIST_ENTRY_B;
				b.inUse = true;
				rb = &b;
				break;
			}
		}
	}
	if (!rb) {
		return NNV_ERR_NO_MEMORY;
	}
	uint32_t nextIdx = rb->activeIdx ^ 1U;
	const NvidiaBoRecord *rlRec = mem_->findBo(rb->boHandles[nextIdx]);
	if (!rlRec || !rlRec->cpuVirt) {
		return NNV_ERR_HW_FAULT;
	}

	auto *entries = static_cast<NvidiaRunlistEntry *>(rlRec->cpuVirt);
	uint32_t n = 0U;
	for (const auto &ch : channels_) {
		if (!ch.inUse || !ch.runlistBound || ch.runlistId != runlistId) {
			continue;
		}
		if (n + 2U > rb->capEntries) {
			return NNV_ERR_NO_MEMORY;
		}
		const NvidiaBoRecord *raminRec = mem_->findBo(ch.raminBo);
		const NvidiaBoRecord *userdRec = mem_->findBo(ch.userdBo);
		if (!raminRec || !userdRec) {
			return NNV_ERR_HW_FAULT;
		}
		encodeRunlistTsgEntry(&entries[n++], ch.hwChannelId, 1U, 128U);
		encodeRunlistChannelEntry(&entries[n++], ch.hwChannelId, raminRec->physAddr, userdRec->physAddr, hal_->isIoCoherent());
	}
	if (n > 0U) {
		nvCleanInvalidateRange(entries, static_cast<size_t>(n) * sizeof(NvidiaRunlistEntry));
	}
#if defined(__aarch64__) || defined(__arm64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__sync_synchronize();
#endif
	if (n == 0U) {
		if (mmio_.read32) {
			bool ready = false;
			for (uint32_t i = 0U; i < 2000U; ++i) {
				if ((mmio_.read32(mmio_.ctx, 0U, tgt->rlPriBase + GA10B_RUNLIST_SUBMIT_INFO) &
				     GA10B_RUNLIST_SUBMIT_INFO_PENDING) == 0U) {
					ready = true;
					break;
				}
				if (mmio_.delayUs) mmio_.delayUs(mmio_.ctx, 2U);
			}
			if (!ready) {
				return NNV_ERR_TIMEOUT;
			}
		}
		mmio_.write32(mmio_.ctx, 0U, tgt->rlPriBase + GA10B_RUNLIST_SUBMIT_BASE_LO, 0U);
		mmio_.write32(mmio_.ctx, 0U, tgt->rlPriBase + GA10B_RUNLIST_SUBMIT_BASE_HI, 0U);
		mmio_.write32(mmio_.ctx, 0U, tgt->rlPriBase + GA10B_RUNLIST_SUBMIT, 0U);
		if (mmio_.read32) {
			bool done = false;
			for (uint32_t i = 0U; i < 2000U; ++i) {
				if ((mmio_.read32(mmio_.ctx, 0U, tgt->rlPriBase + GA10B_RUNLIST_SUBMIT_INFO) &
				     GA10B_RUNLIST_SUBMIT_INFO_PENDING) == 0U) {
					done = true;
					break;
				}
				if (mmio_.delayUs) mmio_.delayUs(mmio_.ctx, 2U);
			}
			if (!done) {
				return NNV_ERR_TIMEOUT;
			}
		}
		rb->activeIdx = nextIdx;
		return NNV_OK;
	}
	auto *ga = static_cast<HalGa10b *>(hal_);
	int rc = ga->submitRunlist(mmio_, tgt->rlPriBase, rlRec->physAddr, n);
	if (rc == NNV_OK) {
		rb->activeIdx = nextIdx;
	}
	return rc;
}

void NvidiaChannelManager::encodeRunlistTsgEntry(
	NvidiaRunlistEntry *out,
	uint32_t tsgId,
	uint32_t channelCount,
	uint32_t timesliceUs) {
	memset(out, 0, sizeof(*out));
	// Exact `runlist_ram_gv11b_fusa.c:46-75`: type=TSG(1), timeout[31:24], scale[19:16].
	uint32_t timeout = (timesliceUs == 0U) ? 128U : timesliceUs;
	uint32_t scale = 0U;
	while (timeout > 0xFFU && scale < 0xFU) {
		timeout >>= 1U;
		scale++;
	}
	if (timeout > 0xFFU) timeout = 0xFFU;
	out->w[0] = 1U | ((scale & 0xFU) << 16U) | ((timeout & 0xFFU) << 24U);
	out->w[1] = channelCount & 0xFFU;
	out->w[2] = tsgId & 0xFFFU;
	out->w[3] = 0U;
}

void NvidiaChannelManager::encodeRunlistChannelEntry(
	NvidiaRunlistEntry *out,
	uint32_t hwChannelId,
	uint64_t raminPhys,
	uint64_t userdPhys,
	bool ioCoherent) {
	memset(out, 0, sizeof(*out));
	// `hw_ram_ga10b.h:147-160`: type=channel(0), inst/userd target=coh(2)/ncoh(3).
	uint32_t target = ioCoherent ? 2U : 3U;
	out->w[0] = ((target & 0x3U) << 4U) | ((target & 0x3U) << 6U) |
	            ((static_cast<uint32_t>(userdPhys >> 8U) & 0xFFFFFFU) << 8U);
	out->w[1] = static_cast<uint32_t>(userdPhys >> 32U);
	out->w[2] = (hwChannelId & 0xFFFU) |
	            ((static_cast<uint32_t>(raminPhys >> 12U) & 0xFFFFFU) << 12U);
	out->w[3] = static_cast<uint32_t>(raminPhys >> 32U);
}

int NvidiaChannelManager::createChannel(
	uint32_t engineClass,
	uint32_t gpfifoEntries,
	uint32_t fenceSlot,
	uint32_t *handleOut,
	uint32_t *hwIdOut,
	uint64_t *gpfifoVaOut,
	uint64_t *userdVaOut,
	uint32_t ownerClientId) {
	if (!hal_ || !gmmu_ || !mem_ || !handleOut || fenceSlot >= NATIVE_NV_FENCE_SLOTS) {
		return NNV_ERR_INVALID_ARG;
	}
	if (!isPowerOf2(gpfifoEntries) || gpfifoEntries > 4096U) {
		return NNV_ERR_INVALID_ARG;
	}
	const auto &c = hal_->caps();
	if (engineClass != c.class3d && engineClass != c.classCompute && engineClass != c.classCopy) {
		return NNV_ERR_UNSUPPORTED;
	}

	int slotIdx = -1;
	for (uint32_t off = 0U; off < NNV_MAX_CHANNELS; ++off) {
		uint32_t cand = (nextSlotHint_ + off) % NNV_MAX_CHANNELS;
		if (!channels_[cand].inUse) {
			slotIdx = static_cast<int>(cand);
			break;
		}
	}
	if (slotIdx < 0) {
		return NNV_ERR_NO_MEMORY;
	}

	constexpr uint32_t kCtrlMemFlags = NNV_MEM_FLAG_COHERENT | NNV_MEM_FLAG_VOLATILE;
	uint32_t raminBo = 0U, userdBo = 0U, gpfifoBo = 0U;
	uint64_t gpfifoBytes = static_cast<uint64_t>(gpfifoEntries) * sizeof(NativeNvidiaGpfifoEntry);
	if (mem_->allocBo(NNV_RAMIN_SIZE_B, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &raminBo, nullptr, nullptr) != NNV_OK) {
		return NNV_ERR_NO_MEMORY;
	}
	if (mem_->allocBo(NNV_USERD_SIZE_B, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &userdBo, nullptr, nullptr) != NNV_OK) {
		(void)mem_->freeBo(raminBo);
		return NNV_ERR_NO_MEMORY;
	}
	if (mem_->allocBo(gpfifoBytes, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &gpfifoBo, nullptr, nullptr) != NNV_OK) {
		(void)mem_->freeBo(userdBo);
		(void)mem_->freeBo(raminBo);
		return NNV_ERR_NO_MEMORY;
	}

	uint64_t gpfifoVa = 0ULL, userdVa = 0ULL;
	if (mem_->mapBo(gpfifoBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &gpfifoVa, nullptr) != NNV_OK ||
	    mem_->mapBo(userdBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &userdVa, nullptr) != NNV_OK) {
		if (gpfifoVa) (void)mem_->unmapBo(gpfifoVa, 0ULL);
		if (userdVa)  (void)mem_->unmapBo(userdVa, 0ULL);
		(void)mem_->freeBo(gpfifoBo);
		(void)mem_->freeBo(userdBo);
		(void)mem_->freeBo(raminBo);
		return NNV_ERR_NO_MEMORY;
	}

	NvidiaRunlistTarget target{};
	bool hasTarget = targetForClass(engineClass, &target);
	bool isGrClass = (engineClass == c.class3d || engineClass == c.classCompute);

	uint32_t grCtxBo = 0U, patchCtxBo = 0U, ctxHeaderBo = 0U;
	uint64_t grCtxVa = 0ULL, patchCtxVa = 0ULL, ctxHeaderVa = 0ULL;
	if (isGrClass && c.chipId == NATIVE_NV_CHIP_GA10B && grGolden_.ready) {
		uint64_t grSz = (static_cast<uint64_t>(grGolden_.goldenBytes) + 4095ULL) & ~4095ULL;
		if (mem_->allocBo(grSz, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &grCtxBo, nullptr, nullptr) != NNV_OK ||
		    mem_->allocBo(4096U, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &patchCtxBo, nullptr, nullptr) != NNV_OK ||
		    mem_->allocBo(4096U, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &ctxHeaderBo, nullptr, nullptr) != NNV_OK ||
		    mem_->mapBo(grCtxBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &grCtxVa, nullptr) != NNV_OK ||
		    mem_->mapBo(patchCtxBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &patchCtxVa, nullptr) != NNV_OK ||
		    mem_->mapBo(ctxHeaderBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &ctxHeaderVa, nullptr) != NNV_OK) {
			if (grCtxVa) (void)mem_->unmapBo(grCtxVa, 0ULL);
			if (patchCtxVa) (void)mem_->unmapBo(patchCtxVa, 0ULL);
			if (ctxHeaderVa) (void)mem_->unmapBo(ctxHeaderVa, 0ULL);
			if (grCtxBo) (void)mem_->freeBo(grCtxBo);
			if (patchCtxBo) (void)mem_->freeBo(patchCtxBo);
			if (ctxHeaderBo) (void)mem_->freeBo(ctxHeaderBo);
			(void)mem_->unmapBo(gpfifoVa, 0ULL);
			(void)mem_->unmapBo(userdVa, 0ULL);
			(void)mem_->freeBo(gpfifoBo);
			(void)mem_->freeBo(userdBo);
			(void)mem_->freeBo(raminBo);
			return NNV_ERR_NO_MEMORY;
		}
		const NvidiaBoRecord *grRec = mem_->findBo(grCtxBo);
		const NvidiaBoRecord *patchRec = mem_->findBo(patchCtxBo);
		const NvidiaBoRecord *hdrRec = mem_->findBo(ctxHeaderBo);
		memcpy(grRec->cpuVirt, grGolden_.goldenCpu, grGolden_.goldenBytes);
		HalGa10b::initMainGrCtxHeaderFields(
			static_cast<uint32_t *>(grRec->cpuVirt),
			patchCtxVa, grGolden_.privAccessMapVa, 0U);
		nvCleanInvalidateRange(grRec->cpuVirt, static_cast<size_t>(grSz));
		if (patchRec && patchRec->cpuVirt) {
			nvCleanInvalidateRange(patchRec->cpuVirt, 4096U);
		}
		HalGa10b::initGrCtxHeader(
			static_cast<uint32_t *>(hdrRec->cpuVirt),
			grCtxVa, patchCtxVa, grGolden_.privAccessMapVa);
		nvCleanInvalidateRange(hdrRec->cpuVirt, 4096U);
	}
	const NvidiaBoRecord *uRec = mem_->findBo(userdBo);
	if (uRec && uRec->cpuVirt) {
		nvCleanInvalidateRange(uRec->cpuVirt, NNV_USERD_SIZE_B);
	}
	const NvidiaBoRecord *gRec = mem_->findBo(gpfifoBo);
	if (gRec && gRec->cpuVirt) {
		nvCleanInvalidateRange(gRec->cpuVirt, static_cast<size_t>(gpfifoBytes));
	}

	// Populate RAMIN (RAMFC first, then PDB at words [128..129], plus GR ctx_header ptr if present).
	const NvidiaBoRecord *raminRec = mem_->findBo(raminBo);
	auto *raminW = static_cast<uint32_t *>(raminRec->cpuVirt);
	uint32_t hwChid = static_cast<uint32_t>(slotIdx);
	if (c.chipId == NATIVE_NV_CHIP_GA10B) {
		HalGa10b::setupGa10bRamfc(
			raminW, gpfifoVa, gpfifoEntries, hwChid, 0U,
			hasTarget ? target.rlengId : 0U,
			hasTarget ? target.intrId : 0U,
			false);
	} else {
		raminW[kRamFcGpBaseLoW] = static_cast<uint32_t>(gpfifoVa & 0xFFFFFFFCULL);
		raminW[kRamFcGpBaseHiW] = static_cast<uint32_t>(gpfifoVa >> 32U) | (log2U32(gpfifoEntries) << 16U);
		raminW[kRamFcTargetW]   = hal_->isIoCoherent() ? 2U : 3U;
		raminW[kRamFcConfigW]   = 1U; // Enable GPFIFO fetch
	}
	gmmu_->encodeRaminPdb(raminW);
	if (ctxHeaderVa != 0ULL) {
		HalGa10b::setRaminGrPtr(raminW, ctxHeaderVa);
	}
	if (c.chipId == NATIVE_NV_CHIP_GA10B && bar2EngMethodBaseVa_ != 0ULL && bar2EngMethodStride_ != 0U) {
		HalGa10b::setRaminEngMethodBuffer(
			raminW, bar2EngMethodBaseVa_ + static_cast<uint64_t>(hwChid) * bar2EngMethodStride_);
	}
	nvCleanInvalidateRange(raminW, NNV_RAMIN_SIZE_B);

	NvidiaChannelSlot &ch = channels_[slotIdx];
	ch.inUse          = true;
	nextSlotHint_     = (static_cast<uint32_t>(slotIdx) + 1U) % NNV_MAX_CHANNELS;
	ch.runlistBound   = hasTarget;
	ch.handle         = nextHandle_++;
	ch.ownerClientId  = ownerClientId;
	ch.hwChannelId    = hwChid;
	ch.runlistId      = hasTarget ? target.runlistId : 0U;
	ch.chramBase      = hasTarget ? target.chramBase : 0U;
	ch.engineClass    = engineClass;
	ch.fenceSlot      = fenceSlot;
	ch.gpfifoEntries  = gpfifoEntries;
	ch.gpPut          = 0U;
	ch.lastFence      = 0ULL;
	ch.raminBo        = raminBo;
	ch.userdBo        = userdBo;
	ch.gpfifoBo       = gpfifoBo;
	ch.grCtxBo        = grCtxBo;
	ch.patchCtxBo     = patchCtxBo;
	ch.ctxHeaderBo    = ctxHeaderBo;
	ch.gpfifoGpuVa    = gpfifoVa;
	ch.userdGpuVa     = userdVa;
	ch.grCtxGpuVa     = grCtxVa;
	ch.patchCtxGpuVa  = patchCtxVa;
	ch.ctxHeaderGpuVa = ctxHeaderVa;

	if (hasTarget && c.chipId == NATIVE_NV_CHIP_GA10B && mmio_.write32) {
		auto *ga = static_cast<HalGa10b *>(hal_);
		(void)gmmu_->takeTlbDirty();
		(void)ga->invalidateMmuTlb(mmio_, gmmu_->rootPdbPhys());
		(void)ga->enableChannel(mmio_, target.chramBase, hwChid, true);
		int rrc = rebuildAndSubmitRunlist(target.runlistId);
		if (rrc != NNV_OK) {
			(void)destroyChannel(ch.handle);
			return rrc;
		}
	}

	*handleOut = ch.handle;
	if (hwIdOut)     *hwIdOut     = ch.hwChannelId;
	if (gpfifoVaOut) *gpfifoVaOut = ch.gpfifoGpuVa;
	if (userdVaOut)  *userdVaOut  = ch.userdGpuVa;
	return NNV_OK;
}

int NvidiaChannelManager::destroyChannel(uint32_t channelHandle, uint32_t ownerClientId, bool enforceOwner) {
	for (auto &ch : channels_) {
		if (ch.inUse && ch.handle == channelHandle) {
			if (enforceOwner && ch.ownerClientId != ownerClientId) {
				return NNV_ERR_NOT_FOUND;
			}
			NvidiaChannelSlot saved = ch;
			ch = NvidiaChannelSlot{};
			if (saved.runlistBound && hal_ && hal_->caps().chipId == NATIVE_NV_CHIP_GA10B && mmio_.write32) {
				auto *ga = static_cast<HalGa10b *>(hal_);
				uint32_t rlPriBase = 0U;
				if (grTarget_.configured && grTarget_.runlistId == saved.runlistId) {
					rlPriBase = grTarget_.rlPriBase;
				} else if (ceTarget_.configured && ceTarget_.runlistId == saved.runlistId) {
					rlPriBase = ceTarget_.rlPriBase;
				}
				bool hadCtxReload = false;
				if (rlPriBase != 0U) {
					(void)ga->teardownChannelHw(mmio_, rlPriBase, saved.chramBase, saved.hwChannelId, &hadCtxReload);
				} else {
					(void)ga->enableChannel(mmio_, saved.chramBase, saved.hwChannelId, false);
				}
				if (hadCtxReload) {
					for (const auto &other : channels_) {
						if (other.inUse && other.runlistBound && other.runlistId == saved.runlistId) {
							mmio_.write32(mmio_.ctx, 0U,
							              saved.chramBase + GA10B_CHRAM_CHANNEL(other.hwChannelId),
							              GA10B_CHRAM_UPDATE_FORCE_CTX_RELOAD);
							break;
						}
					}
				}
				(void)rebuildAndSubmitRunlist(saved.runlistId);
			}
			if (saved.ctxHeaderGpuVa) (void)mem_->unmapBo(saved.ctxHeaderGpuVa, 0ULL);
			if (saved.patchCtxGpuVa)  (void)mem_->unmapBo(saved.patchCtxGpuVa, 0ULL);
			if (saved.grCtxGpuVa)     (void)mem_->unmapBo(saved.grCtxGpuVa, 0ULL);
			if (saved.ctxHeaderBo)    (void)mem_->freeBo(saved.ctxHeaderBo);
			if (saved.patchCtxBo)     (void)mem_->freeBo(saved.patchCtxBo);
			if (saved.grCtxBo)        (void)mem_->freeBo(saved.grCtxBo);
			(void)mem_->unmapBo(saved.gpfifoGpuVa, 0ULL);
			(void)mem_->unmapBo(saved.userdGpuVa, 0ULL);
			(void)mem_->freeBo(saved.gpfifoBo);
			(void)mem_->freeBo(saved.userdBo);
			(void)mem_->freeBo(saved.raminBo);
			return NNV_OK;
		}
	}
	return NNV_ERR_NOT_FOUND;
}

void NvidiaChannelManager::destroyAllForClient(uint32_t ownerClientId) {
	if (ownerClientId == 0U) {
		return;
	}
	uint32_t handles[NNV_MAX_CHANNELS]{};
	size_t count = 0U;
	for (const auto &ch : channels_) {
		if (ch.inUse && ch.ownerClientId == ownerClientId) {
			handles[count++] = ch.handle;
		}
	}
	for (size_t i = 0U; i < count; ++i) {
		(void)destroyChannel(handles[i], ownerClientId, true);
	}
}

bool NvidiaChannelManager::setChannelRunlist(
	uint32_t channelHandle,
	uint32_t runlistId,
	uint32_t rlengId,
	uint32_t engIntrVector) {
	if (!hal_ || !gmmu_ || !mem_) {
		return false;
	}
	for (auto &ch : channels_) {
		if (!ch.inUse || ch.handle != channelHandle) {
			continue;
		}
		ch.runlistId = runlistId;
		const NvidiaBoRecord *raminRec = mem_->findBo(ch.raminBo);
		if (!raminRec || !raminRec->cpuVirt) {
			return false;
		}
		auto *raminW = static_cast<uint32_t *>(raminRec->cpuVirt);
		if (hal_->caps().chipId == NATIVE_NV_CHIP_GA10B) {
			HalGa10b::setupGa10bRamfc(
				raminW, ch.gpfifoGpuVa, ch.gpfifoEntries, ch.hwChannelId, 0U, rlengId, engIntrVector, false);
		}
		gmmu_->encodeRaminPdb(raminW);
		if (ch.ctxHeaderGpuVa != 0ULL) {
			HalGa10b::setRaminGrPtr(raminW, ch.ctxHeaderGpuVa);
		}
		nvCleanInvalidateRange(raminW, NNV_RAMIN_SIZE_B);
		return true;
	}
	return false;
}

int NvidiaChannelManager::submitGpfifo(
	uint32_t channelHandle,
	const NativeNvidiaGpfifoEntry *entries,
	uint32_t count,
	uint64_t fenceValue,
	uint32_t *gpPutOut,
	uint32_t ownerClientId,
	bool enforceOwner) {
	if (!hal_ || !mem_ || !entries || count == 0U || count > NATIVE_NV_MAX_GPFIFO_BATCH) {
		return NNV_ERR_INVALID_ARG;
	}
	NvidiaChannelSlot *ch = nullptr;
	for (auto &slot : channels_) {
		if (slot.inUse && slot.handle == channelHandle) {
			ch = &slot;
			break;
		}
	}
	if (!ch) {
		return NNV_ERR_NOT_FOUND;
	}
	if (enforceOwner && ch->ownerClientId != ownerClientId) {
		return NNV_ERR_NOT_FOUND;
	}
	const NvidiaBoRecord *gpRec    = mem_->findBo(ch->gpfifoBo);
	const NvidiaBoRecord *userdRec = mem_->findBo(ch->userdBo);
	if (!gpRec || !userdRec) {
		return NNV_ERR_HW_FAULT;
	}

	auto *ring = static_cast<NativeNvidiaGpfifoEntry *>(gpRec->cpuVirt);
	auto *userd = static_cast<volatile uint32_t *>(userdRec->cpuVirt);
	nvCleanInvalidateRange(const_cast<const uint32_t *>(userd + kRamUserdGpGetW), sizeof(uint32_t));
	uint32_t mask = ch->gpfifoEntries - 1U;
	uint32_t gpGet = userd[kRamUserdGpGetW] & mask;
	uint32_t used = (ch->gpPut + ch->gpfifoEntries - gpGet) & mask;
	uint32_t freeSlots = ch->gpfifoEntries - 1U - used;
	if (count > freeSlots) {
		return NNV_ERR_BUSY;
	}

	uint32_t oldPut = ch->gpPut;
	for (uint32_t i = 0U; i < count; ++i) {
		// Validate each pushbuffer entry carries non-zero dword length in GP_ENTRY1[30:10].
		uint32_t lenDw = (entries[i].entry1 >> 10U) & 0x001FFFFFU;
		if (lenDw == 0U) {
			return NNV_ERR_INVALID_ARG;
		}
		ring[(oldPut + i) & mask] = entries[i];
	}
	if (oldPut + count <= ch->gpfifoEntries) {
		nvCleanInvalidateRange(&ring[oldPut], static_cast<size_t>(count) * sizeof(NativeNvidiaGpfifoEntry));
	} else {
		uint32_t firstPart = ch->gpfifoEntries - oldPut;
		uint32_t secondPart = count - firstPart;
		nvCleanInvalidateRange(&ring[oldPut], static_cast<size_t>(firstPart) * sizeof(NativeNvidiaGpfifoEntry));
		nvCleanInvalidateRange(&ring[0], static_cast<size_t>(secondPart) * sizeof(NativeNvidiaGpfifoEntry));
	}
	ch->gpPut = (oldPut + count) & mask;
	ch->lastFence = fenceValue;
	userd[kRamUserdGpPutW] = ch->gpPut;
	nvCleanInvalidateRange(const_cast<const uint32_t *>(userd + kRamUserdGpPutW), sizeof(uint32_t));
	if (hal_->caps().chipId == NATIVE_NV_CHIP_GA10B && gmmu_ && gmmu_->takeTlbDirty() && mmio_.write32) {
		(void)static_cast<HalGa10b *>(hal_)->invalidateMmuTlb(mmio_, gmmu_->rootPdbPhys());
	}
#if defined(__aarch64__) || defined(__arm64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__sync_synchronize();
#endif

	int rc = hal_->ringDoorbell(mmio_, ch->runlistId, ch->hwChannelId);
	if (rc != NNV_OK) {
		return rc;
	}
	if (gpPutOut) {
		*gpPutOut = ch->gpPut;
	}
	return NNV_OK;
}

void NvidiaChannelManager::signalFence(uint32_t fenceSlot, uint64_t completedValue, uint64_t timestampNs) {
	if (!mem_ || fenceSlot >= NATIVE_NV_FENCE_SLOTS) {
		return;
	}
	NativeNvidiaFencePage *fp = mem_->fencePage();
	if (!fp) {
		return;
	}
	if (completedValue >= fp->completed[fenceSlot]) {
		fp->completed[fenceSlot]  = completedValue;
		fp->timestamps[fenceSlot] = timestampNs;
		nvCleanInvalidateRange(const_cast<const uint64_t *>(&fp->completed[fenceSlot]), sizeof(uint64_t));
		nvCleanInvalidateRange(const_cast<const uint64_t *>(&fp->timestamps[fenceSlot]), sizeof(uint64_t));
	}
}

uint32_t NvidiaChannelManager::liveChannelCount() const {
	uint32_t n = 0U;
	for (const auto &ch : channels_) {
		if (ch.inUse) ++n;
	}
	return n;
}

const NvidiaChannelSlot *NvidiaChannelManager::findChannel(uint32_t channelHandle) const {
	for (const auto &ch : channels_) {
		if (ch.inUse && ch.handle == channelHandle) {
			return &ch;
		}
	}
	return nullptr;
}

} // namespace unixnu::nv
