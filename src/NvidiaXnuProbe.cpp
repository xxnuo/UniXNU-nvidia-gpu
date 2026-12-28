// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bare-metal XNU arm64e probe & gated self-test for Jetson AGX Orin GA10B (0x17b, SM87).
// Strictly zero __attribute__((weak)) / unresolved weak_import symbols.

#if defined(__APPLE__) && defined(KERNEL)

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include "HalGa10b.h"
#include "NvidiaAccelerator.h"
#include "NvidiaGpuAddon.h"
#include "TegraBpmp.h"

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void nvidia_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NvidiaAccelerator.cpp");
extern "C" IOReturn armcpu_spi_attach(
	uint32_t intid,
	bool edge,
	void (*handler)(void *),
	void *context,
	uint32_t *readback,
	uint64_t *router);
extern "C" int IODTGetLoaderInfo(const char *key, void **infoAddr, int *infoSize);
extern "C" int nvgpu_wait_sem_kernel(const void *cpuVirtU64, uint64_t target, uint64_t timeoutNs);
extern "C" int nvgpu_wait_sem_kernel_ex(const void *cpuVirtU64, uint64_t target, uint64_t timeoutNs,
                                        uint32_t clientId, uint32_t boHandle);
// Strong externs exported by OrinPlatformMisc.cpp in libOrinBoardServices.a (-Wl,-force_load).
// Never mark weak: build-nvidia-gpu-27.py enforces 0 weak undefined imports.
extern "C" bool orin_get_gpu_temp_mc(int32_t *out_mc);
extern "C" int orin_set_gpu_emc_floor_khz(uint32_t floor_khz);

namespace {

using namespace unixnu::nv;

constexpr uint32_t kGa10bSpiBase = 32U;
constexpr uint32_t kGa10bIntidStall0   = kGa10bSpiBase + GA10B_IRQ_STALL0;   // 100
constexpr uint32_t kGa10bIntidStall1   = kGa10bSpiBase + GA10B_IRQ_STALL1;   // 102
constexpr uint32_t kGa10bIntidStall2   = kGa10bSpiBase + GA10B_IRQ_STALL2;   // 103
constexpr uint32_t kGa10bIntidNonStall = kGa10bSpiBase + GA10B_IRQ_NONSTALL; // 99

constexpr uint64_t kGa10bDmaMask40 = 0x000000FFFFFFC000ULL;
constexpr uint32_t kMaxGa10bFwItems = 17U;
constexpr uint64_t kSelfTestSemValue   = 0xDECAFBAD12345678ULL;
constexpr uint64_t kSelfTest3dSemValue = 0xCAFEBABE87654321ULL;
constexpr uint32_t kSelfTestPattern    = 0x11223344U;
constexpr uint32_t kSelfTestLenBytes   = 4096U;

static bool nvprobe_debug_enabled(void) {
	static int cached = -1;
	if (cached < 0) {
		unsigned v = 0;
		cached = (PE_parse_boot_argn("nvidia-gpu-debug", &v, sizeof(v)) && v == 1u) ? 1 : 0;
	}
	return cached == 1;
}

static bool nvprobe_irqwait_enabled(void) {
	static int cached = -1;
	if (cached < 0) {
		unsigned v = 1u;
		if (PE_parse_boot_argn("nvidia-gpu-irqwait", &v, sizeof(v))) {
			cached = (v != 0u) ? 1 : 0;
		} else {
			cached = 1; // default enabled
		}
	}
	return cached == 1;
}

static bool nvprobe_gfxp_enabled(void) {
	static int cached = -1;
	if (cached < 0) {
		unsigned v = 0u;
		cached = (PE_parse_boot_argn("nvgpu-gfxp", &v, sizeof(v)) && v == 1u) ? 1 : 0;
	}
	return cached == 1;
}

#define NVLOG(fmt, ...) do { \
	if (nvprobe_debug_enabled()) { \
		kprintf(fmt, ##__VA_ARGS__); \
		IOLog(fmt, ##__VA_ARGS__); \
	} \
} while (0)

#define NVINFO(fmt, ...) do { \
	kprintf(fmt, ##__VA_ARGS__); \
	IOLog(fmt, ##__VA_ARGS__); \
} while (0)

struct XnuAllocRec {
	IOBufferMemoryDescriptor *desc;
	uint64_t phys;
	void *cpu;
	size_t size;
	bool inUse;
	bool prepared;
	bool contiguous;
};

constexpr size_t kMaxAllocRecs = 4096U;

struct NonStallWaitSlot {
	volatile uint32_t claimed = 0U;   // 1 while slot is owned by a waiting thread
	volatile uint32_t active = 0U;    // 1 while semCpu/target are valid for ISR reads
	volatile uint32_t isrBusy = 0U;   // refcount held by ISR while dereferencing semCpu
	volatile uint32_t gen = 0U;
	uint32_t event = 0U;
	uint32_t clientId = 0U;
	uint32_t boHandle = 0U;
	const volatile uint64_t *semCpu = nullptr;
	uint64_t target = 0ULL;
};

struct Ga10bXnuState {
	bool probed = false;
	bool metaLoaded = false;

	IOMemoryMap *bar0Map = nullptr;
	IOMemoryMap *bar1Map = nullptr;
	IOMemoryMap *ctrlMap = nullptr;
	IOMemoryMap *hspMap = nullptr;
	IOMemoryMap *bpmpTxMap = nullptr;
	IOMemoryMap *bpmpRxMap = nullptr;

	volatile uint8_t *bar0 = nullptr;
	volatile uint8_t *bar1 = nullptr;
	volatile uint8_t *ctrl = nullptr;

	tegra_bpmp_t bpmp{};
	bool bpmpReady = false;
	bool grGoldenReady = false;
	uint32_t goldenGrCtxBytes = 0U;
	uint64_t privAccessMapVa = 0ULL;
	void *goldenGrCtxCpu = nullptr;

	HalGa10b *hal = nullptr;
	NvidiaAcceleratorCore core{};
	AGXAccelerator *service = nullptr;

	IOBufferMemoryDescriptor *faultBufDesc = nullptr;
	uint64_t faultBufPhys = 0ULL;
	void *faultBufCpu = nullptr;
	uint64_t sysmemFlushPhys = 0ULL;
	void *sysmemFlushCpu = nullptr;
	uint64_t mmuDebugWrPhys = 0ULL;
	void *mmuDebugWrCpu = nullptr;
	uint64_t mmuDebugRdPhys = 0ULL;
	void *mmuDebugRdCpu = nullptr;
	uint64_t cbcBufPhys = 0ULL;
	void *cbcBufCpu = nullptr;

	// Persistent LS-PMU runtime state (MUST stay allocated while LS-PMU RTOS runs).
	NvidiaGmmu pmuGmmu;
	uint64_t pmuInstBlkPhys = 0ULL;
	void *pmuInstBlkCpu = nullptr;
	uint64_t pmuSuperSurfacePhys = 0ULL;
	void *pmuSuperSurfaceCpu = nullptr;
	uint64_t pmuBootArgsPhys = 0ULL;
	void *pmuBootArgsCpu = nullptr;
	uint64_t pmuCoreDumpPhys = 0ULL;
	void *pmuCoreDumpCpu = nullptr;
	uint64_t pmuTraceBufPhys = 0ULL;
	void *pmuTraceBufCpu = nullptr;

	// Persistent BAR2 VM + per-channel engine method buffers.
	NvidiaGmmu bar2Gmmu;
	bool bar2Ready = false;
	uint64_t bar2InstBlkPhys = 0ULL;
	void *bar2InstBlkCpu = nullptr;
	uint64_t bar2MethodPhys[NNV_MAX_CHANNELS]{};
	void *bar2MethodCpu[NNV_MAX_CHANNELS]{};

	XnuAllocRec allocs[kMaxAllocRecs]{};

	volatile bool enginesEnabled = false;
	volatile bool nonStallEnabled = false;
	volatile bool nonStallStormMasked = false;
	volatile bool nonStallStormLogPending = false;
	uint64_t nonStallSubtreeMask = 0ULL;
	volatile uint32_t grIntrClearedIsr = 0U;
	volatile uint32_t stallIrqCount = 0U;
	volatile uint32_t nonStallIrqCount = 0U;
	volatile uint32_t nonStallAckCount = 0U;
	volatile uint32_t nonStallGen = 0U;
	uint32_t nonStallEvent = 0U;
	volatile uint32_t nonStallOverflowWaiters = 0U;
	NonStallWaitSlot waitSlots[NNV_MAX_CHANNELS]{};
	uint64_t nonStallStormWindowAbs = 0ULL;
	uint64_t nonStallStorm1MsAbs = 0ULL;
	uint32_t nonStallStormNoProg = 0U;
	uint32_t nonStallStormInMs = 0U;
	volatile uint32_t lastGrErrIntr = 0U;
	volatile uint32_t lastGrExc = 0U;
	volatile uint32_t lastGrTrapAddr = 0U;
	volatile uint32_t lastGrTrapData = 0U;
	volatile uint32_t lastSmWarpEsr = 0U;
	NvidiaRunlistTarget grTargetSaved{};
	NvidiaRunlistTarget ceTargetSaved{};

	NvidiaDvfsGovernor dvfsGov{};
	uint32_t dvfsWakeEvent = 0U;
	bool dvfsThreadRunning = false;
};

static Ga10bXnuState gState;

alignas(HalGa10b) static unsigned char gHalStorage[sizeof(HalGa10b)];
static Ga10bBpmpOps gBpmpOps{};

static void delayUsCb(void *, uint32_t us) {
	IODelay(us);
}

static IOMemoryMap *mapPhysRange(uint64_t phys, size_t size) {
	IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
		static_cast<IOPhysicalAddress>(phys),
		static_cast<IOByteCount>(size),
		kIODirectionInOut);
	if (!desc) {
		return nullptr;
	}
	IOMemoryMap *map = desc->map(kIOMapInhibitCache);
	desc->release();
	return map;
}

static uint32_t mmioRead32(void *ctx, uint32_t bar, uint32_t offset) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	volatile uint8_t *base = nullptr;
	size_t limit = 0U;
	if (bar == 0U) {
		base = st->bar0;
		limit = GA10B_BAR0_SIZE;
	} else if (bar == 1U) {
		base = st->bar1;
		limit = GA10B_BAR1_SIZE;
	} else if (bar == 2U) {
		base = st->ctrl;
		limit = GA10B_CTRL_SIZE;
	}
	if (!base || offset > limit - 4U) {
		return 0U;
	}
	auto *reg = reinterpret_cast<volatile uint32_t *>(base + offset);
	return *reg;
}

static void mmioWrite32(void *ctx, uint32_t bar, uint32_t offset, uint32_t value) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	volatile uint8_t *base = nullptr;
	size_t limit = 0U;
	if (bar == 0U) {
		base = st->bar0;
		limit = GA10B_BAR0_SIZE;
	} else if (bar == 1U) {
		base = st->bar1;
		limit = GA10B_BAR1_SIZE;
	} else if (bar == 2U) {
		base = st->ctrl;
		limit = GA10B_CTRL_SIZE;
	}
	if (!base || offset > limit - 4U) {
		return;
	}
	auto *reg = reinterpret_cast<volatile uint32_t *>(base + offset);
	*reg = value;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void logBpmpDiag(Ga10bXnuState *st, const char *op, uint32_t id, int rc, int32_t bpmpErr) {
	if (rc == 0) {
		NVLOG("NvidiaGpu: BPMP %s id=0x%x OK\n", op, id);
		return;
	}
	tegra_bpmp_diag_t d{};
	tegra_bpmp_snapshot(&st->bpmp, &d);
	NVINFO("NvidiaGpu: BPMP %s id=0x%x FAIL rc=%d bpmp_err=%d db_raw=0x%x db_pend=0x%x tx=(w=%u st=%u r=%u) rx=(w=%u st=%u r=%u)\n",
	      op, id, rc, static_cast<int>(bpmpErr), d.db_raw, d.db_pending,
	      d.tx_w_count, d.tx_state, d.tx_r_count,
	      d.rx_w_count, d.rx_state, d.rx_r_count);
}

static int bpmpPgSetStateCb(void *ctx, uint32_t pdId, uint32_t state) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	struct { uint32_t cmd, id, state; } req = {BPMP_CMD_PG_SET_STATE, pdId, state};
	int32_t bpmpErr = 0;
	int rc = tegra_bpmp_transfer(&st->bpmp, BPMP_MRQ_PG, &req, sizeof(req), nullptr, 0U, &bpmpErr, 500000U);
	logBpmpDiag(st, "pg_set", pdId, rc, bpmpErr);
	return rc;
}

static int bpmpResetAssertCb(void *ctx, uint32_t resetId) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	struct { uint32_t cmd, reset_id; } req = {BPMP_CMD_RESET_ASSERT, resetId};
	int32_t bpmpErr = 0;
	int rc = tegra_bpmp_transfer(&st->bpmp, BPMP_MRQ_RESET, &req, sizeof(req), nullptr, 0U, &bpmpErr, 500000U);
	logBpmpDiag(st, "rst_assert", resetId, rc, bpmpErr);
	return rc;
}

static int bpmpResetDeassertCb(void *ctx, uint32_t resetId) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	struct { uint32_t cmd, reset_id; } req = {BPMP_CMD_RESET_DEASSERT, resetId};
	int32_t bpmpErr = 0;
	int rc = tegra_bpmp_transfer(&st->bpmp, BPMP_MRQ_RESET, &req, sizeof(req), nullptr, 0U, &bpmpErr, 500000U);
	logBpmpDiag(st, "rst_deassert", resetId, rc, bpmpErr);
	return rc;
}

static int bpmpClkEnableCb(void *ctx, uint32_t clkId) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	struct { uint32_t cmd_and_id; } req = {((BPMP_CMD_CLK_ENABLE & 0xffU) << 24U) | (clkId & 0x00ffffffU)};
	int32_t bpmpErr = 0;
	int rc = tegra_bpmp_transfer(&st->bpmp, BPMP_MRQ_CLK, &req, sizeof(req), nullptr, 0U, &bpmpErr, 500000U);
	logBpmpDiag(st, "clk_enable", clkId, rc, bpmpErr);
	return rc;
}

static int bpmpClkSetRateCb(void *ctx, uint32_t clkId, int64_t rateHz, int64_t *actualHz) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	int64_t actual = 0;
	int rc = tegra_bpmp_clk_set_rate(&st->bpmp, clkId, rateHz, &actual);
	if (actualHz) {
		*actualHz = actual;
	}
	NVLOG("NvidiaGpu: BPMP clk_set_rate id=0x%x req=%lld actual=%lld rc=%d\n",
	      clkId, static_cast<long long>(rateHz), static_cast<long long>(actual), rc);
	return rc;
}

static int bpmpClkGetRateCb(void *ctx, uint32_t clkId, int64_t *rateHz) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	return tegra_bpmp_clk_get_rate(&st->bpmp, clkId, rateHz);
}

struct BpmpMrqClkRoundRateReq {
	uint32_t cmd_and_id;
	int32_t unused;
	int64_t rate;
} __attribute__((packed));
static_assert(sizeof(BpmpMrqClkRoundRateReq) == 16U, "MRQ_CLK CMD_CLK_ROUND_RATE req must be 16B");

struct BpmpMrqClkRoundRateResp {
	int64_t rate;
} __attribute__((packed));
static_assert(sizeof(BpmpMrqClkRoundRateResp) == 8U, "MRQ_CLK CMD_CLK_ROUND_RATE resp must be 8B");

struct BpmpMrqClkGetAllInfoReq {
	uint32_t cmd_and_id;
} __attribute__((packed));
static_assert(sizeof(BpmpMrqClkGetAllInfoReq) == 4U, "MRQ_CLK CMD_CLK_GET_ALL_INFO req must be 4B");

struct BpmpMrqClkGetAllInfoResp {
	uint32_t flags;
	uint32_t parent;
	uint32_t parents[16];
	uint8_t num_parents;
	uint8_t name[40];
} __attribute__((packed));
static_assert(sizeof(BpmpMrqClkGetAllInfoResp) == 113U, "MRQ_CLK CMD_CLK_GET_ALL_INFO resp must be 113B");

static int bpmpClkRoundRateCb(void *ctx, uint32_t clkId, int64_t rateHz, int64_t *roundedHz) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	BpmpMrqClkRoundRateReq req{};
	req.cmd_and_id = ((GA10B_BPMP_CMD_CLK_ROUND_RATE & 0xFFU) << 24U) | (clkId & 0x00FFFFFFU);
	req.unused     = 0;
	req.rate       = rateHz;
	BpmpMrqClkRoundRateResp resp{};
	int32_t bpmpErr = 0;
	int rc = tegra_bpmp_transfer(&st->bpmp, BPMP_MRQ_CLK, &req, sizeof(req),
	                             &resp, sizeof(resp), &bpmpErr, 500000U);
	if (rc == 0 && bpmpErr == 0 && roundedHz) {
		*roundedHz = resp.rate;
	}
	return (rc != 0) ? rc : ((bpmpErr != 0) ? TEGRA_BPMP_ERR_REMOTE : 0);
}

static int bpmpClkGetFlagsCb(void *ctx, uint32_t clkId, uint32_t *flagsOut) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	BpmpMrqClkGetAllInfoReq req{};
	req.cmd_and_id = ((GA10B_BPMP_CMD_CLK_GET_ALL_INFO & 0xFFU) << 24U) | (clkId & 0x00FFFFFFU);
	BpmpMrqClkGetAllInfoResp resp{};
	int32_t bpmpErr = 0;
	int rc = tegra_bpmp_transfer(&st->bpmp, BPMP_MRQ_CLK, &req, sizeof(req),
	                             &resp, sizeof(resp), &bpmpErr, 500000U);
	if (rc == 0 && bpmpErr == 0 && flagsOut) {
		*flagsOut = resp.flags;
	}
	return (rc != 0) ? rc : ((bpmpErr != 0) ? TEGRA_BPMP_ERR_REMOTE : 0);
}

static inline uint64_t nvprobeMonotonicNs(void) {
	uint64_t nowAbs = 0ULL;
	uint64_t nowNs = 0ULL;
	clock_get_uptime(&nowAbs);
	absolutetime_to_nanoseconds(nowAbs, &nowNs);
	return nowNs;
}

static bool nvprobe_dvfs_enabled(void) {
	unsigned v = 1U;
	if (PE_parse_boot_argn("orin-gpu-dvfs", &v, sizeof(v))) {
		return v != 0U;
	}
	return true;
}

static void wakeGpuDvfsThreadCb(void *ctx) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	if (st) {
		thread_wakeup(reinterpret_cast<event_t>(&st->dvfsWakeEvent));
	}
}

