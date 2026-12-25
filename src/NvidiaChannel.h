// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ampere/Blackwell RAMIN (4 KiB), RAMFC (512B), USERD (512B), GPFIFO ring,
// 16-byte runlist entry encoder, priority interleave scheduler, and doorbell submission manager.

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
constexpr uint32_t NNV_MAX_CLIENT_PRIOS = 64U;
constexpr uint32_t NNV_RAMIN_SIZE_B    = 4096U;
constexpr uint32_t NNV_RAMFC_SIZE_B    = 512U;
constexpr uint32_t NNV_USERD_SIZE_B    = 512U;
constexpr uint32_t NNV_RUNLIST_ENTRY_B = 16U;

// Optional external locking callbacks (injected by XNU AGXAccelerator).
// Strict acquisition order (NEVER reverse):
//   runlistLock -> submitLock -> chanLock -> memLock
//   tlbLock is a leaf lock (never acquires any other lock).
// Hot-path submitGpfifo acquires only submitLock (+ brief chanLock lookup) and
// NEVER blocks on memLock, runlistLock, teardownChannelHw, or submitRunlist.
struct NvidiaChannelLockOps {
	void *ctx = nullptr;
	void (*lockRunlist)(void *ctx) = nullptr;
	void (*unlockRunlist)(void *ctx) = nullptr;
	void (*lockSubmit)(void *ctx) = nullptr;
	void (*unlockSubmit)(void *ctx) = nullptr;
	void (*lockChan)(void *ctx) = nullptr;
	void (*unlockChan)(void *ctx) = nullptr;
	void (*lockMem)(void *ctx) = nullptr;
	void (*unlockMem)(void *ctx) = nullptr;
	void (*lockTlb)(void *ctx) = nullptr;
	void (*unlockTlb)(void *ctx) = nullptr;
};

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
	uint32_t preemptImageBytes = 0U;
	bool enableGfxp = false;
};

struct NvidiaRunlistEntry {
	uint32_t w[4];
};
static_assert(sizeof(NvidiaRunlistEntry) == NNV_RUNLIST_ENTRY_B, "runlist entry must be 16B");

struct NvidiaRunlistSchedInput {
	uint32_t hwChannelId = 0U;
	uint32_t priority = NNV_PRIO_MEDIUM;
	uint32_t timesliceUs = NNV_PRIO_MEDIUM_TIMESLICE_US;
	uint64_t raminPhys = 0ULL;
	uint64_t userdPhys = 0ULL;
};

struct NvidiaClientPrioDefault {
	bool inUse = false;
	uint32_t clientId = 0U;
	uint32_t priority = NNV_PRIO_MEDIUM;
	uint32_t timesliceUs = NNV_PRIO_MEDIUM_TIMESLICE_US;
};

struct NvidiaChannelSlot {
	bool inUse = false;
	bool ready = false;
	bool runlistBound = false;
	bool gfxpEnabled = false;
	uint32_t handle = 0U;
	uint32_t ownerClientId = 0U;
	uint32_t hwChannelId = 0U;
	uint32_t runlistId = 0U;
	uint32_t chramBase = 0U;
	uint32_t engineClass = 0U;
	uint32_t fenceSlot = 0U;
	uint32_t gpfifoEntries = 0U;
	uint32_t gpPut = 0U;
	uint32_t priority = NNV_PRIO_MEDIUM;
	uint32_t timesliceUs = NNV_PRIO_MEDIUM_TIMESLICE_US;
	uint64_t lastFence = 0ULL;

	void *gpfifoCpu = nullptr;
	void *userdCpu = nullptr;

	uint32_t raminBo = 0U;
	uint32_t userdBo = 0U;
	uint32_t gpfifoBo = 0U;
	uint32_t grCtxBo = 0U;
	uint32_t patchCtxBo = 0U;
	uint32_t ctxHeaderBo = 0U;
	uint32_t preemptCtxswBo = 0U;
	uint32_t spillBo = 0U;
	uint32_t pagepoolBo = 0U;
	uint32_t betacbBo = 0U;
	uint32_t rtvCbBo = 0U;
	uint64_t gpfifoGpuVa = 0ULL;
	uint64_t userdGpuVa = 0ULL;
	uint64_t grCtxGpuVa = 0ULL;
	uint64_t patchCtxGpuVa = 0ULL;
	uint64_t ctxHeaderGpuVa = 0ULL;
	uint64_t preemptCtxswGpuVa = 0ULL;
	uint64_t spillGpuVa = 0ULL;
	uint64_t pagepoolGpuVa = 0ULL;
	uint64_t betacbGpuVa = 0ULL;
	uint64_t rtvCbGpuVa = 0ULL;
};

class NvidiaChannelManager {
public:
	NvidiaChannelManager() = default;

	bool init(NvidiaHal *hal, NvidiaGmmu *gmmu, NvidiaMemoryManager *mem, const NvidiaMmioOps &mmio);
	void setLockOps(const NvidiaChannelLockOps &ops) { lockOps_ = ops; }
	void configureRunlistTargets(const NvidiaRunlistTarget &grTarget, const NvidiaRunlistTarget &ceTarget);
	void setGrGoldenContext(const void *goldenCpu, uint32_t goldenBytes, uint64_t privAccessMapVa,
	                        uint32_t preemptImageBytes = 0U, bool enableGfxp = false);
	void setBar2EngMethodBufferPool(uint64_t baseGpuVa, uint32_t strideBytes);
	bool targetForClass(uint32_t engineClass, NvidiaRunlistTarget *out) const;
	int rebuildAndSubmitRunlist(uint32_t runlistId);

