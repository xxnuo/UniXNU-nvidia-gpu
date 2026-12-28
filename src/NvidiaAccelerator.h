// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOAccelerator / AGXAccelerator personality bridge for UniXNU-nvidia-gpu.
// Guarded so core C++ modules also build cleanly on Linux host under ASan/UBSan.

#ifndef UNIXNU_NVIDIA_ACCELERATOR_H
#define UNIXNU_NVIDIA_ACCELERATOR_H

#include "../hal/NvidiaHal.h"
#include "NvidiaChannel.h"
#include "NvidiaClient.h"
#include "NvidiaGmmu.h"
#include "NvidiaMemory.h"

namespace unixnu::nv {

// Lightweight leaf lock callbacks for the shared 64-bit PMU cycle accumulator.
// Must NEVER acquire submitLock_, runlistLock_, chanLock_, memLock_, or perfLock_.
struct NvidiaPmuLockOps {
	void *ctx = nullptr;
	void (*lock)(void *ctx) = nullptr;
	void (*unlock)(void *ctx) = nullptr;
};

enum NvidiaDvfsBoostReason : uint32_t {
	NNV_DVFS_BOOST_NONE         = 0U,
	NNV_DVFS_BOOST_SUBMIT       = (1U << 0U), // Submit wakeup from idle 306 MHz -> 918 MHz
	NNV_DVFS_BOOST_DISPLAY_WAIT = (1U << 1U), // Display fence wait -> max thermal-allowed OPP
};

using NvidiaDvfsWakeFn = void (*)(void *ctx);

struct NvidiaDvfsWindowSample {
	uint32_t utilPct = 0U;        // max(devUtilPct, grUtilPct) in 0..100
	uint32_t devUtilPct = 0U;     // GR|CE2 busy % (0..100)
	uint32_t grUtilPct = 0U;      // GR busy % (0..100)
	uint64_t submitDelta = 0ULL;  // GPU submissions since previous DVFS poll
	uint64_t totalCycles = 0ULL;  // GPU_SYS cycles accumulated in this DVFS window
	bool hwCountersValid = false; // true when PMU cycle delta > 0
	bool grHwBusy = false;        // live GA10B_GR_STATUS busy bit
};

struct NvidiaDvfsTelemetrySnapshot {
	bool enabled = false;
	uint32_t curClockMhz = 0U;
	uint32_t curOppIdx = 0U;
	uint32_t oppCount = 0U;
	uint32_t thermalCapMhz = 0U;
	uint32_t emcFloorKhz = 0U;
};

class NvidiaAcceleratorCore {
public:
	~NvidiaAcceleratorCore();

	bool attach(
		NvidiaHal *hal,
		const NvidiaMmioOps &mmio,
		const GmmuPageAllocator &ptAlloc,
		const NvidiaBoBackingOps &boOps);
	void detach();

	NvidiaClient &client() { return client_; }
	NvidiaChannelManager &channels() { return channels_; }
	NvidiaMemoryManager &memory() { return memory_; }
	NvidiaGmmu &gmmu() { return gmmu_; }
	const NvidiaHal *hal() const { return hal_; }
	void setPmuLockOps(const NvidiaPmuLockOps &ops) { pmuLockOps_ = ops; }
	void invalidateTlbIfDirty();
	void flushGpuL2(bool invalidate);
	bool isGrHwBusy() const;
	bool hasHwIdleCounters() const;
	void initHwIdleCounters() const;
	bool sampleHwIdleCounters(uint32_t *devBusyOut, uint32_t *grBusyOut, uint32_t *totalOut) const;
	bool sampleHwUtilization(uint32_t *devicePctOut, uint32_t *rendererPctOut) const;

	// Converged 64-bit monotonic PMU cycle accumulator (protected by pmuLockOps_, NOT submitLock_).
	// Shared by PerformanceStatistics and the DVFS governor without hardware counter stealing.
	bool refreshPmuAccumulators(
		uint64_t nowNs,
		uint64_t minIntervalNs,
		uint64_t *cumDevBusyOut,
		uint64_t *cumGrBusyOut,
		uint64_t *cumTotalOut,
		bool *tailSampleOkOut = nullptr) const;
	void readPmuAccumulators(
		uint64_t *cumDevBusyOut,
		uint64_t *cumGrBusyOut,
		uint64_t *cumTotalOut) const;
	uint64_t lastValidPmuSampleNs() const;
	bool sampleDvfsWindow(uint64_t nowNs, NvidiaDvfsWindowSample *out);

