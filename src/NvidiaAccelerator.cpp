// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOAccelerator / AGXAccelerator core attach/detach + XNU IOKit hook.

#include "NvidiaAccelerator.h"
#include "../hal/HalGa10b.h"

#include <string.h>

#if defined(__APPLE__) && defined(KERNEL)
#include <IOKit/IOLib.h>
static inline void *accZeroAlloc(size_t bytes) {
	void *p = IOMalloc(static_cast<vm_size_t>(bytes));
	if (p) memset(p, 0, bytes);
	return p;
}
static inline void accFree(void *p, size_t bytes) {
	if (p) IOFree(p, static_cast<vm_size_t>(bytes));
}
#else
#include <stdlib.h>
static inline void *accZeroAlloc(size_t bytes) {
	return calloc(1U, bytes);
}
static inline void accFree(void *p, size_t) {
	free(p);
}
#endif

namespace unixnu::nv {

NvidiaAcceleratorCore::~NvidiaAcceleratorCore() {
	detach();
}

bool NvidiaAcceleratorCore::isSlabCpuPtr(const void *cpu) const {
	if (!cpu) return false;
	const uintptr_t p = reinterpret_cast<uintptr_t>(cpu);
	for (size_t i = 0U; i < ptSlabCount_; ++i) {
		const uintptr_t base = reinterpret_cast<uintptr_t>(ptSlabs_[i].cpu0);
		if (p >= base && p < base + ptSlabs_[i].bytes) {
			return true;
		}
	}
	return false;
}

bool NvidiaAcceleratorCore::growPtSlabPool() {
	if (!usePtSlabPool_ || ptSlabCount_ >= kMaxPtSlabs ||
	    !boOps_.allocBoEx || !boOps_.getPhysPages4K || !boOps_.freeBo) {
		return false;
	}
	const size_t needCap = (ptSlabCount_ + 1U) * kPtPagesPerSlab;
	if (needCap > ptFreeCap_) {
		size_t nextCap = (ptFreeCap_ == 0U) ? 1024U : ptFreeCap_;
		while (nextCap < needCap) {
			nextCap *= 2U;
		}
		auto *nextBuf = static_cast<PtFreeEntry *>(accZeroAlloc(nextCap * sizeof(PtFreeEntry)));
		if (!nextBuf) {
			return false;
		}
		if (ptFree_ && ptFreeCount_ > 0U) {
			memcpy(nextBuf, ptFree_, ptFreeCount_ * sizeof(PtFreeEntry));
		}
		if (ptFree_) {
			accFree(ptFree_, ptFreeCap_ * sizeof(PtFreeEntry));
		}
		ptFree_    = nextBuf;
		ptFreeCap_ = nextCap;
	}

	uint64_t phys0 = 0ULL;
	void *cpu0 = nullptr;
	void *backingObj = nullptr;
	if (!boOps_.allocBoEx(boOps_.ctx, kPtSlabBytes, NNV_PAGE_SIZE_4K, &phys0, &cpu0, &backingObj) ||
	    !cpu0 || !backingObj) {
		return false;
	}
	if (!boOps_.getPhysPages4K(boOps_.ctx, backingObj, 0ULL, kPtSlabBytes, ptSlabPhysTmp_, kPtPagesPerSlab)) {
		boOps_.freeBo(boOps_.ctx, phys0, cpu0, kPtSlabBytes);
		return false;
	}
	ptSlabs_[ptSlabCount_++] = {phys0, cpu0, kPtSlabBytes};
	auto *baseCpu = static_cast<uint8_t *>(cpu0);
	for (size_t i = 0U; i < kPtPagesPerSlab; ++i) {
		ptFree_[ptFreeCount_++] = {ptSlabPhysTmp_[i], baseCpu + i * NNV_PAGE_SIZE_4K};
	}
	return true;
}

void NvidiaAcceleratorCore::destroyPtSlabPool() {
	if (boOps_.freeBo) {
		for (size_t i = 0U; i < ptSlabCount_; ++i) {
			boOps_.freeBo(boOps_.ctx, ptSlabs_[i].phys0, ptSlabs_[i].cpu0, ptSlabs_[i].bytes);
			ptSlabs_[i] = {};
		}
	}
	ptSlabCount_ = 0U;
	if (ptFree_) {
		accFree(ptFree_, ptFreeCap_ * sizeof(PtFreeEntry));
		ptFree_ = nullptr;
	}
	ptFreeCount_ = 0U;
	ptFreeCap_   = 0U;
	usePtSlabPool_ = false;
}

bool NvidiaAcceleratorCore::slabAllocPtPage(void *ctx, uint64_t *physOut, void **cpuOut) {
	auto *self = static_cast<NvidiaAcceleratorCore *>(ctx);
	if (!self || !physOut || !cpuOut) {
		return false;
	}
	if (self->ptFreeCount_ == 0U) {
		if (!self->growPtSlabPool()) {
			return self->origPtAlloc_.allocPage4K
				? self->origPtAlloc_.allocPage4K(self->origPtAlloc_.ctx, physOut, cpuOut)
				: false;
		}
	}
	const PtFreeEntry e = self->ptFree_[--self->ptFreeCount_];
	*physOut = e.phys;
	*cpuOut  = e.cpu;
	return true;
}

void NvidiaAcceleratorCore::slabFreePtPage(void *ctx, uint64_t phys, void *cpu) {
	auto *self = static_cast<NvidiaAcceleratorCore *>(ctx);
	if (!self || !cpu) {
		return;
	}
	if (self->isSlabCpuPtr(cpu)) {
		if (self->ptFree_ && self->ptFreeCount_ < self->ptFreeCap_) {
			self->ptFree_[self->ptFreeCount_++] = {phys, cpu};
		}
		return;
	}
	if (self->origPtAlloc_.freePage4K) {
		self->origPtAlloc_.freePage4K(self->origPtAlloc_.ctx, phys, cpu);
	}
}

bool NvidiaAcceleratorCore::attach(
	NvidiaHal *hal,
	const NvidiaMmioOps &mmio,
	const GmmuPageAllocator &ptAlloc,
	const NvidiaBoBackingOps &boOps) {
	if (!hal) {
		lastFailStep_ = "null_hal";
		lastFailRc_   = NNV_ERR_INVALID_ARG;
		return false;
	}
	detach();
	hal_         = hal;
	mmio_        = mmio;
	origPtAlloc_ = ptAlloc;
	boOps_       = boOps;
	usePtSlabPool_ = (boOps.allocBoEx != nullptr && boOps.getPhysPages4K != nullptr && boOps.freeBo != nullptr);

	int rc = hal_->powerAndReset(mmio);
	if (rc != NNV_OK) {
		lastFailStep_ = "powerAndReset";
		lastFailRc_   = rc;
		destroyPtSlabPool();
		return false;
	}
	rc = hal_->initMemoryAndRings(mmio);
	if (rc != NNV_OK) {
		lastFailStep_ = "initMemoryAndRings";
		lastFailRc_   = rc;
		destroyPtSlabPool();
		return false;
	}
	const auto &c = hal_->caps();
	GmmuPageAllocator effPtAlloc = usePtSlabPool_
		? GmmuPageAllocator{this, slabAllocPtPage, slabFreePtPage}
		: ptAlloc;
	if (!gmmu_.init(effPtAlloc, hal_->isIoCoherent(), c.vaRangeStart, c.vaRangeEnd)) {
		lastFailStep_ = "gmmu.init";
		lastFailRc_   = NNV_ERR_NO_MEMORY;
		destroyPtSlabPool();
		return false;
	}
	if (!memory_.init(boOps, &gmmu_)) {
		lastFailStep_ = "memory.init";
		lastFailRc_   = NNV_ERR_NO_MEMORY;
		gmmu_.destroy();
		destroyPtSlabPool();
		return false;
	}
	if (!channels_.init(hal_, &gmmu_, &memory_, mmio)) {
		lastFailStep_ = "channels.init";
		lastFailRc_   = NNV_ERR_NO_MEMORY;
		memory_.shutdown();
		gmmu_.destroy();
		destroyPtSlabPool();
		return false;
	}
	if (!client_.init(hal_, &memory_, &channels_)) {
		lastFailStep_ = "client.init";
		lastFailRc_   = NNV_ERR_INVALID_ARG;
		memory_.shutdown();
		gmmu_.destroy();
		destroyPtSlabPool();
		return false;
	}
	lastFailStep_ = "ok";
	lastFailRc_   = NNV_OK;
	attached_ = true;
	if (hal_->caps().chipId == NATIVE_NV_CHIP_GA10B) {
		const uint64_t bootHz = static_cast<HalGa10b *>(hal_)->currentClockRateHz();
		const uint64_t effHz = (bootHz != 0ULL) ? bootHz : static_cast<uint64_t>(GA10B_BPMP_DEFAULT_CLK_HZ);
		updateDvfsTelemetry(false, effHz, 0U, 1U, effHz, 0U, 0U);
	}
	return true;
}

void NvidiaAcceleratorCore::invalidateTlbIfDirty() {
	if (attached_ && hal_ && hal_->caps().chipId == NATIVE_NV_CHIP_GA10B && mmio_.write32 && gmmu_.takeTlbDirty()) {
		(void)static_cast<HalGa10b *>(hal_)->invalidateMmuTlb(mmio_, gmmu_.rootPdbPhys());
	}
}

void NvidiaAcceleratorCore::flushGpuL2(bool invalidate) {
	if (attached_ && hal_ && hal_->caps().chipId == NATIVE_NV_CHIP_GA10B && mmio_.write32) {
		(void)static_cast<HalGa10b *>(hal_)->flushL2(mmio_, invalidate);
	}
}

bool NvidiaAcceleratorCore::isGrHwBusy() const {
	if (!attached_ || !hal_ || hal_->caps().chipId != NATIVE_NV_CHIP_GA10B || !mmio_.read32) {
		return false;
	}
	const uint32_t st = mmio_.read32(mmio_.ctx, 0U, GA10B_GR_STATUS);
	if ((st & 0xFFFF0000U) == 0xBADF0000U || st == 0xFFFFFFFFU) {
		return false;
	}
	return (st & 0x1U) != 0U;
}

bool NvidiaAcceleratorCore::hasHwIdleCounters() const {
	return attached_ && hal_ && hal_->caps().chipId == NATIVE_NV_CHIP_GA10B &&
	       mmio_.read32 != nullptr && mmio_.write32 != nullptr;
}

void NvidiaAcceleratorCore::initHwIdleCounters() const {
	if (hasHwIdleCounters()) {
		lockPmu();
		static_cast<HalGa10b *>(hal_)->initIdleCounters(mmio_);
		cumDevBusyCycles_      = 0ULL;
		cumGrBusyCycles_       = 0ULL;
		cumTotalCycles_        = 0ULL;
		lastPmuReadNs_         = 0ULL;
		lastValidPmuSampleNs_  = 0ULL;
		lastPmuSampleOk_       = false;
		unlockPmu();
	}
}

bool NvidiaAcceleratorCore::sampleHwIdleCounters(
	uint32_t *devBusyOut,
	uint32_t *grBusyOut,
	uint32_t *totalOut) const {
	if (!hasHwIdleCounters() || !devBusyOut || !grBusyOut || !totalOut) {
		return false;
	}
	lockPmu();
	const bool ok = static_cast<HalGa10b *>(hal_)->sampleIdleCounters(mmio_, devBusyOut, grBusyOut, totalOut);
	if (ok) {
		cumDevBusyCycles_ += *devBusyOut;
		cumGrBusyCycles_  += *grBusyOut;
		cumTotalCycles_   += *totalOut;
	}
	lastPmuSampleOk_ = ok;
	unlockPmu();
	return ok;
}

bool NvidiaAcceleratorCore::refreshPmuAccumulatorsLocked(uint64_t nowNs, uint64_t minIntervalNs) const {
	if (!hasHwIdleCounters()) {
		return false;
	}
	if (minIntervalNs > 0ULL && nowNs != 0ULL && lastPmuReadNs_ != 0ULL &&
	    nowNs >= lastPmuReadNs_ && (nowNs - lastPmuReadNs_) < minIntervalNs) {
		return lastPmuSampleOk_;
	}
	uint32_t devBusy = 0U;
	uint32_t grBusy  = 0U;
	uint32_t total   = 0U;
	const bool ok = static_cast<HalGa10b *>(hal_)->sampleIdleCounters(mmio_, &devBusy, &grBusy, &total);
	if (nowNs != 0ULL) {
		lastPmuReadNs_ = nowNs;
	}
	if (ok) {
		cumDevBusyCycles_ += devBusy;
		cumGrBusyCycles_  += grBusy;
		cumTotalCycles_   += total;
		if (nowNs != 0ULL) {
			lastValidPmuSampleNs_ = nowNs;
		}
	}
	lastPmuSampleOk_ = ok;
	return ok;
}

bool NvidiaAcceleratorCore::refreshPmuAccumulators(
	uint64_t nowNs,
	uint64_t minIntervalNs,
	uint64_t *cumDevBusyOut,
	uint64_t *cumGrBusyOut,
	uint64_t *cumTotalOut,
	bool *tailSampleOkOut) const {
	if (!hasHwIdleCounters()) {
		if (cumDevBusyOut)   *cumDevBusyOut   = 0ULL;
		if (cumGrBusyOut)    *cumGrBusyOut    = 0ULL;
		if (cumTotalOut)     *cumTotalOut     = 0ULL;
		if (tailSampleOkOut) *tailSampleOkOut = false;
		return false;
	}
	lockPmu();
	const bool ok = refreshPmuAccumulatorsLocked(nowNs, minIntervalNs);
	if (cumDevBusyOut) *cumDevBusyOut = cumDevBusyCycles_;
	if (cumGrBusyOut)  *cumGrBusyOut  = cumGrBusyCycles_;
	if (cumTotalOut)   *cumTotalOut   = cumTotalCycles_;
	unlockPmu();
	if (tailSampleOkOut) {
		*tailSampleOkOut = ok;
	}
	return ok;
}

void NvidiaAcceleratorCore::readPmuAccumulators(
	uint64_t *cumDevBusyOut,
	uint64_t *cumGrBusyOut,
	uint64_t *cumTotalOut) const {
	lockPmu();
	if (cumDevBusyOut) *cumDevBusyOut = cumDevBusyCycles_;
	if (cumGrBusyOut)  *cumGrBusyOut  = cumGrBusyCycles_;
	if (cumTotalOut)   *cumTotalOut   = cumTotalCycles_;
	unlockPmu();
}

uint64_t NvidiaAcceleratorCore::lastValidPmuSampleNs() const {
	lockPmu();
	const uint64_t ts = lastValidPmuSampleNs_;
	unlockPmu();
	return ts;
}

bool NvidiaAcceleratorCore::sampleDvfsWindow(uint64_t nowNs, NvidiaDvfsWindowSample *out) {
	if (!out) {
		return false;
	}
	*out = NvidiaDvfsWindowSample{};
	if (!attached_) {
		return false;
	}

	uint64_t dDev = 0ULL;
	uint64_t dGr  = 0ULL;
	uint64_t dTot = 0ULL;
	uint64_t subDelta = 0ULL;

	lockPmu();
	constexpr uint64_t kMinPmuSampleIntervalNs = 5000000ULL; // 5 ms dedup guard
	(void)refreshPmuAccumulatorsLocked(nowNs, kMinPmuSampleIntervalNs);
	dDev = (cumDevBusyCycles_ >= dvfsPrevDevBusyCycles_) ? (cumDevBusyCycles_ - dvfsPrevDevBusyCycles_) : 0ULL;
	dGr  = (cumGrBusyCycles_  >= dvfsPrevGrBusyCycles_)  ? (cumGrBusyCycles_  - dvfsPrevGrBusyCycles_)  : 0ULL;
	dTot = (cumTotalCycles_   >= dvfsPrevTotalCycles_)   ? (cumTotalCycles_   - dvfsPrevTotalCycles_)   : 0ULL;
	dvfsPrevDevBusyCycles_ = cumDevBusyCycles_;
	dvfsPrevGrBusyCycles_  = cumGrBusyCycles_;
	dvfsPrevTotalCycles_   = cumTotalCycles_;

	const uint64_t curSubs = __atomic_load_n(&cumSubmits_, __ATOMIC_ACQUIRE);
	subDelta = (curSubs >= dvfsPrevSubmits_) ? (curSubs - dvfsPrevSubmits_) : 0ULL;
	dvfsPrevSubmits_ = curSubs;
	unlockPmu();

	out->submitDelta = subDelta;
	out->totalCycles = dTot;
	out->grHwBusy    = isGrHwBusy();
	if (dTot > 0ULL) {
		uint64_t devPct = (dDev * 100ULL + (dTot / 2ULL)) / dTot;
		uint64_t grPct  = (dGr  * 100ULL + (dTot / 2ULL)) / dTot;
		if (devPct > 100ULL) devPct = 100ULL;
		if (grPct  > 100ULL) grPct  = 100ULL;
		out->devUtilPct      = static_cast<uint32_t>(devPct);
		out->grUtilPct       = static_cast<uint32_t>(grPct);
		out->utilPct         = (grPct > devPct) ? static_cast<uint32_t>(grPct) : static_cast<uint32_t>(devPct);
		out->hwCountersValid = true;
	} else {
		out->hwCountersValid = false;
		out->utilPct         = out->grHwBusy ? 100U : 0U;
		out->devUtilPct      = out->utilPct;
		out->grUtilPct       = out->utilPct;
	}
	return true;
}

void NvidiaAcceleratorCore::setDvfsWakeCallback(NvidiaDvfsWakeFn fn, void *ctx) {
	__atomic_store_n(&dvfsWakeCtx_, ctx, __ATOMIC_RELEASE);
	__atomic_store_n(&dvfsWakeFn_, fn, __ATOMIC_RELEASE);
}

void NvidiaAcceleratorCore::noteSubmitKickoff() {
	__atomic_fetch_add(&cumSubmits_, 1ULL, __ATOMIC_RELAXED);
	if (__atomic_load_n(&dvfsEnabled_, __ATOMIC_RELAXED) == 0U) {
		return;
	}
	// Lock-free fast path: only wake the DVFS thread when settled at OPP 0 (306 MHz).
	if (__atomic_load_n(&dvfsCurOppIdx_, __ATOMIC_ACQUIRE) == 0U &&
	    __atomic_load_n(&dvfsMaxAllowedOppIdx_, __ATOMIC_RELAXED) > 0U) {
		const uint32_t prev = __atomic_fetch_or(&dvfsBoostPending_, NNV_DVFS_BOOST_SUBMIT, __ATOMIC_ACQ_REL);
		if ((prev & (NNV_DVFS_BOOST_SUBMIT | NNV_DVFS_BOOST_DISPLAY_WAIT)) == 0U) {
			NvidiaDvfsWakeFn wake = __atomic_load_n(&dvfsWakeFn_, __ATOMIC_ACQUIRE);
			if (wake) {
				wake(__atomic_load_n(&dvfsWakeCtx_, __ATOMIC_ACQUIRE));
			}
		}
	}
}

void NvidiaAcceleratorCore::noteDisplayWait() {
	if (__atomic_load_n(&dvfsEnabled_, __ATOMIC_RELAXED) == 0U) {
		return;
	}
	const uint32_t curIdx = __atomic_load_n(&dvfsCurOppIdx_, __ATOMIC_ACQUIRE);
	const uint32_t maxIdx = __atomic_load_n(&dvfsMaxAllowedOppIdx_, __ATOMIC_RELAXED);
	if (curIdx < maxIdx) {
		const uint32_t prev = __atomic_fetch_or(&dvfsBoostPending_, NNV_DVFS_BOOST_DISPLAY_WAIT, __ATOMIC_ACQ_REL);
		if ((prev & NNV_DVFS_BOOST_DISPLAY_WAIT) == 0U) {
			NvidiaDvfsWakeFn wake = __atomic_load_n(&dvfsWakeFn_, __ATOMIC_ACQUIRE);
			if (wake) {
				wake(__atomic_load_n(&dvfsWakeCtx_, __ATOMIC_ACQUIRE));
			}
		}
	}
}

bool NvidiaAcceleratorCore::hasPendingDvfsBoost() const {
	return __atomic_load_n(&dvfsBoostPending_, __ATOMIC_ACQUIRE) != 0U;
}

uint32_t NvidiaAcceleratorCore::takePendingDvfsBoost() {
	return __atomic_exchange_n(&dvfsBoostPending_, 0U, __ATOMIC_ACQ_REL);
}

void NvidiaAcceleratorCore::updateDvfsTelemetry(
	bool enabled,
	uint64_t curClockHz,
	uint32_t curOppIdx,
	uint32_t oppCount,
	uint64_t thermalCapHz,
	uint32_t emcFloorKhz,
	uint32_t maxAllowedOppIdx) {
	__atomic_store_n(&dvfsCurClockHz_, curClockHz, __ATOMIC_RELAXED);
	__atomic_store_n(&dvfsThermalCapHz_, thermalCapHz, __ATOMIC_RELAXED);
	__atomic_store_n(&dvfsOppCount_, oppCount, __ATOMIC_RELAXED);
	__atomic_store_n(&dvfsEmcFloorKhz_, emcFloorKhz, __ATOMIC_RELAXED);
	__atomic_store_n(&dvfsMaxAllowedOppIdx_, maxAllowedOppIdx, __ATOMIC_RELAXED);
	__atomic_store_n(&dvfsCurOppIdx_, curOppIdx, __ATOMIC_RELEASE);
	if (curOppIdx > 0U) {
		// Any submit boost queued while transitioning out of OPP 0 is now satisfied.
		__atomic_fetch_and(&dvfsBoostPending_, ~static_cast<uint32_t>(NNV_DVFS_BOOST_SUBMIT), __ATOMIC_ACQ_REL);
	}
	__atomic_store_n(&dvfsEnabled_, enabled ? 1U : 0U, __ATOMIC_RELEASE);
}

void NvidiaAcceleratorCore::getDvfsTelemetry(NvidiaDvfsTelemetrySnapshot *out) const {
	if (!out) {
		return;
	}
	const uint64_t clkHz = __atomic_load_n(&dvfsCurClockHz_, __ATOMIC_RELAXED);
	const uint64_t capHz = __atomic_load_n(&dvfsThermalCapHz_, __ATOMIC_RELAXED);
	out->enabled       = (__atomic_load_n(&dvfsEnabled_, __ATOMIC_ACQUIRE) != 0U);
	out->curOppIdx     = __atomic_load_n(&dvfsCurOppIdx_, __ATOMIC_ACQUIRE);
	out->oppCount      = __atomic_load_n(&dvfsOppCount_, __ATOMIC_RELAXED);
	out->emcFloorKhz   = __atomic_load_n(&dvfsEmcFloorKhz_, __ATOMIC_RELAXED);
	out->curClockMhz   = static_cast<uint32_t>(clkHz / 1000000ULL);
	out->thermalCapMhz = static_cast<uint32_t>(capHz / 1000000ULL);
}

bool NvidiaAcceleratorCore::sampleHwUtilization(uint32_t *devicePctOut, uint32_t *rendererPctOut) const {
	if (!devicePctOut || !rendererPctOut) {
		return false;
	}
	uint32_t devBusy = 0U, grBusy = 0U, total = 0U;
	if (!sampleHwIdleCounters(&devBusy, &grBusy, &total)) {
		return false;
	}
	uint64_t devPct = (static_cast<uint64_t>(devBusy) * 100ULL + (total / 2U)) / total;
	uint64_t grPct  = (static_cast<uint64_t>(grBusy) * 100ULL + (total / 2U)) / total;
	if (devPct > 100ULL) devPct = 100ULL;
	if (grPct > 100ULL)  grPct = 100ULL;
	if (grPct > devPct)  devPct = grPct;
	*devicePctOut   = static_cast<uint32_t>(devPct);
	*rendererPctOut = static_cast<uint32_t>(grPct);
	return true;
}

void NvidiaPerfTelemetry::resetHwAccumulatorsLocked(uint64_t nowNs, NvidiaAcceleratorCore *core) {
	perfHwAccDevBusy_   = 0ULL;
	perfHwAccGrBusy_    = 0ULL;
	perfHwAccTotal_     = 0ULL;
	perfPrevCumDevBusy_ = 0ULL;
	perfPrevCumGrBusy_  = 0ULL;
	perfPrevCumTotal_   = 0ULL;
	if (core) {
		core->readPmuAccumulators(&perfPrevCumDevBusy_, &perfPrevCumGrBusy_, &perfPrevCumTotal_);
	}
	perfLastHwSampleNs_ = nowNs;
}

bool NvidiaPerfTelemetry::accumulateHwIdleLocked(
	NvidiaAcceleratorCore *core,
	uint64_t nowNs,
	bool force) {
	if (!core || !core->isAttached() || !core->hasHwIdleCounters()) {
		return false;
	}
	constexpr uint64_t kHwSampleIntervalNs = 400000000ULL; // 400 ms (< ~1.64 s 31-bit wrap at 1300.5 MHz)
	constexpr uint64_t kMinPmuSampleIntervalNs = 5000000ULL; // 5 ms dedup guard with DVFS thread
	const bool due = force || perfLastHwSampleNs_ == 0ULL ||
	                 (nowNs >= perfLastHwSampleNs_ && (nowNs - perfLastHwSampleNs_) >= kHwSampleIntervalNs);
	if (!due) {
		return false;
	}
	uint64_t cumDev = 0ULL;
	uint64_t cumGr  = 0ULL;
	uint64_t cumTot = 0ULL;
	bool tailOk = false;
	(void)core->refreshPmuAccumulators(nowNs, kMinPmuSampleIntervalNs, &cumDev, &cumGr, &cumTot, &tailOk);
	perfLastHwSampleNs_ = nowNs;
	perfHwAccDevBusy_ = (cumDev >= perfPrevCumDevBusy_) ? (cumDev - perfPrevCumDevBusy_) : 0ULL;
	perfHwAccGrBusy_  = (cumGr  >= perfPrevCumGrBusy_)  ? (cumGr  - perfPrevCumGrBusy_)  : 0ULL;
	perfHwAccTotal_   = (cumTot >= perfPrevCumTotal_)   ? (cumTot - perfPrevCumTotal_)   : 0ULL;
	return tailOk;
}

void NvidiaPerfTelemetry::recordGpuSubmitLocked(
	NvidiaAcceleratorCore *core,
	bool isGr,
	uint64_t nowNs) {
	accumulateHwIdleLocked(core, nowNs, false);
	const bool grHwBusy = (core && core->isAttached() && core->isGrHwBusy());
	constexpr uint64_t kUnwaitedTailCapNs = 300000ULL; // 300 us cap for userspace-polled submits

	// Close any previous un-waited submit interval whose GPU work already finished
	// in userspace without entering NNV_SEL_WAIT_SEM; otherwise periodic 60 Hz submits
	// would keep perf*ActiveStartNs_ open across the entire idle gap and report ~99%.
	if (perfWaiters_ == 0U && !grHwBusy) {
		if (perfDeviceActiveStartNs_ != 0ULL && nowNs > perfLastSubmitNs_ &&
		    (nowNs - perfLastSubmitNs_) > kUnwaitedTailCapNs) {
			uint64_t endNs = perfLastSubmitNs_ + kUnwaitedTailCapNs;
			if (endNs > nowNs) endNs = nowNs;
			if (endNs > perfDeviceActiveStartNs_) {
				perfDeviceBusyNs_ += (endNs - perfDeviceActiveStartNs_);
			}
			perfDeviceActiveStartNs_ = nowNs;
		}
		if (isGr && perfGrActiveStartNs_ != 0ULL && nowNs > perfLastGrSubmitNs_ &&
		    (nowNs - perfLastGrSubmitNs_) > kUnwaitedTailCapNs) {
			uint64_t endNs = perfLastGrSubmitNs_ + kUnwaitedTailCapNs;
			if (endNs > nowNs) endNs = nowNs;
			if (endNs > perfGrActiveStartNs_) {
				perfGrBusyNs_ += (endNs - perfGrActiveStartNs_);
			}
			perfGrActiveStartNs_ = nowNs;
		}
	}
	perfLastSubmitNs_ = nowNs;
	if (perfDeviceActiveStartNs_ == 0ULL) {
		perfDeviceActiveStartNs_ = nowNs;
	}
	if (isGr) {
		perfLastGrSubmitNs_ = nowNs;
		if (perfGrActiveStartNs_ == 0ULL) {
			perfGrActiveStartNs_ = nowNs;
		}
	}
}

void NvidiaPerfTelemetry::recordWaitSemBeginLocked(
	NvidiaAcceleratorCore *core,
	uint64_t nowNs) {
	const bool grHwBusy = (core && core->isAttached() && core->isGrHwBusy());
	constexpr uint64_t kStaleUnwaitedNs   = 1000000ULL; // 1 ms (< 16.6 ms / 33.3 ms 60/30 Hz gaps)
	constexpr uint64_t kUnwaitedTailCapNs = 300000ULL;  // 300 us max tail for un-waited submits
	if (perfWaiters_ == 0U && !grHwBusy) {
		if (perfDeviceActiveStartNs_ != 0ULL && nowNs > perfLastSubmitNs_ &&
		    (nowNs - perfLastSubmitNs_) > kStaleUnwaitedNs) {
			uint64_t endNs = perfLastSubmitNs_ + kUnwaitedTailCapNs;
			if (endNs > nowNs) endNs = nowNs;
			if (endNs > perfDeviceActiveStartNs_) {
				perfDeviceBusyNs_ += (endNs - perfDeviceActiveStartNs_);
			}
			perfDeviceActiveStartNs_ = 0ULL;
		}
		if (perfGrActiveStartNs_ != 0ULL && nowNs > perfLastGrSubmitNs_ &&
		    (nowNs - perfLastGrSubmitNs_) > kStaleUnwaitedNs) {
			uint64_t endNs = perfLastGrSubmitNs_ + kUnwaitedTailCapNs;
			if (endNs > nowNs) endNs = nowNs;
			if (endNs > perfGrActiveStartNs_) {
				perfGrBusyNs_ += (endNs - perfGrActiveStartNs_);
			}
			perfGrActiveStartNs_ = 0ULL;
		}
	}
	++perfWaiters_;
	if (perfDeviceActiveStartNs_ == 0ULL) {
		perfDeviceActiveStartNs_ = nowNs;
	}
	if (perfGrActiveStartNs_ == 0ULL && grHwBusy) {
		perfGrActiveStartNs_ = nowNs;
	}
}

void NvidiaPerfTelemetry::recordWaitSemEndLocked(
	NvidiaAcceleratorCore *core,
	bool waitOk,
	uint64_t nowNs) {
	accumulateHwIdleLocked(core, nowNs, false);
	const bool grHwBusy = (core && core->isAttached() && core->isGrHwBusy());
	if (perfWaiters_ > 0U) {
		--perfWaiters_;
	}
	if (perfDeviceActiveStartNs_ != 0ULL) {
		if ((waitOk || grHwBusy) && nowNs > perfDeviceActiveStartNs_) {
			perfDeviceBusyNs_ += (nowNs - perfDeviceActiveStartNs_);
		}
		perfDeviceActiveStartNs_ = (perfWaiters_ > 0U || grHwBusy) ? nowNs : 0ULL;
	}
	if (perfGrActiveStartNs_ != 0ULL) {
		if ((waitOk || grHwBusy) && nowNs > perfGrActiveStartNs_) {
			perfGrBusyNs_ += (nowNs - perfGrActiveStartNs_);
		}
		const bool keepGr = grHwBusy || (perfWaiters_ > 0U && perfLastGrSubmitNs_ >= perfLastSubmitNs_);
		perfGrActiveStartNs_ = keepGr ? nowNs : 0ULL;
	}
}

bool NvidiaPerfTelemetry::sampleStatisticsLocked(
	NvidiaAcceleratorCore *core,
	uint64_t nowNs,
	uint32_t *deviceUtilOut,
	uint32_t *rendererUtilOut,
	uint32_t *tilerUtilOut) {
	constexpr uint64_t kMinUpdateIntervalNs = 100000000ULL;  // 100 ms throttle
	constexpr uint64_t kUnwaitedTailCapNs   = 300000ULL;     // 300 us max tail for un-waited submits
	constexpr uint64_t kHwSaturateMinNs     = 1600000000ULL; // ~1.64 s 31-bit wrap at 1300.5 MHz

	if (perfLastUpdateNs_ != 0ULL && nowNs >= perfLastUpdateNs_ &&
	    (nowNs - perfLastUpdateNs_) < kMinUpdateIntervalNs) {
		return false;
	}

	const bool coreReady = (core && core->isAttached());
	const bool grHwBusy = coreReady && core->isGrHwBusy();
	const uint64_t prevHwSampleNs = (coreReady && core->hasHwIdleCounters())
		? core->lastValidPmuSampleNs()
		: perfLastHwSampleNs_;
	const bool tailSampleOk = coreReady && accumulateHwIdleLocked(core, nowNs, true);

	if (perfDeviceActiveStartNs_ != 0ULL && nowNs > perfDeviceActiveStartNs_) {
		if (perfWaiters_ > 0U || grHwBusy) {
			perfDeviceBusyNs_ += (nowNs - perfDeviceActiveStartNs_);
			perfDeviceActiveStartNs_ = nowNs;
		} else {
			uint64_t endNs = perfLastSubmitNs_ + kUnwaitedTailCapNs;
			if (endNs > nowNs) endNs = nowNs;
			if (endNs > perfDeviceActiveStartNs_) {
				perfDeviceBusyNs_ += (endNs - perfDeviceActiveStartNs_);
			}
			perfDeviceActiveStartNs_ = 0ULL;
		}
	} else if (grHwBusy && perfDeviceActiveStartNs_ == 0ULL) {
		perfDeviceActiveStartNs_ = nowNs;
	}

	if (perfGrActiveStartNs_ != 0ULL && nowNs > perfGrActiveStartNs_) {
		if (grHwBusy || (perfWaiters_ > 0U && perfLastGrSubmitNs_ >= perfLastSubmitNs_)) {
			perfGrBusyNs_ += (nowNs - perfGrActiveStartNs_);
			perfGrActiveStartNs_ = nowNs;
		} else {
			uint64_t endNs = perfLastGrSubmitNs_ + kUnwaitedTailCapNs;
			if (endNs > nowNs) endNs = nowNs;
			if (endNs > perfGrActiveStartNs_) {
				perfGrBusyNs_ += (endNs - perfGrActiveStartNs_);
			}
			perfGrActiveStartNs_ = 0ULL;
		}
	} else if (grHwBusy && perfGrActiveStartNs_ == 0ULL) {
		perfGrActiveStartNs_ = nowNs;
	}

	uint32_t deviceUtil = 0U;
	uint32_t rendererUtil = 0U;
	if (perfHwAccTotal_ > 0ULL) {
		uint64_t devPct = (perfHwAccDevBusy_ * 100ULL + (perfHwAccTotal_ / 2ULL)) / perfHwAccTotal_;
		uint64_t grPct  = (perfHwAccGrBusy_  * 100ULL + (perfHwAccTotal_ / 2ULL)) / perfHwAccTotal_;
		if (devPct > 100ULL) devPct = 100ULL;
		if (grPct > 100ULL)  grPct = 100ULL;
		if (grPct > devPct)  devPct = grPct;
		if (!tailSampleOk && !grHwBusy && perfWaiters_ == 0U &&
		    prevHwSampleNs > perfPrevWindowNs_ && nowNs > prevHwSampleNs &&
		    (nowNs - prevHwSampleNs) >= kHwSaturateMinNs) {
			const uint64_t accNs    = prevHwSampleNs - perfPrevWindowNs_;
			const uint64_t windowNs = nowNs - perfPrevWindowNs_;
			if (windowNs > accNs && accNs <= (~0ULL / 100ULL)) {
				devPct = (devPct * accNs + (windowNs / 2ULL)) / windowNs;
				grPct  = (grPct  * accNs + (windowNs / 2ULL)) / windowNs;
				if (grPct > devPct) devPct = grPct;
			}
		}
		deviceUtil   = static_cast<uint32_t>(devPct);
		rendererUtil = static_cast<uint32_t>(grPct);
		perfPrevCumDevBusy_ += perfHwAccDevBusy_;
		perfPrevCumGrBusy_  += perfHwAccGrBusy_;
		perfPrevCumTotal_   += perfHwAccTotal_;
		perfHwAccDevBusy_ = 0ULL;
		perfHwAccGrBusy_  = 0ULL;
		perfHwAccTotal_   = 0ULL;
	} else if (coreReady && core->hasHwIdleCounters() && !grHwBusy && perfWaiters_ == 0U) {
		deviceUtil   = 0U;
		rendererUtil = 0U;
	} else if (perfPrevWindowNs_ != 0ULL && nowNs > perfPrevWindowNs_) {
		const uint64_t dtNs = nowNs - perfPrevWindowNs_;
		const uint64_t devDelta = (perfDeviceBusyNs_ >= perfPrevDeviceBusyNs_)
			? (perfDeviceBusyNs_ - perfPrevDeviceBusyNs_) : 0ULL;
		const uint64_t grDelta = (perfGrBusyNs_ >= perfPrevGrBusyNs_)
			? (perfGrBusyNs_ - perfPrevGrBusyNs_) : 0ULL;
		uint64_t devPct = (devDelta * 100ULL + (dtNs / 2ULL)) / dtNs;
		uint64_t grPct  = (grDelta * 100ULL + (dtNs / 2ULL)) / dtNs;
		if (devPct > 100ULL) devPct = 100ULL;
		if (grPct > 100ULL)  grPct = 100ULL;
		if (grPct > devPct)  devPct = grPct;
		deviceUtil   = static_cast<uint32_t>(devPct);
		rendererUtil = static_cast<uint32_t>(grPct);
	}

	perfLastUpdateNs_     = nowNs;
	perfPrevWindowNs_     = nowNs;
	perfPrevDeviceBusyNs_ = perfDeviceBusyNs_;
	perfPrevGrBusyNs_     = perfGrBusyNs_;

	if (deviceUtilOut)   *deviceUtilOut   = deviceUtil;
	if (rendererUtilOut) *rendererUtilOut = rendererUtil;
	if (tilerUtilOut)    *tilerUtilOut    = rendererUtil;
	return true;
}

uint32_t NvidiaDvfsGovernor::emcFloorKhzForRateHz(uint64_t gpuRateHz) {
	constexpr uint64_t kTolHz = 1000000ULL;
	if (gpuRateHz <= GA10B_DVFS_OPP_306_MHZ + kTolHz) {
		return NNV_DVFS_EMC_FLOOR_IDLE_KHZ;
	}
	if (gpuRateHz <= GA10B_DVFS_OPP_918_MHZ + kTolHz) {
		return NNV_DVFS_EMC_FLOOR_MID_KHZ;
	}
	return NNV_DVFS_EMC_FLOOR_HIGH_KHZ;
}

bool NvidiaDvfsGovernor::init(const uint64_t *oppsHz, size_t oppCount, uint64_t initialRateHz) {
	memset(oppsHz_, 0, sizeof(oppsHz_));
	oppCount_              = 0U;
	curOppIdx_             = 0U;
	curRateHz_             = 0ULL;
	thermalCapIdx_         = 0U;
	cap90COppIdx_          = 0U;
	cap85COppIdx_          = 0U;
	boostOppIdx_           = 0U;
	committedEmcFloorKhz_  = 0U;
	lowUtilMs_             = 0ULL;
	idleMs_                = 0ULL;
	sustainedBacklogTicks_ = 0U;
	enabled_               = false;
	settledIdle_           = false;

	if (!oppsHz || oppCount == 0U) {
		return false;
	}
	if (oppCount > NNV_DVFS_MAX_OPPS) {
		oppCount = NNV_DVFS_MAX_OPPS;
	}
	for (size_t i = 0U; i < oppCount; ++i) {
		if (oppsHz[i] == 0ULL || (i > 0U && oppsHz[i] <= oppsHz[i - 1U])) {
			return false;
		}
		oppsHz_[i] = oppsHz[i];
	}
	oppCount_ = static_cast<uint32_t>(oppCount);

	constexpr uint64_t kTolHz = 1000000ULL;
	cap90COppIdx_ = 0U;
	cap85COppIdx_ = 0U;
	boostOppIdx_  = oppCount_ - 1U;
	bool foundBoost = false;
	for (uint32_t i = 0U; i < oppCount_; ++i) {
		if (oppsHz_[i] <= GA10B_DVFS_OPP_510_MHZ + kTolHz) {
			cap90COppIdx_ = i;
		}
		if (oppsHz_[i] <= GA10B_DVFS_OPP_918_MHZ + kTolHz) {
			cap85COppIdx_ = i;
		}
		if (!foundBoost && oppsHz_[i] + kTolHz >= GA10B_DVFS_OPP_918_MHZ) {
			boostOppIdx_ = i;
			foundBoost = true;
		}
	}

	thermalCapIdx_ = oppCount_ - 1U;
	uint32_t initIdx = oppCount_ - 1U;
	if (initialRateHz != 0ULL) {
		uint64_t bestDiff = ~0ULL;
		for (uint32_t i = 0U; i < oppCount_; ++i) {
			const uint64_t diff = (oppsHz_[i] > initialRateHz)
				? (oppsHz_[i] - initialRateHz)
				: (initialRateHz - oppsHz_[i]);
			if (diff < bestDiff) {
				bestDiff = diff;
				initIdx = i;
			}
		}
	}
	curOppIdx_            = initIdx;
	curRateHz_            = oppsHz_[initIdx];
	committedEmcFloorKhz_ = 0U;
	settledIdle_          = false;
	enabled_              = true;
	return true;
}

NvidiaDvfsDecision NvidiaDvfsGovernor::evaluateTick(
	const NvidiaDvfsWindowSample &sample,
	uint32_t boostFlags,
	bool tempValid,
	int32_t tempMc,
	uint64_t elapsedMs) {
	NvidiaDvfsDecision dec{};
	if (!enabled_ || oppCount_ == 0U) {
		return dec;
	}

	const uint32_t maxIdx = oppCount_ - 1U;
	// 1. Update thermal cap with hysteresis:
	//    >= 90 C -> cap 510 MHz
	//    >= 85 C -> cap 918 MHz (holds 510 MHz while cooling in [85 C, 90 C))
	//    (80 C, 85 C) -> lifts emergency 510 MHz cap to 918 MHz, holds 918 MHz
	//    <= 80 C -> restores full 1300.5 MHz
	if (tempValid) {
		if (tempMc >= NNV_DVFS_TEMP_CAP_90C_MC) {
			thermalCapIdx_ = cap90COppIdx_;
		} else if (tempMc >= NNV_DVFS_TEMP_CAP_85C_MC) {
			if (thermalCapIdx_ > cap85COppIdx_) {
				thermalCapIdx_ = cap85COppIdx_;
			}
		} else if (tempMc <= NNV_DVFS_TEMP_RESTORE_80C_MC) {
			thermalCapIdx_ = maxIdx;
		} else if (thermalCapIdx_ < cap85COppIdx_) {
			thermalCapIdx_ = cap85COppIdx_;
		}
	}

	uint32_t targetIdx = curOppIdx_;

	// 2. Instant wakeup boost flags (submit from low OPP / display fence wait).
	const bool hasDisplayBoost = (boostFlags & NNV_DVFS_BOOST_DISPLAY_WAIT) != 0U;
	const bool hasSubmitBoost  = (boostFlags & NNV_DVFS_BOOST_SUBMIT) != 0U;
	if (hasDisplayBoost) {
		targetIdx   = thermalCapIdx_;
		lowUtilMs_  = 0ULL;
		idleMs_     = 0ULL;
		settledIdle_ = false;
	} else if (hasSubmitBoost && targetIdx < boostOppIdx_) {
		targetIdx   = boostOppIdx_;
		lowUtilMs_  = 0ULL;
		idleMs_     = 0ULL;
		settledIdle_ = false;
	}

	// 3. Utilization & backlog evaluation.
	const bool highBacklog = (sample.grHwBusy && sample.utilPct > 55U);
	if (highBacklog) {
		++sustainedBacklogTicks_;
	} else {
		sustainedBacklogTicks_ = 0U;
	}

	if (sample.utilPct > 70U || sustainedBacklogTicks_ >= 2U) {
		targetIdx    = thermalCapIdx_;
		lowUtilMs_   = 0ULL;
		idleMs_      = 0ULL;
		settledIdle_ = false;
	} else if (sample.utilPct > 55U) {
		uint32_t next = targetIdx + 2U;
		if (next > maxIdx) next = maxIdx;
		if (next > targetIdx) targetIdx = next;
		lowUtilMs_   = 0ULL;
		idleMs_      = 0ULL;
		settledIdle_ = false;
	} else if (sample.utilPct > 35U) {
		uint32_t next = targetIdx + 1U;
		if (next > maxIdx) next = maxIdx;
		if (next > targetIdx) targetIdx = next;
		lowUtilMs_   = 0ULL;
		idleMs_      = 0ULL;
		settledIdle_ = false;
	} else if (targetIdx == 0U && sample.submitDelta > 0ULL) {
		// Active submissions observed while at 306 MHz -> jump to 918 MHz boost OPP.
		targetIdx    = boostOppIdx_;
		lowUtilMs_   = 0ULL;
		idleMs_      = 0ULL;
		settledIdle_ = false;
	} else if (sample.utilPct >= 20U) {
		// Steady 20..35% deadband: hold current OPP and clear step-down timers.
		lowUtilMs_   = 0ULL;
		idleMs_      = 0ULL;
		settledIdle_ = false;
	} else if (!hasDisplayBoost && !(hasSubmitBoost && elapsedMs < NNV_DVFS_ACTIVE_POLL_MS)) {
		// Hysteretic step-down:
		//   - util < 20% for 300 ms -> -1 OPP
		//   - completely idle (submitDelta == 0 && !grHwBusy && util < 3%) for 1.0 s -> 306 MHz
		const uint64_t dtMs = (elapsedMs > 0ULL) ? elapsedMs : NNV_DVFS_ACTIVE_POLL_MS;
		lowUtilMs_ += dtMs;
		const bool completelyIdle = (sample.submitDelta == 0ULL && !sample.grHwBusy && sample.utilPct < 3U);
		if (completelyIdle) {
			idleMs_ += dtMs;
		} else {
			idleMs_ = 0ULL;
		}

		if (idleMs_ >= NNV_DVFS_IDLE_FLOOR_HOLD_MS) {
			targetIdx    = 0U;
			lowUtilMs_   = 0ULL;
			settledIdle_ = true;
		} else if (lowUtilMs_ >= NNV_DVFS_STEP_DOWN_HOLD_MS) {
			if (targetIdx > 0U) {
				--targetIdx;
			}
			lowUtilMs_ = 0ULL;
			if (targetIdx == 0U && completelyIdle) {
				settledIdle_ = true;
			}
		} else if (targetIdx == 0U && completelyIdle) {
			settledIdle_ = true;
		} else {
			settledIdle_ = false;
		}
	}

	// 4. Enforce thermal ceiling unconditionally.
	if (targetIdx > thermalCapIdx_) {
		targetIdx = thermalCapIdx_;
	}
	if (targetIdx > 0U) {
		settledIdle_ = false;
	}

	const uint64_t targetHz = oppsHz_[targetIdx];
	const uint32_t targetEmcKhz = emcFloorKhzForRateHz(targetHz);

	dec.targetOppIdx      = targetIdx;
	dec.targetRateHz      = targetHz;
	dec.thermalCapOppIdx  = thermalCapIdx_;
	dec.thermalCapHz      = oppsHz_[thermalCapIdx_];
	dec.targetEmcFloorKhz = targetEmcKhz;
	dec.nextPollMs        = settledIdle_ ? NNV_DVFS_IDLE_POLL_MS : NNV_DVFS_ACTIVE_POLL_MS;
	dec.clockChanged      = (targetIdx != curOppIdx_ || targetHz != curRateHz_);
	dec.emcChanged        = (targetEmcKhz != committedEmcFloorKhz_);
	return dec;
}

void NvidiaDvfsGovernor::commitClockChange(uint32_t appliedOppIdx, uint64_t appliedRateHz) {
	if (appliedOppIdx < oppCount_) {
		curOppIdx_ = appliedOppIdx;
		curRateHz_ = (appliedRateHz != 0ULL) ? appliedRateHz : oppsHz_[appliedOppIdx];
		if (curOppIdx_ > 0U) {
			settledIdle_ = false;
		}
	}
}

void NvidiaAcceleratorCore::detach() {
	if (!attached_) {
		destroyPtSlabPool();
		return;
	}
	memory_.shutdown();
	gmmu_.destroy();
	destroyPtSlabPool();
	hal_      = nullptr;
	mmio_     = {};
	attached_ = false;
}

} // namespace unixnu::nv

