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
		lastFailStep_ = "null_hal";
		lastFailRc_   = NNV_ERR_INVALID_ARG;
		return false;
	}
	hal_ = hal;
	int rc = hal_->powerAndReset(mmio);
	if (rc != NNV_OK) {
		lastFailStep_ = "powerAndReset";
		lastFailRc_   = rc;
		return false;
	}
	rc = hal_->initMemoryAndRings(mmio);
	if (rc != NNV_OK) {
		lastFailStep_ = "initMemoryAndRings";
		lastFailRc_   = rc;
		return false;
	}
	const auto &c = hal_->caps();
	if (!gmmu_.init(ptAlloc, hal_->isIoCoherent(), c.vaRangeStart, c.vaRangeEnd)) {
		lastFailStep_ = "gmmu.init";
		lastFailRc_   = NNV_ERR_NO_MEMORY;
		return false;
	}
	if (!memory_.init(boOps, &gmmu_)) {
		lastFailStep_ = "memory.init";
		lastFailRc_   = NNV_ERR_NO_MEMORY;
		gmmu_.destroy();
		return false;
	}
	if (!channels_.init(hal_, &gmmu_, &memory_, mmio)) {
		lastFailStep_ = "channels.init";
		lastFailRc_   = NNV_ERR_NO_MEMORY;
		memory_.shutdown();
		gmmu_.destroy();
		return false;
	}
	if (!client_.init(hal_, &memory_, &channels_)) {
		lastFailStep_ = "client.init";
		lastFailRc_   = NNV_ERR_INVALID_ARG;
		memory_.shutdown();
		gmmu_.destroy();
		return false;
	}
	lastFailStep_ = "ok";
	lastFailRc_   = NNV_OK;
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
#include <IOKit/IOMemoryDescriptor.h>

namespace {
constexpr UInt32 kNvFenceMemType = 0x4E46564EU; // 'NVFN'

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

#define super IOService
OSDefineMetaClassAndStructors(AGXAccelerator, IOService)

void AGXAccelerator::attachExternalCore(unixnu::nv::NvidiaAcceleratorCore *core) {
	externalCore_ = core;
}

unixnu::nv::NvidiaAcceleratorCore *AGXAccelerator::activeCore() {
	return externalCore_ ? externalCore_ : &core_;
}

bool AGXAccelerator::start(IOService *provider) {
	if (!super::start(provider)) {
		return false;
	}
	setProperty("IOGLBundleName", "NativeNvidiaMetal");
	setProperty("MetalPluginName", "NativeNvidiaMetal");
	setProperty("MetalPluginClassName", "NativeNvidiaMetalDevice");
	setProperty("IOAcceleratorFamily", "Metal3");
	setProperty("UniXNU-GPU-Stack", "NativeMetal-NAK-BareMetal");
	setProperty("NativeSandboxGrantProcess", "WindowServer,loginwindow,Dock,Finder,SystemUIServer,ControlCenter,WallpaperAgent");
	registerService();
	return true;
}

void AGXAccelerator::stop(IOService *provider) {
	if (!externalCore_) {
		core_.detach();
	}
	super::stop(provider);
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
	if (!handler) {
		return kIOReturnBadArgument;
	}
	*handler = nullptr;
	unixnu::nv::NvidiaAcceleratorCore *core = activeCore();
	if (!core || !core->isAttached()) {
		return kIOReturnNotReady;
	}
	auto *client = new AGXDeviceUserClient;
	if (!client) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owningTask, securityID, type, nullptr) ||
	    !client->attach(this) ||
	    !client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}

#undef super
#define super IOUserClient
OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient)

bool AGXDeviceUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) {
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
	unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
	if (!core || !core->isAttached()) {
		return kIOReturnNotReady;
	}
	if (selector >= NNV_SEL_MAX) {
		return kIOReturnUnsupported;
	}
	if (args->structureInputSize > NATIVE_NV_MIG_MAX_BYTES ||
	    args->structureOutputSize > NATIVE_NV_MIG_MAX_BYTES) {
		return kIOReturnBadArgument;
	}
	size_t outLen = args->structureOutputSize;
	int rc = core->client().dispatch(
		selector,
		args->structureInput,
		args->structureInputSize,
		args->structureOutput,
		&outLen);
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
	if (type != kNvFenceMemType) {
		return kIOReturnUnsupported;
	}
	unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
	if (!core || !core->isAttached()) {
		return kIOReturnNotReady;
	}
	uint64_t fencePhys = core->memory().fencePagePhys();
	if (fencePhys == 0ULL) {
		return kIOReturnNotReady;
	}
	IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
		static_cast<IOPhysicalAddress>(fencePhys),
		sizeof(NativeNvidiaFencePage),
		kIODirectionIn);
	if (!desc) {
		return kIOReturnNoMemory;
	}
	*options = kIOMapReadOnly;
	*memory = desc;
	return kIOReturnSuccess;
}
#endif