	// Zero-blocking lock-free instant-boost wakeup hooks (safe on submit/display hot paths).
	void setDvfsWakeCallback(NvidiaDvfsWakeFn fn, void *ctx);
	void noteSubmitKickoff();
	void noteDisplayWait();
	bool hasPendingDvfsBoost() const;
	uint32_t takePendingDvfsBoost();
	uint64_t totalSubmits() const { return __atomic_load_n(&cumSubmits_, __ATOMIC_ACQUIRE); }

	void updateDvfsTelemetry(
		bool enabled,
		uint64_t curClockHz,
		uint32_t curOppIdx,
		uint32_t oppCount,
		uint64_t thermalCapHz,
		uint32_t emcFloorKhz,
		uint32_t maxAllowedOppIdx);
	void getDvfsTelemetry(NvidiaDvfsTelemetrySnapshot *out) const;

	bool isAttached() const { return attached_; }
	const char *lastFailStep() const { return lastFailStep_; }
	int lastFailRc() const { return lastFailRc_; }
	size_t ptSlabCount() const { return ptSlabCount_; }
	size_t ptFreePoolPages() const { return ptFreeCount_; }

private:
	static constexpr size_t kMaxPtSlabs = 256U;
	static constexpr size_t kPtPagesPerSlab = 512U; // 2 MiB slab -> 512 x 4 KiB PT pages per 1 XnuAllocRec
	static constexpr size_t kPtSlabBytes = kPtPagesPerSlab * NNV_PAGE_SIZE_4K;

	struct PtSlabRec {
		uint64_t phys0 = 0ULL;
		void *cpu0 = nullptr;
		size_t bytes = 0U;
	};
	struct PtFreeEntry {
		uint64_t phys = 0ULL;
		void *cpu = nullptr;
	};

	static bool slabAllocPtPage(void *ctx, uint64_t *physOut, void **cpuOut);
	static void slabFreePtPage(void *ctx, uint64_t phys, void *cpu);
	bool growPtSlabPool();
	void destroyPtSlabPool();
	bool isSlabCpuPtr(const void *cpu) const;
	void lockPmu() const { if (pmuLockOps_.lock) pmuLockOps_.lock(pmuLockOps_.ctx); }
	void unlockPmu() const { if (pmuLockOps_.unlock) pmuLockOps_.unlock(pmuLockOps_.ctx); }
	bool refreshPmuAccumulatorsLocked(uint64_t nowNs, uint64_t minIntervalNs) const;

	NvidiaHal *hal_ = nullptr;
	NvidiaMmioOps mmio_{};
	GmmuPageAllocator origPtAlloc_{};
	NvidiaBoBackingOps boOps_{};
	NvidiaPmuLockOps pmuLockOps_{};
	bool usePtSlabPool_ = false;
	PtSlabRec ptSlabs_[kMaxPtSlabs]{};
	size_t ptSlabCount_ = 0U;
	PtFreeEntry *ptFree_ = nullptr;
	size_t ptFreeCount_ = 0U;
	size_t ptFreeCap_ = 0U;
	uint64_t ptSlabPhysTmp_[kPtPagesPerSlab]{};
	NvidiaGmmu gmmu_{};
	NvidiaMemoryManager memory_{};
	NvidiaChannelManager channels_{};
	NvidiaClient client_{};

	mutable uint64_t cumDevBusyCycles_ = 0ULL;
	mutable uint64_t cumGrBusyCycles_ = 0ULL;
	mutable uint64_t cumTotalCycles_ = 0ULL;
	mutable uint64_t lastPmuReadNs_ = 0ULL;
	mutable uint64_t lastValidPmuSampleNs_ = 0ULL;
	mutable bool lastPmuSampleOk_ = false;

	uint64_t dvfsPrevDevBusyCycles_ = 0ULL;
	uint64_t dvfsPrevGrBusyCycles_ = 0ULL;
	uint64_t dvfsPrevTotalCycles_ = 0ULL;
	uint64_t dvfsPrevSubmits_ = 0ULL;