	int createChannel(uint32_t engineClass, uint32_t gpfifoEntries, uint32_t fenceSlot,
	                  uint32_t *handleOut, uint32_t *hwIdOut, uint64_t *gpfifoVaOut, uint64_t *userdVaOut,
	                  uint32_t ownerClientId = 0U);
	int destroyChannel(uint32_t channelHandle, uint32_t ownerClientId = 0U, bool enforceOwner = false);
	void destroyAllForClient(uint32_t ownerClientId);
	bool setChannelRunlist(uint32_t channelHandle, uint32_t runlistId, uint32_t rlengId, uint32_t engIntrVector);
	int setClientDefaultPriority(uint32_t clientId, uint32_t priority, uint32_t timesliceUs = 0U);
	void getClientDefaultPriority(uint32_t clientId, uint32_t *priorityOut, uint32_t *timesliceUsOut) const;
	int setPriority(uint32_t channelId, uint32_t priority, uint32_t timesliceUs,
	                uint32_t *appliedPriorityOut, uint32_t *appliedTimesliceOut,
	                uint32_t ownerClientId = 0U, bool enforceOwner = false);
	int submitGpfifo(uint32_t channelHandle, const NativeNvidiaGpfifoEntry *entries, uint32_t count,
	                 uint64_t fenceValue, uint32_t *gpPutOut,
	                 uint32_t ownerClientId = 0U, bool enforceOwner = false,
	                 uint32_t *engineClassOut = nullptr);
	void signalFence(uint32_t fenceSlot, uint64_t completedValue, uint64_t timestampNs);

	static uint32_t defaultTimesliceForPriority(uint32_t priority);
	static bool resolvePriorityTimeslice(uint32_t priority, uint32_t requestedTimesliceUs, uint32_t *outTimesliceUs);

	// GA10B runlist interleave builder (`common/fifo/runlist.c:175-305`):
	// inserts all HIGH TSGs before each MEDIUM and each LOW TSG entry, falling back
	// to flat priority order (HIGH -> MEDIUM -> LOW) if interleaving exceeds capEntries.
	static uint32_t buildRunlistSchedule(
		const NvidiaRunlistSchedInput *items,
		uint32_t itemCount,
		bool ioCoherent,
		NvidiaRunlistEntry *outEntries,
		uint32_t capEntries,
		bool *fellBackFlatOut = nullptr);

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
	void lockRunlist() const { if (lockOps_.lockRunlist) lockOps_.lockRunlist(lockOps_.ctx); }
	void unlockRunlist() const { if (lockOps_.unlockRunlist) lockOps_.unlockRunlist(lockOps_.ctx); }
	void lockSubmit() const { if (lockOps_.lockSubmit) lockOps_.lockSubmit(lockOps_.ctx); }
	void unlockSubmit() const { if (lockOps_.unlockSubmit) lockOps_.unlockSubmit(lockOps_.ctx); }
	void lockChan() const { if (lockOps_.lockChan) lockOps_.lockChan(lockOps_.ctx); }
	void unlockChan() const { if (lockOps_.unlockChan) lockOps_.unlockChan(lockOps_.ctx); }
	void lockMem() const { if (lockOps_.lockMem) lockOps_.lockMem(lockOps_.ctx); }
	void unlockMem() const { if (lockOps_.unlockMem) lockOps_.unlockMem(lockOps_.ctx); }
	void lockTlb() const { if (lockOps_.lockTlb) lockOps_.lockTlb(lockOps_.ctx); }
	void unlockTlb() const { if (lockOps_.unlockTlb) lockOps_.unlockTlb(lockOps_.ctx); }

	void setClientDefaultPriorityLocked(uint32_t clientId, uint32_t priority, uint32_t timesliceUs);
	void getClientDefaultPriorityLocked(uint32_t clientId, uint32_t *priorityOut, uint32_t *timesliceUsOut) const;
	void clearClientDefaultPriorityLocked(uint32_t clientId);
	void freeChannelBosLocked(const NvidiaChannelSlot &saved);
	int rebuildAndSubmitRunlistLocked(uint32_t runlistId);
	int destroyChannelLocked(uint32_t channelHandle, uint32_t ownerClientId, bool enforceOwner);

	NvidiaHal *hal_ = nullptr;
	NvidiaGmmu *gmmu_ = nullptr;
	NvidiaMemoryManager *mem_ = nullptr;
	NvidiaMmioOps mmio_{};
	NvidiaChannelLockOps lockOps_{};
	uint32_t nextHandle_ = 1U;
	uint32_t nextSlotHint_ = 0U;
	NvidiaRunlistTarget grTarget_{};
	NvidiaRunlistTarget ceTarget_{};
	NvidiaGrGoldenCtxTemplate grGolden_{};
	uint64_t bar2EngMethodBaseVa_ = 0ULL;
	uint32_t bar2EngMethodStride_ = 0U;
	NvidiaRunlistBuffer runlistBufs_[NNV_MAX_RUNLISTS]{};
	NvidiaClientPrioDefault clientPrios_[NNV_MAX_CLIENT_PRIOS]{};
	NvidiaChannelSlot channels_[NNV_MAX_CHANNELS]{};
};

} // namespace unixnu::nv

#endif /* UNIXNU_NVIDIA_CHANNEL_H */