#if defined(__APPLE__) && defined(KERNEL)
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" void proc_selfname(char *buf, int size);

extern "C" IOReturn native_gop_handoff_call(uint32_t op, task_t task,
                                            const void *in, size_t inSize,
                                            void *out, size_t outSize);
extern "C" IOMemoryDescriptor *native_gop_handoff_memory(void);
extern "C" int nvgpu_wait_sem_kernel_ex(const void *cpuVirtU64, uint64_t target, uint64_t timeoutNs,
                                        uint32_t clientId, uint32_t boHandle);
// Exported by OrinPlatformMisc.cpp (libOrinBoardServices.a); strong extern to
// satisfy build-nvidia-gpu-27.py's 0-weak-undefined-import gate.
extern "C" bool orin_get_gpu_temp_mc(int32_t *out_mc);

namespace {
constexpr UInt32 kNvFenceMemType      = 0x4E46564EU; // 'NVFN'
constexpr UInt32 kNvGopHandoffBase    = 0x7000U;
constexpr UInt32 kNvGopHandoffLast    = 0x7003U;
constexpr UInt32 kNvGopScanoutMemType = 0x5343U;     // 'SC' (matches NativeAdrenoScanoutType)

static inline uint64_t nvaccMonotonicNs(void) {
	uint64_t nowAbs = 0ULL;
	uint64_t nowNs = 0ULL;
	clock_get_uptime(&nowAbs);
	absolutetime_to_nanoseconds(nowAbs, &nowNs);
	return nowNs;
}

static bool nvacc_gop_wc_enabled(void) {
	static int cached = -1;
	if (cached < 0) {
		unsigned v = 0;
		cached = (PE_parse_boot_argn("legacy-gop-wc", &v, sizeof(v)) && v == 1u) ? 1 : 0;
	}
	return cached == 1;
}

static bool nvacc_debug_enabled(void) {
	static int cached = -1;
	if (cached < 0) {
		unsigned v = 0;
		cached = (PE_parse_boot_argn("nvidia-gpu-debug", &v, sizeof(v)) && v == 1u) ? 1 : 0;
	}
	return cached == 1;
}

static bool nvacc_kprintf_enabled(void) {
	static int cached = -1;
	if (cached < 0) {
		unsigned v = 0;
		cached = (PE_parse_boot_argn("nvidia-gpu-kprintf", &v, sizeof(v)) && v == 1u) ? 1 : 0;
	}
	return cached == 1;
}

#define NVACC_LOG(fmt, ...) do { \
	if (nvacc_debug_enabled()) { \
		IOLog(fmt, ##__VA_ARGS__); \
		if (nvacc_kprintf_enabled()) { \
			kprintf(fmt, ##__VA_ARGS__); \
		} \
	} \
} while (0)

#define NVACC_INFO(fmt, ...) do { \
	IOLog(fmt, ##__VA_ARGS__); \
	if (nvacc_kprintf_enabled()) { \
		kprintf(fmt, ##__VA_ARGS__); \
	} \
} while (0)

struct UserImportCtx {
	IOMemoryDescriptor *desc;
	IOMemoryMap *kmap;
	IODirection prepareDir;
	bool needsComplete;
};

static bool fetchIoMemDescPages4K(
	void *fetchCtx,
	uint64_t offsetBytes,
	uint64_t lengthBytes,
	uint64_t *outPages4K,
	size_t maxPages) {
	auto *desc = static_cast<IOMemoryDescriptor *>(fetchCtx);
	if (!desc || !outPages4K || (offsetBytes & 0xFFFULL) != 0ULL || (lengthBytes & 0xFFFULL) != 0ULL) {
		return false;
	}
	const size_t needPages = static_cast<size_t>(lengthBytes / NNV_PAGE_SIZE_4K);
	if (needPages == 0U || needPages > maxPages) {
		return false;
	}
	size_t written = 0U;
	IOByteCount pos = static_cast<IOByteCount>(offsetBytes);
	IOByteCount end = static_cast<IOByteCount>(offsetBytes + lengthBytes);
	while (pos < end) {
		IOByteCount segLen = 0U;
		uint64_t segPhys = static_cast<uint64_t>(
			desc->getPhysicalSegment(pos, &segLen, kIOMemoryMapperNone));
		if (segPhys == 0ULL || (segPhys & 0xFFFULL) != 0ULL || segLen < NNV_PAGE_SIZE_4K ||
		    segPhys >= (1ULL << 40U) || segLen > (1ULL << 40U) - segPhys) {
			return false;
		}
		IOByteCount rem = end - pos;
		if (segLen > rem) {
			segLen = rem;
		}
		for (IOByteCount s = 0U; s + NNV_PAGE_SIZE_4K <= segLen && written < needPages; s += NNV_PAGE_SIZE_4K) {
			outPages4K[written++] = segPhys + static_cast<uint64_t>(s);
		}
		pos += segLen;
	}
	return written == needPages;
}

static void releaseUserImport(void *ctx, void *, uint64_t) {
	auto *ic = static_cast<UserImportCtx *>(ctx);
	if (!ic) {
		return;
	}
	if (ic->kmap) {
		ic->kmap->release();
	}
	if (ic->desc) {
		if (ic->needsComplete) {
			ic->desc->complete(ic->prepareDir);
		}
		ic->desc->release();
	}
	IOFree(ic, sizeof(UserImportCtx));
}

static IOReturn nvStatusToIoReturn(int rc) {
	switch (rc) {
	case NNV_OK:                   return kIOReturnSuccess;
	case NNV_ERR_INVALID_ARG:      return kIOReturnBadArgument;
	case NNV_ERR_NO_MEMORY:        return kIOReturnNoMemory;
	case NNV_ERR_NOT_FOUND:        return kIOReturnNotFound;
	case NNV_ERR_BUSY:             return kIOReturnBusy;
	case NNV_ERR_TIMEOUT:          return kIOReturnTimeout;
	case NNV_ERR_HW_FAULT:         return kIOReturnDeviceError;
	case NNV_ERR_VERSION_MISMATCH: return kIOReturnUnsupportedMode;
	case NNV_ERR_UNSUPPORTED:      return kIOReturnUnsupported;
	default:                       return kIOReturnError;
	}
}
} // namespace

#define super IOAccelerator
OSDefineMetaClassAndStructors(AGXAccelerator, IOAccelerator)

static void lockRunlistCb(void *ctx)   { static_cast<AGXAccelerator *>(ctx)->lockRunlist(); }
static void unlockRunlistCb(void *ctx) { static_cast<AGXAccelerator *>(ctx)->unlockRunlist(); }
static void lockSubmitCb(void *ctx)    { static_cast<AGXAccelerator *>(ctx)->lockSubmit(); }
static void unlockSubmitCb(void *ctx)  { static_cast<AGXAccelerator *>(ctx)->unlockSubmit(); }
static void lockChanCb(void *ctx)      { static_cast<AGXAccelerator *>(ctx)->lockChan(); }
static void unlockChanCb(void *ctx)    { static_cast<AGXAccelerator *>(ctx)->unlockChan(); }
static void lockMemCb(void *ctx)       { static_cast<AGXAccelerator *>(ctx)->lockMem(); }
static void unlockMemCb(void *ctx)     { static_cast<AGXAccelerator *>(ctx)->unlockMem(); }
static void lockTlbCb(void *ctx)       { static_cast<AGXAccelerator *>(ctx)->lockTlb(); }
static void unlockTlbCb(void *ctx)     { static_cast<AGXAccelerator *>(ctx)->unlockTlb(); }
static void lockPmuCb(void *ctx)       { static_cast<AGXAccelerator *>(ctx)->lockPmu(); }
static void unlockPmuCb(void *ctx)     { static_cast<AGXAccelerator *>(ctx)->unlockPmu(); }

static AGXAccelerator *gActiveAccel = nullptr;

void AGXAccelerator::attachExternalCore(unixnu::nv::NvidiaAcceleratorCore *core) {
	externalCore_ = core;
	__atomic_store_n(&gActiveAccel, (core && core->isAttached()) ? this : nullptr, __ATOMIC_RELEASE);
	if (core && core->isAttached()) {
		unixnu::nv::NvidiaPmuLockOps pops{};
		pops.ctx    = this;
		pops.lock   = lockPmuCb;
		pops.unlock = unlockPmuCb;
		core->setPmuLockOps(pops);
		unixnu::nv::NvidiaChannelLockOps lops{};
		lops.ctx           = this;
		lops.lockRunlist   = lockRunlistCb;
		lops.unlockRunlist = unlockRunlistCb;
		lops.lockSubmit    = lockSubmitCb;
		lops.unlockSubmit  = unlockSubmitCb;
		lops.lockChan      = lockChanCb;
		lops.unlockChan    = unlockChanCb;
		lops.lockMem       = lockMemCb;
		lops.unlockMem     = unlockMemCb;
		lops.lockTlb       = lockTlbCb;
		lops.unlockTlb     = unlockTlbCb;
		core->channels().setLockOps(lops);
		// Tegra234 DT marks gpu@17000000 `dma-coherent` and nvgpu sets NVGPU_USE_COHERENT_SYSMEM:
		// GPU SYS_MEM_COHERENT reads snoop CPU caches via SCF, so CPU dc civac is redundant.
		// `nvidia-gpu-cmo=1` restores legacy per-sync CPU cache maintenance.
		unsigned cmo = 0U;
		const bool forceCmo = PE_parse_boot_argn("nvidia-gpu-cmo", &cmo, sizeof(cmo)) && cmo == 1U;
		const bool elide = core->gmmu().isIoCoherent() && !forceCmo;
		lockMem();
		core->memory().setCpuCmoElided(elide);
		unlockMem();
		lockPerf();
		core->initHwIdleCounters();
		perf_.resetHwAccumulatorsLocked(nvaccMonotonicNs(), core);
		unlockPerf();
		NVACC_INFO("NvidiaGpu: io-coherent=%d cpu-cmo=%s\n",
		           core->gmmu().isIoCoherent() ? 1 : 0, elide ? "elided" : "on");
	}
}

void AGXAccelerator::flushL2Coalesced(unixnu::nv::NvidiaAcceleratorCore *core, bool invalidate) {
	if (!core || !l2Lock_) {
		return;
	}
	const uint64_t entryAny = __atomic_load_n(&l2AnyStartSeq_, __ATOMIC_ACQUIRE);
	const uint64_t entryInv = __atomic_load_n(&l2InvStartSeq_, __ATOMIC_ACQUIRE);
	IOLockLock(l2Lock_);
	const bool covered = invalidate ? (l2InvDoneSeq_ > entryInv) : (l2AnyDoneSeq_ > entryAny);
	if (covered) {
		++l2Coalesced_;
	} else {
		const uint64_t anySeq = __atomic_add_fetch(&l2AnyStartSeq_, 1ULL, __ATOMIC_ACQ_REL);
		const uint64_t invSeq = invalidate ? __atomic_add_fetch(&l2InvStartSeq_, 1ULL, __ATOMIC_ACQ_REL) : 0ULL;
		core->flushGpuL2(invalidate);
		l2AnyDoneSeq_ = anySeq;
		if (invalidate) {
			l2InvDoneSeq_ = invSeq;
		}
		++l2Flushes_;
		if ((l2Flushes_ & 0xFFFFULL) == 0ULL) {
			NVACC_LOG("NvidiaGpu: L2 flushes=%llu coalesced=%llu\n",
			          static_cast<unsigned long long>(l2Flushes_),
			          static_cast<unsigned long long>(l2Coalesced_));
		}
	}
	IOLockUnlock(l2Lock_);
}

unixnu::nv::NvidiaAcceleratorCore *AGXAccelerator::activeCore() {
	return externalCore_;
}

void AGXAccelerator::lockRunlist() const { if (runlistLock_) IOLockLock(runlistLock_); }
void AGXAccelerator::unlockRunlist() const { if (runlistLock_) IOLockUnlock(runlistLock_); }
void AGXAccelerator::lockSubmit() const { if (submitLock_) IOLockLock(submitLock_); }
void AGXAccelerator::unlockSubmit() const { if (submitLock_) IOLockUnlock(submitLock_); }
void AGXAccelerator::lockChan() const { if (chanLock_) IOLockLock(chanLock_); }
void AGXAccelerator::unlockChan() const { if (chanLock_) IOLockUnlock(chanLock_); }
void AGXAccelerator::lockMem() const { if (memLock_) IOLockLock(memLock_); }
void AGXAccelerator::unlockMem() const { if (memLock_) IOLockUnlock(memLock_); }
void AGXAccelerator::lockTlb() const { if (tlbLock_) IOLockLock(tlbLock_); }
void AGXAccelerator::unlockTlb() const { if (tlbLock_) IOLockUnlock(tlbLock_); }
void AGXAccelerator::lockPerf() const { if (perfLock_) IOLockLock(perfLock_); }
void AGXAccelerator::unlockPerf() const { if (perfLock_) IOLockUnlock(perfLock_); }
void AGXAccelerator::lockPmu() const { if (pmuLock_) IOLockLock(pmuLock_); }
void AGXAccelerator::unlockPmu() const { if (pmuLock_) IOLockUnlock(pmuLock_); }
void AGXAccelerator::lockMeta() const { if (metaLock_) IOLockLock(metaLock_); }
void AGXAccelerator::unlockMeta() const { if (metaLock_) IOLockUnlock(metaLock_); }

void AGXAccelerator::invalidateTlbIfDirty(unixnu::nv::NvidiaAcceleratorCore *core) {
	if (!core || !core->gmmu().hasTlbDirty()) {
		return;
	}
	lockTlb();
	core->invalidateTlbIfDirty();
	unlockTlb();
}

uint32_t AGXAccelerator::defaultPriorityForProcess(const char *procName, uint32_t *timesliceUsOut) {
	uint32_t prio = NNV_PRIO_MEDIUM;
	if (procName) {
		if (strcmp(procName, "WindowServer") == 0 ||
		    strcmp(procName, "loginwindow") == 0 ||
		    strcmp(procName, "Dock") == 0 ||
		    strcmp(procName, "SystemUIServer") == 0 ||
		    strcmp(procName, "ControlCenter") == 0) {
			prio = NNV_PRIO_HIGH;
		}
	}
	if (timesliceUsOut) {
		*timesliceUsOut = unixnu::nv::NvidiaChannelManager::defaultTimesliceForPriority(prio);
	}
	return prio;
}

bool AGXAccelerator::takeDebugLogSlot() {
	lockMeta();
	bool allowed = (debugLogCount_ < 512U);
	if (allowed) {
		++debugLogCount_;
	}
	unlockMeta();
	return allowed;
}

void AGXAccelerator::setTimeoutDiagHook(TimeoutDiagHookFn fn, void *ctx) {
	lockMeta();
	timeoutDiagFn_ = fn;
	timeoutDiagCtx_ = ctx;
	unlockMeta();
}

void AGXAccelerator::maybeRunTimeoutDiag(uint32_t clientId, const char *msg) {
	if (!msg || strncmp(msg, "sem TIMEOUT", 11) != 0) {
		return;
	}
	TimeoutDiagHookFn fn = nullptr;
	void *ctx = nullptr;
	lockMeta();
	if (timeoutDiagFn_ && timeoutDiagCount_ < 4U) {
		++timeoutDiagCount_;
		fn = timeoutDiagFn_;
		ctx = timeoutDiagCtx_;
	}
	unlockMeta();
	if (fn) {
		fn(ctx, clientId);
	}
}

bool AGXAccelerator::start(IOService *provider) {
	if (!IOService::start(provider)) {
		return false;
	}
	runlistLock_ = IOLockAlloc();
	submitLock_  = IOLockAlloc();
	chanLock_    = IOLockAlloc();
	memLock_     = IOLockAlloc();
	tlbLock_     = IOLockAlloc();
	perfLock_    = IOLockAlloc();
	pmuLock_     = IOLockAlloc();
	metaLock_    = IOLockAlloc();
	l2Lock_      = IOLockAlloc();
	if (!runlistLock_ || !submitLock_ || !chanLock_ || !memLock_ ||
	    !tlbLock_ || !perfLock_ || !pmuLock_ || !metaLock_ || !l2Lock_) {
		return false;
	}
	setProperty("IOClass", "AGXAccelerator");
	setProperty("model", "NVIDIA Orin GA10B");
	setProperty("IOGLBundleName", "NativeNvidiaMetal");
	setProperty("MetalPluginName", "NativeNvidiaMetal");
	setProperty("MetalPluginClassName", "NativeNvidiaMetalDevice");
	setProperty("IOAcceleratorFamily", "Metal3");
	setProperty("UniXNU-GPU-Stack", "NativeMetal-NAK-BareMetal");
	setProperty("NativeSandboxGrantProcess",
	            "WindowServer,loginwindow,Dock,com.apple.dock.extra,Finder,SystemUIServer,"
	            "ControlCenter,MenuBarAgent,WallpaperAgent,WallpaperAerialsExtension,"
	            "WallpaperImageExtension,WallpaperVideoExtension,WallpaperTahoeExtension,"
	            "WallpaperMacintoshExtension,WallpaperSequoiaExtension,WallpaperSonomaExtension,"
	            "WallpaperDynamicExtension,wallpaperexportd,LegacyScreenSaver,"
	            "iconservicesagent,iconservicesd,NotificationCenter,Spotlight,Safari,"
	            "com.apple.WebKit.GPU,com.apple.WebKit.WebContent,talagentd,replayd,"
	            "ViewBridgeAuxiliary,TextInputMenuAgent,SystemSettings,System Settings,"
	            "CursorUIViewService,universalaccessd,WidgetRenderer,PosterBoard,ChronoCore,"
	            "UIKitSystem,QuickLookUIService,QuickLookThumbnailing,QuickLookSatellite,"
	            "Preview,Photos,Weather,Terminal,Console,Activity Monitor,"
	            "VTDecoderXPCService,mediaanalysisd,photoanalysisd,coreservicesd,lsd,screencapture");
	updatePerformanceStatistics();
	registerService();
	return true;
}

bool AGXAccelerator::accumulateHwIdleLocked(
	unixnu::nv::NvidiaAcceleratorCore *core,
	uint64_t nowNs,
	bool force) const {
	return perf_.accumulateHwIdleLocked(core, nowNs, force);
}

void AGXAccelerator::recordGpuSubmitLocked(unixnu::nv::NvidiaAcceleratorCore *core, bool isGr) {
	perf_.recordGpuSubmitLocked(core, isGr, nvaccMonotonicNs());
}

void AGXAccelerator::recordWaitSemBeginLocked(unixnu::nv::NvidiaAcceleratorCore *core) {
	perf_.recordWaitSemBeginLocked(core, nvaccMonotonicNs());
}

void AGXAccelerator::recordWaitSemEndLocked(unixnu::nv::NvidiaAcceleratorCore *core, bool waitOk) {
	perf_.recordWaitSemEndLocked(core, waitOk, nvaccMonotonicNs());
}

void AGXAccelerator::updatePerformanceStatistics() const {
	if (!perfLock_) {
		return;
	}
	const uint64_t nowNs = nvaccMonotonicNs();
	uint32_t deviceUtil = 0U;
	uint32_t rendererUtil = 0U;
	uint32_t tilerUtil = 0U;

	lockPerf();
	unixnu::nv::NvidiaAcceleratorCore *core = externalCore_;
	if (!perf_.sampleStatisticsLocked(core, nowNs, &deviceUtil, &rendererUtil, &tilerUtil)) {
		unlockPerf();
		return;
	}
	const bool coreReady = (core && core->isAttached());
	const uint64_t allocBytes = coreReady ? core->memory().allocatedBoBytes() : 0ULL;
	const uint64_t inUseBytes = coreReady ? core->memory().inUseBoBytes() : 0ULL;
	unixnu::nv::NvidiaDvfsTelemetrySnapshot dvfs{};
	if (core) {
		core->getDvfsTelemetry(&dvfs);
		if (dvfs.curClockMhz == 0U && coreReady && core->hal() &&
		    core->hal()->caps().chipId == NATIVE_NV_CHIP_GA10B) {
			const uint64_t hz = static_cast<const unixnu::nv::HalGa10b *>(core->hal())->currentClockRateHz();
			dvfs.curClockMhz = static_cast<uint32_t>(hz / 1000000ULL);
			if (dvfs.thermalCapMhz == 0U) {
				dvfs.thermalCapMhz = dvfs.curClockMhz;
			}
		}
	}
	unlockPerf();

	int32_t gpuTempMc = 0;
	const bool hasGpuTemp = orin_get_gpu_temp_mc(&gpuTempMc);

	OSDictionary *dict = OSDictionary::withCapacity(12U);
	if (!dict) {
		return;
	}
	if (OSString *s = OSString::withCString("NVIDIA Orin GA10B")) {
		dict->setObject("model", s);
		s->release();
	}
	auto putU32 = [dict](const char *key, uint32_t val) {
		if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(val), 32U)) {
			dict->setObject(key, n);
			n->release();
		}
	};
	auto putU64 = [dict](const char *key, uint64_t val) {
		if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(val), 64U)) {
			dict->setObject(key, n);
			n->release();
		}
	};
	putU32("Device Utilization %", deviceUtil);
	putU32("Renderer Utilization %", rendererUtil);
	putU32("Tiler Utilization %", tilerUtil);
	putU64("In use system memory", inUseBytes);
	putU64("Alloc system memory", allocBytes);
	putU32("Core Clock(MHz)", dvfs.curClockMhz);
	putU32("DVFS OPP", dvfs.curOppIdx);
	putU32("Thermal Cap(MHz)", dvfs.thermalCapMhz);
	if (hasGpuTemp) {
		const uint32_t tempC = (gpuTempMc >= 0) ? static_cast<uint32_t>((gpuTempMc + 500) / 1000) : 0U;
		putU32("Temperature(C)", tempC);
		putU32("GPU Temp(C)", tempC);
	}
	const_cast<AGXAccelerator *>(this)->setProperty("PerformanceStatistics", dict);
	dict->release();
}