	uint64_t cumSubmits_ = 0ULL;
	NvidiaDvfsWakeFn dvfsWakeFn_ = nullptr;
	void *dvfsWakeCtx_ = nullptr;
	uint32_t dvfsEnabled_ = 0U;
	uint32_t dvfsCurOppIdx_ = 0U;
	uint32_t dvfsOppCount_ = 0U;
	uint32_t dvfsMaxAllowedOppIdx_ = 0U;
	uint32_t dvfsEmcFloorKhz_ = 0U;
	uint32_t dvfsBoostPending_ = 0U;
	uint64_t dvfsCurClockHz_ = 0ULL;
	uint64_t dvfsThermalCapHz_ = 0ULL;

	bool attached_ = false;
	const char *lastFailStep_ = "none";
	int lastFailRc_ = 0;
};

// Portable PerformanceStatistics state machine shared between XNU AGXAccelerator
// (under perfLock_) and host ASan/UBSan unit tests.
struct NvidiaPerfTelemetry {
	uint64_t perfLastUpdateNs_ = 0ULL;
	uint64_t perfPrevWindowNs_ = 0ULL;
	uint64_t perfDeviceBusyNs_ = 0ULL;
	uint64_t perfGrBusyNs_ = 0ULL;
	uint64_t perfPrevDeviceBusyNs_ = 0ULL;
	uint64_t perfPrevGrBusyNs_ = 0ULL;
	uint64_t perfDeviceActiveStartNs_ = 0ULL;
	uint64_t perfGrActiveStartNs_ = 0ULL;
	uint64_t perfLastSubmitNs_ = 0ULL;
	uint64_t perfLastGrSubmitNs_ = 0ULL;
	uint64_t perfHwAccDevBusy_ = 0ULL;
	uint64_t perfHwAccGrBusy_ = 0ULL;
	uint64_t perfHwAccTotal_ = 0ULL;
	uint64_t perfPrevCumDevBusy_ = 0ULL;
	uint64_t perfPrevCumGrBusy_ = 0ULL;
	uint64_t perfPrevCumTotal_ = 0ULL;
	uint64_t perfLastHwSampleNs_ = 0ULL;
	uint32_t perfWaiters_ = 0U;

	void resetHwAccumulatorsLocked(uint64_t nowNs, NvidiaAcceleratorCore *core = nullptr);
	bool accumulateHwIdleLocked(NvidiaAcceleratorCore *core, uint64_t nowNs, bool force);
	void recordGpuSubmitLocked(NvidiaAcceleratorCore *core, bool isGr, uint64_t nowNs);
	void recordWaitSemBeginLocked(NvidiaAcceleratorCore *core, uint64_t nowNs);
	void recordWaitSemEndLocked(NvidiaAcceleratorCore *core, bool waitOk, uint64_t nowNs);
	bool sampleStatisticsLocked(
		NvidiaAcceleratorCore *core,
		uint64_t nowNs,
		uint32_t *deviceUtilOut,
		uint32_t *rendererUtilOut,
		uint32_t *tilerUtilOut);
};

// Portable GA10B dynamic DVFS + thermal + EMC tier governor shared between XNU
// `gpuDvfsThreadMain` and host ASan/UBSan unit tests.
constexpr uint32_t NNV_DVFS_MAX_OPPS              = 8U;
constexpr uint32_t NNV_DVFS_ACTIVE_POLL_MS        = 100U;
constexpr uint32_t NNV_DVFS_IDLE_POLL_MS          = 500U;
constexpr uint64_t NNV_DVFS_STEP_DOWN_HOLD_MS     = 300ULL;
constexpr uint64_t NNV_DVFS_IDLE_FLOOR_HOLD_MS    = 1000ULL;
constexpr int32_t  NNV_DVFS_TEMP_CAP_90C_MC       = 90000;
constexpr int32_t  NNV_DVFS_TEMP_CAP_85C_MC       = 85000;
constexpr int32_t  NNV_DVFS_TEMP_RESTORE_80C_MC   = 80000;
constexpr uint32_t NNV_DVFS_EMC_FLOOR_IDLE_KHZ    = 1600000U; // >= 1600 MHz safe 4K@60 ISO floor
constexpr uint32_t NNV_DVFS_EMC_FLOOR_MID_KHZ     = 2133000U; // 510..918 MHz
constexpr uint32_t NNV_DVFS_EMC_FLOOR_HIGH_KHZ    = 3199000U; // 1122..1300.5 MHz

struct NvidiaDvfsDecision {
	uint32_t targetOppIdx = 0U;
	uint64_t targetRateHz = 0ULL;
	uint32_t thermalCapOppIdx = 0U;
	uint64_t thermalCapHz = 0ULL;
	uint32_t targetEmcFloorKhz = 0U;
	uint32_t nextPollMs = NNV_DVFS_ACTIVE_POLL_MS;
	bool clockChanged = false;
	bool emcChanged = false;
};

class NvidiaDvfsGovernor {
public:
	bool init(const uint64_t *oppsHz, size_t oppCount, uint64_t initialRateHz = 0ULL);
	bool isEnabled() const { return enabled_; }
	uint32_t oppCount() const { return oppCount_; }
	uint64_t oppRateHz(uint32_t idx) const { return (idx < oppCount_) ? oppsHz_[idx] : 0ULL; }
	uint32_t currentOppIdx() const { return curOppIdx_; }
	uint64_t currentRateHz() const { return curRateHz_; }
	uint32_t thermalCapOppIdx() const { return thermalCapIdx_; }
	uint64_t thermalCapRateHz() const { return (thermalCapIdx_ < oppCount_) ? oppsHz_[thermalCapIdx_] : 0ULL; }
	uint32_t boostOppIdx() const { return boostOppIdx_; }
	uint32_t lastCommittedEmcFloorKhz() const { return committedEmcFloorKhz_; }
	uint32_t recommendedPollMs() const { return settledIdle_ ? NNV_DVFS_IDLE_POLL_MS : NNV_DVFS_ACTIVE_POLL_MS; }

