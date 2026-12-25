// SPDX-License-Identifier: BSD-2-Clause-Patent
// Channel RAMIN/RAMFC/USERD/GPFIFO/Runlist implementation grounded in `hw_ram_ga10b.h`,
// `common/fifo/runlist.c:175-305`, and `hal/fifo/runlist_ram_gv11b_fusa.c:46-75`.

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

static uint64_t alignUp4K(uint64_t v) {
	return (v + 4095ULL) & ~4095ULL;
}

uint32_t NvidiaChannelManager::defaultTimesliceForPriority(uint32_t priority) {
	switch (priority) {
	case NNV_PRIO_LOW:    return NNV_PRIO_LOW_TIMESLICE_US;
	case NNV_PRIO_HIGH:   return NNV_PRIO_HIGH_TIMESLICE_US;
	case NNV_PRIO_MEDIUM:
	default:              return NNV_PRIO_MEDIUM_TIMESLICE_US;
	}
}

bool NvidiaChannelManager::resolvePriorityTimeslice(
	uint32_t priority,
	uint32_t requestedTimesliceUs,
	uint32_t *outTimesliceUs) {
	if (priority > NNV_PRIO_HIGH || !outTimesliceUs) {
		return false;
	}
	if (requestedTimesliceUs == 0U) {
		*outTimesliceUs = defaultTimesliceForPriority(priority);
		return true;
	}
	if (requestedTimesliceUs < NNV_PRIO_MIN_TIMESLICE_US ||
	    requestedTimesliceUs > NNV_PRIO_MAX_TIMESLICE_US) {
		return false;
	}
	*outTimesliceUs = requestedTimesliceUs;
	return true;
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
	uint64_t privAccessMapVa,
	uint32_t preemptImageBytes,
	bool enableGfxp) {
	grGolden_.ready = (goldenCpu != nullptr && goldenBytes > 0U && privAccessMapVa != 0ULL);
	grGolden_.goldenCpu = goldenCpu;
	grGolden_.goldenBytes = goldenBytes;
	grGolden_.privAccessMapVa = privAccessMapVa;
	grGolden_.preemptImageBytes = preemptImageBytes;
	grGolden_.enableGfxp = (enableGfxp && preemptImageBytes > 0U);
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

void NvidiaChannelManager::setClientDefaultPriorityLocked(
	uint32_t clientId,
	uint32_t priority,
	uint32_t timesliceUs) {
	if (clientId == 0U) {
		return;
	}
	int emptyIdx = -1;
	for (uint32_t i = 0U; i < NNV_MAX_CLIENT_PRIOS; ++i) {
		if (clientPrios_[i].inUse && clientPrios_[i].clientId == clientId) {
			clientPrios_[i].priority = priority;
			clientPrios_[i].timesliceUs = timesliceUs;
			return;
		}
		if (!clientPrios_[i].inUse && emptyIdx < 0) {
			emptyIdx = static_cast<int>(i);
		}
	}
	uint32_t target = (emptyIdx >= 0) ? static_cast<uint32_t>(emptyIdx) : (clientId % NNV_MAX_CLIENT_PRIOS);
	clientPrios_[target] = {true, clientId, priority, timesliceUs};
}

void NvidiaChannelManager::getClientDefaultPriorityLocked(
	uint32_t clientId,
	uint32_t *priorityOut,
	uint32_t *timesliceUsOut) const {
	if (clientId != 0U) {
		for (const auto &cp : clientPrios_) {
			if (cp.inUse && cp.clientId == clientId) {
				if (priorityOut) *priorityOut = cp.priority;
				if (timesliceUsOut) *timesliceUsOut = cp.timesliceUs;
				return;
			}
		}
	}
	if (priorityOut) *priorityOut = NNV_PRIO_MEDIUM;
	if (timesliceUsOut) *timesliceUsOut = NNV_PRIO_MEDIUM_TIMESLICE_US;
}

void NvidiaChannelManager::clearClientDefaultPriorityLocked(uint32_t clientId) {
	if (clientId == 0U) {
		return;
	}
	for (auto &cp : clientPrios_) {
		if (cp.inUse && cp.clientId == clientId) {
			cp = NvidiaClientPrioDefault{};
		}
	}
}

int NvidiaChannelManager::setClientDefaultPriority(uint32_t clientId, uint32_t priority, uint32_t timesliceUs) {
	uint32_t effTs = 0U;
	if (!resolvePriorityTimeslice(priority, timesliceUs, &effTs)) {
		return NNV_ERR_INVALID_ARG;
	}
	lockChan();
	setClientDefaultPriorityLocked(clientId, priority, effTs);
	unlockChan();
	return NNV_OK;
}

void NvidiaChannelManager::getClientDefaultPriority(
	uint32_t clientId,
	uint32_t *priorityOut,
	uint32_t *timesliceUsOut) const {
	lockChan();
	getClientDefaultPriorityLocked(clientId, priorityOut, timesliceUsOut);
	unlockChan();
}

uint32_t NvidiaChannelManager::buildRunlistSchedule(
	const NvidiaRunlistSchedInput *items,
	uint32_t itemCount,
	bool ioCoherent,
	NvidiaRunlistEntry *outEntries,
	uint32_t capEntries,
	bool *fellBackFlatOut) {
	if (fellBackFlatOut) {
		*fellBackFlatOut = false;
	}
	if (!items || itemCount == 0U || !outEntries || capEntries < 2U) {
		return 0U;
	}
	uint32_t highIdx[NNV_MAX_CHANNELS]{};
	uint32_t medIdx[NNV_MAX_CHANNELS]{};
	uint32_t lowIdx[NNV_MAX_CHANNELS]{};
	uint32_t nHigh = 0U, nMed = 0U, nLow = 0U;
	for (uint32_t i = 0U; i < itemCount && i < NNV_MAX_CHANNELS; ++i) {
		if (items[i].priority == NNV_PRIO_HIGH) {
			highIdx[nHigh++] = i;
		} else if (items[i].priority == NNV_PRIO_LOW) {
			lowIdx[nLow++] = i;
		} else {
			medIdx[nMed++] = i;
		}
	}

	uint32_t n = 0U;
	auto emitOne = [&](uint32_t idx) -> bool {
		if (n + 2U > capEntries) {
			return false;
		}
		const NvidiaRunlistSchedInput &it = items[idx];
		encodeRunlistTsgEntry(&outEntries[n++], it.hwChannelId, 1U, it.timesliceUs);
		encodeRunlistChannelEntry(&outEntries[n++], it.hwChannelId, it.raminPhys, it.userdPhys, ioCoherent);
		return true;
	};

	const uint32_t total = nHigh + nMed + nLow;
	if (total == 0U) {
		return 0U;
	}

	// Interleave: insert all HIGH TSGs before every MEDIUM and every LOW TSG entry
	// (`common/fifo/runlist.c:175-305`, linear-per-MED/LOW bounded form).
	uint64_t interleavePairs = 0ULL;
	if (nMed == 0U && nLow == 0U) {
		interleavePairs = nHigh;
	} else {
		interleavePairs = static_cast<uint64_t>(nMed + nLow) * (static_cast<uint64_t>(nHigh) + 1ULL);
	}
	const bool useInterleave = (nHigh > 0U) && (nMed + nLow > 0U) &&
	                           (interleavePairs * 2ULL <= static_cast<uint64_t>(capEntries));

	if (useInterleave) {
		for (uint32_t m = 0U; m < nMed; ++m) {
			for (uint32_t h = 0U; h < nHigh; ++h) {
				if (!emitOne(highIdx[h])) return n;
			}
			if (!emitOne(medIdx[m])) return n;
		}
		for (uint32_t l = 0U; l < nLow; ++l) {
			for (uint32_t h = 0U; h < nHigh; ++h) {
				if (!emitOne(highIdx[h])) return n;
			}
			if (!emitOne(lowIdx[l])) return n;
		}
		return n;
	}

	// Flat priority-ordered fallback (HIGH -> MEDIUM -> LOW) when interleaving would overflow
	// or when only one priority level is active.
	if (fellBackFlatOut && nHigh > 0U && (nMed + nLow > 0U)) {
		*fellBackFlatOut = true;
	}
	for (uint32_t h = 0U; h < nHigh; ++h) {
		if (!emitOne(highIdx[h])) break;
	}
	for (uint32_t m = 0U; m < nMed; ++m) {
		if (!emitOne(medIdx[m])) break;
	}
	for (uint32_t l = 0U; l < nLow; ++l) {
		if (!emitOne(lowIdx[l])) break;
	}
	return n;
}

int NvidiaChannelManager::rebuildAndSubmitRunlist(uint32_t runlistId) {
	lockRunlist();
	int rc = rebuildAndSubmitRunlistLocked(runlistId);
	unlockRunlist();
	return rc;
}

// Caller MUST hold runlistLock_. Never holds submitLock_, chanLock_, or memLock_ across IODelay.
int NvidiaChannelManager::rebuildAndSubmitRunlistLocked(uint32_t runlistId) {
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
				lockMem();
				int rc0 = mem_->allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &bo0, nullptr, nullptr);
				int rc1 = (rc0 == NNV_OK)
					? mem_->allocBo(4096U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &bo1, nullptr, nullptr)
					: rc0;
				if (rc0 == NNV_OK && rc1 != NNV_OK) {
					(void)mem_->freeBo(bo0);
				}
				unlockMem();
				if (rc1 != NNV_OK) {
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

	struct ChannelSnap {
		uint32_t hwChannelId;
		uint32_t priority;
		uint32_t timesliceUs;
		uint32_t raminBo;
		uint32_t userdBo;
	};
	ChannelSnap snaps[NNV_MAX_CHANNELS]{};
	uint32_t snapCount = 0U;
	lockChan();
	for (const auto &ch : channels_) {
		if (!ch.inUse || !ch.ready || !ch.runlistBound || ch.runlistId != runlistId) {
			continue;
		}
		snaps[snapCount++] = {ch.hwChannelId, ch.priority, ch.timesliceUs, ch.raminBo, ch.userdBo};
	}
	unlockChan();

	uint32_t nextIdx = rb->activeIdx ^ 1U;
	NvidiaRunlistSchedInput items[NNV_MAX_CHANNELS]{};
	uint32_t n = 0U;
	uint64_t rlPhys = 0ULL;
	void *rlCpu = nullptr;
	int prepRc = NNV_OK;

	lockMem();
	const NvidiaBoRecord *rlRec = mem_->findBo(rb->boHandles[nextIdx]);
	if (!rlRec || !rlRec->cpuVirt) {
		prepRc = NNV_ERR_HW_FAULT;
	} else {
		rlPhys = rlRec->physAddr;
		rlCpu = rlRec->cpuVirt;
		for (uint32_t i = 0U; i < snapCount; ++i) {
			const NvidiaBoRecord *raminRec = mem_->findBo(snaps[i].raminBo);
			const NvidiaBoRecord *userdRec = mem_->findBo(snaps[i].userdBo);
			if (!raminRec || !userdRec) {
				prepRc = NNV_ERR_HW_FAULT;
				break;
			}
			items[i] = {
				snaps[i].hwChannelId,
				snaps[i].priority,
				snaps[i].timesliceUs,
				raminRec->physAddr,
				userdRec->physAddr,
			};
		}
		if (prepRc == NNV_OK) {
			auto *entries = static_cast<NvidiaRunlistEntry *>(rlCpu);
			n = buildRunlistSchedule(items, snapCount, hal_->isIoCoherent(), entries, rb->capEntries, nullptr);
			if (snapCount > 0U && n == 0U) {
				prepRc = NNV_ERR_NO_MEMORY;
			}
		}
	}
	unlockMem();
	if (prepRc != NNV_OK) {
		return prepRc;
	}

	if (n > 0U) {
		nvCleanInvalidateRange(rlCpu, static_cast<size_t>(n) * sizeof(NvidiaRunlistEntry));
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
	int rc = ga->submitRunlist(mmio_, tgt->rlPriBase, rlPhys, n);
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
	// Exact `runlist_ram_gv11b_fusa.c:46-75` + `hw_ram_ga10b.h:168-172` + `ptimer.c:32-65`:
	// On GA10B ptimer_src_freq == PTIMER_REF_FREQ_HZ (31.25 MHz), so 1 tick == 1 us (~1.024 us HW).
	// type=TSG(1), timeout[31:24], scale[19:16].
	uint32_t timeout = (timesliceUs == 0U) ? 128U : timesliceUs;
	uint32_t scale = 0U;
	while (timeout > 0xFFU && scale < 0xFU) {
		timeout >>= 1U;
		scale++;
	}
	if (timeout > 0xFFU) {
		timeout = 0xFFU;
	}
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

void NvidiaChannelManager::freeChannelBosLocked(const NvidiaChannelSlot &saved) {
	if (saved.rtvCbGpuVa)        (void)mem_->unmapBo(saved.rtvCbGpuVa, 0ULL);
	if (saved.betacbGpuVa)       (void)mem_->unmapBo(saved.betacbGpuVa, 0ULL);
	if (saved.pagepoolGpuVa)     (void)mem_->unmapBo(saved.pagepoolGpuVa, 0ULL);
	if (saved.spillGpuVa)        (void)mem_->unmapBo(saved.spillGpuVa, 0ULL);
	if (saved.preemptCtxswGpuVa) (void)mem_->unmapBo(saved.preemptCtxswGpuVa, 0ULL);
	if (saved.ctxHeaderGpuVa)    (void)mem_->unmapBo(saved.ctxHeaderGpuVa, 0ULL);
	if (saved.patchCtxGpuVa)     (void)mem_->unmapBo(saved.patchCtxGpuVa, 0ULL);
	if (saved.grCtxGpuVa)        (void)mem_->unmapBo(saved.grCtxGpuVa, 0ULL);
	if (saved.rtvCbBo)           (void)mem_->freeBo(saved.rtvCbBo);
	if (saved.betacbBo)          (void)mem_->freeBo(saved.betacbBo);
	if (saved.pagepoolBo)        (void)mem_->freeBo(saved.pagepoolBo);
	if (saved.spillBo)           (void)mem_->freeBo(saved.spillBo);
	if (saved.preemptCtxswBo)    (void)mem_->freeBo(saved.preemptCtxswBo);
	if (saved.ctxHeaderBo)       (void)mem_->freeBo(saved.ctxHeaderBo);
	if (saved.patchCtxBo)        (void)mem_->freeBo(saved.patchCtxBo);
	if (saved.grCtxBo)           (void)mem_->freeBo(saved.grCtxBo);
	if (saved.gpfifoGpuVa)       (void)mem_->unmapBo(saved.gpfifoGpuVa, 0ULL);
	if (saved.userdGpuVa)        (void)mem_->unmapBo(saved.userdGpuVa, 0ULL);
	if (saved.gpfifoBo)          (void)mem_->freeBo(saved.gpfifoBo);
	if (saved.userdBo)           (void)mem_->freeBo(saved.userdBo);
	if (saved.raminBo)           (void)mem_->freeBo(saved.raminBo);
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

	NvidiaRunlistTarget target{};
	bool hasTarget = targetForClass(engineClass, &target);
	bool isGrClass = (engineClass == c.class3d || engineClass == c.classCompute);

	lockRunlist();

	int slotIdx = -1;
	uint32_t chHandle = 0U;
	uint32_t defPrio = NNV_PRIO_MEDIUM;
	uint32_t defTimeslice = NNV_PRIO_MEDIUM_TIMESLICE_US;
	lockChan();
	for (uint32_t off = 0U; off < NNV_MAX_CHANNELS; ++off) {
		uint32_t cand = (nextSlotHint_ + off) % NNV_MAX_CHANNELS;
		if (!channels_[cand].inUse) {
			slotIdx = static_cast<int>(cand);
			channels_[cand] = NvidiaChannelSlot{};
			channels_[cand].inUse = true;
			channels_[cand].ready = false;
			chHandle = nextHandle_++;
			if (chHandle == 0U) {
				chHandle = nextHandle_++;
			}
			channels_[cand].handle = chHandle;
			channels_[cand].ownerClientId = ownerClientId;
			nextSlotHint_ = (cand + 1U) % NNV_MAX_CHANNELS;
			break;
		}
	}
	if (slotIdx >= 0) {
		getClientDefaultPriorityLocked(ownerClientId, &defPrio, &defTimeslice);
	}
	unlockChan();

	if (slotIdx < 0) {
		unlockRunlist();
		return NNV_ERR_NO_MEMORY;
	}

	const uint32_t hwChid = static_cast<uint32_t>(slotIdx);
	constexpr uint32_t kCtrlMemFlags = NNV_MEM_FLAG_COHERENT | NNV_MEM_FLAG_VOLATILE;
	uint64_t gpfifoBytes = static_cast<uint64_t>(gpfifoEntries) * sizeof(NativeNvidiaGpfifoEntry);

	NvidiaChannelSlot staging{};
	staging.inUse = true;
	staging.ready = true;
	staging.runlistBound = hasTarget;
	staging.handle = chHandle;
	staging.ownerClientId = ownerClientId;
	staging.hwChannelId = hwChid;
	staging.runlistId = hasTarget ? target.runlistId : 0U;
	staging.chramBase = hasTarget ? target.chramBase : 0U;
	staging.engineClass = engineClass;
	staging.fenceSlot = fenceSlot;
	staging.gpfifoEntries = gpfifoEntries;
	staging.priority = defPrio;
	staging.timesliceUs = defTimeslice;

	int allocRc = NNV_OK;
	lockMem();
	if (mem_->allocBo(NNV_RAMIN_SIZE_B, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &staging.raminBo, nullptr, nullptr) != NNV_OK ||
	    mem_->allocBo(NNV_USERD_SIZE_B, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &staging.userdBo, nullptr, nullptr) != NNV_OK ||
	    mem_->allocBo(gpfifoBytes, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &staging.gpfifoBo, nullptr, nullptr) != NNV_OK ||
	    mem_->mapBo(staging.gpfifoBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &staging.gpfifoGpuVa, nullptr) != NNV_OK ||
	    mem_->mapBo(staging.userdBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &staging.userdGpuVa, nullptr) != NNV_OK) {
		allocRc = NNV_ERR_NO_MEMORY;
	}

	if (allocRc == NNV_OK && isGrClass && c.chipId == NATIVE_NV_CHIP_GA10B && grGolden_.ready) {
		uint64_t grSz = alignUp4K(grGolden_.goldenBytes);
		if (mem_->allocBo(grSz, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &staging.grCtxBo, nullptr, nullptr) != NNV_OK ||
		    mem_->allocBo(4096U, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &staging.patchCtxBo, nullptr, nullptr) != NNV_OK ||
		    mem_->allocBo(4096U, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &staging.ctxHeaderBo, nullptr, nullptr) != NNV_OK ||
		    mem_->mapBo(staging.grCtxBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &staging.grCtxGpuVa, nullptr) != NNV_OK ||
		    mem_->mapBo(staging.patchCtxBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &staging.patchCtxGpuVa, nullptr) != NNV_OK ||
		    mem_->mapBo(staging.ctxHeaderBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &staging.ctxHeaderGpuVa, nullptr) != NNV_OK) {
			allocRc = NNV_ERR_NO_MEMORY;
		}

		uint32_t patchCount = 0U;
		if (allocRc == NNV_OK && grGolden_.enableGfxp && grGolden_.preemptImageBytes > 0U) {
			uint64_t preemptSz = alignUp4K(grGolden_.preemptImageBytes);
			uint64_t spillSz = alignUp4K(GA10B_GR_GFXP_SPILL_BYTES);
			uint64_t ppSz = alignUp4K(GA10B_GR_GFXP_PAGEPOOL_BYTES);
			uint64_t betaSz = alignUp4K(GA10B_GR_GFXP_ATTRIB_CB_BYTES);
			uint64_t rtvSz = alignUp4K(GA10B_GR_GFXP_RTV_CB_BYTES);
			if (mem_->allocBo(preemptSz, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &staging.preemptCtxswBo, nullptr, nullptr) != NNV_OK ||
			    mem_->allocBo(spillSz, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &staging.spillBo, nullptr, nullptr) != NNV_OK ||
			    mem_->allocBo(ppSz, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &staging.pagepoolBo, nullptr, nullptr) != NNV_OK ||
			    mem_->allocBo(betaSz, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &staging.betacbBo, nullptr, nullptr) != NNV_OK ||
			    mem_->allocBo(rtvSz, kCtrlMemFlags, NNV_PAGE_SIZE_4K, &staging.rtvCbBo, nullptr, nullptr) != NNV_OK ||
			    mem_->mapBo(staging.preemptCtxswBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &staging.preemptCtxswGpuVa, nullptr) != NNV_OK ||
			    mem_->mapBo(staging.spillBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &staging.spillGpuVa, nullptr) != NNV_OK ||
			    mem_->mapBo(staging.pagepoolBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &staging.pagepoolGpuVa, nullptr) != NNV_OK ||
			    mem_->mapBo(staging.betacbBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &staging.betacbGpuVa, nullptr) != NNV_OK ||
			    mem_->mapBo(staging.rtvCbBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlMemFlags, &staging.rtvCbGpuVa, nullptr) != NNV_OK) {
				allocRc = NNV_ERR_NO_MEMORY;
			} else if ((staging.preemptCtxswGpuVa >> 40U) == 0ULL) {
				const NvidiaBoRecord *patchRec = mem_->findBo(staging.patchCtxBo);
				patchCount = HalGa10b::buildGfxpPatchList(
					static_cast<uint32_t *>(patchRec->cpuVirt),
					4096U,
					staging.spillGpuVa, GA10B_GR_GFXP_SPILL_BYTES,
					staging.pagepoolGpuVa, GA10B_GR_GFXP_PAGEPOOL_BYTES,
					staging.betacbGpuVa, GA10B_GR_GFXP_ATTRIB_CB_BYTES,
					staging.rtvCbGpuVa);
				if (patchCount > 0U) {
					staging.gfxpEnabled = true;
				}
			}
		}

		if (allocRc == NNV_OK) {
			const NvidiaBoRecord *grRec = mem_->findBo(staging.grCtxBo);
			const NvidiaBoRecord *patchRec = mem_->findBo(staging.patchCtxBo);
			const NvidiaBoRecord *hdrRec = mem_->findBo(staging.ctxHeaderBo);
			memcpy(grRec->cpuVirt, grGolden_.goldenCpu, grGolden_.goldenBytes);
			HalGa10b::initMainGrCtxHeaderFields(
				static_cast<uint32_t *>(grRec->cpuVirt),
				staging.patchCtxGpuVa, grGolden_.privAccessMapVa, patchCount,
				staging.gfxpEnabled, staging.preemptCtxswGpuVa);
			nvCleanInvalidateRange(grRec->cpuVirt, static_cast<size_t>(grSz));
			if (patchRec && patchRec->cpuVirt) {
				nvCleanInvalidateRange(patchRec->cpuVirt, 4096U);
			}
			HalGa10b::initGrCtxHeader(
				static_cast<uint32_t *>(hdrRec->cpuVirt),
				staging.grCtxGpuVa, staging.patchCtxGpuVa, grGolden_.privAccessMapVa,
				staging.gfxpEnabled ? staging.preemptCtxswGpuVa : 0ULL);
			nvCleanInvalidateRange(hdrRec->cpuVirt, 4096U);
		}
	}

	if (allocRc == NNV_OK) {
		const NvidiaBoRecord *uRec = mem_->findBo(staging.userdBo);
		const NvidiaBoRecord *gRec = mem_->findBo(staging.gpfifoBo);
		const NvidiaBoRecord *raminRec = mem_->findBo(staging.raminBo);
		if (!uRec || !gRec || !raminRec || !raminRec->cpuVirt) {
			allocRc = NNV_ERR_HW_FAULT;
		} else {
			staging.userdCpu = uRec->cpuVirt;
			staging.gpfifoCpu = gRec->cpuVirt;
			if (uRec->cpuVirt) {
				nvCleanInvalidateRange(uRec->cpuVirt, NNV_USERD_SIZE_B);
			}
			if (gRec->cpuVirt) {
				nvCleanInvalidateRange(gRec->cpuVirt, static_cast<size_t>(gpfifoBytes));
			}
			// Populate RAMIN (RAMFC first, then PDB at words [128..129], plus GR ctx_header ptr if present).
			auto *raminW = static_cast<uint32_t *>(raminRec->cpuVirt);
			if (c.chipId == NATIVE_NV_CHIP_GA10B) {
				HalGa10b::setupGa10bRamfc(
					raminW, staging.gpfifoGpuVa, gpfifoEntries, hwChid, 0U,
					hasTarget ? target.rlengId : 0U,
					hasTarget ? target.intrId : 0U,
					false);
			} else {
				raminW[kRamFcGpBaseLoW] = static_cast<uint32_t>(staging.gpfifoGpuVa & 0xFFFFFFFCULL);
				raminW[kRamFcGpBaseHiW] = static_cast<uint32_t>(staging.gpfifoGpuVa >> 32U) | (log2U32(gpfifoEntries) << 16U);
				raminW[kRamFcTargetW]   = hal_->isIoCoherent() ? 2U : 3U;
				raminW[kRamFcConfigW]   = 1U; // Enable GPFIFO fetch
			}
			gmmu_->encodeRaminPdb(raminW);
			if (staging.ctxHeaderGpuVa != 0ULL) {
				HalGa10b::setRaminGrPtr(raminW, staging.ctxHeaderGpuVa);
			}
			if (c.chipId == NATIVE_NV_CHIP_GA10B && bar2EngMethodBaseVa_ != 0ULL && bar2EngMethodStride_ != 0U) {
				HalGa10b::setRaminEngMethodBuffer(
					raminW, bar2EngMethodBaseVa_ + static_cast<uint64_t>(hwChid) * bar2EngMethodStride_);
			}
			nvCleanInvalidateRange(raminW, NNV_RAMIN_SIZE_B);
		}
	}

	if (allocRc != NNV_OK) {
		freeChannelBosLocked(staging);
	}
	unlockMem();

	if (allocRc != NNV_OK) {
		lockChan();
		channels_[slotIdx] = NvidiaChannelSlot{};
		unlockChan();
		unlockRunlist();
		return allocRc;
	}

	lockChan();
	channels_[slotIdx] = staging;
	unlockChan();

	if (hasTarget && c.chipId == NATIVE_NV_CHIP_GA10B && mmio_.write32) {
		auto *ga = static_cast<HalGa10b *>(hal_);
		lockTlb();
		(void)gmmu_->takeTlbDirty();
		(void)ga->invalidateMmuTlb(mmio_, gmmu_->rootPdbPhys());
		unlockTlb();
		(void)ga->enableChannel(mmio_, target.chramBase, hwChid, true);
		int rrc = rebuildAndSubmitRunlistLocked(target.runlistId);
		if (rrc != NNV_OK) {
			(void)destroyChannelLocked(chHandle, ownerClientId, false);
			unlockRunlist();
			return rrc;
		}
	}

	*handleOut = chHandle;
	if (hwIdOut)     *hwIdOut     = hwChid;
	if (gpfifoVaOut) *gpfifoVaOut = staging.gpfifoGpuVa;
	if (userdVaOut)  *userdVaOut  = staging.userdGpuVa;
	unlockRunlist();
	return NNV_OK;
}

int NvidiaChannelManager::destroyChannel(uint32_t channelHandle, uint32_t ownerClientId, bool enforceOwner) {
	lockRunlist();
	int rc = destroyChannelLocked(channelHandle, ownerClientId, enforceOwner);
	unlockRunlist();
	return rc;
}

// Caller MUST hold runlistLock_. Acquires submitLock_ -> chanLock_ briefly only to unlink,
// then performs teardownChannelHw (up to 60 ms IODelay) and rebuildAndSubmitRunlist (up to 8 ms)
// WITHOUT holding submitLock_, chanLock_, or memLock_.
int NvidiaChannelManager::destroyChannelLocked(uint32_t channelHandle, uint32_t ownerClientId, bool enforceOwner) {
	bool found = false;
	bool forbidden = false;
	NvidiaChannelSlot saved{};

	lockSubmit();
	lockChan();
	for (auto &ch : channels_) {
		if (ch.inUse && ch.ready && ch.handle == channelHandle) {
			if (enforceOwner && ch.ownerClientId != ownerClientId) {
				forbidden = true;
			} else {
				saved = ch;
				ch = NvidiaChannelSlot{};
				found = true;
			}
			break;
		}
	}
	unlockChan();
	unlockSubmit();

	if (forbidden || !found) {
		return NNV_ERR_NOT_FOUND;
	}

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
			uint32_t reloadChid = 0xFFFFFFFFU;
			lockChan();
			for (const auto &other : channels_) {
				if (other.inUse && other.ready && other.runlistBound && other.runlistId == saved.runlistId) {
					reloadChid = other.hwChannelId;
					break;
				}
			}
			unlockChan();
			if (reloadChid != 0xFFFFFFFFU) {
				mmio_.write32(mmio_.ctx, 0U,
				              saved.chramBase + GA10B_CHRAM_CHANNEL(reloadChid),
				              GA10B_CHRAM_UPDATE_FORCE_CTX_RELOAD);
			}
		}
		(void)rebuildAndSubmitRunlistLocked(saved.runlistId);
	}

	lockMem();
	freeChannelBosLocked(saved);
	unlockMem();

	if (hal_ && hal_->caps().chipId == NATIVE_NV_CHIP_GA10B && gmmu_ && gmmu_->hasTlbDirty() && mmio_.write32) {
		lockTlb();
		if (gmmu_->takeTlbDirty()) {
			(void)static_cast<HalGa10b *>(hal_)->invalidateMmuTlb(mmio_, gmmu_->rootPdbPhys());
		}
		unlockTlb();
	}
	return NNV_OK;
}

void NvidiaChannelManager::destroyAllForClient(uint32_t ownerClientId) {
	if (ownerClientId == 0U) {
		return;
	}
	uint32_t handles[NNV_MAX_CHANNELS]{};
	size_t count = 0U;
	lockChan();
	for (const auto &ch : channels_) {
		if (ch.inUse && ch.ready && ch.ownerClientId == ownerClientId) {
			handles[count++] = ch.handle;
		}
	}
	clearClientDefaultPriorityLocked(ownerClientId);
	unlockChan();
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
	uint32_t raminBo = 0U, hwChid = 0U, gpEntries = 0U;
	uint64_t gpVa = 0ULL, ctxHdrVa = 0ULL;
	bool found = false;

	lockChan();
	for (auto &ch : channels_) {
		if (!ch.inUse || !ch.ready || ch.handle != channelHandle) {
			continue;
		}
		ch.runlistId = runlistId;
		raminBo = ch.raminBo;
		hwChid = ch.hwChannelId;
		gpEntries = ch.gpfifoEntries;
		gpVa = ch.gpfifoGpuVa;
		ctxHdrVa = ch.ctxHeaderGpuVa;
		found = true;
		break;
	}
	if (!found) {
		unlockChan();
		return false;
	}

	bool ok = false;
	lockMem();
	const NvidiaBoRecord *raminRec = mem_->findBo(raminBo);
	if (raminRec && raminRec->cpuVirt) {
		auto *raminW = static_cast<uint32_t *>(raminRec->cpuVirt);
		if (hal_->caps().chipId == NATIVE_NV_CHIP_GA10B) {
			HalGa10b::setupGa10bRamfc(raminW, gpVa, gpEntries, hwChid, 0U, rlengId, engIntrVector, false);
		}
		gmmu_->encodeRaminPdb(raminW);
		if (ctxHdrVa != 0ULL) {
			HalGa10b::setRaminGrPtr(raminW, ctxHdrVa);
		}
		nvCleanInvalidateRange(raminW, NNV_RAMIN_SIZE_B);
		ok = true;
	}
	unlockMem();
	unlockChan();
	return ok;
}

int NvidiaChannelManager::setPriority(
	uint32_t channelId,
	uint32_t priority,
	uint32_t timesliceUs,
	uint32_t *appliedPriorityOut,
	uint32_t *appliedTimesliceOut,
	uint32_t ownerClientId,
	bool enforceOwner) {
	uint32_t effTs = 0U;
	if (!resolvePriorityTimeslice(priority, timesliceUs, &effTs)) {
		return NNV_ERR_INVALID_ARG;
	}

	uint32_t dirtyRunlistMask = 0U;
	bool found = false;

	lockRunlist();
	lockChan();
	if (channelId == NNV_PRIO_ALL_CHANNELS) {
		setClientDefaultPriorityLocked(ownerClientId, priority, effTs);
		for (auto &ch : channels_) {
			if (!ch.inUse || !ch.ready) {
				continue;
			}
			if (enforceOwner && ch.ownerClientId != ownerClientId) {
				continue;
			}
			if (ch.priority != priority || ch.timesliceUs != effTs) {
				ch.priority = priority;
				ch.timesliceUs = effTs;
				if (ch.runlistBound && ch.runlistId < 32U) {
					dirtyRunlistMask |= (1U << ch.runlistId);
				}
			}
		}
		found = true;
	} else {
		for (auto &ch : channels_) {
			if (!ch.inUse || !ch.ready || ch.handle != channelId) {
				continue;
			}
			if (enforceOwner && ch.ownerClientId != ownerClientId) {
				break;
			}
			found = true;
			if (ch.priority != priority || ch.timesliceUs != effTs) {
				ch.priority = priority;
				ch.timesliceUs = effTs;
				if (ch.runlistBound && ch.runlistId < 32U) {
					dirtyRunlistMask |= (1U << ch.runlistId);
				}
			}
			break;
		}
	}
	unlockChan();

	int rc = found ? NNV_OK : NNV_ERR_NOT_FOUND;
	if (rc == NNV_OK) {
		for (uint32_t rlId = 0U; rlId < 32U && dirtyRunlistMask != 0U; ++rlId) {
			if ((dirtyRunlistMask & (1U << rlId)) != 0U) {
				dirtyRunlistMask &= ~(1U << rlId);
				int rrc = rebuildAndSubmitRunlistLocked(rlId);
				if (rrc != NNV_OK) {
					rc = rrc;
				}
			}
		}
	}
	unlockRunlist();

	if (rc == NNV_OK) {
		if (appliedPriorityOut)  *appliedPriorityOut  = priority;
		if (appliedTimesliceOut) *appliedTimesliceOut = effTs;
	}
	return rc;
}

int NvidiaChannelManager::submitGpfifo(
	uint32_t channelHandle,
	const NativeNvidiaGpfifoEntry *entries,
	uint32_t count,
	uint64_t fenceValue,
	uint32_t *gpPutOut,
	uint32_t ownerClientId,
	bool enforceOwner,
	uint32_t *engineClassOut) {
	if (!hal_ || !mem_ || !entries || count == 0U || count > NATIVE_NV_MAX_GPFIFO_BATCH) {
		return NNV_ERR_INVALID_ARG;
	}
	// Pre-validate pushbuffer lengths before taking any lock.
	for (uint32_t i = 0U; i < count; ++i) {
		uint32_t lenDw = (entries[i].entry1 >> 10U) & 0x001FFFFFU;
		if (lenDw == 0U) {
			return NNV_ERR_INVALID_ARG;
		}
	}

	// Fast-path: submitLock_ -> brief chanLock_ lookup (NO memLock_, NO runlistLock_, NO IODelay).
	lockSubmit();
	NvidiaChannelSlot *ch = nullptr;
	lockChan();
	for (auto &slot : channels_) {
		if (slot.inUse && slot.ready && slot.handle == channelHandle) {
			ch = &slot;
			break;
		}
	}
	if (!ch || (enforceOwner && ch->ownerClientId != ownerClientId)) {
		unlockChan();
		unlockSubmit();
		return NNV_ERR_NOT_FOUND;
	}
	void *gpfifoCpu = ch->gpfifoCpu;
	void *userdCpu = ch->userdCpu;
	uint32_t gpfifoEntries = ch->gpfifoEntries;
	uint32_t runlistId = ch->runlistId;
	uint32_t hwChannelId = ch->hwChannelId;
	uint32_t engineClass = ch->engineClass;
	unlockChan();

	if (!gpfifoCpu || !userdCpu) {
		unlockSubmit();
		return NNV_ERR_HW_FAULT;
	}

	auto *ring = static_cast<NativeNvidiaGpfifoEntry *>(gpfifoCpu);
	auto *userd = static_cast<volatile uint32_t *>(userdCpu);
	nvCleanInvalidateRange(const_cast<const uint32_t *>(userd + kRamUserdGpGetW), sizeof(uint32_t));
	uint32_t mask = gpfifoEntries - 1U;
	uint32_t gpGet = userd[kRamUserdGpGetW] & mask;
	uint32_t oldPut = ch->gpPut;
	uint32_t used = (oldPut + gpfifoEntries - gpGet) & mask;
	uint32_t freeSlots = gpfifoEntries - 1U - used;
	if (count > freeSlots) {
		unlockSubmit();
		return NNV_ERR_BUSY;
	}

	for (uint32_t i = 0U; i < count; ++i) {
		ring[(oldPut + i) & mask] = entries[i];
	}
	if (oldPut + count <= gpfifoEntries) {
		nvCleanInvalidateRange(&ring[oldPut], static_cast<size_t>(count) * sizeof(NativeNvidiaGpfifoEntry));
	} else {
		uint32_t firstPart = gpfifoEntries - oldPut;
		uint32_t secondPart = count - firstPart;
		nvCleanInvalidateRange(&ring[oldPut], static_cast<size_t>(firstPart) * sizeof(NativeNvidiaGpfifoEntry));
		nvCleanInvalidateRange(&ring[0], static_cast<size_t>(secondPart) * sizeof(NativeNvidiaGpfifoEntry));
	}
	uint32_t newPut = (oldPut + count) & mask;
	ch->gpPut = newPut;
	ch->lastFence = fenceValue;
	userd[kRamUserdGpPutW] = newPut;
	nvCleanInvalidateRange(const_cast<const uint32_t *>(userd + kRamUserdGpPutW), sizeof(uint32_t));

	// Zero-overhead atomic fast-path: only touch tlbLock_/MMIO when GMMU actually changed.
	if (hal_->caps().chipId == NATIVE_NV_CHIP_GA10B && gmmu_ && gmmu_->hasTlbDirty() && mmio_.write32) {
		lockTlb();
		if (gmmu_->takeTlbDirty()) {
			(void)static_cast<HalGa10b *>(hal_)->invalidateMmuTlb(mmio_, gmmu_->rootPdbPhys());
		}
		unlockTlb();
	}
#if defined(__aarch64__) || defined(__arm64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__sync_synchronize();
#endif

	int rc = hal_->ringDoorbell(mmio_, runlistId, hwChannelId);
	unlockSubmit();
	if (rc != NNV_OK) {
		return rc;
	}
	if (gpPutOut) {
		*gpPutOut = newPut;
	}
	if (engineClassOut) {
		*engineClassOut = engineClass;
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
		if (ch.inUse && ch.ready && ch.handle == channelHandle) {
			return &ch;
		}
	}
	return nullptr;
}

} // namespace unixnu::nv