void AGXAccelerator::stop(IOService *provider) {
	AGXAccelerator *expected = this;
	__atomic_compare_exchange_n(&gActiveAccel, &expected, nullptr, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
	if (runlistLock_) { IOLockFree(runlistLock_); runlistLock_ = nullptr; }
	if (submitLock_)  { IOLockFree(submitLock_);  submitLock_  = nullptr; }
	if (chanLock_)    { IOLockFree(chanLock_);    chanLock_    = nullptr; }
	if (memLock_)     { IOLockFree(memLock_);     memLock_     = nullptr; }
	if (tlbLock_)     { IOLockFree(tlbLock_);     tlbLock_     = nullptr; }
	if (perfLock_)    { IOLockFree(perfLock_);    perfLock_    = nullptr; }
	if (pmuLock_)     { IOLockFree(pmuLock_);     pmuLock_     = nullptr; }
	if (metaLock_)    { IOLockFree(metaLock_);    metaLock_    = nullptr; }
	if (l2Lock_)      { IOLockFree(l2Lock_);      l2Lock_      = nullptr; }
	IOService::stop(provider);
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *aKey) const {
	if (aKey) {
		if (aKey->isEqualTo("PerformanceStatistics")) {
			updatePerformanceStatistics();
		} else {
			char pname[17]{};
			if (!pluginNameLogged_ && aKey->isEqualTo("MetalPluginName")) {
				pluginNameLogged_ = true;
				proc_selfname(pname, sizeof(pname));
				NVACC_LOG("NvidiaGpu: copyProperty MetalPluginName proc=%s\n", pname);
			} else if (!pluginClassLogged_ && aKey->isEqualTo("MetalPluginClassName")) {
				pluginClassLogged_ = true;
				proc_selfname(pname, sizeof(pname));
				NVACC_LOG("NvidiaGpu: copyProperty MetalPluginClassName proc=%s\n", pname);
			}
		}
	}
	return IORegistryEntry::copyProperty(aKey);
}

OSObject *AGXAccelerator::copyProperty(const OSString *aKey) const {
	if (aKey) {
		if (aKey->isEqualTo("PerformanceStatistics")) {
			updatePerformanceStatistics();
		} else {
			char pname[17]{};
			if (!pluginNameLogged_ && aKey->isEqualTo("MetalPluginName")) {
				pluginNameLogged_ = true;
				proc_selfname(pname, sizeof(pname));
				NVACC_LOG("NvidiaGpu: copyProperty MetalPluginName proc=%s\n", pname);
			} else if (!pluginClassLogged_ && aKey->isEqualTo("MetalPluginClassName")) {
				pluginClassLogged_ = true;
				proc_selfname(pname, sizeof(pname));
				NVACC_LOG("NvidiaGpu: copyProperty MetalPluginClassName proc=%s\n", pname);
			}
		}
	}
	return IORegistryEntry::copyProperty(aKey);
}

OSObject *AGXAccelerator::copyProperty(const char *aKey) const {
	if (aKey) {
		if (strcmp(aKey, "PerformanceStatistics") == 0) {
			updatePerformanceStatistics();
		} else {
			char pname[17]{};
			if (!pluginNameLogged_ && strcmp(aKey, "MetalPluginName") == 0) {
				pluginNameLogged_ = true;
				proc_selfname(pname, sizeof(pname));
				NVACC_LOG("NvidiaGpu: copyProperty MetalPluginName proc=%s\n", pname);
			} else if (!pluginClassLogged_ && strcmp(aKey, "MetalPluginClassName") == 0) {
				pluginClassLogged_ = true;
				proc_selfname(pname, sizeof(pname));
				NVACC_LOG("NvidiaGpu: copyProperty MetalPluginClassName proc=%s\n", pname);
			}
		}
	}
	return IORegistryEntry::copyProperty(aKey);
}

bool AGXAccelerator::serializeProperties(OSSerialize *s) const {
	updatePerformanceStatistics();
	// MUST call IORegistryEntry::serializeProperties (not super::) to keep
	// IOAccelerator imports strictly limited to {gMetaClass, ctor, dtor}.
	return IORegistryEntry::serializeProperties(s);
}

IOReturn AGXAccelerator::newUserClient(
	task_t owningTask,
	void *securityID,
	UInt32 type,
	OSDictionary *properties,
	IOUserClient **handler) {
	if (!handler) {
		return kIOReturnBadArgument;
	}
	*handler = nullptr;
	char pname[17]{};
	proc_selfname(pname, sizeof(pname));
	if (type != NATIVE_NV_OPEN_TYPE_METAL) {
		lockMeta();
		bool shouldLog = (foreignOpenLogCount_ < 8U);
		if (shouldLog) {
			++foreignOpenLogCount_;
		}
		unlockMeta();
		if (shouldLog) {
			NVACC_LOG("NvidiaGpu: foreign open rejected type=0x%x proc=%s\n",
			          static_cast<unsigned>(type), pname);
		}
		return kIOReturnUnsupported;
	}

	lockMeta();
	unixnu::nv::NvidiaAcceleratorCore *core = activeCore();
	if (!core || !core->isAttached()) {
		unlockMeta();
		return kIOReturnNotReady;
	}
	uint32_t cid = nextClientId_++;
	if (cid == 0U) {
		cid = nextClientId_++;
	}
	bool firstOpen = !openedLogged_;
	openedLogged_ = true;
	unlockMeta();

	uint32_t defTimeslice = NNV_PRIO_MEDIUM_TIMESLICE_US;
	uint32_t defPrio = defaultPriorityForProcess(pname, &defTimeslice);
	(void)core->channels().setClientDefaultPriority(cid, defPrio, defTimeslice);

	auto *client = new AGXDeviceUserClient;
	if (!client) {
		return kIOReturnNoMemory;
	}
	client->setClientIdentity(cid, owningTask);
	client->setDefaultPriority(defPrio, defTimeslice);
	if (!client->initWithTask(owningTask, securityID, type, properties) ||
	    !client->attach(this) ||
	    !client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnError;
	}
	if (firstOpen) {
		NVACC_LOG("NvidiaGpu: first AGXDeviceUserClient open cid=%u type=0x%x proc=%s prio=%u ts=%uus\n",
		          cid, static_cast<unsigned>(type), pname, defPrio, defTimeslice);
	}
	*handler = client;
	return kIOReturnSuccess;
}

#undef super
#define super IOUserClient
OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient)

