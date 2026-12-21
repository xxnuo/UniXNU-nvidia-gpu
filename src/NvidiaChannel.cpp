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
	uint64_t *userdVaOut) {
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
	for (int i = 0; i < static_cast<int>(NNV_MAX_CHANNELS); ++i) {
		if (!channels_[i].inUse) {
			slotIdx = i;
			break;
		}
	}
	if (slotIdx < 0) {
		return NNV_ERR_NO_MEMORY;
	}

	uint32_t raminBo = 0U, userdBo = 0U, gpfifoBo = 0U;
	uint64_t gpfifoBytes = static_cast<uint64_t>(gpfifoEntries) * sizeof(NativeNvidiaGpfifoEntry);
	if (mem_->allocBo(NNV_RAMIN_SIZE_B, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &raminBo, nullptr, nullptr) != NNV_OK) {
		return NNV_ERR_NO_MEMORY;
	}
	if (mem_->allocBo(NNV_USERD_SIZE_B, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &userdBo, nullptr, nullptr) != NNV_OK) {
		(void)mem_->freeBo(raminBo);
		return NNV_ERR_NO_MEMORY;
	}
	if (mem_->allocBo(gpfifoBytes, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &gpfifoBo, nullptr, nullptr) != NNV_OK) {
		(void)mem_->freeBo(userdBo);
		(void)mem_->freeBo(raminBo);
		return NNV_ERR_NO_MEMORY;
	}

	uint64_t gpfifoVa = 0ULL, userdVa = 0ULL;
	if (mem_->mapBo(gpfifoBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &gpfifoVa, nullptr) != NNV_OK ||
	    mem_->mapBo(userdBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &userdVa, nullptr) != NNV_OK) {
		if (gpfifoVa) (void)mem_->unmapBo(gpfifoVa, 0ULL);
		if (userdVa)  (void)mem_->unmapBo(userdVa, 0ULL);
		(void)mem_->freeBo(gpfifoBo);
		(void)mem_->freeBo(userdBo);
		(void)mem_->freeBo(raminBo);
		return NNV_ERR_NO_MEMORY;
	}

	// Populate RAMIN (RAMFC first, then PDB at words [128..129]).
	const NvidiaBoRecord *raminRec = mem_->findBo(raminBo);
	auto *raminW = static_cast<uint32_t *>(raminRec->cpuVirt);
	uint32_t hwChid = static_cast<uint32_t>(slotIdx);
	if (c.chipId == NATIVE_NV_CHIP_GA10B) {
		HalGa10b::setupGa10bRamfc(raminW, gpfifoVa, gpfifoEntries, hwChid, 0U, 0U, 0U, false);
	} else {
		raminW[kRamFcGpBaseLoW] = static_cast<uint32_t>(gpfifoVa & 0xFFFFFFFCULL);
		raminW[kRamFcGpBaseHiW] = static_cast<uint32_t>(gpfifoVa >> 32U) | (log2U32(gpfifoEntries) << 16U);
		raminW[kRamFcTargetW]   = hal_->isIoCoherent() ? 2U : 3U;
		raminW[kRamFcConfigW]   = 1U; // Enable GPFIFO fetch
	}
	gmmu_->encodeRaminPdb(raminW);

	NvidiaChannelSlot &ch = channels_[slotIdx];
	ch.inUse         = true;
	ch.handle        = nextHandle_++;
	ch.hwChannelId   = static_cast<uint32_t>(slotIdx);
	ch.runlistId     = 0U;
	ch.engineClass   = engineClass;
	ch.fenceSlot     = fenceSlot;
	ch.gpfifoEntries = gpfifoEntries;
	ch.gpPut         = 0U;
	ch.lastFence     = 0ULL;
	ch.raminBo       = raminBo;
	ch.userdBo       = userdBo;
	ch.gpfifoBo      = gpfifoBo;
	ch.gpfifoGpuVa   = gpfifoVa;
	ch.userdGpuVa    = userdVa;

	*handleOut = ch.handle;
	if (hwIdOut)     *hwIdOut     = ch.hwChannelId;
	if (gpfifoVaOut) *gpfifoVaOut = ch.gpfifoGpuVa;
	if (userdVaOut)  *userdVaOut  = ch.userdGpuVa;
	return NNV_OK;
}

int NvidiaChannelManager::destroyChannel(uint32_t channelHandle) {
	for (auto &ch : channels_) {
		if (ch.inUse && ch.handle == channelHandle) {
			(void)mem_->unmapBo(ch.gpfifoGpuVa, 0ULL);
			(void)mem_->unmapBo(ch.userdGpuVa, 0ULL);
			(void)mem_->freeBo(ch.gpfifoBo);
			(void)mem_->freeBo(ch.userdBo);
			(void)mem_->freeBo(ch.raminBo);
			ch = NvidiaChannelSlot{};
			return NNV_OK;
		}
	}
	return NNV_ERR_NOT_FOUND;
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
		return true;
	}
	return false;
}

int NvidiaChannelManager::submitGpfifo(
	uint32_t channelHandle,
	const NativeNvidiaGpfifoEntry *entries,
	uint32_t count,
	uint64_t fenceValue,
	uint32_t *gpPutOut) {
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
	const NvidiaBoRecord *gpRec    = mem_->findBo(ch->gpfifoBo);
	const NvidiaBoRecord *userdRec = mem_->findBo(ch->userdBo);
	if (!gpRec || !userdRec) {
		return NNV_ERR_HW_FAULT;
	}

	auto *ring = static_cast<NativeNvidiaGpfifoEntry *>(gpRec->cpuVirt);
	auto *userd = static_cast<volatile uint32_t *>(userdRec->cpuVirt);
	uint32_t mask = ch->gpfifoEntries - 1U;
	uint32_t gpGet = userd[kRamUserdGpGetW] & mask;
	uint32_t used = (ch->gpPut + ch->gpfifoEntries - gpGet) & mask;
	uint32_t freeSlots = ch->gpfifoEntries - 1U - used;
	if (count > freeSlots) {
		return NNV_ERR_BUSY;
	}

	for (uint32_t i = 0U; i < count; ++i) {
		// Validate each pushbuffer entry carries non-zero dword length in GP_ENTRY1[30:10].
		uint32_t lenDw = (entries[i].entry1 >> 10U) & 0x001FFFFFU;
		if (lenDw == 0U) {
			return NNV_ERR_INVALID_ARG;
		}
		ring[(ch->gpPut + i) & mask] = entries[i];
	}
	ch->gpPut = (ch->gpPut + count) & mask;
	ch->lastFence = fenceValue;
	userd[kRamUserdGpPutW] = ch->gpPut;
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