static void gpuDvfsThreadMain(void *arg, wait_result_t) {
	auto *st = static_cast<Ga10bXnuState *>(arg);
	if (!st || !st->hal || !st->dvfsGov.isEnabled()) {
		thread_terminate(current_thread());
		return;
	}

	uint64_t lastTickNs = nvprobeMonotonicNs();
	{
		NvidiaDvfsWindowSample baseline{};
		(void)st->core.sampleDvfsWindow(lastTickNs, &baseline);
	}

	for (;;) {
		const uint32_t pollMs = st->dvfsGov.recommendedPollMs();
		uint64_t sleepAbs = 0ULL;
		nanoseconds_to_absolutetime(static_cast<uint64_t>(pollMs) * 1000000ULL, &sleepAbs);
		const uint64_t deadlineAbs = mach_absolute_time() + sleepAbs;

		wait_result_t wr = assert_wait_deadline(
			reinterpret_cast<event_t>(&st->dvfsWakeEvent),
			THREAD_UNINT,
			deadlineAbs);
		if (wr == THREAD_WAITING) {
			if (st->core.hasPendingDvfsBoost()) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				wr = THREAD_AWAKENED;
			} else {
				wr = thread_block(THREAD_CONTINUE_NULL);
			}
		}

		const uint64_t nowNs = nvprobeMonotonicNs();
		uint64_t elapsedMs = (nowNs > lastTickNs)
			? ((nowNs - lastTickNs + 500000ULL) / 1000000ULL)
			: 0ULL;
		if (wr == THREAD_TIMED_OUT && elapsedMs < pollMs) {
			elapsedMs = pollMs;
		}
		lastTickNs = nowNs;

		const uint32_t boostFlags = st->core.takePendingDvfsBoost();
		NvidiaDvfsWindowSample sample{};
		(void)st->core.sampleDvfsWindow(nowNs, &sample);

		int32_t tempMc = 0;
		const bool tempValid = orin_get_gpu_temp_mc(&tempMc);

		const NvidiaDvfsDecision dec = st->dvfsGov.evaluateTick(
			sample, boostFlags, tempValid, tempMc, elapsedMs);

		// Scale UP: raise EMC bandwidth floor before raising GPU clocks.
		if (dec.emcChanged && dec.targetRateHz >= st->dvfsGov.currentRateHz()) {
			if (orin_set_gpu_emc_floor_khz(dec.targetEmcFloorKhz) == 0) {
				st->dvfsGov.commitEmcFloorKhz(dec.targetEmcFloorKhz);
			}
		}

		bool clockOk = true;
		uint64_t appliedHz = st->dvfsGov.currentRateHz();
		if (dec.clockChanged) {
			const int crc = st->hal->setGpuClockRateHz(dec.targetRateHz, &appliedHz);
			if (crc == NNV_OK) {
				st->dvfsGov.commitClockChange(dec.targetOppIdx, appliedHz);
				NVLOG("NvidiaGpu: DVFS opp=%u/%u clk=%lluMHz util=%u%% sub=%llu boost=0x%x temp=%d.%dC cap=%lluMHz emc=%ukHz\n",
				      dec.targetOppIdx, st->dvfsGov.oppCount(),
				      static_cast<unsigned long long>(appliedHz / 1000000ULL),
				      sample.utilPct, static_cast<unsigned long long>(sample.submitDelta),
				      boostFlags,
				      tempMc / 1000, (tempMc < 0 ? -tempMc : tempMc) % 1000 / 100,
				      static_cast<unsigned long long>(dec.thermalCapHz / 1000000ULL),
				      dec.targetEmcFloorKhz);
			} else {
				clockOk = false;
				NVINFO("NvidiaGpu: DVFS setGpuClockRateHz(%llu) failed rc=%d\n",
				       static_cast<unsigned long long>(dec.targetRateHz), crc);
			}
		}

		// Scale DOWN (or thermal clamp): lower EMC floor only after GPU clock reduction succeeded.
		if (clockOk && dec.emcChanged &&
		    st->dvfsGov.lastCommittedEmcFloorKhz() != dec.targetEmcFloorKhz) {
			if (orin_set_gpu_emc_floor_khz(dec.targetEmcFloorKhz) == 0) {
				st->dvfsGov.commitEmcFloorKhz(dec.targetEmcFloorKhz);
			}
		}

		st->core.updateDvfsTelemetry(
			true,
			st->dvfsGov.currentRateHz(),
			st->dvfsGov.currentOppIdx(),
			st->dvfsGov.oppCount(),
			st->dvfsGov.thermalCapRateHz(),
			st->dvfsGov.lastCommittedEmcFloorKhz(),
			st->dvfsGov.thermalCapOppIdx());
	}
}

static bool prepareGpuDvfs(Ga10bXnuState *st) {
	if (!st || !st->hal) {
		return false;
	}
	uint64_t opps[GA10B_DVFS_MAX_OPPS]{};
	uint64_t bootHz = 0ULL;
	const size_t oppCount = st->hal->buildValidatedOppTable(opps, GA10B_DVFS_MAX_OPPS, &bootHz);
	if (oppCount == 0U) {
		const uint64_t fallbackHz = (bootHz != 0ULL)
			? bootHz
			: ((st->hal->currentClockRateHz() != 0ULL)
				? st->hal->currentClockRateHz()
				: static_cast<uint64_t>(GA10B_BPMP_DEFAULT_CLK_HZ));
		st->core.updateDvfsTelemetry(false, fallbackHz, 0U, 1U, fallbackHz, 0U, 0U);
		NVINFO("NvidiaGpu: DVFS disabled (BPMP OPP validation failed, staying at %llu MHz)\n",
		       static_cast<unsigned long long>(fallbackHz / 1000000ULL));
		return false;
	}

	const uint32_t maxIdx = static_cast<uint32_t>(oppCount - 1U);
	const uint64_t maxOppHz = opps[maxIdx];
	uint64_t appliedHz = maxOppHz;
	if (st->hal->setGpuClockRateHz(maxOppHz, &appliedHz) != NNV_OK) {
		appliedHz = (bootHz != 0ULL) ? bootHz : maxOppHz;
	}
	const uint32_t initEmcKhz = NvidiaDvfsGovernor::emcFloorKhzForRateHz(appliedHz);
	(void)orin_set_gpu_emc_floor_khz(initEmcKhz);

	if (!nvprobe_dvfs_enabled()) {
		st->core.updateDvfsTelemetry(false, appliedHz, maxIdx, static_cast<uint32_t>(oppCount),
		                             maxOppHz, initEmcKhz, maxIdx);
		NVINFO("NvidiaGpu: DVFS disabled by boot-arg (orin-gpu-dvfs=0), pinned at %llu MHz (opps=%u)\n",
		       static_cast<unsigned long long>(appliedHz / 1000000ULL),
		       static_cast<unsigned>(oppCount));
		return false;
	}

	if (!st->dvfsGov.init(opps, oppCount, appliedHz)) {
		st->core.updateDvfsTelemetry(false, appliedHz, maxIdx, static_cast<uint32_t>(oppCount),
		                             maxOppHz, initEmcKhz, maxIdx);
		return false;
	}
	st->dvfsGov.commitEmcFloorKhz(initEmcKhz);
	st->core.updateDvfsTelemetry(
		true,
		st->dvfsGov.currentRateHz(),
		st->dvfsGov.currentOppIdx(),
		st->dvfsGov.oppCount(),
		st->dvfsGov.thermalCapRateHz(),
		initEmcKhz,
		st->dvfsGov.thermalCapOppIdx());
	st->core.setDvfsWakeCallback(wakeGpuDvfsThreadCb, st);
	NVINFO("NvidiaGpu: DVFS validated %u OPPs [%llu..%llu MHz] boot=%llu MHz emc=%u kHz\n",
	       static_cast<unsigned>(oppCount),
	       static_cast<unsigned long long>(opps[0] / 1000000ULL),
	       static_cast<unsigned long long>(maxOppHz / 1000000ULL),
	       static_cast<unsigned long long>(appliedHz / 1000000ULL),
	       initEmcKhz);
	return true;
}

static void ga10bStallIsr(void *ctx) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	__atomic_fetch_add(&st->stallIrqCount, 1U, __ATOMIC_RELAXED);
	if (st->bar0) {
		uint32_t busIntr = mmioRead32(st, 0U, GA10B_BUS_INTR_0);
		if (busIntr != 0U) {
			mmioWrite32(st, 0U, GA10B_BUS_INTR_0, busIntr);
		}
		if (__atomic_load_n(&st->enginesEnabled, __ATOMIC_ACQUIRE)) {
			uint32_t grIntr = mmioRead32(st, 0U, GA10B_GR_INTR);
			if (grIntr != 0U) {
				if ((grIntr & ~0x00010003U) != 0U) {
					st->lastGrErrIntr |= grIntr;
					st->lastGrExc = mmioRead32(st, 0U, 0x00400108U);
					st->lastGrTrapAddr = mmioRead32(st, 0U, 0x00400704U);
					st->lastGrTrapData = mmioRead32(st, 0U, 0x00400708U);
					st->lastSmWarpEsr = mmioRead32(st, 0U, 0x00419e48U);
				}
				mmioWrite32(st, 0U, GA10B_GR_INTR, grIntr);
				mmioWrite32(st, 0U, GA10B_GR_INTR_RETRIGGER, 1U);
				__atomic_fetch_add(&st->grIntrClearedIsr, 1U, __ATOMIC_RELAXED);
			}
		}
	}
}

static void ga10bNonStallIsr(void *ctx) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	__atomic_fetch_add(&st->nonStallIrqCount, 1U, __ATOMIC_RELAXED);
	if (!st->bar0) {
		return;
	}
	if (!__atomic_load_n(&st->nonStallEnabled, __ATOMIC_ACQUIRE)) {
		// Defensive mask if hardware asserted SPI while disabled or storm-masked.
		mmioWrite32(st, 0U, GA10B_FUNC_PRIV_INTR_TOP_EN_CLEAR(0U), 1U);
		return;
	}

	NvidiaMmioOps mmio{st, mmioRead32, mmioWrite32, nullptr};
	uint64_t ackedMask = 0ULL;
	const bool hadTop = HalGa10b::ackNonStallInterrupts(mmio, false, &ackedMask);

	// IRQ storm guard: mask HOST2SOC_0 and wake sleepers (forcing poll fallback) if
	// >= 256 no-progress IRQs or >= 8000 total IRQs occur within a 1 ms window.
	// Sized high enough to avoid false masking under concurrent multi-channel bursts.
	constexpr uint32_t kStormMaxNoProg = 256U;
	constexpr uint32_t kStormMaxPerMs  = 8000U;
	const uint64_t nowAbs = mach_absolute_time();
	const uint64_t win1Ms = st->nonStallStorm1MsAbs;
	if (win1Ms == 0ULL || (nowAbs - st->nonStallStormWindowAbs) >= win1Ms) {
		st->nonStallStormWindowAbs = nowAbs;
		st->nonStallStormInMs = 0U;
		st->nonStallStormNoProg = 0U;
	}
	st->nonStallStormInMs++;
	if (ackedMask == 0ULL) {
		st->nonStallStormNoProg++;
	} else {
		st->nonStallStormNoProg = 0U;
	}
	if (st->nonStallStormNoProg >= kStormMaxNoProg || st->nonStallStormInMs >= kStormMaxPerMs) {
		mmioWrite32(st, 0U, GA10B_FUNC_PRIV_INTR_TOP_EN_CLEAR(0U), 1U);
		mmioWrite32(st, 0U, GA10B_FUNC_PRIV_INTR_LEAF_EN_CLEAR(0U), 0xFFFFFFFFU);
		mmioWrite32(st, 0U, GA10B_FUNC_PRIV_INTR_LEAF_EN_CLEAR(1U), 0xFFFFFFFFU);
		__atomic_store_n(&st->nonStallStormMasked, true, __ATOMIC_RELEASE);
		__atomic_store_n(&st->nonStallEnabled, false, __ATOMIC_RELEASE);
		__atomic_store_n(&st->nonStallStormLogPending, true, __ATOMIC_RELEASE);
		for (uint32_t i = 0U; i < NNV_MAX_CHANNELS; ++i) {
			NonStallWaitSlot &ws = st->waitSlots[i];
			if (__atomic_load_n(&ws.active, __ATOMIC_ACQUIRE) != 0U) {
				__atomic_fetch_add(&ws.gen, 1U, __ATOMIC_RELEASE);
				thread_wakeup(reinterpret_cast<event_t>(&ws.event));
			}
		}
		__atomic_fetch_add(&st->nonStallGen, 1U, __ATOMIC_RELEASE);
		thread_wakeup(reinterpret_cast<event_t>(&st->nonStallEvent));
		return;
	}

	if (hadTop) {
		mmioWrite32(st, 0U, GA10B_FUNC_PRIV_INTR_TOP_EN_SET(0U), 1U);
	}
	if (ackedMask != 0ULL) {
		__atomic_fetch_add(&st->nonStallAckCount, 1U, __ATOMIC_RELAXED);
		const bool coherent = st->core.memory().cpuCmoElided();
		bool wokeAny = false;
		bool hadActive = false;
		if (coherent) {
			for (uint32_t i = 0U; i < NNV_MAX_CHANNELS; ++i) {
				NonStallWaitSlot &ws = st->waitSlots[i];
				if (__atomic_load_n(&ws.active, __ATOMIC_ACQUIRE) == 0U) {
					continue;
				}
				__atomic_fetch_add(&ws.isrBusy, 1U, __ATOMIC_ACQ_REL);
				if (__atomic_load_n(&ws.active, __ATOMIC_ACQUIRE) != 0U && ws.semCpu != nullptr) {
					hadActive = true;
					const uint64_t val = __atomic_load_n(ws.semCpu, __ATOMIC_ACQUIRE);
					if (val >= ws.target) {
						__atomic_fetch_add(&ws.gen, 1U, __ATOMIC_RELEASE);
						thread_wakeup(reinterpret_cast<event_t>(&ws.event));
						wokeAny = true;
					}
				}
				__atomic_fetch_sub(&ws.isrBusy, 1U, __ATOMIC_RELEASE);
			}
		}
		// Fallback wake only if no exact semaphore matched (prevents lost wakeup when a pushbuf
		// omits WFI before NON_STALL_INTERRUPT or when cpuCmoElided is false).
		if (!wokeAny && (hadActive || !coherent)) {
			for (uint32_t i = 0U; i < NNV_MAX_CHANNELS; ++i) {
				NonStallWaitSlot &ws = st->waitSlots[i];
				if (__atomic_load_n(&ws.active, __ATOMIC_ACQUIRE) != 0U) {
					__atomic_fetch_add(&ws.gen, 1U, __ATOMIC_RELEASE);
					thread_wakeup(reinterpret_cast<event_t>(&ws.event));
				}
			}
		}
		if (__atomic_load_n(&st->nonStallOverflowWaiters, __ATOMIC_ACQUIRE) != 0U) {
			__atomic_fetch_add(&st->nonStallGen, 1U, __ATOMIC_RELEASE);
			thread_wakeup(reinterpret_cast<event_t>(&st->nonStallEvent));
		}
	}
}

static inline void cleanInvCacheRange(const void *ptr, size_t bytes) {
	if (!ptr || bytes == 0U) {
		return;
	}
	uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63U);
	uintptr_t end   = (reinterpret_cast<uintptr_t>(ptr) + bytes + 63U) & ~static_cast<uintptr_t>(63U);
	for (uintptr_t addr = start; addr < end; addr += 64U) {
		__asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool prepareAndValidateDmaDesc(
	IOBufferMemoryDescriptor *desc,
	size_t allocBytes,
	bool needContig,
	void **cpuOut,
	uint64_t *physOut) {
	if (!desc) {
		return false;
	}
	if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		desc->release();
		return false;
	}
	void *cpu = desc->getBytesNoCopy();
	IOByteCount segLen = 0U;
	uint64_t phys = static_cast<uint64_t>(desc->getPhysicalSegment(0U, &segLen, kIOMemoryMapperNone));
	if (!cpu || phys == 0ULL || (phys & 0x3FFFULL) != 0ULL) {
		desc->complete(kIODirectionInOut);
		desc->release();
		return false;
	}
	if (needContig && segLen < allocBytes) {
		desc->complete(kIODirectionInOut);
		desc->release();
		return false;
	}
	if (!needContig) {
		IOByteCount off = 0U;
		while (off < allocBytes) {
			IOByteCount slen = 0U;
			uint64_t sp = static_cast<uint64_t>(desc->getPhysicalSegment(off, &slen, kIOMemoryMapperNone));
			if (sp == 0ULL || (sp & 0xFFFULL) != 0ULL || slen == 0U ||
			    sp >= (1ULL << 40U) || slen > (1ULL << 40U) - sp) {
				desc->complete(kIODirectionInOut);
				desc->release();
				return false;
			}
			off += slen;
		}
	}
	*cpuOut  = cpu;
	*physOut = phys;
	return true;
}

static bool allocDmaEx(void *ctx, size_t bytes, size_t, uint64_t *physOut, void **cpuOut, void **backingObjOut) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	size_t allocBytes = (bytes < 16384U) ? 16384U : ((bytes + 16383U) & ~static_cast<size_t>(16383U));
	int slot = -1;
	for (size_t i = 0U; i < kMaxAllocRecs; ++i) {
		if (!st->allocs[i].inUse) {
			slot = static_cast<int>(i);
			break;
		}
	}
	if (slot < 0) {
		return false;
	}
	const bool needContig = (backingObjOut == nullptr) || (allocBytes <= 16384U);
	const IOOptionBits baseOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
	                              static_cast<IOOptionBits>(kIOMemoryMapperNone);
	IOBufferMemoryDescriptor *desc = nullptr;
	void *cpu = nullptr;
	uint64_t phys = 0ULL;

	// Use inTaskWithPhysicalMask for normal WB-cacheable kernel_task pages so ARM64
	// dc zva inside _bzero does not fault (kIOMemoryPageable faults with ESR 0x96000061).
	// Omit kIOMemoryPhysicallyContiguous when !needContig to avoid contiguous scans.
	IOOptionBits maskOpts = baseOpts;
	if (needContig) {
		maskOpts |= static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
	}
	IOBufferMemoryDescriptor *candidate = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
		kernel_task,
		maskOpts,
		static_cast<mach_vm_size_t>(allocBytes),
		kGa10bDmaMask40);
	if (prepareAndValidateDmaDesc(candidate, allocBytes, needContig, &cpu, &phys)) {
		desc = candidate;
	}
	if (!desc) {
		return false;
	}
	memset(cpu, 0, allocBytes);
	if (!needContig && st->hal && st->hal->isIoCoherent()) {
		__asm__ volatile("dsb ish" ::: "memory");
	} else {
		cleanInvCacheRange(cpu, allocBytes);
	}
	st->allocs[slot] = {desc, phys, cpu, allocBytes, true, true, needContig};
	*physOut = phys;
	*cpuOut  = cpu;
	if (backingObjOut) {
		*backingObjOut = static_cast<void *>(desc);
	}
	return true;
}

static bool getPhysPages4KCb(void *, void *backingObj, uint64_t offsetBytes, uint64_t lengthBytes,
                             uint64_t *outPages4K, size_t maxPages) {
	if (!backingObj || !outPages4K || (offsetBytes & 0xFFFULL) != 0ULL || (lengthBytes & 0xFFFULL) != 0ULL) {
		return false;
	}
	auto *desc = static_cast<IOBufferMemoryDescriptor *>(backingObj);
	const uint64_t descLen = desc->getLength();
	if (offsetBytes >= descLen || lengthBytes > descLen - offsetBytes) {
		return false;
	}
	const size_t needPages = static_cast<size_t>(lengthBytes / 4096ULL);
	if (needPages == 0U || needPages > maxPages) {
		return false;
	}
	size_t written = 0U;
	IOByteCount pos = static_cast<IOByteCount>(offsetBytes);
	IOByteCount end = static_cast<IOByteCount>(offsetBytes + lengthBytes);
	while (pos < end) {
		IOByteCount segLen = 0U;
		uint64_t segPhys = static_cast<uint64_t>(desc->getPhysicalSegment(pos, &segLen, kIOMemoryMapperNone));
		if (segPhys == 0ULL || (segPhys & 0xFFFULL) != 0ULL || segLen < 4096U) {
			return false;
		}
		IOByteCount rem = end - pos;
		if (segLen > rem) {
			segLen = rem;
		}
		for (IOByteCount s = 0U; s + 4096U <= segLen && written < needPages; s += 4096U) {
			outPages4K[written++] = segPhys + static_cast<uint64_t>(s);
		}
		pos += segLen;
	}
	return written == needPages;
}

static bool allocDma(void *ctx, size_t bytes, size_t align, uint64_t *physOut, void **cpuOut) {
	return allocDmaEx(ctx, bytes, align, physOut, cpuOut, nullptr);
}