void AGXDeviceUserClient::setClientIdentity(uint32_t clientId, task_t owningTask) {
	clientId_   = clientId;
	owningTask_ = owningTask;
}

void AGXDeviceUserClient::setDefaultPriority(uint32_t priority, uint32_t timesliceUs) {
	defaultPriority_    = priority;
	defaultTimesliceUs_ = timesliceUs;
}

bool AGXDeviceUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) {
	owningTask_ = owningTask;
	return super::initWithTask(owningTask, securityToken, type, properties);
}

bool AGXDeviceUserClient::start(IOService *provider) {
	if (!super::start(provider)) {
		return false;
	}
	owner_ = OSDynamicCast(AGXAccelerator, provider);
	return owner_ != nullptr;
}

void AGXDeviceUserClient::stop(IOService *provider) {
	owner_ = nullptr;
	super::stop(provider);
}

IOReturn AGXDeviceUserClient::clientClose(void) {
	if (owner_ && clientId_ != 0U) {
		unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
		if (core && core->isAttached()) {
			core->channels().destroyAllForClient(clientId_);
			owner_->lockMem();
			core->memory().freeAllForClient(clientId_);
			owner_->unlockMem();
			owner_->invalidateTlbIfDirty(core);
		}
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn AGXDeviceUserClient::externalMethod(
	uint32_t selector,
	IOExternalMethodArguments *args,
	IOExternalMethodDispatch *,
	OSObject *,
	void *) {
	if (!owner_ || !args) {
		return kIOReturnBadArgument;
	}
	if (args->structureInputSize > NATIVE_NV_MIG_MAX_BYTES ||
	    args->structureOutputSize > NATIVE_NV_MIG_MAX_BYTES) {
		return kIOReturnBadArgument;
	}
	// Forward GOP GPU hand-off (fb-gpu=1) without holding driver locks, since
	// NGP_METHOD_WAIT_SWAP (0x7002) sleeps for the next offered frame.
	if (selector >= kNvGopHandoffBase && selector <= kNvGopHandoffLast) {
		if (args->structureInputDescriptor || args->structureOutputDescriptor) {
			return kIOReturnUnsupported;
		}
		if (!owningTask_) {
			return kIOReturnNotReady;
		}
		return native_gop_handoff_call(
			selector - kNvGopHandoffBase,
			owningTask_,
			args->structureInput,
			args->structureInputSize,
			args->structureOutput,
			args->structureOutputSize);
	}
	if (selector >= NNV_SEL_MAX) {
		return kIOReturnUnsupported;
	}

	if (selector == NNV_SEL_WAIT_SEM) {
		if (!args->structureInput || args->structureInputSize != sizeof(NativeNvidiaWaitSemReq) ||
		    !args->structureOutput || args->structureOutputSize < sizeof(NativeNvidiaWaitSemResp)) {
			return kIOReturnBadArgument;
		}
		NativeNvidiaWaitSemReq req{};
		NativeNvidiaWaitSemResp resp{};
		memcpy(&req, args->structureInput, sizeof(req));
		if (req.hdr.abiVersion != NATIVE_NV_ABI_VERSION) {
			resp.status = NNV_ERR_VERSION_MISMATCH;
		} else if (req.hdr.selector != selector || req.hdr.structSize != sizeof(req) ||
		           req.boHandle == 0U || (req.offsetBytes & 7ULL) != 0ULL) {
			resp.status = NNV_ERR_INVALID_ARG;
		} else {
			const uint8_t *semCpu = nullptr;
			IOMemoryDescriptor *desc = nullptr;
			unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
			if (!core || !core->isAttached()) {
				resp.status = NNV_ERR_UNSUPPORTED;
			} else {
				owner_->lockMem();
				const unixnu::nv::NvidiaBoRecord *bo = core->memory().findBo(req.boHandle);
				if (!bo || bo->ownerClientId != clientId_ || bo->imported || !bo->cpuVirt || !bo->backingObj) {
					resp.status = NNV_ERR_NOT_FOUND;
				} else if (req.offsetBytes > bo->sizeBytes || (bo->sizeBytes - req.offsetBytes) < sizeof(uint64_t)) {
					resp.status = NNV_ERR_INVALID_ARG;
				} else {
					semCpu = static_cast<const uint8_t *>(bo->cpuVirt) + req.offsetBytes;
					desc = static_cast<IOMemoryDescriptor *>(bo->backingObj);
					desc->retain();
				}
				owner_->unlockMem();
			}
			if (semCpu && desc) {
				owner_->lockPerf();
				owner_->recordWaitSemBeginLocked(core);
				owner_->unlockPerf();
				resp.status = nvgpu_wait_sem_kernel_ex(semCpu, req.targetValue, req.timeoutNs,
				                                       clientId_, req.boHandle);
				resp.completedValue = __atomic_load_n(
					reinterpret_cast<const volatile uint64_t *>(semCpu), __ATOMIC_ACQUIRE);
				owner_->lockPerf();
				owner_->recordWaitSemEndLocked(owner_->activeCore(), resp.status == NNV_OK);
				owner_->unlockPerf();
				desc->release();
			}
		}
		memcpy(args->structureOutput, &resp, sizeof(resp));
		args->structureOutputSize = sizeof(resp);
		return kIOReturnSuccess;
	}

	if (selector == NNV_SEL_DEBUG_LOG) {
		if (!args->structureInput || args->structureInputSize != sizeof(NativeNvidiaDebugLogReq)) {
			return kIOReturnBadArgument;
		}
		NativeNvidiaDebugLogReq req{};
		memcpy(&req, args->structureInput, sizeof(req));
		if (req.hdr.abiVersion != NATIVE_NV_ABI_VERSION) {
			return kIOReturnUnsupportedMode;
		}
		if (req.hdr.selector != selector || req.hdr.structSize != sizeof(req)) {
			return kIOReturnBadArgument;
		}
		if (owner_->takeDebugLogSlot()) {
			req.message[sizeof(req.message) - 1U] = '\0';
			for (size_t i = 0U; i < sizeof(req.message) - 1U && req.message[i] != '\0'; ++i) {
				unsigned char ch = static_cast<unsigned char>(req.message[i]);
				if (ch < 0x20U || ch > 0x7EU) {
					req.message[i] = ' ';
				}
			}
			NVACC_INFO("NvidiaMetal[cid=%u]: %s\n", clientId_, req.message);
			owner_->maybeRunTimeoutDiag(clientId_, req.message);
		}
		args->structureOutputSize = 0U;
		return kIOReturnSuccess;
	}

	if (selector == NNV_SEL_IMPORT_USER_RANGE) {
		if (!args->structureInput || args->structureInputSize != sizeof(NativeNvidiaImportUserRangeReq) ||
		    !args->structureOutput || args->structureOutputSize < sizeof(NativeNvidiaImportUserRangeResp)) {
			return kIOReturnBadArgument;
		}
		NativeNvidiaImportUserRangeReq req{};
		NativeNvidiaImportUserRangeResp resp{};
		memcpy(&req, args->structureInput, sizeof(req));
		const bool isGopScanout = ((req.memFlags & NNV_MEM_FLAG_GOP_SCANOUT) != 0U) &&
		                          (req.userAddr == 0ULL);
		if (req.hdr.abiVersion != NATIVE_NV_ABI_VERSION) {
			resp.status = NNV_ERR_VERSION_MISMATCH;
		} else if (req.hdr.selector != selector || req.hdr.structSize != sizeof(req) ||
		           !owningTask_ || (!isGopScanout && req.userAddr == 0ULL) || req.sizeBytes == 0ULL ||
		           (req.userAddr & 0xFFFULL) != 0ULL || (req.sizeBytes & 0xFFFULL) != 0ULL ||
		           req.sizeBytes > NATIVE_NV_MAX_BO_BYTES) {
			resp.status = NNV_ERR_INVALID_ARG;
		} else {
			auto *ic = static_cast<UserImportCtx *>(IOMalloc(sizeof(UserImportCtx)));
			if (!ic) {
				resp.status = NNV_ERR_NO_MEMORY;
			} else {
				ic->desc = nullptr;
				ic->kmap = nullptr;
				ic->prepareDir = kIODirectionInOut;
				ic->needsComplete = false;
				bool ok = false;
				bool readOnlyFallback = false;
				bool cmoElided = false;
				if (unixnu::nv::NvidiaAcceleratorCore *c0 = owner_->activeCore(); c0 && c0->isAttached()) {
					cmoElided = c0->memory().cpuCmoElided();
				}
				if (isGopScanout) {
					// Direct kernel import of the GOP scanout IODeviceMemory without
					// bouncing through a userspace VM range or cacheable kIOMapDefaultCache alias.
					ic->desc = native_gop_handoff_memory();
					if (ic->desc && ic->desc->getLength() >= req.sizeBytes) {
						ok = true;
					}
				} else {
					const bool wantReadOnly = (req.memFlags & NNV_MEM_FLAG_READ_ONLY) != 0U;
					const IODirection primaryDir = wantReadOnly ? kIODirectionOut : kIODirectionInOut;
					ic->desc = IOMemoryDescriptor::withAddressRange(
						static_cast<mach_vm_address_t>(req.userAddr),
						static_cast<mach_vm_size_t>(req.sizeBytes),
						primaryDir,
						owningTask_);
					if (ic->desc && ic->desc->prepare(primaryDir) == kIOReturnSuccess) {
						ic->prepareDir = primaryDir;
						ic->needsComplete = true;
						ok = true;
					} else if (!wantReadOnly) {
						// Support PROT_READ-only mmap'd multi-GB model files (e.g. GGUF/safetensors)
						// zero-copy by retrying with host-to-device (read-only) wiring.
						if (ic->desc) {
							ic->desc->release();
							ic->desc = nullptr;
						}
						ic->desc = IOMemoryDescriptor::withAddressRange(
							static_cast<mach_vm_address_t>(req.userAddr),
							static_cast<mach_vm_size_t>(req.sizeBytes),
							kIODirectionOut,
							owningTask_);
						if (ic->desc && ic->desc->prepare(kIODirectionOut) == kIOReturnSuccess) {
							ic->prepareDir = kIODirectionOut;
							ic->needsComplete = true;
							readOnlyFallback = true;
							ok = true;
						}
					}
					// Skip kernel KVA mapping when GA10B dma-coherency elides CPU CMO (or >64 MiB),
					// preventing kernel_map exhaustion on 4-48 GiB zero-copy imports.
					if (ok && !cmoElided && req.sizeBytes <= (64ULL << 20U)) {
						ic->kmap = ic->desc->map(kIOMapDefaultCache);
					}
				}
				if (!ok) {
					if (ic->desc) ic->desc->release();
					IOFree(ic, sizeof(UserImportCtx));
					resp.status = NNV_ERR_NO_MEMORY;
				} else {
					void *cpuVirt = ic->kmap ? reinterpret_cast<void *>(ic->kmap->getVirtualAddress()) : nullptr;
					uint32_t importFlags = isGopScanout
						? ((req.memFlags & ~NNV_MEM_FLAG_COHERENT) | NNV_MEM_FLAG_VOLATILE)
						: req.memFlags;
					if (readOnlyFallback) {
						importFlags |= NNV_MEM_FLAG_READ_ONLY;
					}
					unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
					bool needLogGop = false;
					bool needLogImp = false;
					uint64_t pa0 = 0ULL;
					uint64_t big64k = 0ULL;
					if (!core || !core->isAttached()) {
						resp.status = NNV_ERR_UNSUPPORTED;
					} else {
						owner_->lockMem();
						resp.status = core->memory().importExternalPagesStream(
							req.sizeBytes, fetchIoMemDescPages4K, ic->desc,
							cpuVirt, importFlags, req.pageSizeBytes, clientId_,
							ic, releaseUserImport,
							&resp.boHandle, &resp.gpuVa, &resp.mappedBytes);
						if (resp.status == NNV_OK) {
							const unixnu::nv::NvidiaBoRecord *impBo = core->memory().findBo(resp.boHandle);
							pa0 = impBo ? impBo->physAddr : 0ULL;
							big64k = core->gmmu().mappedBigPages64K();
							if (isGopScanout) {
								needLogGop = true;
							} else if (!firstImportLogged_) {
								firstImportLogged_ = true;
								needLogImp = true;
							}
						}
						owner_->unlockMem();
						if (resp.status == NNV_OK) {
							owner_->invalidateTlbIfDirty(core);
						}
					}
					if (needLogGop) {
						NVACC_INFO("NvidiaGpu: GOP scanout imported cid=%u bo=%u bytes=%llu va=0x%llx pa0=0x%llx\n",
						           clientId_, resp.boHandle,
						           static_cast<unsigned long long>(resp.mappedBytes),
						           static_cast<unsigned long long>(resp.gpuVa),
						           static_cast<unsigned long long>(pa0));
					} else if (needLogImp) {
						NVACC_INFO("NvidiaGpu: import cid=%u bo=%u bytes=%llu va=0x%llx ro=%d big64k=%llu\n",
						           clientId_, resp.boHandle,
						           static_cast<unsigned long long>(resp.mappedBytes),
						           static_cast<unsigned long long>(resp.gpuVa),
						           readOnlyFallback ? 1 : 0,
						           static_cast<unsigned long long>(big64k));
					}
					if (resp.status != NNV_OK) {
						releaseUserImport(ic, cpuVirt, req.sizeBytes);
					}
				}
			}
		}
		memcpy(args->structureOutput, &resp, sizeof(resp));
		args->structureOutputSize = sizeof(resp);
		return kIOReturnSuccess;
	}

	unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
	if (!core || !core->isAttached()) {
		return kIOReturnNotReady;
	}

	const bool cmoElided = core->memory().cpuCmoElided();
	size_t outLen = args->structureOutputSize;
	int rc = NNV_OK;

	// Hot path: submitGpfifo acquires only submitLock_ (+ brief chanLock_ lookup) and NEVER
	// contends with memLock_, runlistLock_, teardownChannelHw, or submitRunlist.
	if (selector == NNV_SEL_SUBMIT_GPFIFO) {
		if (!args->structureInput || args->structureInputSize != sizeof(NativeNvidiaSubmitReq) ||
		    !args->structureOutput || outLen < sizeof(NativeNvidiaSubmitResp)) {
			return kIOReturnBadArgument;
		}
		NativeNvidiaSubmitReq req{};
		NativeNvidiaSubmitResp resp{};
		memcpy(&req, args->structureInput, sizeof(req));
		uint32_t engineClass = 0U;
		if (req.hdr.abiVersion != NATIVE_NV_ABI_VERSION) {
			rc = NNV_ERR_VERSION_MISMATCH;
		} else if (req.hdr.selector != selector || req.hdr.structSize != sizeof(req)) {
			rc = NNV_ERR_INVALID_ARG;
		} else {
			rc = core->channels().submitGpfifo(req.channelHandle, req.entries, req.entryCount,
			                                   req.fenceValue, &resp.gpPut, clientId_, true, &engineClass);
		}
		resp.status = rc;
		resp.submittedFence = req.fenceValue;
		memcpy(args->structureOutput, &resp, sizeof(resp));
		outLen = sizeof(resp);
		if (rc == NNV_OK) {
			core->noteSubmitKickoff();
			const unixnu::nv::NvidiaHal *hal = core->hal();
			const bool isGr = hal &&
				(engineClass == hal->caps().class3d || engineClass == hal->caps().classCompute);
			owner_->lockPerf();
			owner_->recordGpuSubmitLocked(core, isGr);
			owner_->unlockPerf();
			if (!firstSubmitLogged_) {
				firstSubmitLogged_ = true;
				NVACC_LOG("NvidiaGpu: first submit cid=%u\n", clientId_);
			}
		}
		args->structureOutputSize = static_cast<uint32_t>(outLen);
		return kIOReturnSuccess;
	}

	// Channel lifecycle & priority selectors manage runlistLock_ -> submitLock_ -> chanLock_ -> memLock_
	// internally and release submitLock_/chanLock_/memLock_ before any hardware IODelay.
	if (selector == NNV_SEL_CREATE_CHANNEL ||
	    selector == NNV_SEL_DESTROY_CHANNEL ||
	    selector == NNV_SEL_SET_PRIORITY) {
		rc = core->client().dispatchForClient(
			clientId_, selector,
			args->structureInput, args->structureInputSize,
			args->structureOutput, &outLen);
		if (selector == NNV_SEL_SET_PRIORITY && rc == NNV_OK && args->structureInput &&
		    args->structureInputSize == sizeof(NativeNvidiaSetPriorityReq) &&
		    args->structureOutput && outLen >= sizeof(NativeNvidiaSetPriorityResp)) {
			NativeNvidiaSetPriorityReq req{};
			NativeNvidiaSetPriorityResp resp{};
			memcpy(&req, args->structureInput, sizeof(req));
			memcpy(&resp, args->structureOutput, sizeof(resp));
			if (req.channelId == NNV_PRIO_ALL_CHANNELS) {
				defaultPriority_ = resp.appliedPriority;
				defaultTimesliceUs_ = resp.appliedTimesliceUs;
			}
		}
		if (selector == NNV_SEL_CREATE_CHANNEL && rc == NNV_OK && !firstChannelLogged_) {
			firstChannelLogged_ = true;
			NVACC_LOG("NvidiaGpu: first channel create cid=%u\n", clientId_);
		}
		args->structureOutputSize = static_cast<uint32_t>(outLen);
		if (outLen > 0U && args->structureOutput != nullptr) {
			return kIOReturnSuccess;
		}
		return nvStatusToIoReturn(rc);
	}

	// Lock-free read-only selectors.
	if (selector == NNV_SEL_QUERY_CAPS || selector == NNV_SEL_WAIT_FENCE) {
		rc = core->client().dispatchForClient(
			clientId_, selector,
			args->structureInput, args->structureInputSize,
			args->structureOutput, &outLen);
		if (selector == NNV_SEL_QUERY_CAPS && rc == NNV_OK && args->structureOutput &&
		    outLen >= sizeof(NativeNvidiaCaps)) {
			auto *caps = static_cast<NativeNvidiaCaps *>(args->structureOutput);
			if (caps->ioCoherent != 0U) {
				caps->ioCoherent |= NNV_CAPS_IOCOH_COHERENT;
				if (cmoElided) {
					caps->ioCoherent |= NNV_CAPS_IOCOH_NO_CPU_CMO;
				}
			}
		}
		args->structureOutputSize = static_cast<uint32_t>(outLen);
		if (outLen > 0U && args->structureOutput != nullptr) {
			return kIOReturnSuccess;
		}
		return nvStatusToIoReturn(rc);
	}

	// Memory selectors acquire only memLock_ (never contending with submitGpfifo or runlistLock_).
	uint32_t syncFlags = 0U;
	bool syncCpuOnly = false;
	if (selector == NNV_SEL_SYNC_BO && args->structureInput &&
	    args->structureInputSize == sizeof(NativeNvidiaSyncBoReq)) {
		NativeNvidiaSyncBoReq sreq{};
		memcpy(&sreq, args->structureInput, sizeof(sreq));
		syncFlags = sreq.syncFlags;
		syncCpuOnly = (syncFlags & NNV_SYNC_FLAG_CPU_ONLY) != 0U;
		if (!cmoElided && !syncCpuOnly && (syncFlags & NNV_SYNC_FLAG_FOR_CPU) != 0U) {
			owner_->flushL2Coalesced(core, false);
		}
	}

	owner_->lockMem();
	rc = core->client().dispatchForClient(
		clientId_, selector,
		args->structureInput, args->structureInputSize,
		args->structureOutput, &outLen);
	owner_->unlockMem();

	if (selector == NNV_SEL_MAP_BO || selector == NNV_SEL_UNMAP_BO) {
		owner_->invalidateTlbIfDirty(core);
	}
	if (selector == NNV_SEL_SYNC_BO && rc == NNV_OK && !syncCpuOnly &&
	    (syncFlags & (NNV_SYNC_FLAG_FOR_GPU | NNV_SYNC_FLAG_FOR_CPU)) != 0U) {
		if (!cmoElided && (syncFlags & NNV_SYNC_FLAG_FOR_GPU) != 0U) {
			owner_->flushL2Coalesced(core, true);
		} else if (cmoElided) {
			owner_->flushL2Coalesced(core, (syncFlags & NNV_SYNC_FLAG_FOR_GPU) != 0U);
		}
	}

	args->structureOutputSize = static_cast<uint32_t>(outLen);
	// When a structured response payload carrying resp.status was written, return
	// kIOReturnSuccess so userspace reads the exact ABI status from the struct.
	if (outLen > 0U && args->structureOutput != nullptr) {
		return kIOReturnSuccess;
	}
	return nvStatusToIoReturn(rc);
}

IOReturn AGXDeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
	if (!owner_ || !options || !memory) {
		return kIOReturnBadArgument;
	}
	*memory = nullptr;
	if (type == kNvGopScanoutMemType) {
		IOMemoryDescriptor *scanout = native_gop_handoff_memory();
		if (!scanout) {
			return kIOReturnNotReady;
		}
		*memory = scanout; // already retained by native_gop_handoff_memory()
		*options = kIOMapAnywhere | (nvacc_gop_wc_enabled() ? kIOMapWriteCombineCache : kIOMapInhibitCache);
		return kIOReturnSuccess;
	}
	unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
	if (!core || !core->isAttached()) {
		return kIOReturnNotReady;
	}
	if (type == kNvFenceMemType) {
		owner_->lockMem();
		auto *desc = static_cast<IOMemoryDescriptor *>(core->memory().fencePageBackingObj());
		if (desc) {
			desc->retain();
		}
		owner_->unlockMem();
		if (!desc) {
			return kIOReturnNotReady;
		}
		*options = kIOMapAnywhere | kIOMapReadOnly;
		*memory = desc;
		return kIOReturnSuccess;
	}
	if ((type & NATIVE_NV_BO_MEM_TYPE_FLAG) != 0U) {
		uint32_t boHandle = type & ~NATIVE_NV_BO_MEM_TYPE_FLAG;
		owner_->lockMem();
		const unixnu::nv::NvidiaBoRecord *bo = core->memory().findBo(boHandle);
		IOMemoryDescriptor *desc = nullptr;
		if (bo && bo->ownerClientId == clientId_ && !bo->imported && bo->backingObj) {
			desc = static_cast<IOMemoryDescriptor *>(bo->backingObj);
			desc->retain();
		}
		owner_->unlockMem();
		if (!desc) {
			return kIOReturnNotFound;
		}
		*options = kIOMapAnywhere;
		*memory = desc;
		return kIOReturnSuccess;
	}
	return kIOReturnUnsupported;
}

extern "C" void nvidia_gpu_note_display_wait(void) {
	AGXAccelerator *accel = __atomic_load_n(&gActiveAccel, __ATOMIC_ACQUIRE);
	if (!accel) {
		return;
	}
	unixnu::nv::NvidiaAcceleratorCore *core = accel->activeCore();
	if (!core || !core->isAttached()) {
		return;
	}
	core->noteDisplayWait();
}

extern "C" void nvgpu_note_display_wait(void) {
	nvidia_gpu_note_display_wait();
}

extern "C" void nvgpu_flush_l2_for_display(void) {
	AGXAccelerator *accel = __atomic_load_n(&gActiveAccel, __ATOMIC_ACQUIRE);
	if (!accel) {
		return;
	}
	unixnu::nv::NvidiaAcceleratorCore *core = accel->activeCore();
	if (!core || !core->isAttached()) {
		return;
	}
	if (core->isGrHwBusy()) {
		core->noteDisplayWait();
	}
	accel->flushL2Coalesced(core, false);
}
#endif
