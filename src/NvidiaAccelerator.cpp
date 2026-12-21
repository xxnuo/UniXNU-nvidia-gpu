// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOAccelerator / AGXAccelerator core attach/detach + XNU IOKit hook.

#include "NvidiaAccelerator.h"

namespace unixnu::nv {

bool NvidiaAcceleratorCore::attach(
	NvidiaHal *hal,
	const NvidiaMmioOps &mmio,
	const GmmuPageAllocator &ptAlloc,
	const NvidiaBoBackingOps &boOps) {
	if (!hal) {
		return false;
	}
	hal_ = hal;
	if (hal_->powerAndReset(mmio) != NNV_OK) {
		return false;
	}
	if (hal_->initMemoryAndRings(mmio) != NNV_OK) {
		return false;
	}
	const auto &c = hal_->caps();
	if (!gmmu_.init(ptAlloc, hal_->isIoCoherent(), c.vaRangeStart, c.vaRangeEnd)) {
		return false;
	}
	if (!memory_.init(boOps, &gmmu_)) {
		gmmu_.destroy();
		return false;
	}
	if (!channels_.init(hal_, &gmmu_, &memory_, mmio)) {
		memory_.shutdown();
		gmmu_.destroy();
		return false;
	}
	if (!client_.init(hal_, &memory_, &channels_)) {
		memory_.shutdown();
		gmmu_.destroy();
		return false;
	}
	attached_ = true;
	return true;
}

void NvidiaAcceleratorCore::detach() {
	if (!attached_) {
		return;
	}
	memory_.shutdown();
	gmmu_.destroy();
	hal_      = nullptr;
	attached_ = false;
}

} // namespace unixnu::nv

#if defined(__APPLE__) && defined(KERNEL)
#include <IOKit/IOLib.h>

#define super IOService
OSDefineMetaClassAndStructors(AGXAccelerator, IOService)

bool AGXAccelerator::start(IOService *provider) {
	if (!super::start(provider)) {
		return false;
	}
	setProperty("IOAcceleratorFamily", "Metal3");
	setProperty("UniXNU-GPU-Stack", "NativeMetal-NAK-BareMetal");
	registerService();
	return true;
}

void AGXAccelerator::stop(IOService *provider) {
	core_.detach();
	super::stop(provider);
}

IOReturn AGXAccelerator::newUserClient(task_t, void *, UInt32, IOUserClient **handler) {
	if (handler) {
		*handler = nullptr;
	}
	return kIOReturnUnsupported;
}
#endif