static void flushAllActiveDma(Ga10bXnuState *st) {
	if (!st) {
		return;
	}
	for (size_t i = 0U; i < kMaxAllocRecs; ++i) {
		if (!st->allocs[i].inUse || !st->allocs[i].cpu || st->allocs[i].size == 0U) {
			continue;
		}
		uintptr_t start = reinterpret_cast<uintptr_t>(st->allocs[i].cpu) & ~static_cast<uintptr_t>(63U);
		uintptr_t end   = (reinterpret_cast<uintptr_t>(st->allocs[i].cpu) + st->allocs[i].size + 63U) &
		                  ~static_cast<uintptr_t>(63U);
		for (uintptr_t addr = start; addr < end; addr += 64U) {
			__asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void freeDma(void *ctx, uint64_t phys, void *cpu, size_t) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	for (size_t i = 0U; i < kMaxAllocRecs; ++i) {
		if (st->allocs[i].inUse && st->allocs[i].phys == phys && st->allocs[i].cpu == cpu) {
			IOBufferMemoryDescriptor *desc = st->allocs[i].desc;
			bool wasPrepared = st->allocs[i].prepared;
			st->allocs[i] = {};
			// Keep desc prepared while any user IOMemoryMap retains it; IOBufferMemoryDescriptor::free()
			// completes and releases backing pages once the final PTE drops during vm_map_destroy.
			if (wasPrepared && desc->getRetainCount() == 1U) {
				desc->complete(kIODirectionInOut);
			}
			desc->release();
			return;
		}
	}
}

static bool allocPtPage(void *ctx, uint64_t *physOut, void **cpuOut) {
	return allocDma(ctx, 4096U, 4096U, physOut, cpuOut);
}

static void freePtPage(void *ctx, uint64_t phys, void *cpu) {
	freeDma(ctx, phys, cpu, 4096U);
}

static void *addonZalloc(void *, size_t bytes) {
	return IOMalloc(static_cast<vm_size_t>(bytes));
}

static void addonZfree(void *, void *ptr, size_t bytes) {
	if (ptr) {
		IOFree(ptr, static_cast<vm_size_t>(bytes));
	}
}

struct FwBlob {
	uint8_t *data;
	uint32_t size;
};

static bool loadOneFwFromVfs(const char *relPath, FwBlob *out) {
	char fullPath[192];
	snprintf(fullPath, sizeof(fullPath), "/private/var/ngpu/%s", relPath);
	vfs_context_t vctx = vfs_context_current();
	vnode_t vp = NULLVP;
	if (vnode_open(fullPath, FREAD | O_NOFOLLOW, 0, 0, &vp, vctx) != 0) {
		return false;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, vctx) != 0 || va.va_data_size == 0 || va.va_data_size > (8ULL << 20U)) {
		vnode_close(vp, FREAD, vctx);
		return false;
	}
	uint32_t sz = static_cast<uint32_t>(va.va_data_size);
	auto *buf = static_cast<uint8_t *>(IOMalloc(sz));
	if (!buf) {
		vnode_close(vp, FREAD, vctx);
		return false;
	}
	int resid = 0;
	int err = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(buf), static_cast<int>(sz), 0,
	                  UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(vctx), &resid, vfs_context_proc(vctx));
	vnode_close(vp, FREAD, vctx);
	if (err != 0 || resid != 0) {
		IOFree(buf, sz);
		return false;
	}
	out->data = buf;
	out->size = sz;
	return true;
}

static bool loadOneFw(const uint8_t *addon, uint64_t addonSize, const char *specPath, FwBlob *out) {
	char relPath[192];
	snprintf(relPath, sizeof(relPath), "firmware/%s", specPath);
	if (addon && addonSize > 0ULL) {
		const uint8_t *packed = nullptr;
		uint64_t packedSz = 0ULL, rawSz = 0ULL;
		if (ngpuadd2FindEntry(addon, addonSize, relPath, &packed, &packedSz, &rawSz) == NNV_OK &&
		    rawSz > 0ULL && rawSz <= (8ULL << 20U)) {
			auto *buf = static_cast<uint8_t *>(IOMalloc(static_cast<vm_size_t>(rawSz)));
			if (buf) {
				int irc = ngpuadd2InflateEntry(packed, packedSz, buf, rawSz, addonZalloc, addonZfree, nullptr);
				if (irc == NNV_OK) {
					out->data = buf;
					out->size = static_cast<uint32_t>(rawSz);
					return true;
				}
				IOFree(buf, static_cast<vm_size_t>(rawSz));
			}
		}
	}
	return loadOneFwFromVfs(relPath, out);
}

static bool initBpmp() {
	gState.hspMap    = mapPhysRange(TEGRA234_HSP_TOP0_PHYS, TEGRA234_HSP_TOP0_SIZE);
	gState.bpmpTxMap = mapPhysRange(TEGRA234_BPMP_SHMEM_TX_PHYS, TEGRA234_BPMP_SHMEM_TX_SIZE);
	gState.bpmpRxMap = mapPhysRange(TEGRA234_BPMP_SHMEM_RX_PHYS, TEGRA234_BPMP_SHMEM_RX_SIZE);
	if (!gState.hspMap || !gState.bpmpTxMap || !gState.bpmpRxMap) {
		NVINFO("NvidiaGpu: BPMP MMIO map failed\n");
		return false;
	}
	auto *hsp = reinterpret_cast<volatile uint8_t *>(gState.hspMap->getVirtualAddress());
	auto *tx  = reinterpret_cast<volatile uint8_t *>(gState.bpmpTxMap->getVirtualAddress());
	auto *rx  = reinterpret_cast<volatile uint8_t *>(gState.bpmpRxMap->getVirtualAddress());
	if (tegra_bpmp_init(&gState.bpmp, hsp, TEGRA234_HSP_TOP0_SIZE, tx, rx, delayUsCb, nullptr) != 0) {
		NVINFO("NvidiaGpu: tegra_bpmp_init failed\n");
		return false;
	}
	int src = tegra_bpmp_channel_sync(&gState.bpmp, 500000U);
	if (src != 0) {
		tegra_bpmp_diag_t d{};
		tegra_bpmp_snapshot(&gState.bpmp, &d);
		NVINFO("NvidiaGpu: BPMP SYNC failed (%d) dim=0x%x db_off=0x%x en=0x%x raw=0x%x pend=0x%x tx=%u/%u/%u rx=%u/%u/%u sync=%u\n",
		      src, d.hsp_dimensioning, d.db_offset, d.db_enable, d.db_raw, d.db_pending,
		      d.tx_w_count, d.tx_state, d.tx_r_count, d.rx_w_count, d.rx_state, d.rx_r_count, d.synced);
		return false;
	}
	uint32_t reply = 0U;
	int prc = tegra_bpmp_ping(&gState.bpmp, 0x13572468U, &reply);
	if (prc != 0) {
		tegra_bpmp_diag_t d{};
		tegra_bpmp_snapshot(&gState.bpmp, &d);
		NVINFO("NvidiaGpu: BPMP MRQ_PING failed (%d) dim=0x%x db_off=0x%x en=0x%x raw=0x%x pend=0x%x tx=%u/%u/%u rx=%u/%u/%u sync=%u\n",
		      prc, d.hsp_dimensioning, d.db_offset, d.db_enable, d.db_raw, d.db_pending,
		      d.tx_w_count, d.tx_state, d.tx_r_count, d.rx_w_count, d.rx_state, d.rx_r_count, d.synced);
		return false;
	}
	NVLOG("NvidiaGpu: BPMP MRQ_PING OK (reply=0x%08x)\n", reply);
	gState.bpmpReady = true;
	return true;
}

static void logPriErrorState(const char *tag) {
	uint32_t busIntr = mmioRead32(&gState, 0U, GA10B_BUS_INTR_0);
	uint32_t priRes = mmioRead32(&gState, 0U, GA10B_PRI_RINGMASTER_START_RESULTS);
	uint32_t priStat0 = mmioRead32(&gState, 0U, GA10B_PRI_RINGMASTER_INTR_STATUS0);
	uint32_t errAdr = mmioRead32(&gState, 0U, GA10B_PRI_SYS_PRIV_ERROR_ADR);
	uint32_t errWr = mmioRead32(&gState, 0U, GA10B_PRI_SYS_PRIV_ERROR_WRDAT);
	uint32_t errInfo = mmioRead32(&gState, 0U, GA10B_PRI_SYS_PRIV_ERROR_INFO);
	uint32_t errCode = mmioRead32(&gState, 0U, GA10B_PRI_SYS_PRIV_ERROR_CODE);
	uint32_t tSave0 = mmioRead32(&gState, 0U, GA10B_TIMER_PRI_TIMEOUT_SAVE_0);
	uint32_t tSave1 = mmioRead32(&gState, 0U, GA10B_TIMER_PRI_TIMEOUT_SAVE_1);
	uint32_t mcDevEn = mmioRead32(&gState, 0U, GA10B_MC_DEVICE_ENABLE(0U));
	uint32_t mcElpg = mmioRead32(&gState, 0U, GA10B_MC_ELPG_ENABLE);
	NVLOG("NvidiaGpu: diag[%s] mc_dev_en=0x%08x mc_elpg=0x%08x pri_res=0x%08x pri_stat0=0x%08x bus=0x%08x sys_err=(adr=0x%08x wr=0x%08x info=0x%08x code=0x%08x) tmr_save=(0x%08x,0x%08x)\n",
	      tag, mcDevEn, mcElpg, priRes, priStat0, busIntr,
	      errAdr, errWr, errInfo, errCode, tSave0, tSave1);
}

static void logRunlistAndPbdmaDiag(
	const char *stage,
	uint32_t rlPriBase,
	uint32_t chramBase,
	uint32_t rlengId,
	uint32_t hwChid) {
	uint32_t subInfo = mmioRead32(&gState, 0U, rlPriBase + GA10B_RUNLIST_SUBMIT_INFO);
	uint32_t rlSched = mmioRead32(&gState, 0U, rlPriBase + GA10B_RUNLIST_SCHED_DISABLE);
	uint32_t rlVcfg = mmioRead32(&gState, 0U, rlPriBase + GA10B_RUNLIST_VIRTUAL_CHANNEL_CFG(0U));
	uint32_t rlDbCfg = mmioRead32(&gState, 0U, rlPriBase + GA10B_RUNLIST_DB_CONFIG);
	uint32_t rlEngSt0 = mmioRead32(&gState, 0U, rlPriBase + GA10B_RUNLIST_ENGINE_STATUS0(rlengId));
	uint32_t chramSt = mmioRead32(&gState, 0U, chramBase + GA10B_CHRAM_CHANNEL(hwChid));
	uint32_t pbdmaCfg = mmioRead32(&gState, 0U, rlPriBase + GA10B_RUNLIST_PBDMA_CONFIG(0U));
	NVLOG("NvidiaGpu: rl_diag[%s] sub_info=0x%08x sched_dis=0x%08x vcfg=0x%08x db_cfg=0x%08x eng_st0=0x%08x chram=0x%08x pbdma_cfg=0x%08x\n",
	      stage, subInfo, rlSched, rlVcfg, rlDbCfg, rlEngSt0, chramSt, pbdmaCfg);
	if ((pbdmaCfg >> 31U) != 0U) {
		uint32_t pbBase = ((pbdmaCfg >> 10U) & 0xFFFFU) << 10U;
		if (pbBase + GA10B_PBDMA_STATUS_SCHED <= GA10B_BAR0_SIZE - 4U) {
			NVLOG("NvidiaGpu: pbdma_diag[%s] base=0x%06x gp_put=0x%x gp_get=0x%x fetch=0x%x pbh=0x%08x intr0=0x%08x intr1=0x%08x sched=0x%08x m0=0x%08x sh0=0x%08x sh1=0x%08x\n",
			      stage, pbBase,
			      mmioRead32(&gState, 0U, pbBase + GA10B_PBDMA_GP_PUT),
			      mmioRead32(&gState, 0U, pbBase + GA10B_PBDMA_GP_GET),
			      mmioRead32(&gState, 0U, pbBase + GA10B_PBDMA_GP_FETCH),
			      mmioRead32(&gState, 0U, pbBase + GA10B_PBDMA_PB_HEADER),
			      mmioRead32(&gState, 0U, pbBase + GA10B_PBDMA_INTR_0),
			      mmioRead32(&gState, 0U, pbBase + GA10B_PBDMA_INTR_1),
			      mmioRead32(&gState, 0U, pbBase + GA10B_PBDMA_STATUS_SCHED),
			      mmioRead32(&gState, 0U, pbBase + GA10B_PBDMA_METHOD0),
			      mmioRead32(&gState, 0U, pbBase + GA10B_PBDMA_GP_SHADOW_0),
			      mmioRead32(&gState, 0U, pbBase + GA10B_PBDMA_GP_SHADOW_1));
		}
	}
}

static void logFalconTrace(const char *name, const char *stage, uint32_t base) {
	uint32_t tinfo = mmioRead32(&gState, 0U, base + GA10B_FALCON_TRACEIDX);
	uint32_t maxIdx = (tinfo >> 16U) & 0xFFU;
	uint32_t pcs[8]{};
	uint32_t cnt = (maxIdx > 8U) ? 8U : maxIdx;
	for (uint32_t i = 0U; i < cnt; ++i) {
		mmioWrite32(&gState, 0U, base + GA10B_FALCON_TRACEIDX, i);
		pcs[i] = mmioRead32(&gState, 0U, base + GA10B_FALCON_TRACEPC) & 0xFFFFFFU;
	}
	NVLOG("NvidiaGpu: %s_ext[%s] mb=(0x%08x,0x%08x) dbg=0x%08x imstat=0x%08x dma=(base=0x%08x moffs=0x%08x cmd=0x%08x fboffs=0x%08x) trace(n=%u)=(0x%06x,0x%06x,0x%06x,0x%06x,0x%06x,0x%06x,0x%06x,0x%06x)\n",
	      name, stage,
	      mmioRead32(&gState, 0U, base + GA10B_FALCON_MAILBOX0),
	      mmioRead32(&gState, 0U, base + GA10B_FALCON_MAILBOX1),
	      mmioRead32(&gState, 0U, base + GA10B_FALCON_DEBUGINFO),
	      mmioRead32(&gState, 0U, base + GA10B_FALCON_IMSTAT),
	      mmioRead32(&gState, 0U, base + GA10B_FALCON_DMATRFBASE),
	      mmioRead32(&gState, 0U, base + GA10B_FALCON_DMATRFMOFFS),
	      mmioRead32(&gState, 0U, base + GA10B_FALCON_DMATRFCMD),
	      mmioRead32(&gState, 0U, base + GA10B_FALCON_DMATRFFBOFFS),
	      maxIdx, pcs[0], pcs[1], pcs[2], pcs[3], pcs[4], pcs[5], pcs[6], pcs[7]);
}

static void logMailboxes(const char *tag, uint32_t mbBase, uint32_t tmbBase) {
	NVLOG("NvidiaGpu: %s mb0_8=(0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x) mb9_17=(0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x) tmb=(0x%x,0x%x,0x%x,0x%x,0x%x,0x%x)\n",
	      tag,
	      mmioRead32(&gState, 0U, mbBase + 0U),  mmioRead32(&gState, 0U, mbBase + 4U),
	      mmioRead32(&gState, 0U, mbBase + 8U),  mmioRead32(&gState, 0U, mbBase + 12U),
	      mmioRead32(&gState, 0U, mbBase + 16U), mmioRead32(&gState, 0U, mbBase + 20U),
	      mmioRead32(&gState, 0U, mbBase + 24U), mmioRead32(&gState, 0U, mbBase + 28U),
	      mmioRead32(&gState, 0U, mbBase + 32U),
	      mmioRead32(&gState, 0U, mbBase + 36U), mmioRead32(&gState, 0U, mbBase + 40U),
	      mmioRead32(&gState, 0U, mbBase + 44U), mmioRead32(&gState, 0U, mbBase + 48U),
	      mmioRead32(&gState, 0U, mbBase + 52U), mmioRead32(&gState, 0U, mbBase + 56U),
	      mmioRead32(&gState, 0U, mbBase + 60U), mmioRead32(&gState, 0U, mbBase + 64U),
	      mmioRead32(&gState, 0U, mbBase + 68U),
	      mmioRead32(&gState, 0U, tmbBase + 0U), mmioRead32(&gState, 0U, tmbBase + 4U),
	      mmioRead32(&gState, 0U, tmbBase + 8U), mmioRead32(&gState, 0U, tmbBase + 12U),
	      mmioRead32(&gState, 0U, tmbBase + 16U), mmioRead32(&gState, 0U, tmbBase + 20U));
}