	NvidiaDvfsDecision evaluateTick(
		const NvidiaDvfsWindowSample &sample,
		uint32_t boostFlags,
		bool tempValid,
		int32_t tempMc,
		uint64_t elapsedMs = NNV_DVFS_ACTIVE_POLL_MS);

	void commitClockChange(uint32_t appliedOppIdx, uint64_t appliedRateHz);
	void commitEmcFloorKhz(uint32_t floorKhz) { committedEmcFloorKhz_ = floorKhz; }

	static uint32_t emcFloorKhzForRateHz(uint64_t gpuRateHz);

private:
	uint64_t oppsHz_[NNV_DVFS_MAX_OPPS]{};
	uint32_t oppCount_ = 0U;
	uint32_t curOppIdx_ = 0U;
	uint64_t curRateHz_ = 0ULL;
	uint32_t thermalCapIdx_ = 0U;
	uint32_t cap90COppIdx_ = 0U;
	uint32_t cap85COppIdx_ = 0U;
	uint32_t boostOppIdx_ = 0U;
	uint32_t committedEmcFloorKhz_ = 0U;
	uint64_t lowUtilMs_ = 0ULL;
	uint64_t idleMs_ = 0ULL;
	uint32_t sustainedBacklogTicks_ = 0U;
	bool enabled_ = false;
	bool settledIdle_ = false;
};

} // namespace unixnu::nv

#if defined(__APPLE__) && defined(KERNEL)
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

class IOAccelerator : public IOService {
	OSDeclareAbstractStructors(IOAccelerator)
};
static_assert(sizeof(IOService) == 136 && sizeof(IOAccelerator) == 136,
              "IOAccelerator ABI size mismatch for macOS 27.3 26C5035r");

