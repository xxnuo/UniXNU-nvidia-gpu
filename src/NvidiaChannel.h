// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ampere/Blackwell RAMIN (4 KiB), RAMFC (512B), USERD (512B), GPFIFO ring,
// 16-byte runlist entry encoder, and doorbell submission manager.

#ifndef UNIXNU_NVIDIA_CHANNEL_H
#define UNIXNU_NVIDIA_CHANNEL_H

#include <stddef.h>
#include <stdint.h>

#include "../hal/NvidiaHal.h"
#include "NvidiaGmmu.h"
#include "NvidiaMemory.h"

namespace unixnu::nv {

constexpr uint32_t NNV_MAX_CHANNELS    = 64U;
constexpr uint32_t NNV_MAX_RUNLISTS    = 4U;
constexpr uint32_t NNV_RAMIN_SIZE_B    = 4096U;
constexpr uint32_t NNV_RAMFC_SIZE_B    = 512U;
constexpr uint32_t NNV_USERD_SIZE_B    = 512U;
constexpr uint32_t NNV_RUNLIST_ENTRY_B = 16U;

struct NvidiaRunlistTarget {
	bool configured = false;
	uint32_t runlistId = 0U;
	uint32_t rlengId = 0U;
	uint32_t rlPriBase = 0U;
	uint32_t chramBase = 0U;
	uint32_t intrId = 0U;
};

struct NvidiaRunlistBuffer {
	uint32_t runlistId = 0U;
	uint32_t boHandles[2]{0U, 0U};
	uint32_t activeIdx = 0U;
	uint32_t capEntries = 0U;
	bool inUse = false;
};

struct NvidiaGrGoldenCtxTemplate {
	bool ready = false;
	const void *goldenCpu = nullptr;
	uint32_t goldenBytes = 0U;
	uint64_t privAccessMapVa = 0ULL;
};

struct NvidiaRunlistEntry {
	uint32_t w[4];
};
static_assert(sizeof(NvidiaRunlistEntry) == NNV_RUNLIST_ENTRY_B, "runlist entry must be 16B");

struct NvidiaChannelSlot {
	bool inUse = false;
	bool runlistBound = false;
	uint32_t handle = 0U;
	uint32_t ownerClientId = 0U;
	uint32_t hwChannelId = 0U;
	uint32_t runlistId = 0U;
	uint32_t chramBase = 0U;
	uint32_t engineClass = 0U;
	uint32_t fenceSlot = 0U;
	uint32_t gpfifoEntries = 0U;
	uint32_t gpPut = 0U;
	uint64_t lastFence = 0ULL;

	uint32_t raminBo = 0U;
	uint32_t userdBo = 0U;
	uint32_t gpfifoBo = 0U;
	uint32_t grCtxBo = 0U;
	uint32_t patchCtxBo = 0U;
	uint32_t ctxHeaderBo = 0U;
	uint64_t gpfifoGpuVa = 0ULL;
	uint64_t userdGpuVa = 0ULL;
	uint64_t grCtxGpuVa = 0ULL;
	uint64_t patchCtxGpuVa = 0ULL;
	uint64_t ctxHeaderGpuVa = 0ULL;
};

class NvidiaChannelManager {
public:
	NvidiaChannelManager() = default;

	bool init(NvidiaHal *hal, NvidiaGmmu *gmmu, NvidiaMemoryManager *mem, const NvidiaMmioOps &mmio);
	void configureRunlistTargets(const NvidiaRunlistTarget &grTarget, const NvidiaRunlistTarget &ceTarget);
	void setGrGoldenContext(const void *goldenCpu, uint32_t goldenBytes, uint64_t privAccessMapVa);
	void setBar2EngMethodBufferPool(uint64_t baseGpuVa, uint32_t strideBytes);
	bool targetForClass(uint32_t engineClass, NvidiaRunlistTarget *out) const;
	int rebuildAndSubmitRunlist(uint32_t runlistId);

	int createChannel(uint32_t engineClass, uint32_t gpfifoEntries, uint32_t fenceSlot,
	                  uint32_t *handleOut, uint32_t *hwIdOut, uint64_t *gpfifoVaOut, uint64_t *userdVaOut,
	                  uint32_t ownerClientId = 0U);
	int destroyChannel(uint32_t channelHandle, uint32_t ownerClientId = 0U, bool enforceOwner = false);
	void destroyAllForClient(uint32_t ownerClientId);
	bool setChannelRunlist(uint32_t channelHandle, uint32_t runlistId, uint32_t rlengId, uint32_t engIntrVector);
	int submitGpfifo(uint32_t channelHandle, const NativeNvidiaGpfifoEntry *entries, uint32_t count,
	                 uint64_t fenceValue, uint32_t *gpPutOut,
	                 uint32_t ownerClientId = 0U, bool enforceOwner = false);
	void signalFence(uint32_t fenceSlot, uint64_t completedValue, uint64_t timestampNs);

	static void encodeRunlistTsgEntry(
		NvidiaRunlistEntry *out,
		uint32_t tsgId,
		uint32_t channelCount,
		uint32_t timesliceUs);

	static void encodeRunlistChannelEntry(
		NvidiaRunlistEntry *out,
		uint32_t hwChannelId,
		uint64_t raminPhys,
		uint64_t userdPhys,
		bool ioCoherent);

	uint32_t liveChannelCount() const;
	const NvidiaChannelSlot *findChannel(uint32_t channelHandle) const;
	const NvidiaChannelSlot *channelAt(size_t idx) const {
		return (idx < NNV_MAX_CHANNELS && channels_[idx].inUse) ? &channels_[idx] : nullptr;
	}

private:
	NvidiaHal *hal_ = nullptr;
	NvidiaGmmu *gmmu_ = nullptr;
	NvidiaMemoryManager *mem_ = nullptr;
	NvidiaMmioOps mmio_{};
	uint32_t nextHandle_ = 1U;
	uint32_t nextSlotHint_ = 0U;
	NvidiaRunlistTarget grTarget_{};
	NvidiaRunlistTarget ceTarget_{};
	NvidiaGrGoldenCtxTemplate grGolden_{};
	uint64_t bar2EngMethodBaseVa_ = 0ULL;
	uint32_t bar2EngMethodStride_ = 0U;
	NvidiaRunlistBuffer runlistBufs_[NNV_MAX_RUNLISTS]{};
	NvidiaChannelSlot channels_[NNV_MAX_CHANNELS]{};
};

} // namespace unixnu::nv

#endif /* UNIXNU_NVIDIA_CHANNEL_H */