static void logGrFalconDiag(const char *stage) {
	NVLOG("NvidiaGpu: gr_diag[%s] status=0x%08x intr=0x%x intr_en=0x%x exc=(0x%x,0x%x) gpfifo=0x%x pd_tpc=0x%x cwd_fs=0x%x rev=0x%x cfg=(0x%x,0x%x) fs=(0x%x,0x%x) rst=(0x%x,0x%x) pes=(0x%x,0x%x->0x%x,0x%x) fb_fl=0x%x mgmt3=0x%x\n",
	      stage,
	      mmioRead32(&gState, 0U, GA10B_GR_STATUS),
	      mmioRead32(&gState, 0U, GA10B_GR_INTR),
	      mmioRead32(&gState, 0U, GA10B_GR_INTR_EN),
	      mmioRead32(&gState, 0U, GA10B_GR_EXCEPTION),
	      mmioRead32(&gState, 0U, GA10B_GR_EXCEPTION1),
	      mmioRead32(&gState, 0U, GA10B_GR_GPFIFO_CTL),
	      mmioRead32(&gState, 0U, GA10B_GR_PD_NUM_TPC_PER_GPC(0U)),
	      mmioRead32(&gState, 0U, GA10B_GR_CWD_FS),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_CTX_STATE_STORE_MAJOR_REV_ID),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_CFG),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_CFG),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_FS_GPC),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_FS_GPC + GA10B_GR_GPC_STRIDE),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_ENGINE_RESET_CTL),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_ENGINE_RESET_CTL + GA10B_GR_GPC_STRIDE),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPM_PD_LIVE_PHYSICAL_PES),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPM_PD_LIVE_PHYSICAL_PES + GA10B_GR_GPC_STRIDE),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_SWDX_PES_MASK),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_SWDX_PES_MASK + GA10B_GR_GPC_STRIDE),
	      mmioRead32(&gState, 0U, GA10B_FB_NISO_FLUSH_SYSMEM_ADDR),
	      mmioRead32(&gState, 0U, GA10B_LTC_TSTG_SET_MGMT_3));
	NVLOG("NvidiaGpu: gr_stat[%s] fecs=(st0=0x%x st1=0x%x idle=0x%x hint=0x%x) gpccs0=(st0=0x%x st1=0x%x idle=0x%x exc=0x%x) gpccs1=(st0=0x%x st1=0x%x idle=0x%x exc=0x%x) wpr_allow=(0x%x,0x%x)\n",
	      stage,
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_CTXSW_STATUS_FE_0),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_CTXSW_STATUS_1),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_CTXSW_IDLESTATE),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_HOST_INT_STATUS),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_CTXSW_STATUS_GPC_0),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_CTXSW_STATUS_1),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_CTXSW_IDLESTATE),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_GPC_EXCEPTION),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_CTXSW_STATUS_GPC_0 + GA10B_GR_GPC_STRIDE),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_CTXSW_STATUS_1 + GA10B_GR_GPC_STRIDE),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_CTXSW_IDLESTATE + GA10B_GR_GPC_STRIDE),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_GPC_EXCEPTION + GA10B_GR_GPC_STRIDE),
	      mmioRead32(&gState, 0U, GA10B_FB_MMU_WPR_ALLOW_READ),
	      mmioRead32(&gState, 0U, GA10B_FB_MMU_WPR_ALLOW_WRITE));
	logMailboxes("fecs", GA10B_GR_FECS_CTXSW_MAILBOX(0U), GA10B_GR_FECS_CTXSW_FUNC_TRACING_MAILBOX(0U));
	logMailboxes("gpccs0", GA10B_GR_GPC0_GPCCS_CTXSW_MAILBOX(0U), GA10B_GR_GPC0_GPCCS_CTXSW_FUNC_TRACING_MAILBOX(0U));
	logMailboxes("gpccs1", GA10B_GR_GPC0_GPCCS_CTXSW_MAILBOX(0U) + GA10B_GR_GPC_STRIDE,
	             GA10B_GR_GPC0_GPCCS_CTXSW_FUNC_TRACING_MAILBOX(0U) + GA10B_GR_GPC_STRIDE);
	NVLOG("NvidiaGpu: fecs_flcn[%s] cpuctl=0x%08x bootvec=0x%08x dmactl=0x%08x hwcfg=0x%08x hwcfg2=0x%08x irq=0x%08x os=0x%08x sctl=0x%08x cur_ctx=0x%08x\n",
	      stage,
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_CPUCTL),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_BOOTVEC),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_DMACTL),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_HWCFG),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_HWCFG2),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_IRQSTAT),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_OS),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_SCTL),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_CURRENT_CTX));
	NVLOG("NvidiaGpu: gpccs_flcn[%s] bcast=(cpuctl=0x%x bv=0x%x hw2=0x%x irq=0x%x sctl=0x%x) gpc0=(cpuctl=0x%x bv=0x%x hwcfg=0x%x irq=0x%x sctl=0x%x) gpc1=(cpuctl=0x%x bv=0x%x hwcfg=0x%x irq=0x%x sctl=0x%x)\n",
	      stage,
	      mmioRead32(&gState, 0U, GA10B_GR_GPCCS_BASE + GA10B_FALCON_CPUCTL),
	      mmioRead32(&gState, 0U, GA10B_GR_GPCCS_BASE + GA10B_FALCON_BOOTVEC),
	      mmioRead32(&gState, 0U, GA10B_GR_GPCCS_BASE + GA10B_FALCON_HWCFG2),
	      mmioRead32(&gState, 0U, GA10B_GR_GPCCS_BASE + GA10B_FALCON_IRQSTAT),
	      mmioRead32(&gState, 0U, GA10B_GR_GPCCS_BASE + GA10B_FALCON_SCTL),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_CPUCTL),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_BOOTVEC),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_HWCFG),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_IRQSTAT),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_SCTL),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC1_GPCCS_BASE + GA10B_FALCON_CPUCTL),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC1_GPCCS_BASE + GA10B_FALCON_BOOTVEC),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC1_GPCCS_BASE + GA10B_FALCON_HWCFG),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC1_GPCCS_BASE + GA10B_FALCON_IRQSTAT),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC1_GPCCS_BASE + GA10B_FALCON_SCTL));
	logFalconTrace("fecs", stage, GA10B_GR_FECS_BASE);
	logFalconTrace("gpccs0", stage, GA10B_GR_GPC0_GPCCS_BASE);
	logFalconTrace("gpccs1", stage, GA10B_GR_GPC1_GPCCS_BASE);
	NVLOG("NvidiaGpu: csb_plm[%s] fecs=(imem=0x%08x dmem=0x%08x irqtmr=0x%08x mthdctx=0x%08x) gpccs0=(imem=0x%08x dmem=0x%08x irqtmr=0x%08x mthdctx=0x%08x)\n",
	      stage,
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_IMEM_PLM),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_DMEM_PLM),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_IRQTMR_PLM),
	      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_MTHDCTX_PLM),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_IMEM_PLM),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_DMEM_PLM),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_IRQTMR_PLM),
	      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_MTHDCTX_PLM));
}

static bool initGr0GoldenContext(
	const NvidiaMmioOps &mmio,
	const Ga10bNetlistRegions &netFull,
	bool preNonCtxDone) {
	logGrFalconDiag("pre_fecs");
	const bool wantGfxp = nvprobe_gfxp_enabled();
	uint32_t goldenSize = 0U, zcullSize = 0U, preemptSize = 0U, mb0 = 0U;
	int frc = gState.hal->startFecsAndDiscoverGrCtxSize(
		mmio, netFull, &goldenSize, &zcullSize, &mb0, preNonCtxDone,
		wantGfxp ? &preemptSize : nullptr);
	NVLOG("NvidiaGpu: FECS start rc=%d golden=%u zcull=%u preempt=%u gfxp=%d mb0=0x%08x\n",
	      frc, goldenSize, zcullSize, preemptSize, wantGfxp ? 1 : 0, mb0);
	if (frc != NNV_OK || goldenSize == 0U) {
		logGrFalconDiag("fecs_start_fail");
		logPriErrorState("fecs_start_fail");
		return false;
	}

	NvidiaMemoryManager &mem = gState.core.memory();
	uint32_t grCtxAligned = (goldenSize + 4095U) & ~4095U;
	uint32_t circBo = 0U, ppBo = 0U, attrBo = 0U, rtvBo = 0U, privBo = 0U;
	uint32_t raminBo = 0U, hdrBo = 0U, patchBo = 0U, grBo = 0U;
	uint64_t circVa = 0ULL, ppVa = 0ULL, attrVa = 0ULL, rtvVa = 0ULL, privVa = 0ULL;
	uint64_t hdrVa = 0ULL, patchVa = 0ULL, grVa = 0ULL;

	constexpr uint32_t kCtrlFlags = NNV_MEM_FLAG_COHERENT | NNV_MEM_FLAG_VOLATILE;
	if (mem.allocBo(GA10B_GR_BUNDLE_CB_SIZE, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &circBo, nullptr, nullptr) != NNV_OK ||
	    mem.allocBo(GA10B_GR_PAGEPOOL_CB_SIZE, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &ppBo, nullptr, nullptr) != NNV_OK ||
	    mem.allocBo(GA10B_GR_ATTRIB_CB_SIZE, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &attrBo, nullptr, nullptr) != NNV_OK ||
	    mem.allocBo(GA10B_GR_RTV_CB_SIZE, kCtrlFlags, NNV_PAGE_SIZE_4K, &rtvBo, nullptr, nullptr) != NNV_OK ||
	    mem.allocBo(GA10B_GR_PRIV_ACCESS_MAP_SIZE, kCtrlFlags, NNV_PAGE_SIZE_4K, &privBo, nullptr, nullptr) != NNV_OK ||
	    mem.allocBo(NNV_RAMIN_SIZE_B, kCtrlFlags, NNV_PAGE_SIZE_4K, &raminBo, nullptr, nullptr) != NNV_OK ||
	    mem.allocBo(4096U, kCtrlFlags, NNV_PAGE_SIZE_4K, &hdrBo, nullptr, nullptr) != NNV_OK ||
	    mem.allocBo(4096U, kCtrlFlags, NNV_PAGE_SIZE_4K, &patchBo, nullptr, nullptr) != NNV_OK ||
	    mem.allocBo(grCtxAligned, kCtrlFlags, NNV_PAGE_SIZE_4K, &grBo, nullptr, nullptr) != NNV_OK) {
		NVINFO("NvidiaGpu: GR0 golden ctx BO alloc failed\n");
		return false;
	}

	if (mem.mapBo(circBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &circVa, nullptr) != NNV_OK ||
	    mem.mapBo(ppBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &ppVa, nullptr) != NNV_OK ||
	    mem.mapBo(attrBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &attrVa, nullptr) != NNV_OK ||
	    mem.mapBo(rtvBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlFlags, &rtvVa, nullptr) != NNV_OK ||
	    mem.mapBo(privBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlFlags, &privVa, nullptr) != NNV_OK ||
	    mem.mapBo(hdrBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlFlags, &hdrVa, nullptr) != NNV_OK ||
	    mem.mapBo(patchBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlFlags, &patchVa, nullptr) != NNV_OK ||
	    mem.mapBo(grBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlFlags, &grVa, nullptr) != NNV_OK) {
		NVINFO("NvidiaGpu: GR0 golden ctx GMMU map failed\n");
		return false;
	}

	const NvidiaBoRecord *privRec = mem.findBo(privBo);
	const NvidiaBoRecord *raminRec = mem.findBo(raminBo);
	const NvidiaBoRecord *hdrRec = mem.findBo(hdrBo);
	const NvidiaBoRecord *grRec = mem.findBo(grBo);
	HalGa10b::buildPrivAccessMap(static_cast<uint32_t *>(privRec->cpuVirt), GA10B_GR_PRIV_ACCESS_MAP_SIZE);
	HalGa10b::initGrCtxHeader(static_cast<uint32_t *>(hdrRec->cpuVirt), grVa, patchVa, privVa);
	HalGa10b::initMainGrCtxHeaderPreSave(static_cast<uint32_t *>(grRec->cpuVirt));
	auto *raminW = static_cast<uint32_t *>(raminRec->cpuVirt);
	gState.core.gmmu().encodeRaminPdb(raminW);
	raminW[131U] = 0xCAFECA11U;
	HalGa10b::setRaminGrPtr(raminW, hdrVa);
	if (gState.bar2Ready) {
		HalGa10b::setRaminEngMethodBuffer(raminW, GA10B_BAR2_ENG_METHOD_VA_BASE);
	}
	cleanInvCacheRange(privRec->cpuVirt, GA10B_GR_PRIV_ACCESS_MAP_SIZE);
	cleanInvCacheRange(hdrRec->cpuVirt, 4096U);
	cleanInvCacheRange(raminRec->cpuVirt, NNV_RAMIN_SIZE_B);
	cleanInvCacheRange(grRec->cpuVirt, grCtxAligned);
	__asm__ volatile("dsb sy" ::: "memory");
	(void)gState.hal->invalidateMmuTlb(mmio, gState.core.gmmu().rootPdbPhys());

	Ga10bGrGlobalCtx gctx{};
	gctx.circularVa = circVa;
	gctx.circularSize = GA10B_GR_BUNDLE_CB_SIZE;
	gctx.pagepoolVa = ppVa;
	gctx.pagepoolSize = GA10B_GR_PAGEPOOL_CB_SIZE;
	gctx.attribVa = attrVa;
	gctx.attribSize = GA10B_GR_ATTRIB_CB_SIZE;
	gctx.rtvVa = rtvVa;
	gctx.rtvSize = GA10B_GR_RTV_CB_SIZE;
	gctx.privAccessMapVa = privVa;
	gctx.goldenRaminPhys = raminRec->physAddr;
	gctx.goldenCtxHeaderVa = hdrVa;
	gctx.goldenGrCtxVa = grVa;
	gctx.goldenGrCtxBytes = grCtxAligned;

	uint32_t saveMb0 = 0U;
	int grc = gState.hal->buildAndSaveGoldenGrCtx(mmio, netFull, gctx, &saveMb0);
	NVLOG("NvidiaGpu: GR0 golden ctx rc=%d size=%u mb0=0x%08x\n", grc, goldenSize, saveMb0);
	if (grc != NNV_OK) {
		logGrFalconDiag("golden_save_fail");
		logPriErrorState("golden_save_fail");
		return false;
	}
	(void)gState.hal->flushL2(mmio, false);
	cleanInvCacheRange(grRec->cpuVirt, grCtxAligned);
	HalGa10b::initMainGrCtxHeaderPreSave(static_cast<uint32_t *>(grRec->cpuVirt));
	cleanInvCacheRange(grRec->cpuVirt, 0x300U);
	const auto *gw = static_cast<const uint32_t *>(grRec->cpuVirt);
	uint32_t totalW = goldenSize / 4U, halfW = totalW / 2U, nzLo = 0U, nzHi = 0U;
	for (uint32_t i = 0U; i < halfW; ++i) { if (gw[i] != 0U) ++nzLo; }
	for (uint32_t i = halfW; i < totalW; ++i) { if (gw[i] != 0U) ++nzHi; }
	NVLOG("NvidiaGpu: GR0 golden ctx cache-synced (words=%u nz_lo=%u nz_hi=%u)\n", totalW, nzLo, nzHi);
	NVLOG("NvidiaGpu: GR0 golden hdr magic=(0x%08x,0x%08x) gpcs=%u zcull=%u layout=0x%x rstr2d=(0x%x,0x%x) pd_tpc=0x%x cwd_fs=0x%x gpc_ltcs=0x%x\n",
	      gw[0xfcU / 4U], gw[0x1fcU / 4U], gw[0x08U / 4U], gw[0x1cU / 4U], gw[0xe4U / 4U],
	      mmioRead32(&gState, 0U, GA10B_GR_RSTR2D_MAP_TABLE_CFG),
	      mmioRead32(&gState, 0U, GA10B_GR_RSTR2D_GPC_MAP(0U)),
	      mmioRead32(&gState, 0U, GA10B_GR_PD_NUM_TPC_PER_GPC(0U)),
	      mmioRead32(&gState, 0U, GA10B_GR_CWD_FS),
	      mmioRead32(&gState, 0U, GA10B_GR_GPCS_MMU_NUM_ACTIVE_LTCS));

	gState.grGoldenReady = true;
	gState.goldenGrCtxBytes = goldenSize;
	gState.privAccessMapVa = privVa;
	gState.goldenGrCtxCpu = grRec->cpuVirt;
	const bool enableGfxp = wantGfxp && preemptSize > 0U;
	if (wantGfxp && !enableGfxp) {
		NVINFO("NvidiaGpu: nvgpu-gfxp=1 requested but FECS preempt size is 0; staying on WFI\n");
	}
	NVINFO("NvidiaGpu: GR0 GFXP=%s (preempt_size=%u)\n", enableGfxp ? "enabled" : "disabled", preemptSize);
	gState.core.channels().setGrGoldenContext(grRec->cpuVirt, goldenSize, privVa, preemptSize, enableGfxp);
	return true;
}