class AGXAccelerator final : public IOAccelerator {
	OSDeclareDefaultStructors(AGXAccelerator)
public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	OSObject *copyProperty(const OSSymbol *aKey) const APPLE_KEXT_OVERRIDE;
	OSObject *copyProperty(const OSString *aKey) const APPLE_KEXT_OVERRIDE;
	OSObject *copyProperty(const char *aKey) const APPLE_KEXT_OVERRIDE;
	bool serializeProperties(OSSerialize *s) const APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(
		task_t owningTask,
		void *securityID,
		UInt32 type,
		OSDictionary *properties,
		IOUserClient **handler) APPLE_KEXT_OVERRIDE;
	void attachExternalCore(unixnu::nv::NvidiaAcceleratorCore *core);
	unixnu::nv::NvidiaAcceleratorCore *activeCore();
	// Strict lock order (acquire top-to-bottom, NEVER reverse):
	//   1. runlistLock_ -> 2. submitLock_ -> 3. chanLock_ -> 4. memLock_
	//   perfLock_ may acquire leaf pmuLock_; pmuLock_ never acquires any other lock.
	// Leaf locks (never acquire any other lock): tlbLock_, pmuLock_, metaLock_, l2Lock_.
	void lockRunlist() const;
	void unlockRunlist() const;
	void lockSubmit() const;
	void unlockSubmit() const;
	void lockChan() const;
	void unlockChan() const;
	void lockMem() const;
	void unlockMem() const;
	void lockTlb() const;
	void unlockTlb() const;
	void lockPerf() const;
	void unlockPerf() const;
	void lockPmu() const;
	void unlockPmu() const;
	void lockMeta() const;
	void unlockMeta() const;
	void invalidateTlbIfDirty(unixnu::nv::NvidiaAcceleratorCore *core);
	static uint32_t defaultPriorityForProcess(const char *procName, uint32_t *timesliceUsOut);
	bool takeDebugLogSlot();
	using TimeoutDiagHookFn = void (*)(void *ctx, uint32_t clientId);
	void setTimeoutDiagHook(TimeoutDiagHookFn fn, void *ctx);
	void maybeRunTimeoutDiag(uint32_t clientId, const char *msg);
	// GA10B L2 flush/invalidate serialized on its own leaf lock and coalesced:
	// a request is satisfied by any flush of the same strength that started after it arrived.
	void flushL2Coalesced(unixnu::nv::NvidiaAcceleratorCore *core, bool invalidate);
	// PerformanceStatistics telemetry (Stats.app / Activity Monitor):
	// record*Locked helpers require perfLock_ held; updatePerformanceStatistics must be called unlocked.
	void recordGpuSubmitLocked(unixnu::nv::NvidiaAcceleratorCore *core, bool isGr);
	void recordWaitSemBeginLocked(unixnu::nv::NvidiaAcceleratorCore *core);
	void recordWaitSemEndLocked(unixnu::nv::NvidiaAcceleratorCore *core, bool waitOk);
	void updatePerformanceStatistics() const;
private:
	IOLock *l2Lock_ = nullptr;
	uint64_t l2AnyStartSeq_ = 0ULL;
	uint64_t l2AnyDoneSeq_ = 0ULL;
	uint64_t l2InvStartSeq_ = 0ULL;
	uint64_t l2InvDoneSeq_ = 0ULL;
	uint64_t l2Flushes_ = 0ULL;
	uint64_t l2Coalesced_ = 0ULL;
	unixnu::nv::NvidiaAcceleratorCore *externalCore_ = nullptr;
	IOLock *runlistLock_ = nullptr;
	IOLock *submitLock_ = nullptr;
	IOLock *chanLock_ = nullptr;
	IOLock *memLock_ = nullptr;
	IOLock *tlbLock_ = nullptr;
	IOLock *perfLock_ = nullptr;
	IOLock *pmuLock_ = nullptr;
	IOLock *metaLock_ = nullptr;
	TimeoutDiagHookFn timeoutDiagFn_ = nullptr;
	void *timeoutDiagCtx_ = nullptr;
	uint32_t timeoutDiagCount_ = 0U;
	uint32_t nextClientId_ = 1U;
	uint32_t foreignOpenLogCount_ = 0U;
	uint32_t debugLogCount_ = 0U;
	bool openedLogged_ = false;
	mutable bool pluginNameLogged_ = false;
	mutable bool pluginClassLogged_ = false;
	mutable unixnu::nv::NvidiaPerfTelemetry perf_{};
	bool accumulateHwIdleLocked(unixnu::nv::NvidiaAcceleratorCore *core, uint64_t nowNs, bool force) const;
};

class AGXDeviceUserClient final : public IOUserClient {
	OSDeclareDefaultStructors(AGXDeviceUserClient)
public:
	bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	IOReturn clientClose(void) override;
	IOReturn externalMethod(
		uint32_t selector,
		IOExternalMethodArguments *args,
		IOExternalMethodDispatch *dispatch,
		OSObject *target,
		void *reference) override;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
	void setClientIdentity(uint32_t clientId, task_t owningTask);
	void setDefaultPriority(uint32_t priority, uint32_t timesliceUs);
private:
	AGXAccelerator *owner_ = nullptr;
	task_t owningTask_ = nullptr;
	uint32_t clientId_ = 0U;
	uint32_t defaultPriority_ = NNV_PRIO_MEDIUM;
	uint32_t defaultTimesliceUs_ = NNV_PRIO_MEDIUM_TIMESLICE_US;
	bool firstChannelLogged_ = false;
	bool firstImportLogged_ = false;
	bool firstSubmitLogged_ = false;
};
#endif

#endif /* UNIXNU_NVIDIA_ACCELERATOR_H */