static void runSelfTest(
	const NvidiaMmioOps &mmio,
	const NvidiaRunlistTarget &grTarget,
	const NvidiaRunlistTarget &ceTarget) {
	NvidiaMemoryManager &mem = gState.core.memory();
	NvidiaChannelManager &chm = gState.core.channels();

	constexpr uint32_t kCtrlFlags = NNV_MEM_FLAG_COHERENT | NNV_MEM_FLAG_VOLATILE;
	// Stage 1: LCE2 NVC7B5 DMA copy + 64-bit semaphore via dynamic channel routing.
	if (ceTarget.configured) {
		NVLOG("NvidiaGpu: self-test stage1 LCE rlId=%u rleng=%u intr=%u rlPri=0x%06x chram=0x%06x\n",
		      ceTarget.runlistId, ceTarget.rlengId, ceTarget.intrId, ceTarget.rlPriBase, ceTarget.chramBase);
		uint32_t srcBo = 0U, dstBo = 0U, semBo = 0U, pbBo = 0U;
		uint64_t srcVa = 0ULL, dstVa = 0ULL, semVa = 0ULL, pbVa = 0ULL;
		uint32_t chHandle = 0U, hwChid = 0U;

		if (mem.allocBo(kSelfTestLenBytes, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &srcBo, nullptr, nullptr) == NNV_OK &&
		    mem.allocBo(kSelfTestLenBytes, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &dstBo, nullptr, nullptr) == NNV_OK &&
		    mem.allocBo(4096U, kCtrlFlags, NNV_PAGE_SIZE_4K, &semBo, nullptr, nullptr) == NNV_OK &&
		    mem.allocBo(4096U, kCtrlFlags, NNV_PAGE_SIZE_4K, &pbBo, nullptr, nullptr) == NNV_OK &&
		    mem.mapBo(srcBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &srcVa, nullptr) == NNV_OK &&
		    mem.mapBo(dstBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &dstVa, nullptr) == NNV_OK &&
		    mem.mapBo(semBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlFlags, &semVa, nullptr) == NNV_OK &&
		    mem.mapBo(pbBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlFlags, &pbVa, nullptr) == NNV_OK) {
			auto *srcW = static_cast<uint32_t *>(mem.findBo(srcBo)->cpuVirt);
			auto *dstW = static_cast<uint32_t *>(mem.findBo(dstBo)->cpuVirt);
			auto *sem64 = static_cast<volatile uint64_t *>(mem.findBo(semBo)->cpuVirt);
			for (uint32_t i = 0U; i < kSelfTestLenBytes / 4U; ++i) {
				srcW[i] = kSelfTestPattern ^ i;
				dstW[i] = 0U;
			}
			*sem64 = 0ULL;
			cleanInvCacheRange(srcW, kSelfTestLenBytes);
			cleanInvCacheRange(dstW, kSelfTestLenBytes);
			cleanInvCacheRange(const_cast<const uint64_t *>(sem64), sizeof(uint64_t));
			mmioWrite32(&gState, 0U, GA10B_BUS_INTR_0, 0xFFFFFFFFU);
			if (chm.createChannel(0xC7B5U, 64U, 0U, &chHandle, &hwChid, nullptr, nullptr) == NNV_OK) {
				uint32_t pbWords = 0U;
				if (HalGa10b::buildCeCopyAndSem64Pushbuf(
					    static_cast<uint32_t *>(mem.findBo(pbBo)->cpuVirt), 1024U,
					    srcVa, dstVa, kSelfTestLenBytes, semVa, kSelfTestSemValue, &pbWords) == NNV_OK) {
					auto *pbW = static_cast<uint32_t *>(mem.findBo(pbBo)->cpuVirt);
					pbW[pbWords++] = (2U << 28U) | (1U << 16U) | (GA10B_SUBCH_COPY << 13U) | (GA10B_HOST_WFI >> 2U);
					pbW[pbWords++] = GA10B_HOST_WFI_SCOPE_ALL;
					pbW[pbWords++] = (2U << 28U) | (1U << 16U) | (GA10B_SUBCH_COPY << 13U) | (GA10B_HOST_NON_STALL_INTERRUPT >> 2U);
					pbW[pbWords++] = 0U;
					cleanInvCacheRange(mem.findBo(pbBo)->cpuVirt, pbWords * 4U);
					__asm__ volatile("dsb sy" ::: "memory");
					NativeNvidiaGpfifoEntry gpe{};
					gpe.entry0 = static_cast<uint32_t>(pbVa & 0xFFFFFFFCULL);
					gpe.entry1 = (static_cast<uint32_t>(pbVa >> 32U) & 0xFFU) | ((pbWords & 0x1FFFFFU) << 10U);
					uint32_t irqBefore = __atomic_load_n(&gState.nonStallIrqCount, __ATOMIC_RELAXED);
					uint32_t gpPut = 0U;
					int src = chm.submitGpfifo(chHandle, &gpe, 1U, kSelfTestSemValue, &gpPut);
					uint64_t gotSem = 0ULL;
					int irqWaitRc = NNV_ERR_UNSUPPORTED;
					if (src == NNV_OK) {
						irqWaitRc = nvgpu_wait_sem_kernel(
							const_cast<const uint64_t *>(sem64),
							kSelfTestSemValue,
							2000ULL * 1000000ULL);
						if (irqWaitRc == NNV_OK) {
							cleanInvCacheRange(const_cast<const uint64_t *>(sem64), sizeof(uint64_t));
							gotSem = *sem64;
						} else if (irqWaitRc == NNV_ERR_UNSUPPORTED) {
							for (uint32_t ms = 0U; ms < 2000U; ++ms) {
								cleanInvCacheRange(const_cast<const uint64_t *>(sem64), sizeof(uint64_t));
								gotSem = *sem64;
								if (gotSem == kSelfTestSemValue) break;
								IOSleep(1);
							}
						} else {
							cleanInvCacheRange(const_cast<const uint64_t *>(sem64), sizeof(uint64_t));
							gotSem = *sem64;
						}
					}
					uint32_t irqAfter = __atomic_load_n(&gState.nonStallIrqCount, __ATOMIC_RELAXED);
					if (gotSem == kSelfTestSemValue) {
						(void)gState.hal->flushL2(mmio, false);
						cleanInvCacheRange(dstW, kSelfTestLenBytes);
					}
					bool payloadOk = true;
					for (uint32_t i = 0U; i < kSelfTestLenBytes / 4U; ++i) {
						if (dstW[i] != srcW[i]) {
							payloadOk = false;
							break;
						}
					}
					if (src == NNV_OK && gotSem == kSelfTestSemValue && payloadOk) {
						NVINFO("NvidiaGpu: GA10B bare-metal self-test stage1 PASS (copy=%uB sem64=0x%016llx nonstall_irq=%u irqwait=%d)\n",
						       kSelfTestLenBytes, static_cast<unsigned long long>(gotSem),
						       irqAfter - irqBefore, irqWaitRc);
					} else {
						NVINFO("NvidiaGpu: GA10B bare-metal self-test stage1 FAIL (src=%d sem64=0x%016llx payload=%d rl=0x%08x bad_tsg=0x%x bus=0x%08x)\n",
						      src, static_cast<unsigned long long>(gotSem), payloadOk ? 1 : 0,
						      mmioRead32(&gState, 0U, ceTarget.rlPriBase + GA10B_RUNLIST_INTR_0),
						      mmioRead32(&gState, 0U, ceTarget.rlPriBase + 0x174U),
						      mmioRead32(&gState, 0U, GA10B_BUS_INTR_0));
						logRunlistAndPbdmaDiag("stage1", ceTarget.rlPriBase, ceTarget.chramBase, ceTarget.rlengId, hwChid);
						logPriErrorState("stage1_fail");
					}
				}
				(void)chm.destroyChannel(chHandle);
			}
		} else {
			NVINFO("NvidiaGpu: self-test stage1 FAIL (BO/GMMU)\n");
		}
		if (pbVa) (void)mem.unmapBo(pbVa, 0ULL);
		if (semVa) (void)mem.unmapBo(semVa, 0ULL);
		if (dstVa) (void)mem.unmapBo(dstVa, 0ULL);
		if (srcVa) (void)mem.unmapBo(srcVa, 0ULL);
		if (pbBo) (void)mem.freeBo(pbBo);
		if (semBo) (void)mem.freeBo(semBo);
		if (dstBo) (void)mem.freeBo(dstBo);
		if (srcBo) (void)mem.freeBo(srcBo);
	}

	// Stage 2: GR0 NVC797 SET_OBJECT + SET_REPORT_SEMAPHORE 64-bit release.
	if (!grTarget.configured || !gState.grGoldenReady) {
		NVLOG("NvidiaGpu: self-test stage2 SKIP (gr_cfg=%d golden=%d)\n",
		      grTarget.configured ? 1 : 0, gState.grGoldenReady ? 1 : 0);
		return;
	}
	NVLOG("NvidiaGpu: self-test stage2 GR0 rlId=%u rleng=%u intr=%u rlPri=0x%06x chram=0x%06x\n",
	      grTarget.runlistId, grTarget.rlengId, grTarget.intrId, grTarget.rlPriBase, grTarget.chramBase);
	uint32_t sem2Bo = 0U, pb2Bo = 0U;
	uint64_t sem2Va = 0ULL, pb2Va = 0ULL;
	uint32_t ch2Handle = 0U, hwChid2 = 0U;
	if (mem.allocBo(4096U, kCtrlFlags, NNV_PAGE_SIZE_4K, &sem2Bo, nullptr, nullptr) != NNV_OK ||
	    mem.allocBo(4096U, kCtrlFlags, NNV_PAGE_SIZE_4K, &pb2Bo, nullptr, nullptr) != NNV_OK ||
	    mem.mapBo(sem2Bo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlFlags, &sem2Va, nullptr) != NNV_OK ||
	    mem.mapBo(pb2Bo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlFlags, &pb2Va, nullptr) != NNV_OK) {
		NVINFO("NvidiaGpu: self-test stage2 FAIL (BO/GMMU)\n");
		if (pb2Va) (void)mem.unmapBo(pb2Va, 0ULL);
		if (sem2Va) (void)mem.unmapBo(sem2Va, 0ULL);
		if (pb2Bo) (void)mem.freeBo(pb2Bo);
		if (sem2Bo) (void)mem.freeBo(sem2Bo);
		return;
	}
	auto *sem2 = static_cast<volatile uint64_t *>(mem.findBo(sem2Bo)->cpuVirt);
	*sem2 = 0ULL;
	cleanInvCacheRange(const_cast<const uint64_t *>(sem2), sizeof(uint64_t));
	mmioWrite32(&gState, 0U, GA10B_BUS_INTR_0, 0xFFFFFFFFU);
	int c2rc = chm.createChannel(0xC797U, 64U, 0U, &ch2Handle, &hwChid2, nullptr, nullptr);
	if (c2rc != NNV_OK) {
		NVINFO("NvidiaGpu: self-test stage2 FAIL (createChannel %d)\n", c2rc);
		(void)mem.unmapBo(pb2Va, 0ULL);
		(void)mem.unmapBo(sem2Va, 0ULL);
		(void)mem.freeBo(pb2Bo);
		(void)mem.freeBo(sem2Bo);
		return;
	}
	uint32_t pb2Words = 0U;
	if (HalGa10b::build3dSem64Pushbuf(
		    static_cast<uint32_t *>(mem.findBo(pb2Bo)->cpuVirt), 1024U,
		    sem2Va, kSelfTest3dSemValue, &pb2Words) != NNV_OK) {
		NVINFO("NvidiaGpu: self-test stage2 FAIL (pushbuf encode)\n");
		(void)chm.destroyChannel(ch2Handle);
		(void)mem.unmapBo(pb2Va, 0ULL);
		(void)mem.unmapBo(sem2Va, 0ULL);
		(void)mem.freeBo(pb2Bo);
		(void)mem.freeBo(sem2Bo);
		return;
	}
	auto *pb2W = static_cast<uint32_t *>(mem.findBo(pb2Bo)->cpuVirt);
	pb2W[pb2Words++] = (2U << 28U) | (1U << 16U) | (GA10B_HOST_WFI >> 2U);
	pb2W[pb2Words++] = GA10B_HOST_WFI_SCOPE_ALL;
	pb2W[pb2Words++] = (2U << 28U) | (1U << 16U) | (GA10B_HOST_NON_STALL_INTERRUPT >> 2U);
	pb2W[pb2Words++] = 0U;
	cleanInvCacheRange(mem.findBo(pb2Bo)->cpuVirt, pb2Words * 4U);
	__asm__ volatile("dsb sy" ::: "memory");
	NativeNvidiaGpfifoEntry gpe2{};
	gpe2.entry0 = static_cast<uint32_t>(pb2Va & 0xFFFFFFFCULL);
	gpe2.entry1 = (static_cast<uint32_t>(pb2Va >> 32U) & 0xFFU) | ((pb2Words & 0x1FFFFFU) << 10U);
	uint32_t grIsrBefore = __atomic_load_n(&gState.grIntrClearedIsr, __ATOMIC_RELAXED);
	uint32_t grNonStallBefore = __atomic_load_n(&gState.nonStallIrqCount, __ATOMIC_RELAXED);
	uint32_t grIntrClearedPoll = 0U;
	uint32_t gpPut2 = 0U;
	int s2rc = chm.submitGpfifo(ch2Handle, &gpe2, 1U, kSelfTest3dSemValue, &gpPut2);
	uint64_t gotSem2 = 0ULL;
	int irqWait2Rc = NNV_ERR_UNSUPPORTED;
	if (s2rc == NNV_OK) {
		irqWait2Rc = nvgpu_wait_sem_kernel(
			const_cast<const uint64_t *>(sem2),
			kSelfTest3dSemValue,
			2000ULL * 1000000ULL);
		if (irqWait2Rc == NNV_OK) {
			cleanInvCacheRange(const_cast<const uint64_t *>(sem2), sizeof(uint64_t));
			gotSem2 = *sem2;
		} else if (irqWait2Rc == NNV_ERR_UNSUPPORTED) {
			for (uint32_t ms = 0U; ms < 2000U; ++ms) {
				uint32_t grIntr = mmioRead32(&gState, 0U, GA10B_GR_INTR) & 0x00010003U;
				if (grIntr != 0U) {
					mmioWrite32(&gState, 0U, GA10B_GR_INTR, grIntr);
					mmioWrite32(&gState, 0U, GA10B_GR_INTR_RETRIGGER, 1U);
					++grIntrClearedPoll;
				}
				cleanInvCacheRange(const_cast<const uint64_t *>(sem2), sizeof(uint64_t));
				gotSem2 = *sem2;
				if (gotSem2 == kSelfTest3dSemValue) break;
				IOSleep(1);
			}
		} else {
			cleanInvCacheRange(const_cast<const uint64_t *>(sem2), sizeof(uint64_t));
			gotSem2 = *sem2;
		}
	}
	uint32_t grIsrAfter = __atomic_load_n(&gState.grIntrClearedIsr, __ATOMIC_RELAXED);
	uint32_t grNonStallAfter = __atomic_load_n(&gState.nonStallIrqCount, __ATOMIC_RELAXED);
	bool stage2Ok = (s2rc == NNV_OK && gotSem2 == kSelfTest3dSemValue);
	if (stage2Ok) {
		NVINFO("NvidiaGpu: GA10B bare-metal self-test stage2 GR0 PASS (class=0xc797 sem64=0x%016llx nonstall_irq=%u irqwait=%d gr_intr_isr=%u gr_intr_poll=%u)\n",
		       static_cast<unsigned long long>(gotSem2),
		       grNonStallAfter - grNonStallBefore, irqWait2Rc,
		       grIsrAfter - grIsrBefore, grIntrClearedPoll);

		// Stage 2B: GR0 3D CROP pixel-write check on pitch-linear 64x64 BGRA8 BO (PTE_VOL=0).
		uint32_t rt2bBo = 0U, pb2bBo = 0U;
		uint64_t rt2bVa = 0ULL, pb2bVa = 0ULL;
		if (mem.allocBo(16384U, NNV_MEM_FLAG_COHERENT, NNV_PAGE_SIZE_4K, &rt2bBo, nullptr, nullptr) == NNV_OK &&
		    mem.allocBo(4096U, kCtrlFlags, NNV_PAGE_SIZE_4K, &pb2bBo, nullptr, nullptr) == NNV_OK &&
		    mem.mapBo(rt2bBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, NNV_MEM_FLAG_COHERENT, &rt2bVa, nullptr) == NNV_OK &&
		    mem.mapBo(pb2bBo, NNV_PAGE_SIZE_4K, 0ULL, 0ULL, 0ULL, kCtrlFlags, &pb2bVa, nullptr) == NNV_OK) {
			(void)gState.hal->invalidateMmuTlb(mmio, gState.core.gmmu().rootPdbPhys());
			void *rtCpu = mem.findBo(rt2bBo)->cpuVirt;
			auto *rtW = static_cast<uint32_t *>(rtCpu);
			memset(rtCpu, 0, 16384U);
			cleanInvCacheRange(rtCpu, 16384U);
			const uint32_t clearBits[4] = {0x3e800000U, 0x3f000000U, 0x3f400000U, 0x3f800000U};
			const uint64_t sem2bVal = kSelfTest3dSemValue + 1ULL;
			uint32_t pb2bWords = 0U;
			if (HalGa10b::build3dClearAndSem64Pushbuf(
				    static_cast<uint32_t *>(mem.findBo(pb2bBo)->cpuVirt), 1024U,
				    rt2bVa, 256U, 64U, 64U, clearBits, sem2Va, sem2bVal, &pb2bWords) == NNV_OK) {
				cleanInvCacheRange(mem.findBo(pb2bBo)->cpuVirt, pb2bWords * 4U);
				__asm__ volatile("dsb sy" ::: "memory");
				NativeNvidiaGpfifoEntry gpe2b{};
				gpe2b.entry0 = static_cast<uint32_t>(pb2bVa & 0xFFFFFFFCULL);
				gpe2b.entry1 = (static_cast<uint32_t>(pb2bVa >> 32U) & 0xFFU) | ((pb2bWords & 0x1FFFFFU) << 10U);
				uint32_t gpPut2b = 0U;
				int s2brc = chm.submitGpfifo(ch2Handle, &gpe2b, 1U, sem2bVal, &gpPut2b);
				uint64_t gotSem2b = 0ULL;
				if (s2brc == NNV_OK) {
					for (uint32_t ms = 0U; ms < 1000U; ++ms) {
						uint32_t grIntrRaw = mmioRead32(&gState, 0U, GA10B_GR_INTR);
						if ((grIntrRaw & ~0x00010003U) != 0U) {
							break;
						}
						uint32_t grIntr = grIntrRaw & 0x00010003U;
						if (grIntr != 0U) {
							mmioWrite32(&gState, 0U, GA10B_GR_INTR, grIntr);
							mmioWrite32(&gState, 0U, GA10B_GR_INTR_RETRIGGER, 1U);
						}
						cleanInvCacheRange(const_cast<const uint64_t *>(sem2), sizeof(uint64_t));
						gotSem2b = *sem2;
						if (gotSem2b == sem2bVal) break;
						IOSleep(1);
					}
				}
				if (gotSem2b == sem2bVal) {
					(void)gState.hal->flushL2(mmio, false);
					cleanInvCacheRange(rtCpu, 16384U);
					uint32_t p0 = rtW[0];
					uint32_t pN = rtW[4095];
					uint32_t cbcMax = mmioRead32(&gState, 0U, GA10B_FB_MMU_CBC_MAX);
					if (p0 != 0U && pN == p0) {
						NVLOG("NvidiaGpu: GA10B bare-metal self-test stage2b GR0 CROP PASS (pixel0=0x%08x pixelN=0x%08x cbc_max=0x%08x)\n",
						      p0, pN, cbcMax);
					} else {
						NVINFO("NvidiaGpu: GA10B bare-metal self-test stage2b GR0 CROP FAIL (pixel0=0x%08x pixelN=0x%08x cbc_max=0x%08x ltc_mgmt2=0x%08x)\n",
						      p0, pN, cbcMax, mmioRead32(&gState, 0U, GA10B_LTC_TSTG_SET_MGMT_2));
					}
				} else {
					NVINFO("NvidiaGpu: GA10B bare-metal self-test stage2b GR0 CROP FAIL (src=%d sem64=0x%016llx gr_st=0x%08x intr=0x%08x exc=0x%08x trap=(0x%08x:0x%08x) crop_st1=0x%08x zrop_st=0x%08x cbc_max=0x%08x ltc_mgmt2=0x%08x tex_rm=(0x%08x,0x%08x))\n",
					      s2brc, static_cast<unsigned long long>(gotSem2b),
					      mmioRead32(&gState, 0U, 0x00400700U),
					      mmioRead32(&gState, 0U, GA10B_GR_INTR),
					      mmioRead32(&gState, 0U, 0x00400108U),
					      mmioRead32(&gState, 0U, 0x00400704U),
					      mmioRead32(&gState, 0U, 0x00400708U),
					      mmioRead32(&gState, 0U, 0x0041bca0U),
					      mmioRead32(&gState, 0U, 0x0041bc20U),
					      mmioRead32(&gState, 0U, GA10B_FB_MMU_CBC_MAX),
					      mmioRead32(&gState, 0U, GA10B_LTC_TSTG_SET_MGMT_2),
					      mmioRead32(&gState, 0U, GA10B_GR_GPCS_TPCS_TEX_RM_CB_0),
					      mmioRead32(&gState, 0U, GA10B_GR_GPCS_TPCS_TEX_RM_CB_1));
					NVLOG("NvidiaGpu: stage2b_diag act=(0x%08x,0x%08x,0x%08x) gpc_act=(0x%08x,0x%08x) gpccs_exc=(0x%08x,0x%08x) gpc_crop=(0x%08x,0x%08x) gpc_crop1=(0x%08x,0x%08x)\n",
					      mmioRead32(&gState, 0U, 0x00400380U),
					      mmioRead32(&gState, 0U, 0x00400384U),
					      mmioRead32(&gState, 0U, 0x00400390U),
					      mmioRead32(&gState, 0U, 0x00502c80U),
					      mmioRead32(&gState, 0U, 0x0050ac80U),
					      mmioRead32(&gState, 0U, 0x00502c90U),
					      mmioRead32(&gState, 0U, 0x0050ac90U),
					      mmioRead32(&gState, 0U, 0x005038a0U),
					      mmioRead32(&gState, 0U, 0x0050b8a0U),
					      mmioRead32(&gState, 0U, 0x00503aa0U),
					      mmioRead32(&gState, 0U, 0x0050baa0U));
					logRunlistAndPbdmaDiag("stage2b", grTarget.rlPriBase, grTarget.chramBase, grTarget.rlengId, hwChid2);
					logPriErrorState("stage2b_fail");
				}
			}
			(void)mem.unmapBo(pb2bVa, 0ULL);
			(void)mem.unmapBo(rt2bVa, 0ULL);
			(void)mem.freeBo(pb2bBo);
			(void)mem.freeBo(rt2bBo);
		} else {
			NVINFO("NvidiaGpu: self-test stage2b FAIL (BO/GMMU)\n");
			if (pb2bVa) (void)mem.unmapBo(pb2bVa, 0ULL);
			if (rt2bVa) (void)mem.unmapBo(rt2bVa, 0ULL);
			if (pb2bBo) (void)mem.freeBo(pb2bBo);
			if (rt2bBo) (void)mem.freeBo(rt2bBo);
		}
	} else {
		const NvidiaChannelSlot *ch2 = chm.findChannel(ch2Handle);
		auto *u2 = (ch2 && mem.findBo(ch2->userdBo)) ? static_cast<volatile uint32_t *>(mem.findBo(ch2->userdBo)->cpuVirt) : nullptr;
		NVINFO("NvidiaGpu: GA10B bare-metal self-test stage2 GR0 FAIL (src=%d sem64=0x%016llx rl=0x%08x bad_tsg=0x%x bus=0x%08x gp_get=%u gp_put=%u fault_put=%u gr_intr_isr=%u gr_intr_poll=%u)\n",
		      s2rc, static_cast<unsigned long long>(gotSem2),
		      mmioRead32(&gState, 0U, grTarget.rlPriBase + GA10B_RUNLIST_INTR_0),
		      mmioRead32(&gState, 0U, grTarget.rlPriBase + 0x174U),
		      mmioRead32(&gState, 0U, GA10B_BUS_INTR_0),
		      u2 ? u2[34U] : 0U, u2 ? u2[35U] : 0U,
		      mmioRead32(&gState, 0U, GA10B_FB_MMU_FAULT_BUF_PUT(0U)) & 0xFFFFFU,
		      grIsrAfter - grIsrBefore, grIntrClearedPoll);
		logRunlistAndPbdmaDiag("stage2", grTarget.rlPriBase, grTarget.chramBase, grTarget.rlengId, hwChid2);
		logGrFalconDiag("stage2_fail");
		logPriErrorState("stage2_fail");
	}
	(void)chm.destroyChannel(ch2Handle);
	(void)mem.unmapBo(pb2Va, 0ULL);
	(void)mem.unmapBo(sem2Va, 0ULL);
	(void)mem.freeBo(pb2Bo);
	(void)mem.freeBo(sem2Bo);
}

static void onUserSubmitTimeout(void *ctx, uint32_t clientId) {
	auto *st = static_cast<Ga10bXnuState *>(ctx);
	if (!st || !st->bar0) {
		return;
	}
	NVINFO("NvidiaGpu: usr_to[cid=%u] gr_st=0x%08x intr=0x%08x last_intr=0x%08x exc=0x%08x last_exc=0x%08x cls_err=0x%08x trap=(0x%08x:0x%08x) last_trap=(0x%08x:0x%08x)\n",
	      clientId,
	      mmioRead32(st, 0U, 0x00400700U),
	      mmioRead32(st, 0U, GA10B_GR_INTR),
	      st->lastGrErrIntr,
	      mmioRead32(st, 0U, 0x00400108U),
	      st->lastGrExc,
	      mmioRead32(st, 0U, 0x00400110U),
	      mmioRead32(st, 0U, 0x00400704U),
	      mmioRead32(st, 0U, 0x00400708U),
	      st->lastGrTrapAddr,
	      st->lastGrTrapData);
	NVINFO("NvidiaGpu: usr_to[cid=%u] fe_esr=0x%08x mme_esr=0x%08x sked_esr=0x%08x sm_esr=0x%08x last_sm_esr=0x%08x fecs_ctx=0x%08x gpccs0_exc=0x%08x stall_irq=%u gr_isr=%u nonstall_irq=%u\n",
	      clientId,
	      mmioRead32(st, 0U, 0x00404000U),
	      mmioRead32(st, 0U, 0x00404490U),
	      mmioRead32(st, 0U, 0x00407020U),
	      mmioRead32(st, 0U, 0x00419e48U),
	      st->lastSmWarpEsr,
	      mmioRead32(st, 0U, GA10B_GR_FECS_CURRENT_CTX),
	      mmioRead32(st, 0U, GA10B_GR_GPC0_GPCCS_GPC_EXCEPTION),
	      st->stallIrqCount,
	      st->grIntrClearedIsr,
	      st->nonStallIrqCount);
	NVINFO("NvidiaGpu: usr_to[cid=%u] act=(0x%08x,0x%08x,0x%08x) gpc0_act=0x%08x gpc1_act=0x%08x gpccs1_exc=0x%08x fe_idle=0x%08x sked_act=0x%08x ds_mpipe=0x%08x crop_st1=0x%08x zrop_st=0x%08x cbc_max=0x%08x ltc_mgmt2=0x%08x tex_rm=(0x%08x,0x%08x)\n",
	      clientId,
	      mmioRead32(st, 0U, 0x00400380U),
	      mmioRead32(st, 0U, 0x00400384U),
	      mmioRead32(st, 0U, 0x00400390U),
	      mmioRead32(st, 0U, 0x00502c80U),
	      mmioRead32(st, 0U, 0x0050ac80U),
	      mmioRead32(st, 0U, 0x0050ac90U),
	      mmioRead32(st, 0U, 0x00404194U),
	      mmioRead32(st, 0U, 0x00407054U),
	      mmioRead32(st, 0U, 0x00405858U),
	      mmioRead32(st, 0U, 0x0041bca0U),
	      mmioRead32(st, 0U, 0x0041bc20U),
	      mmioRead32(st, 0U, GA10B_FB_MMU_CBC_MAX),
	      mmioRead32(st, 0U, GA10B_LTC_TSTG_SET_MGMT_2),
	      mmioRead32(st, 0U, GA10B_GR_GPCS_TPCS_TEX_RM_CB_0),
	      mmioRead32(st, 0U, GA10B_GR_GPCS_TPCS_TEX_RM_CB_1));
	for (uint32_t gpc = 0U; gpc < 2U; ++gpc) {
		uint32_t gpcOff = gpc * 0x8000U;
		for (uint32_t tpc = 0U; tpc < 4U; ++tpc) {
			uint32_t tpcOff = tpc * 0x800U;
			uint32_t tpcAct = mmioRead32(st, 0U, 0x00504500U + gpcOff + tpcOff);
			uint32_t tpcExc = mmioRead32(st, 0U, 0x00504508U + gpcOff + tpcOff);
			uint32_t peEsr  = mmioRead32(st, 0U, 0x00504084U + gpcOff + tpcOff);
			uint32_t mpcEsr = mmioRead32(st, 0U, 0x00504430U + gpcOff + tpcOff);
			uint32_t mpcInf = mmioRead32(st, 0U, 0x00504434U + gpcOff + tpcOff);
			if ((gpc == 0U && tpc == 0U) || tpcExc != 0U || peEsr != 0U || mpcEsr != 0U) {
				NVINFO("NvidiaGpu: usr_to tpc[%u,%u] exc=0x%08x pe_esr=0x%08x mpc_esr=0x%08x mpc_inf=0x%08x act=0x%08x\n",
				      gpc, tpc, tpcExc, peEsr, mpcEsr, mpcInf, tpcAct);
			}
			for (uint32_t sm = 0U; sm < 2U; ++sm) {
				uint32_t smOff = sm * 0x80U;
				uint32_t warpEsr = mmioRead32(st, 0U, 0x00504730U + gpcOff + tpcOff + smOff);
				uint32_t globEsr = mmioRead32(st, 0U, 0x00504734U + gpcOff + tpcOff + smOff);
				uint32_t warpPc  = mmioRead32(st, 0U, 0x00504738U + gpcOff + tpcOff + smOff);
				uint32_t dbgr0   = mmioRead32(st, 0U, 0x00504700U + gpcOff + tpcOff + smOff);
				uint32_t wvalid0 = mmioRead32(st, 0U, 0x00504708U + gpcOff + tpcOff + smOff);
				uint32_t wvalid1 = mmioRead32(st, 0U, 0x0050470cU + gpcOff + tpcOff + smOff);
				if ((gpc == 0U && tpc == 0U && sm == 0U) || warpEsr != 0U || globEsr != 0U ||
				    warpPc != 0U || wvalid0 != 0U || wvalid1 != 0U || (sm == 0U && tpcAct != 0U)) {
					NVINFO("NvidiaGpu: usr_to sm[%u,%u,%u] warp_esr=0x%08x glob_esr=0x%08x pc=0x%08x dbgr0=0x%08x wv=(0x%08x,0x%08x) tpc_act=0x%08x\n",
					      gpc, tpc, sm, warpEsr, globEsr, warpPc, dbgr0, wvalid0, wvalid1, tpcAct);
				}
			}
		}
	}
	NvidiaMemoryManager &mem = st->core.memory();
	NvidiaChannelManager &chm = st->core.channels();
	for (size_t i = 0U; i < NNV_MAX_CHANNELS; ++i) {
		const NvidiaChannelSlot *ch = chm.channelAt(i);
		if (!ch) continue;
		const NvidiaBoRecord *uRec = mem.findBo(ch->userdBo);
		uint32_t get = 0U, put = 0U, gpGet = 0U, gpPut = 0U;
		if (uRec && uRec->cpuVirt) {
			cleanInvCacheRange(uRec->cpuVirt, NNV_USERD_SIZE_B);
			auto *u = static_cast<volatile uint32_t *>(uRec->cpuVirt);
			get = u[32U];
			put = u[33U];
			gpGet = u[34U];
			gpPut = u[35U];
		}
		NVINFO("NvidiaGpu: usr_to ch slot=%u h=%u hw=%u cls=0x%x owner=%u get=%u put=%u gp_get=%u gp_put=%u\n",
		      static_cast<unsigned>(i), ch->handle, ch->hwChannelId, ch->engineClass,
		      ch->ownerClientId, get, put, gpGet, gpPut);
		if (ch->runlistBound) {
			if (st->grTargetSaved.configured && ch->runlistId == st->grTargetSaved.runlistId) {
				logRunlistAndPbdmaDiag("usr_to_gr", st->grTargetSaved.rlPriBase, st->grTargetSaved.chramBase,
				                       st->grTargetSaved.rlengId, ch->hwChannelId);
			} else if (st->ceTargetSaved.configured && ch->runlistId == st->ceTargetSaved.runlistId) {
				logRunlistAndPbdmaDiag("usr_to_ce", st->ceTargetSaved.rlPriBase, st->ceTargetSaved.chramBase,
				                       st->ceTargetSaved.rlengId, ch->hwChannelId);
			}
		}
	}
	uint32_t faultPut = mmioRead32(st, 0U, GA10B_FB_MMU_FAULT_BUF_PUT(0U)) & 0xFFFFFU;
	uint32_t faultSt = mmioRead32(st, 0U, GA10B_FB_MMU_FAULT_STATUS);
	NVINFO("NvidiaGpu: usr_to mmu fault_st=0x%08x fault_put=%u addr=(0x%08x,0x%08x) inst=(0x%08x,0x%08x) info=0x%08x\n",
	      faultSt, faultPut,
	      mmioRead32(st, 0U, GA10B_FB_MMU_FAULT_ADDR_LO),
	      mmioRead32(st, 0U, GA10B_FB_MMU_FAULT_ADDR_HI),
	      mmioRead32(st, 0U, GA10B_FB_MMU_FAULT_INST_LO),
	      mmioRead32(st, 0U, GA10B_FB_MMU_FAULT_INST_HI),
	      mmioRead32(st, 0U, GA10B_FB_MMU_FAULT_INFO));
	if (faultPut > 0U && st->faultBufCpu) {
		uint32_t faultWords[8]{};
		auto *fb = static_cast<uint8_t *>(st->faultBufCpu);
		cleanInvCacheRange(fb, 64U);
		memcpy(faultWords, fb, sizeof(faultWords));
		GmmuFaultInfo fi = NvidiaGmmu::decodeFaultEntry(faultWords);
		NVINFO("NvidiaGpu: usr_to mmu_buf0 inst=0x%llx addr=0x%llx eng=%u type=%u ct=%u cli=%u acc=%u valid=%u\n",
		      static_cast<unsigned long long>(fi.instPtr),
		      static_cast<unsigned long long>(fi.faultAddr),
		      fi.engineId, fi.faultType, fi.clientType, fi.clientId, fi.accessType, fi.valid ? 1U : 0U);
	}
}

} // namespace

extern "C" int nvgpu_wait_sem_kernel_ex(
	const void *cpuVirtU64,
	uint64_t target,
	uint64_t timeoutNs,
	uint32_t clientId,
	uint32_t boHandle) {
	if (!cpuVirtU64 || (reinterpret_cast<uintptr_t>(cpuVirtU64) & 7U) != 0U) {
		return NNV_ERR_INVALID_ARG;
	}
	if (__atomic_exchange_n(&gState.nonStallStormLogPending, false, __ATOMIC_ACQ_REL)) {
		NVINFO("NvidiaGpu: nonstall IRQ storm detected (irqs=%u acks=%u), masked and falling back to poll\n",
		       __atomic_load_n(&gState.nonStallIrqCount, __ATOMIC_RELAXED),
		       __atomic_load_n(&gState.nonStallAckCount, __ATOMIC_RELAXED));
	}
	if (!nvprobe_irqwait_enabled() ||
	    !__atomic_load_n(&gState.nonStallEnabled, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&gState.nonStallStormMasked, __ATOMIC_ACQUIRE)) {
		return NNV_ERR_UNSUPPORTED;
	}

	const bool needCmo = !gState.core.memory().cpuCmoElided();
	auto readSem = [cpuVirtU64, needCmo]() -> uint64_t {
		if (needCmo) {
			cleanInvCacheRange(cpuVirtU64, sizeof(uint64_t));
		}
		return __atomic_load_n(static_cast<const volatile uint64_t *>(cpuVirtU64), __ATOMIC_ACQUIRE);
	};

	if (readSem() >= target) {
		return NNV_OK;
	}
	if (timeoutNs == 0ULL) {
		return NNV_ERR_TIMEOUT;
	}

	constexpr uint64_t kMaxTimeoutNs = 60ULL * 1000ULL * 1000ULL * 1000ULL;
	const uint64_t clampedNs = (timeoutNs > kMaxTimeoutNs) ? kMaxTimeoutNs : timeoutNs;
	uint64_t deltaAbs = 0ULL;
	nanoseconds_to_absolutetime(clampedNs, &deltaAbs);
	const uint64_t deadlineAbs = mach_absolute_time() + deltaAbs;

	// Claim a dedicated per-waiter slot so ga10bNonStallIsr wakes only completed semaphores.
	NonStallWaitSlot *slot = nullptr;
	uint32_t startIdx = (boHandle ^ (clientId * 7U)) % NNV_MAX_CHANNELS;
	for (uint32_t off = 0U; off < NNV_MAX_CHANNELS; ++off) {
		NonStallWaitSlot &cand = gState.waitSlots[(startIdx + off) % NNV_MAX_CHANNELS];
		uint32_t expected = 0U;
		if (__atomic_compare_exchange_n(&cand.claimed, &expected, 1U, false,
		                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			cand.clientId = clientId;
			cand.boHandle = boHandle;
			cand.semCpu   = static_cast<const volatile uint64_t *>(cpuVirtU64);
			cand.target   = target;
			__atomic_store_n(&cand.active, 1U, __ATOMIC_RELEASE);
			slot = &cand;
			break;
		}
	}
	if (!slot) {
		__atomic_fetch_add(&gState.nonStallOverflowWaiters, 1U, __ATOMIC_ACQ_REL);
	}

	volatile uint32_t *genPtr = slot ? &slot->gen : &gState.nonStallGen;
	event_t waitEvt = reinterpret_cast<event_t>(slot ? &slot->event : &gState.nonStallEvent);
	int rc = NNV_ERR_TIMEOUT;

	for (;;) {
		const uint32_t genBefore = __atomic_load_n(genPtr, __ATOMIC_ACQUIRE);
		if (readSem() >= target) {
			rc = NNV_OK;
			break;
		}
		if (!__atomic_load_n(&gState.nonStallEnabled, __ATOMIC_ACQUIRE) ||
		    __atomic_load_n(&gState.nonStallStormMasked, __ATOMIC_ACQUIRE)) {
			rc = NNV_ERR_UNSUPPORTED;
			break;
		}
		if (mach_absolute_time() >= deadlineAbs) {
			rc = NNV_ERR_TIMEOUT;
			break;
		}

		wait_result_t wr = assert_wait_deadline(waitEvt, THREAD_ABORTSAFE, deadlineAbs);
		if (wr != THREAD_WAITING) {
			if (readSem() >= target) {
				rc = NNV_OK;
			} else if (wr == THREAD_TIMED_OUT) {
				rc = NNV_ERR_TIMEOUT;
			} else {
				rc = NNV_ERR_BUSY;
			}
			break;
		}

		// Recheck after assert_wait_deadline to close the lost-wakeup race window.
		if (readSem() >= target) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			rc = NNV_OK;
			break;
		}
		if (__atomic_load_n(genPtr, __ATOMIC_ACQUIRE) != genBefore ||
		    !__atomic_load_n(&gState.nonStallEnabled, __ATOMIC_ACQUIRE)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}

		wr = thread_block(THREAD_CONTINUE_NULL);
		if (readSem() >= target) {
			rc = NNV_OK;
			break;
		}
		if (wr == THREAD_INTERRUPTED) {
			rc = NNV_ERR_BUSY;
			break;
		}
		if (wr == THREAD_TIMED_OUT || mach_absolute_time() >= deadlineAbs) {
			rc = NNV_ERR_TIMEOUT;
			break;
		}
	}

	if (slot) {
		__atomic_store_n(&slot->active, 0U, __ATOMIC_RELEASE);
		while (__atomic_load_n(&slot->isrBusy, __ATOMIC_ACQUIRE) != 0U) {
			__asm__ volatile("yield" ::: "memory");
		}
		slot->semCpu = nullptr;
		slot->target = 0ULL;
		slot->clientId = 0U;
		slot->boHandle = 0U;
		__atomic_store_n(&slot->claimed, 0U, __ATOMIC_RELEASE);
	} else {
		__atomic_fetch_sub(&gState.nonStallOverflowWaiters, 1U, __ATOMIC_RELEASE);
	}
	return rc;
}

extern "C" int nvgpu_wait_sem_kernel(const void *cpuVirtU64, uint64_t target, uint64_t timeoutNs) {
	return nvgpu_wait_sem_kernel_ex(cpuVirtU64, target, timeoutNs, 0U, 0U);
}

extern "C" void nvidia_gpu_probe(void) {
	if (gState.probed) {
		return;
	}
	gState.probed = true;

	unsigned enabled = 0U;
	if (!PE_parse_boot_argn("nvidia-gpu", &enabled, sizeof(enabled)) || enabled != 1U) {
		return;
	}

	NVLOG("NvidiaGpu: probing Jetson AGX Orin GA10B (nvidia-gpu=1)\n");

	// 1. Late OSMetaClass init for AGXAccelerator (matching OrinLegacyDisplayProbe.cpp).
	void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (!modHandle) {
		NVINFO("NvidiaGpu: preModLoad failed\n");
		return;
	}
	nvidia_accelerator_static_init();
	if (OSMetaClass::postModLoad(modHandle) != 0) {
		NVINFO("NvidiaGpu: postModLoad failed\n");
		return;
	}
	gState.metaLoaded = true;

	// 2. Map BAR0, BAR1, CTRL MMIO apertures.
	gState.bar0Map = mapPhysRange(GA10B_BAR0_PHYS, GA10B_BAR0_SIZE);
	gState.bar1Map = mapPhysRange(GA10B_BAR1_PHYS, GA10B_BAR1_SIZE);
	gState.ctrlMap = mapPhysRange(GA10B_CTRL_PHYS, GA10B_CTRL_SIZE);
	if (!gState.bar0Map || !gState.bar1Map || !gState.ctrlMap) {
		NVINFO("NvidiaGpu: GPU MMIO mapping failed\n");
		return;
	}
	gState.bar0 = reinterpret_cast<volatile uint8_t *>(gState.bar0Map->getVirtualAddress());
	gState.bar1 = reinterpret_cast<volatile uint8_t *>(gState.bar1Map->getVirtualAddress());
	gState.ctrl = reinterpret_cast<volatile uint8_t *>(gState.ctrlMap->getVirtualAddress());

	// 3. Attach GICv3 level SPIs (INTID 100, 102, 103, 99).
	nanoseconds_to_absolutetime(1000000ULL, &gState.nonStallStorm1MsAbs);
	uint32_t rb = 0U;
	uint64_t rt = 0ULL;
	IOReturn ir = armcpu_spi_attach(kGa10bIntidStall0, false, ga10bStallIsr, &gState, &rb, &rt);
	ir |= armcpu_spi_attach(kGa10bIntidStall1, false, ga10bStallIsr, &gState, &rb, &rt);
	ir |= armcpu_spi_attach(kGa10bIntidStall2, false, ga10bStallIsr, &gState, &rb, &rt);
	ir |= armcpu_spi_attach(kGa10bIntidNonStall, false, ga10bNonStallIsr, &gState, &rb, &rt);
	if (ir != kIOReturnSuccess) {
		NVINFO("NvidiaGpu: armcpu_spi_attach failed (0x%x)\n", static_cast<unsigned>(ir));
		return;
	}

	// 4. Bring up Tegra234 BPMP and power/reset GA10B.
	if (!initBpmp()) {
		return;
	}
	gBpmpOps.ctx           = &gState;
	gBpmpOps.pgSetState    = bpmpPgSetStateCb;
	gBpmpOps.resetAssert   = bpmpResetAssertCb;
	gBpmpOps.resetDeassert = bpmpResetDeassertCb;
	gBpmpOps.clkEnable     = bpmpClkEnableCb;
	gBpmpOps.clkSetRate    = bpmpClkSetRateCb;
	gBpmpOps.clkGetRate    = bpmpClkGetRateCb;
	gBpmpOps.clkRoundRate  = bpmpClkRoundRateCb;
	gBpmpOps.clkGetFlags   = bpmpClkGetFlagsCb;
	HalGa10b *halPtr = new (gHalStorage) HalGa10b(&gBpmpOps);
	HalGa10b &hal = *halPtr;
	gState.hal = halPtr;
	NvidiaMmioOps mmio{&gState, mmioRead32, mmioWrite32, delayUsCb};

	// Attach core (runs powerAndReset -> initMemoryAndRings -> GMMU/BO/Channel/Client init).
	GmmuPageAllocator ptAlloc{&gState, allocPtPage, freePtPage};
	NvidiaBoBackingOps boOps{&gState, allocDma, freeDma, allocDmaEx, getPhysPages4KCb};
	if (!gState.core.attach(&hal, mmio, ptAlloc, boOps)) {
		NVINFO("NvidiaGpu: NvidiaAcceleratorCore::attach failed step=%s rc=%d hal_step=%s hal_rc=%d hal_reg=0x%08x mcBoot0=0x%08x activeLtcs=%u pri_res=0x%08x pri_stat0=0x%08x\n",
		      gState.core.lastFailStep(), gState.core.lastFailRc(),
		      hal.lastStep(), hal.lastRc(), hal.lastReg(),
		      hal.mcBoot0(), hal.activeLtcs(),
		      hal.priStartResults(), hal.priIntrStatus0());
		return;
	}
	uint32_t boot0 = hal.mcBoot0();
	uint32_t chipId = (boot0 >> 20U) & 0x1FFU;
	int64_t sysHz = 0, gpc0Hz = 0, gpc1Hz = 0;
	(void)bpmpClkGetRateCb(&gState, GA10B_BPMP_CLK_GPU_SYS, &sysHz);
	(void)bpmpClkGetRateCb(&gState, GA10B_BPMP_CLK_GPU_GPC0, &gpc0Hz);
	(void)bpmpClkGetRateCb(&gState, GA10B_BPMP_CLK_GPU_GPC1, &gpc1Hz);
	NVINFO("NvidiaGpu: BPMP clk rates sys=%lld gpc0=%lld gpc1=%lld Hz\n",
	      static_cast<long long>(sysHz), static_cast<long long>(gpc0Hz), static_cast<long long>(gpc1Hz));
	NVLOG("NvidiaGpu: GA10B MC_BOOT_0=0x%08x chip=0x%x activeLtcs=%u pri_res=0x%08x pri_stat0=0x%08x\n",
	        boot0, chipId, hal.activeLtcs(), hal.priStartResults(), hal.priIntrStatus0());
	if (chipId != NATIVE_NV_CHIP_GA10B) {
		NVLOG("NvidiaGpu: unexpected chip id 0x%x (expected 0x17b)\n", chipId);
		return;
	}

	// 5. Read WPR1 window, allocate fault buffer, parse top_device_info2.
	uint64_t wprBase = 0ULL, wprSize = 0ULL;
	int wrc = hal.readWprWindow(mmio, &wprBase, &wprSize);
	NVLOG("NvidiaGpu: WPR1 rc=%d base=0x%llx size=0x%llx\n",
	        wrc, static_cast<unsigned long long>(wprBase), static_cast<unsigned long long>(wprSize));

	uint64_t faultPhys = 0ULL;
	void *faultCpu = nullptr;
	if (allocDma(&gState, GA10B_FAULT_BUF_BYTES, 4096U, &faultPhys, &faultCpu)) {
		memset(faultCpu, 0, GA10B_FAULT_BUF_BYTES);
		cleanInvCacheRange(faultCpu, GA10B_FAULT_BUF_BYTES);
		gState.faultBufPhys = faultPhys;
		gState.faultBufCpu = faultCpu;
	}
	if (allocDma(&gState, 16384U, 16384U, &gState.sysmemFlushPhys, &gState.sysmemFlushCpu) &&
	    allocDma(&gState, 16384U, 16384U, &gState.mmuDebugWrPhys, &gState.mmuDebugWrCpu) &&
	    allocDma(&gState, 16384U, 16384U, &gState.mmuDebugRdPhys, &gState.mmuDebugRdCpu)) {
		int fbrc = hal.initFbHw(mmio, gState.sysmemFlushPhys, gState.mmuDebugWrPhys, gState.mmuDebugRdPhys);
		NVLOG("NvidiaGpu: initFbHw rc=%d flush=0x%llx wr=0x%llx rd=0x%llx\n",
		      fbrc,
		      static_cast<unsigned long long>(gState.sysmemFlushPhys),
		      static_cast<unsigned long long>(gState.mmuDebugWrPhys),
		      static_cast<unsigned long long>(gState.mmuDebugRdPhys));
	} else {
		NVINFO("NvidiaGpu: initFbHw DMA alloc failed\n");
	}

	Ga10bTopDevice devs[32]{};
	size_t devCount = 0U;
	int trc = hal.parseTopDevices(mmio, devs, 32U, &devCount);
	NVLOG("NvidiaGpu: top_device_info2 rc=%d count=%u\n", trc, static_cast<unsigned>(devCount));
	if (trc == NNV_OK && devCount > 0U) {
		for (size_t i = 0U; i < devCount; ++i) {
			const Ga10bTopDevice &d = devs[i];
			NVLOG("NvidiaGpu: dev[%u] type=%u inst=%u eng=%u rst=%u pri=0x%06x rlPri=0x%06x chram=0x%06x rlId=%u rleng=%u intr=%u\n",
			      static_cast<unsigned>(i), d.typeEnum, d.instId, d.isEngine ? 1U : 0U,
			      d.resetId, d.priBase, d.rlPriBase, d.chramBar0Offset,
			      d.runlistId, d.rlengId, d.intrId);
		}
		// Load non-GR early SLCG/BLCG `.prod` tables and smcarb timestamp ctrl (`nvgpu_init.c`).
		(void)hal.loadEarlyClockGatingProd(mmio, devs, devCount);
		// Bind persistent BAR2 VM and per-channel 16 KiB engine method buffers (`bus_gp10b_fusa.c`).
		if (gState.bar2Gmmu.init(ptAlloc, true, GA10B_BAR2_VA_START, GA10B_BAR2_VA_END) &&
		    allocDma(&gState, NNV_RAMIN_SIZE_B, 4096U, &gState.bar2InstBlkPhys, &gState.bar2InstBlkCpu)) {
			GmmuMapAttrs bar2Attrs{};
			bar2Attrs.coherent = true;
			bar2Attrs.vol = true;
			bool bar2MapsOk = true;
			for (uint32_t ci = 0U; ci < NNV_MAX_CHANNELS; ++ci) {
				uint64_t va = GA10B_BAR2_ENG_METHOD_VA_BASE + static_cast<uint64_t>(ci) * GA10B_ENG_METHOD_BUF_BYTES;
				if (!allocDma(&gState, GA10B_ENG_METHOD_BUF_BYTES, 16384U,
				              &gState.bar2MethodPhys[ci], &gState.bar2MethodCpu[ci]) ||
				    gState.bar2Gmmu.mapRange(va, gState.bar2MethodPhys[ci],
				                             GA10B_ENG_METHOD_BUF_BYTES, NNV_PAGE_SIZE_4K, bar2Attrs) != NNV_OK) {
					bar2MapsOk = false;
					break;
				}
			}
			if (bar2MapsOk && gState.faultBufPhys != 0ULL) {
				if (gState.bar2Gmmu.mapRange(GA10B_BAR2_FAULT_BUF_VA, gState.faultBufPhys,
				                             GA10B_FAULT_BUF_BYTES, NNV_PAGE_SIZE_4K, bar2Attrs) != NNV_OK) {
					bar2MapsOk = false;
				}
			}
			if (bar2MapsOk) {
				gState.bar2Gmmu.encodeRaminPdb(static_cast<uint32_t *>(gState.bar2InstBlkCpu));
				cleanInvCacheRange(gState.bar2InstBlkCpu, NNV_RAMIN_SIZE_B);
				flushAllActiveDma(&gState);
				(void)hal.invalidateMmuTlb(mmio, gState.bar2Gmmu.rootPdbPhys());
				int b2rc = hal.bindBar2Block(mmio, gState.bar2InstBlkPhys);
				NVLOG("NvidiaGpu: BAR2 bind rc=%d inst=0x%llx\n",
				      b2rc, static_cast<unsigned long long>(gState.bar2InstBlkPhys));
				if (b2rc == NNV_OK) {
					gState.bar2Ready = true;
					gState.core.channels().setBar2EngMethodBufferPool(
						GA10B_BAR2_ENG_METHOD_VA_BASE, GA10B_ENG_METHOD_BUF_BYTES);
				}
			} else {
				NVINFO("NvidiaGpu: BAR2 method buffer setup failed\n");
			}
		} else {
			NVINFO("NvidiaGpu: BAR2 VM init failed\n");
		}
		if (gState.faultBufPhys != 0ULL) {
			uint64_t fbAddr = gState.bar2Ready ? GA10B_BAR2_FAULT_BUF_VA : gState.faultBufPhys;
			(void)hal.initFaultBuffer(mmio, fbAddr, GA10B_FAULT_BUF_BYTES);
		}
		// Match `linux-nvgpu` pre-ACR order: take GR (with GPCS reset) and LCE out of reset BEFORE ACR.
		uint32_t devEn = 0U;
		int erc = hal.enableEngines(mmio, devs, devCount, &devEn);
		if (erc == NNV_OK) {
			__atomic_store_n(&gState.enginesEnabled, true, __ATOMIC_RELEASE);
		}
		uint32_t gpccsRst = mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_ENGINE_RESET_CTL);
		uint32_t fecsHwCfg2 = mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_HWCFG2);
		NVLOG("NvidiaGpu: enableEngines rc=%d mc_dev_en=0x%08x mc_elpg=0x%08x gpccs_rst=0x%08x fecs_hwcfg2=0x%08x\n",
		      erc, devEn, mmioRead32(&gState, 0U, GA10B_MC_ELPG_ENABLE), gpccsRst, fecsHwCfg2);
		(void)hal.initCeAndRunlistHw(mmio, devs, devCount);
	}
	mmioWrite32(&gState, 0U, GA10B_BUS_INTR_0, 0xFFFFFFFFU);
	mmioWrite32(&gState, 0U, GA10B_TIMER_PRI_TIMEOUT_SAVE_0, 0U);
	mmioWrite32(&gState, 0U, GA10B_TIMER_PRI_TIMEOUT_SAVE_1, 0U);

	// 6. Load 17 GA10B firmware blobs (GpuAddon DT range first, VFS fallback).
	const uint8_t *addonPtr = nullptr;
	uint64_t addonBytes = 0ULL;
	void *dtAddr = nullptr;
	int dtSize = 0;
	if (IODTGetLoaderInfo("GpuAddon", &dtAddr, &dtSize) == 0 && dtSize >= 24) {
		auto *cand = reinterpret_cast<const uint8_t *>(ml_static_ptovirt(reinterpret_cast<vm_offset_t>(dtAddr)));
		if (cand && ngpuadd2Validate(cand, static_cast<uint64_t>(dtSize), nullptr) == NNV_OK) {
			addonPtr = cand;
			addonBytes = static_cast<uint64_t>(dtSize);
			NVLOG("NvidiaGpu: using GpuAddon DT range (%d bytes)\n", dtSize);
		}
	}

	FwBlob fw[kMaxGa10bFwItems]{};
	size_t loadedCount = 0U;
	const NvidiaFirmwareSpec *specs = hal.firmwareList();
	for (size_t i = 0U; i < hal.firmwareCount() && i < kMaxGa10bFwItems; ++i) {
		if (loadOneFw(addonPtr, addonBytes, specs[i].path, &fw[i])) {
			loadedCount++;
		}
	}
	NVLOG("NvidiaGpu: firmware loaded %u/%u\n",
	        static_cast<unsigned>(loadedCount),
	        static_cast<unsigned>(hal.firmwareCount()));

	// 7. Parse NETC regions, build non-safety LSF WPR blob + flcn2_acr_desc, run GSP RISC-V ACR, then init GR0 golden ctx.
	NvidiaRunlistTarget grTarget{};
	NvidiaRunlistTarget ceTarget{};
	bool foundStandaloneLce = false;
	for (size_t i = 0U; i < devCount; ++i) {
		const Ga10bTopDevice &d = devs[i];
		if (!d.isEngine || d.rlPriBase == 0U || d.chramBar0Offset == 0U) {
			continue;
		}
		if (d.typeEnum == GA10B_DEVTYPE_GRAPHICS && d.instId == 0U) {
			grTarget = {true, d.runlistId, d.rlengId, d.rlPriBase, d.chramBar0Offset, d.intrId};
		} else if (d.typeEnum == GA10B_DEVTYPE_LCE) {
			if (d.rlengId == 0U && !foundStandaloneLce) {
				ceTarget = {true, d.runlistId, d.rlengId, d.rlPriBase, d.chramBar0Offset, d.intrId};
				foundStandaloneLce = true;
			} else if (!ceTarget.configured) {
				ceTarget = {true, d.runlistId, d.rlengId, d.rlPriBase, d.chramBar0Offset, d.intrId};
			}
		}
	}
	gState.core.channels().configureRunlistTargets(grTarget, ceTarget);
	gState.grTargetSaved = grTarget;
	gState.ceTargetSaved = ceTarget;

	if (loadedCount == hal.firmwareCount() && wrc == NNV_OK && wprSize > 0ULL) {
		Ga10bNetlistRegions netFull{};
		int nrc = HalGa10b::parseNetlistRegions(fw[11].data, fw[11].size, &netFull);
		const Ga10bNetlistCtxswSegments &net = netFull.ucode;
		NVLOG("NvidiaGpu: NETC parse rc=%d fecs=(%u/%u) gpccs=(%u/%u) b=%u v=%u b64=%u ctx=%u m=%u nc=(%u,%u,%u,%u)\n",
		      nrc, net.fecsCodeSize, net.fecsDataSize, net.gpccsCodeSize, net.gpccsDataSize,
		      netFull.swBundleInitCount, netFull.swVeidBundleInitCount, netFull.swBundle64InitCount,
		      netFull.swCtxLoadCount, netFull.swMethodInitCount,
		      netFull.swNonCtxLocalComputeCount, netFull.swNonCtxLocalGfxCount,
		      netFull.swNonCtxGlobalComputeCount, netFull.swNonCtxGlobalGfxCount);
		if (nrc == NNV_OK) {
			Ga10bNonSafetyLsfItem items[3]{};
			items[0].falconId          = GA10B_FALCON_ID_PMU_NEXT_CORE;
			items[0].isPrivLoad        = false;
			items[0].lazyBootstrap     = false;
			items[0].sigFw             = fw[13].data;
			items[0].sigFwSize         = fw[13].size;
			items[0].isNextCore        = true;
			items[0].nextCoreDesc      = fw[7].data;
			items[0].nextCoreDescSize  = fw[7].size;
			items[0].nextCoreImage     = fw[8].data;
			items[0].nextCoreImageSize = fw[8].size;

			items[1] = {GA10B_FALCON_ID_GPCCS, true, true, fw[5].data, fw[5].size,
			            net.gpccsCode, net.gpccsCodeSize, net.gpccsData, net.gpccsDataSize,
			            fw[6].data, fw[6].size};
			items[2] = {GA10B_FALCON_ID_FECS, false, true, fw[3].data, fw[3].size,
			            net.fecsCode, net.fecsCodeSize, net.fecsData, net.fecsDataSize,
			            fw[4].data, fw[4].size};

			constexpr size_t kBlobCap = 1024U * 1024U;
			uint64_t blobPhys = 0ULL, descPhys = 0ULL, lsPmuDescPhys = 0ULL;
			void *blobCpu = nullptr, *descCpu = nullptr, *lsPmuDescCpu = nullptr;
			if (allocDma(&gState, kBlobCap, 4096U, &blobPhys, &blobCpu) &&
			    allocDma(&gState, 4096U, 4096U, &descPhys, &descCpu) &&
			    allocDma(&gState, 4096U, 4096U, &lsPmuDescPhys, &lsPmuDescCpu)) {
				uint32_t blobSize = 0U;
				int brc = HalGa10b::buildNonSafetyLsfWprBlob(
					wprBase, items, 3U, static_cast<uint8_t *>(blobCpu), kBlobCap, &blobSize);
				NVLOG("NvidiaGpu: LSF v1 blob (PMU+GPCCS+FECS) rc=%d size=%u\n", brc, blobSize);
				if (brc == NNV_OK) {
					memcpy(lsPmuDescCpu, fw[7].data, fw[7].size < 4096U ? fw[7].size : 4096U);
					Ga10bFlcn2AcrDesc acrDesc{};
					HalGa10b::buildFlcn2AcrDesc(&acrDesc, blobPhys, blobSize, lsPmuDescPhys);
					memcpy(descCpu, &acrDesc, sizeof(acrDesc));
					flushAllActiveDma(&gState);

					// Match `nvgpu_init.c:975-978`: run `gr_init_prepare_hw_impl` (cg, intr_en, gpfifo_ctl, sw_non_ctx_*) BEFORE ACR.
					int prc = hal.prepareGrPreAcr(mmio, netFull);
					NVLOG("NvidiaGpu: pre-ACR prepareGrPreAcr rc=%d pri_stat0=0x%08x\n",
					      prc, mmioRead32(&gState, 0U, GA10B_PRI_RINGMASTER_INTR_STATUS0));

					uint32_t brCode = 0U, mb0 = 0U, mb1 = 0U;
					int arc = hal.bootstrapGspRiscvAcr(
						mmio,
						fw[1].data, fw[1].size, // acr-gsp.manifest
						fw[2].data, fw[2].size, // acr-gsp.text
						fw[0].data, fw[0].size, // acr-gsp.data
						descPhys, 1000U, &brCode, &mb0, &mb1);
					NVLOG("NvidiaGpu: GSP RISC-V ACR rc=%d br=0x%08x mb0=0x%08x mb1=0x%08x\n",
					      arc, brCode, mb0, mb1);
					if (arc != NNV_OK) {
						logPriErrorState("acr_fail");
						NVLOG("NvidiaGpu: gsp_hwcfg2=0x%08x gsp_bcr=0x%08x fecs_hwcfg2=0x%08x gpccs_hwcfg2=0x%08x\n",
						      mmioRead32(&gState, 0U, GA10B_PGSP_FALCON_BASE + GA10B_FALCON_HWCFG2),
						      mmioRead32(&gState, 0U, GA10B_PGSP_FALCON2_BASE + GA10B_PRISCV_BCR_CTRL),
						      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_HWCFG2),
						      mmioRead32(&gState, 0U, GA10B_GR_GPCCS_BASE + GA10B_FALCON_HWCFG2));
					} else {
						uint32_t preMgmt3 = mmioRead32(&gState, 0U, GA10B_LTC_TSTG_SET_MGMT_3);
						int frc = hal.configureFbAtomicMode(mmio);
						uint32_t cbcMax = 0U;
						int cbcRc = NNV_ERR_NO_MEMORY;
						if (allocDma(&gState, 320U * 1024U, 4096U, &gState.cbcBufPhys, &gState.cbcBufCpu)) {
							uint64_t cbcPhys64K = (gState.cbcBufPhys + 0xFFFFULL) & ~0xFFFFULL;
							uint64_t cbcOff = cbcPhys64K - gState.cbcBufPhys;
							uint8_t *cbcCpu = static_cast<uint8_t *>(gState.cbcBufCpu) + cbcOff;
							memset(cbcCpu, 0, 256U * 1024U);
							cleanInvCacheRange(cbcCpu, 256U * 1024U);
							cbcRc = hal.configureCbc(mmio, cbcPhys64K, 256U * 1024U, 512U, &cbcMax);
						}
						NVLOG("NvidiaGpu: post-ACR configureFbAtomicMode=%d pre_mgmt3=0x%x post_mgmt3=0x%x pre_fb_fl=0x%x cbc_rc=%d cbc_max=0x%08x ltc_mgmt2=0x%08x\n",
						      frc,
						      preMgmt3,
						      mmioRead32(&gState, 0U, GA10B_LTC_TSTG_SET_MGMT_3),
						      mmioRead32(&gState, 0U, GA10B_FB_NISO_FLUSH_SYSMEM_ADDR),
						      cbcRc, cbcMax,
						      mmioRead32(&gState, 0U, GA10B_LTC_TSTG_SET_MGMT_2));
						logPriErrorState("post_acr");

						// Allocate persistent LS-PMU VM + super-surface + trace buf + boot args + core dump (do NOT free).
						GmmuMapAttrs pmuAttrs{};
						pmuAttrs.coherent = true;
						pmuAttrs.vol = true;
						bool pmuReady =
							gState.pmuGmmu.init(ptAlloc, true, GA10B_PMU_VA_START, GA10B_PMU_VA_END) &&
							allocDma(&gState, NNV_RAMIN_SIZE_B, 4096U, &gState.pmuInstBlkPhys, &gState.pmuInstBlkCpu) &&
							allocDma(&gState, GA10B_PMU_SUPER_SURFACE_DMA_BYTES, 4096U, &gState.pmuSuperSurfacePhys, &gState.pmuSuperSurfaceCpu) &&
							allocDma(&gState, GA10B_PMU_TRACE_BUF_BYTES, 4096U, &gState.pmuTraceBufPhys, &gState.pmuTraceBufCpu) &&
							allocDma(&gState, 4096U, 4096U, &gState.pmuBootArgsPhys, &gState.pmuBootArgsCpu) &&
							allocDma(&gState, GA10B_PMU_CORE_DUMP_BYTES, 4096U, &gState.pmuCoreDumpPhys, &gState.pmuCoreDumpCpu) &&
							gState.pmuGmmu.mapRange(GA10B_PMU_TRACE_BUF_VA, gState.pmuTraceBufPhys,
							                        GA10B_PMU_TRACE_BUF_BYTES, NNV_PAGE_SIZE_4K, pmuAttrs) == NNV_OK &&
							gState.pmuGmmu.mapRange(GA10B_PMU_SUPER_SURFACE_VA, gState.pmuSuperSurfacePhys,
							                        GA10B_PMU_SUPER_SURFACE_DMA_BYTES, NNV_PAGE_SIZE_4K, pmuAttrs) == NNV_OK;
						if (!pmuReady) {
							NVINFO("NvidiaGpu: LS-PMU DMA/GMMU setup failed\n");
						} else {
							gState.pmuGmmu.encodeRaminPdb(static_cast<uint32_t *>(gState.pmuInstBlkCpu));
							Ga10bPmuBootParams bootParams{};
							HalGa10b::buildPmuBootParams(
								&bootParams,
								gState.pmuCoreDumpPhys, GA10B_PMU_CORE_DUMP_BYTES,
								GA10B_PMU_SUPER_SURFACE_VA, GA10B_PMU_SUPER_SURFACE_BYTES,
								gState.pmuInstBlkPhys,
								static_cast<uint8_t *>(gState.pmuSuperSurfaceCpu),
								GA10B_PMU_TRACE_BUF_VA, GA10B_PMU_TRACE_BUF_BYTES);
							memcpy(gState.pmuBootArgsCpu, &bootParams, sizeof(bootParams));
							flushAllActiveDma(&gState);
							(void)hal.invalidateMmuTlb(mmio, gState.pmuGmmu.rootPdbPhys());

							uint32_t pmuBr = 0U, rpcStatus = 0U, failStep = 0U;
							Ga10bPmuPtcbDiag ptcbDiag{};
							int pmurc = hal.bootstrapLsPmuAndGrFalcons(
								mmio, gState.pmuBootArgsPhys,
								static_cast<uint8_t *>(gState.pmuSuperSurfaceCpu),
								2000U, &pmuBr, &rpcStatus, &failStep, &ptcbDiag);
							NVLOG("NvidiaGpu: LS-PMU bootstrap rc=%d step=%u pmuBr=0x%08x rpcStatus=0x%08x cpuctl=0x%08x bar0_err=0x%08x\n",
							      pmurc, failStep, pmuBr, rpcStatus,
							      mmioRead32(&gState, 0U, GA10B_PPWR_FALCON2_BASE + GA10B_PRISCV_CPUCTL),
							      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_BAR0_ERR_STATUS));
							if (pmurc == NNV_OK) {
								NVINFO("NvidiaGpu: LS-PMU bootstrap PASS (pops=%u initMsg=(0x%x,0x%x) fecs_plm=(0x%08x,0x%08x) gpccs0_plm=(0x%08x,0x%08x))\n",
								      ptcbDiag.popCount, ptcbDiag.initMsgHead, ptcbDiag.initMsgTail,
								      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_IMEM_PLM),
								      mmioRead32(&gState, 0U, GA10B_GR_FECS_BASE + GA10B_FALCON_DMEM_PLM),
								      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_IMEM_PLM),
								      mmioRead32(&gState, 0U, GA10B_GR_GPC0_GPCCS_BASE + GA10B_FALCON_DMEM_PLM));
								(void)initGr0GoldenContext(mmio, netFull, prc == NNV_OK);
							} else {
								auto *ss = static_cast<uint8_t *>(gState.pmuSuperSurfaceCpu);
								uint32_t ssHdr[2]{}, ssMsgRaw[4]{}, ssMsgInv[4]{}, ssFbqInv[4]{}, ssCmd0[4]{};
								memcpy(ssHdr, ss + GA10B_PMU_SS_HDR_ADDR_OFF, sizeof(ssHdr));
								memcpy(ssMsgRaw, ss + GA10B_PMU_SS_PTCB_MSGQ_OFF, sizeof(ssMsgRaw));
								for (size_t off = 0U; off < GA10B_PMU_SUPER_SURFACE_DMA_BYTES; off += 64U) {
									__asm__ volatile("dc civac, %0" :: "r"(ss + off) : "memory");
								}
								__asm__ volatile("dsb sy" ::: "memory");
								memcpy(ssMsgInv, ss + GA10B_PMU_SS_PTCB_MSGQ_OFF, sizeof(ssMsgInv));
								memcpy(ssFbqInv, ss + 0x00010800U, sizeof(ssFbqInv));
								memcpy(ssCmd0, ss + GA10B_PMU_SS_PTCB_CMDQ_OFF, sizeof(ssCmd0));
								uint32_t nzOff[4]{}, nzVal[4]{}, nzCount = 0U;
								for (uint32_t off = 0U; off < GA10B_PMU_SUPER_SURFACE_DMA_BYTES; off += 4U) {
									if (off == GA10B_PMU_SS_HDR_ADDR_OFF || off == GA10B_PMU_SS_HDR_ADDR_OFF + 4U) continue;
									uint32_t w = 0U;
									memcpy(&w, ss + off, 4U);
									if (w != 0U) {
										if (nzCount < 4U) {
											nzOff[nzCount] = off;
											nzVal[nzCount] = w;
										}
										++nzCount;
									}
								}
								uint32_t faultPut = mmioRead32(&gState, 0U, GA10B_FB_MMU_FAULT_BUF_PUT(0U)) & 0xFFFFFU;
								NVLOG("NvidiaGpu: pmu_diag step=%u initMsg=(0x%x,0x%x) pops=%u pop0=(t=0x%x h=0x%x fl=0x%x u=0x%x fn=0x%x sq=0x%x sz=%u) pop1=(t=0x%x h=0x%x fl=0x%x u=0x%x fn=0x%x sq=0x%x sz=%u) pop2=(t=0x%x h=0x%x u=0x%x fn=0x%x) pop3=(t=0x%x h=0x%x u=0x%x fn=0x%x) fault_put=%u\n",
								      failStep, ptcbDiag.initMsgHead, ptcbDiag.initMsgTail, ptcbDiag.popCount,
								      ptcbDiag.popTail[0], ptcbDiag.popHead[0],
								      ptcbDiag.popHdr[0].flags, ptcbDiag.popHdr[0].unitId,
								      ptcbDiag.popHdr[0].function, ptcbDiag.popHdr[0].seqNumId,
								      ptcbDiag.popHdr[0].rpcSize,
								      ptcbDiag.popTail[1], ptcbDiag.popHead[1],
								      ptcbDiag.popHdr[1].flags, ptcbDiag.popHdr[1].unitId,
								      ptcbDiag.popHdr[1].function, ptcbDiag.popHdr[1].seqNumId,
								      ptcbDiag.popHdr[1].rpcSize,
								      ptcbDiag.popTail[2], ptcbDiag.popHead[2],
								      ptcbDiag.popHdr[2].unitId, ptcbDiag.popHdr[2].function,
								      ptcbDiag.popTail[3], ptcbDiag.popHead[3],
								      ptcbDiag.popHdr[3].unitId, ptcbDiag.popHdr[3].function,
								      faultPut);
								if (faultPut > 0U && gState.faultBufCpu) {
									uint32_t faultWords[8]{};
									auto *fb = static_cast<uint8_t *>(gState.faultBufCpu);
									__asm__ volatile("dc civac, %0" :: "r"(fb) : "memory");
									__asm__ volatile("dsb sy" ::: "memory");
									memcpy(faultWords, fb, sizeof(faultWords));
									GmmuFaultInfo fi = NvidiaGmmu::decodeFaultEntry(faultWords);
									NVINFO("NvidiaGpu: pmu_fault inst=0x%llx addr=0x%llx eng=%u type=%u ct=%u cli=%u acc=%u valid=%u\n",
									      static_cast<unsigned long long>(fi.instPtr),
									      static_cast<unsigned long long>(fi.faultAddr),
									      fi.engineId, fi.faultType, fi.clientType, fi.clientId, fi.accessType, fi.valid ? 1U : 0U);
								}
								NVINFO("NvidiaGpu: pmu_mmu_fault st=0x%08x addr=(0x%08x,0x%08x) inst=(0x%08x,0x%08x) info=0x%08x dbg=(0x%x,0x%x,0x%x,0x%x)\n",
								      mmioRead32(&gState, 0U, GA10B_FB_MMU_FAULT_STATUS),
								      mmioRead32(&gState, 0U, GA10B_FB_MMU_FAULT_ADDR_LO),
								      mmioRead32(&gState, 0U, GA10B_FB_MMU_FAULT_ADDR_HI),
								      mmioRead32(&gState, 0U, GA10B_FB_MMU_FAULT_INST_LO),
								      mmioRead32(&gState, 0U, GA10B_FB_MMU_FAULT_INST_HI),
								      mmioRead32(&gState, 0U, GA10B_FB_MMU_FAULT_INFO),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_DEBUG(0U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_DEBUG(1U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_DEBUG(2U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_DEBUG(3U)));
								if (gState.pmuTraceBufCpu) {
									auto *tb = static_cast<uint8_t *>(gState.pmuTraceBufCpu);
									for (size_t off = 0U; off < GA10B_PMU_TRACE_BUF_BYTES; off += 64U) {
										__asm__ volatile("dc civac, %0" :: "r"(tb + off) : "memory");
									}
									__asm__ volatile("dsb sy" ::: "memory");
									uint32_t tbNzOff = 0U, tbWords[4]{};
									bool tbFound = false;
									for (uint32_t off = 0U; off < GA10B_PMU_TRACE_BUF_BYTES; off += 64U) {
										uint32_t chunk[4]{};
										bool any = false;
										for (uint32_t w = 0U; w < 64U; w += 4U) {
											uint32_t v = 0U;
											memcpy(&v, tb + off + w, 4U);
											if (v != 0U) {
												any = true;
												break;
											}
										}
										if (any) {
											memcpy(chunk, tb + off, sizeof(chunk));
											tbNzOff = off;
											memcpy(tbWords, chunk, sizeof(tbWords));
											tbFound = true;
											break;
										}
									}
									NVLOG("NvidiaGpu: pmu_trace nz=%d off=0x%x w=(0x%08x,0x%08x,0x%08x,0x%08x)\n",
									      tbFound ? 1 : 0, tbNzOff, tbWords[0], tbWords[1], tbWords[2], tbWords[3]);
								}
								NVLOG("NvidiaGpu: pmu_q hwcfg2=0x%08x irqstat=0x%08x msgq=(0x%x,0x%x) q0=(0x%x,0x%x) q1=(0x%x,0x%x) q2=(0x%x,0x%x) q3=(0x%x,0x%x) instblk=0x%08x\n",
								      mmioRead32(&gState, 0U, GA10B_PPWR_FALCON_BASE + GA10B_FALCON_HWCFG2),
								      mmioRead32(&gState, 0U, GA10B_PPWR_FALCON_IRQSTAT),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_MSGQ_HEAD),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_MSGQ_TAIL),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_QUEUE_HEAD(0U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_QUEUE_TAIL(0U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_QUEUE_HEAD(1U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_QUEUE_TAIL(1U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_QUEUE_HEAD(2U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_QUEUE_TAIL(2U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_QUEUE_HEAD(3U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_QUEUE_TAIL(3U)),
								      mmioRead32(&gState, 0U, GA10B_PPWR_PMU_NEW_INSTBLK));
								NVLOG("NvidiaGpu: pmu_ss hdr=(0x%08x,0x%08x) raw8800=(0x%08x,0x%08x,0x%08x,0x%08x) inv8800=(0x%08x,0x%08x,0x%08x,0x%08x) inv10800=(0x%08x,0x%08x,0x%08x,0x%08x) cmd0=(0x%08x,0x%08x,0x%08x,0x%08x)\n",
								      ssHdr[0], ssHdr[1],
								      ssMsgRaw[0], ssMsgRaw[1], ssMsgRaw[2], ssMsgRaw[3],
								      ssMsgInv[0], ssMsgInv[1], ssMsgInv[2], ssMsgInv[3],
								      ssFbqInv[0], ssFbqInv[1], ssFbqInv[2], ssFbqInv[3],
								      ssCmd0[0], ssCmd0[1], ssCmd0[2], ssCmd0[3]);
								NVLOG("NvidiaGpu: pmu_ss_nz count=%u (0x%x=0x%08x, 0x%x=0x%08x, 0x%x=0x%08x, 0x%x=0x%08x)\n",
								      nzCount, nzOff[0], nzVal[0], nzOff[1], nzVal[1],
								      nzOff[2], nzVal[2], nzOff[3], nzVal[3]);
							}
						}
					}
				}
				freeDma(&gState, lsPmuDescPhys, lsPmuDescCpu, 4096U);
				freeDma(&gState, descPhys, descCpu, 4096U);
				freeDma(&gState, blobPhys, blobCpu, kBlobCap);
			} else {
				if (lsPmuDescCpu) freeDma(&gState, lsPmuDescPhys, lsPmuDescCpu, 4096U);
				if (descCpu) freeDma(&gState, descPhys, descCpu, 4096U);
				if (blobCpu) freeDma(&gState, blobPhys, blobCpu, kBlobCap);
			}
		}
	}

	for (size_t i = 0U; i < kMaxGa10bFwItems; ++i) {
		if (fw[i].data) {
			IOFree(fw[i].data, fw[i].size);
		}
	}

	// 7b. Enable GA10B HOST2SOC_0 non-stall interrupts (GR0 + LCE) after ACR/GR0 init.
	if (nvprobe_irqwait_enabled() && devCount > 0U) {
		uint64_t nsMask = 0ULL;
		uint64_t ceMask = 0ULL;
		uint32_t baseVec = 0U;
		uint32_t grVec = 0xFFFFFFFFU;
		int nsrc = hal.enableNonStallInterrupts(mmio, devs, devCount, &nsMask, &baseVec, &grVec, &ceMask);
		if (nsrc == NNV_OK && nsMask != 0ULL) {
			gState.nonStallSubtreeMask = nsMask;
			__atomic_store_n(&gState.nonStallEnabled, true, __ATOMIC_RELEASE);
			NVINFO("NvidiaGpu: nonstall IRQ enabled (mask=0x%016llx base=%u gr_vec=%u ce_mask=0x%016llx top=0x%08x)\n",
			       static_cast<unsigned long long>(nsMask), baseVec, grVec,
			       static_cast<unsigned long long>(ceMask),
			       mmioRead32(&gState, 0U, GA10B_FUNC_PRIV_INTR_TOP(0U)));
		} else {
			NVINFO("NvidiaGpu: nonstall IRQ enable skipped (rc=%d mask=0x%016llx)\n",
			       nsrc, static_cast<unsigned long long>(nsMask));
		}
	} else {
		NVINFO("NvidiaGpu: nonstall IRQ wait disabled (nvidia-gpu-irqwait=0)\n");
	}

	// 8. Run bare-metal Stage 1 (LCE2), Stage 2 (GR0), and Stage 2B (GR0 CROP pixel-write) self-tests
	// before exposing AGXAccelerator to WindowServer (override with nvidia-selftest=0).
	unsigned selftest = 1U;
	(void)PE_parse_boot_argn("nvidia-selftest", &selftest, sizeof(selftest));
	if (selftest != 0U) {
		runSelfTest(mmio, grTarget, ceTarget);
	}

	// 8b. Validate GA10B BPMP DVFS OPP table and seed initial telemetry before publishing AGXAccelerator.
	const bool startDvfsWorker = prepareGpuDvfs(&gState);

	// 9. Register AGXAccelerator service in IORegistry.
	// On macOS, System Information (SPDisplaysDataType) discovers the GPU as the
	// first child of a service named "sgx" (with no device_type="sgx") carrying
	// "model" and "gpu-core-count" properties (aligned with UniXNU-sheng 58f8ebb3).
	IOService *parent = IOService::getResourceService();
	auto *accel = new AGXAccelerator;
	if (accel && parent && accel->init()) {
		IOService *attachParent = parent;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
		accel->setProperty("model", "NVIDIA Orin GA10B");
		accel->setProperty("gpu-core-count", 16U, 32U);
		auto *gpuNode = new IOService;
		if (gpuNode && gpuNode->init()) {
			gpuNode->setName("sgx");
			if (gpuNode->attach(parent)) {
				attachParent = gpuNode;
			}
		}
		const bool gpuNodeUp = (attachParent == gpuNode);
		if (gpuNode) gpuNode->release();
#endif
		if (accel->attach(attachParent)) {
			accel->attachExternalCore(&gState.core);
			accel->setTimeoutDiagHook(onUserSubmitTimeout, &gState);
			if (accel->start(attachParent)) {
				gState.service = accel;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
				if (gpuNodeUp) attachParent->registerService();
#endif
				if (startDvfsWorker) {
					thread_t dvfsThread = nullptr;
					if (kernel_thread_start(gpuDvfsThreadMain, &gState, &dvfsThread) == KERN_SUCCESS) {
						gState.dvfsThreadRunning = true;
						thread_deallocate(dvfsThread);
					} else {
						gState.core.setDvfsWakeCallback(nullptr, nullptr);
						gState.core.updateDvfsTelemetry(
							false,
							gState.dvfsGov.currentRateHz(),
							gState.dvfsGov.currentOppIdx(),
							gState.dvfsGov.oppCount(),
							gState.dvfsGov.thermalCapRateHz(),
							gState.dvfsGov.lastCommittedEmcFloorKhz(),
							gState.dvfsGov.thermalCapOppIdx());
						NVINFO("NvidiaGpu: DVFS worker thread start failed; staying at boot clock\n");
					}
				}
				NVINFO("NvidiaGpu: AGXAccelerator registered (GA10B SM87)\n");
			} else {
				NVINFO("NvidiaGpu: AGXAccelerator start failed\n");
				accel->detach(attachParent);
				accel->release();
			}
		} else {
			NVINFO("NvidiaGpu: AGXAccelerator attach failed\n");
			accel->release();
		}
	} else {
		NVINFO("NvidiaGpu: AGXAccelerator init failed\n");
		if (accel) accel->release();
	}
}

#endif /* __APPLE__ && KERNEL */
