// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOAccelerator / AGXAccelerator core attach/detach + XNU IOKit hook.

#include "NvidiaAccelerator.h"
#include "../hal/HalGa10b.h"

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
	hal_  = hal;
	mmio_ = mmio;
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

void NvidiaAcceleratorCore::detach() {
	if (!attached_) {
		return;
	}
	memory_.shutdown();
	gmmu_.destroy();
	hal_      = nullptr;
	mmio_     = {};
	attached_ = false;
}

} // namespace unixnu::nv

#if defined(__APPLE__) && defined(KERNEL)
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" void proc_selfname(char *buf, int size);

extern "C" IOReturn native_gop_handoff_call(uint32_t op, task_t task,
                                            const void *in, size_t inSize,
                                            void *out, size_t outSize);
extern "C" IOMemoryDescriptor *native_gop_handoff_memory(void);
extern "C" int nvgpu_wait_sem_kernel(const void *cpuVirtU64, uint64_t target, uint64_t timeoutNs);

namespace {
constexpr UInt32 kNvFenceMemType      = 0x4E46564EU; // 'NVFN'
constexpr UInt32 kNvGopHandoffBase    = 0x7000U;
constexpr UInt32 kNvGopHandoffLast    = 0x7003U;
constexpr UInt32 kNvGopScanoutMemType = 0x5343U;     // 'SC' (matches NativeAdrenoScanoutType)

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
	bool needsComplete;
};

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
			ic->desc->complete(kIODirectionInOut);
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

void AGXAccelerator::attachExternalCore(unixnu::nv::NvidiaAcceleratorCore *core) {
	externalCore_ = core;
	if (core && core->isAttached()) {
		// Tegra234 DT marks gpu@17000000 `dma-coherent` and nvgpu sets NVGPU_USE_COHERENT_SYSMEM:
		// GPU SYS_MEM_COHERENT reads snoop CPU caches via SCF, so CPU dc civac is redundant.
		// `nvidia-gpu-cmo=1` restores legacy per-sync CPU cache maintenance.
		unsigned cmo = 0U;
		const bool forceCmo = PE_parse_boot_argn("nvidia-gpu-cmo", &cmo, sizeof(cmo)) && cmo == 1U;
		const bool elide = core->gmmu().isIoCoherent() && !forceCmo;
		lock();
		core->memory().setCpuCmoElided(elide);
		unlock();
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

void AGXAccelerator::lock() const {
	if (ioLock_) {
		IOLockLock(ioLock_);
	}
}

void AGXAccelerator::unlock() const {
	if (ioLock_) {
		IOLockUnlock(ioLock_);
	}
}

bool AGXAccelerator::takeDebugLogSlot() {
	lock();
	bool allowed = (debugLogCount_ < 512U);
	if (allowed) {
		++debugLogCount_;
	}
	unlock();
	return allowed;
}

void AGXAccelerator::setTimeoutDiagHook(TimeoutDiagHookFn fn, void *ctx) {
	lock();
	timeoutDiagFn_ = fn;
	timeoutDiagCtx_ = ctx;
	unlock();
}

void AGXAccelerator::maybeRunTimeoutDiag(uint32_t clientId, const char *msg) {
	if (!msg || strncmp(msg, "sem TIMEOUT", 11) != 0) {
		return;
	}
	TimeoutDiagHookFn fn = nullptr;
	void *ctx = nullptr;
	lock();
	if (timeoutDiagFn_ && timeoutDiagCount_ < 4U) {
		++timeoutDiagCount_;
		fn = timeoutDiagFn_;
		ctx = timeoutDiagCtx_;
	}
	unlock();
	if (fn) {
		fn(ctx, clientId);
	}
}

bool AGXAccelerator::start(IOService *provider) {
	if (!IOService::start(provider)) {
		return false;
	}
	ioLock_ = IOLockAlloc();
	l2Lock_ = IOLockAlloc();
	if (!ioLock_ || !l2Lock_) {
		return false;
	}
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
	registerService();
	return true;
}

void AGXAccelerator::stop(IOService *provider) {
	if (ioLock_) {
		IOLockFree(ioLock_);
		ioLock_ = nullptr;
	}
	if (l2Lock_) {
		IOLockFree(l2Lock_);
		l2Lock_ = nullptr;
	}
	IOService::stop(provider);
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *aKey) const {
	if (aKey) {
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
	return IORegistryEntry::copyProperty(aKey);
}

OSObject *AGXAccelerator::copyProperty(const OSString *aKey) const {
	if (aKey) {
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
	return IORegistryEntry::copyProperty(aKey);
}

OSObject *AGXAccelerator::copyProperty(const char *aKey) const {
	if (aKey) {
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
	return IORegistryEntry::copyProperty(aKey);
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
		lock();
		bool shouldLog = (foreignOpenLogCount_ < 8U);
		if (shouldLog) {
			++foreignOpenLogCount_;
		}
		unlock();
		if (shouldLog) {
			NVACC_LOG("NvidiaGpu: foreign open rejected type=0x%x proc=%s\n",
			          static_cast<unsigned>(type), pname);
		}
		return kIOReturnUnsupported;
	}

	lock();
	unixnu::nv::NvidiaAcceleratorCore *core = activeCore();
	if (!core || !core->isAttached()) {
		unlock();
		return kIOReturnNotReady;
	}
	uint32_t cid = nextClientId_++;
	if (cid == 0U) {
		cid = nextClientId_++;
	}
	bool firstOpen = !openedLogged_;
	openedLogged_ = true;
	unlock();

	auto *client = new AGXDeviceUserClient;
	if (!client) {
		return kIOReturnNoMemory;
	}
	client->setClientIdentity(cid, owningTask);
	if (!client->initWithTask(owningTask, securityID, type, properties) ||
	    !client->attach(this) ||
	    !client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnError;
	}
	if (firstOpen) {
		NVACC_LOG("NvidiaGpu: first AGXDeviceUserClient open cid=%u type=0x%x proc=%s\n",
		          cid, static_cast<unsigned>(type), pname);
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
		owner_->lock();
		unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
		if (core && core->isAttached()) {
			core->channels().destroyAllForClient(clientId_);
			core->memory().freeAllForClient(clientId_);
			core->invalidateTlbIfDirty();
		}
		owner_->unlock();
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
	// Forward GOP GPU hand-off (fb-gpu=1) without holding owner_->lock(), since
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
			owner_->lock();
			unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
			if (!core || !core->isAttached()) {
				resp.status = NNV_ERR_UNSUPPORTED;
			} else {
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
			}
			owner_->unlock();
			if (semCpu && desc) {
				resp.status = nvgpu_wait_sem_kernel(semCpu, req.targetValue, req.timeoutNs);
				resp.completedValue = __atomic_load_n(
					reinterpret_cast<const volatile uint64_t *>(semCpu), __ATOMIC_ACQUIRE);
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
		           req.sizeBytes > (256ULL << 20U)) {
			resp.status = NNV_ERR_INVALID_ARG;
		} else {
			size_t pageCount = static_cast<size_t>(req.sizeBytes / NNV_PAGE_SIZE_4K);
			auto *pages = static_cast<uint64_t *>(IOMalloc(pageCount * sizeof(uint64_t)));
			auto *ic = static_cast<UserImportCtx *>(IOMalloc(sizeof(UserImportCtx)));
			if (!pages || !ic) {
				if (pages) IOFree(pages, pageCount * sizeof(uint64_t));
				if (ic) IOFree(ic, sizeof(UserImportCtx));
				resp.status = NNV_ERR_NO_MEMORY;
			} else {
				ic->desc = nullptr;
				ic->kmap = nullptr;
				ic->needsComplete = false;
				bool ok = false;
				if (isGopScanout) {
					// Direct kernel import of the GOP scanout IODeviceMemory without
					// bouncing through a userspace VM range or cacheable kIOMapDefaultCache alias.
					ic->desc = native_gop_handoff_memory();
					if (ic->desc && ic->desc->getLength() >= req.sizeBytes) {
						ok = true;
						for (size_t i = 0U; i < pageCount; ++i) {
							IOByteCount segLen = 0U;
							uint64_t pa = static_cast<uint64_t>(
								ic->desc->getPhysicalSegment(static_cast<IOByteCount>(i * NNV_PAGE_SIZE_4K),
								                             &segLen, kIOMemoryMapperNone));
							if (pa == 0ULL || (pa & 0xFFFULL) != 0ULL || segLen < NNV_PAGE_SIZE_4K) {
								ok = false;
								break;
							}
							pages[i] = pa;
						}
					}
				} else {
					ic->desc = IOMemoryDescriptor::withAddressRange(
						static_cast<mach_vm_address_t>(req.userAddr),
						static_cast<mach_vm_size_t>(req.sizeBytes),
						kIODirectionInOut,
						owningTask_);
					if (ic->desc && ic->desc->prepare(kIODirectionInOut) == kIOReturnSuccess) {
						ic->needsComplete = true;
						ic->kmap = ic->desc->map(kIOMapDefaultCache);
						ok = true;
						for (size_t i = 0U; i < pageCount; ++i) {
							IOByteCount segLen = 0U;
							uint64_t pa = static_cast<uint64_t>(
								ic->desc->getPhysicalSegment(static_cast<IOByteCount>(i * NNV_PAGE_SIZE_4K),
								                             &segLen, kIOMemoryMapperNone));
							if (pa == 0ULL || (pa & 0xFFFULL) != 0ULL || segLen < NNV_PAGE_SIZE_4K) {
								ok = false;
								break;
							}
							pages[i] = pa;
						}
						if (!ok) {
							if (ic->kmap) { ic->kmap->release(); ic->kmap = nullptr; }
							ic->desc->complete(kIODirectionInOut);
							ic->needsComplete = false;
						}
					}
				}
				if (!ok) {
					if (ic->desc) ic->desc->release();
					IOFree(ic, sizeof(UserImportCtx));
					IOFree(pages, pageCount * sizeof(uint64_t));
					resp.status = NNV_ERR_NO_MEMORY;
				} else {
					void *cpuVirt = ic->kmap ? reinterpret_cast<void *>(ic->kmap->getVirtualAddress()) : nullptr;
					const uint32_t importFlags = isGopScanout
						? (req.memFlags | NNV_MEM_FLAG_VOLATILE)
						: req.memFlags;
					const uint64_t pa0 = pages[0];
					owner_->lock();
					unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
					if (!core || !core->isAttached()) {
						resp.status = NNV_ERR_UNSUPPORTED;
					} else {
						resp.status = core->memory().importExternalPages(
							pages, pageCount, cpuVirt, importFlags, clientId_,
							ic, releaseUserImport,
							&resp.boHandle, &resp.gpuVa, &resp.mappedBytes);
						if (resp.status == NNV_OK) {
							core->invalidateTlbIfDirty();
							if (isGopScanout) {
								NVACC_INFO("NvidiaGpu: GOP scanout imported cid=%u bo=%u bytes=%llu va=0x%llx pa0=0x%llx\n",
								           clientId_, resp.boHandle,
								           static_cast<unsigned long long>(resp.mappedBytes),
								           static_cast<unsigned long long>(resp.gpuVa),
								           static_cast<unsigned long long>(pa0));
							} else if (!firstImportLogged_) {
								firstImportLogged_ = true;
								NVACC_LOG("NvidiaGpu: first import cid=%u bo=%u bytes=%llu va=0x%llx\n",
								          clientId_, resp.boHandle,
								          static_cast<unsigned long long>(resp.mappedBytes),
								          static_cast<unsigned long long>(resp.gpuVa));
							}
						}
					}
					owner_->unlock();
					IOFree(pages, pageCount * sizeof(uint64_t));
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

	owner_->lock();
	unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
	if (!core || !core->isAttached()) {
		owner_->unlock();
		return kIOReturnNotReady;
	}
	uint32_t syncFlags = 0U;
	bool syncCpuOnly = false;
	const bool cmoElided = core->memory().cpuCmoElided();
	if (selector == NNV_SEL_SYNC_BO && args->structureInput &&
	    args->structureInputSize == sizeof(NativeNvidiaSyncBoReq)) {
		NativeNvidiaSyncBoReq sreq{};
		memcpy(&sreq, args->structureInput, sizeof(sreq));
		syncFlags = sreq.syncFlags;
		syncCpuOnly = (syncFlags & NNV_SYNC_FLAG_CPU_ONLY) != 0U;
		if (!cmoElided && !syncCpuOnly && (syncFlags & NNV_SYNC_FLAG_FOR_CPU) != 0U) {
			core->flushGpuL2(false);
		}
	}
	size_t outLen = args->structureOutputSize;
	int rc = core->client().dispatchForClient(
		clientId_,
		selector,
		args->structureInput,
		args->structureInputSize,
		args->structureOutput,
		&outLen);
	if (!cmoElided && selector == NNV_SEL_SYNC_BO && rc == NNV_OK && !syncCpuOnly &&
	    (syncFlags & NNV_SYNC_FLAG_FOR_GPU) != 0U) {
		core->flushGpuL2(true);
	}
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
	if (selector == NNV_SEL_MAP_BO || selector == NNV_SEL_UNMAP_BO) {
		core->invalidateTlbIfDirty();
	}
	bool logCh = (selector == NNV_SEL_CREATE_CHANNEL && rc == NNV_OK && !firstChannelLogged_);
	bool logSub = (selector == NNV_SEL_SUBMIT_GPFIFO && rc == NNV_OK && !firstSubmitLogged_);
	if (logCh) firstChannelLogged_ = true;
	if (logSub) firstSubmitLogged_ = true;
	owner_->unlock();

	// CMO-elided mode: the BO lookup/validation above was cheap (no dc civac); do the GA10B
	// L2 flush outside the global ioLock_ so it never serializes behind alloc/map/submit.
	if (cmoElided && selector == NNV_SEL_SYNC_BO && rc == NNV_OK && !syncCpuOnly &&
	    (syncFlags & (NNV_SYNC_FLAG_FOR_GPU | NNV_SYNC_FLAG_FOR_CPU)) != 0U) {
		owner_->flushL2Coalesced(core, (syncFlags & NNV_SYNC_FLAG_FOR_GPU) != 0U);
	}

	if (logCh) {
		NVACC_LOG("NvidiaGpu: first channel create cid=%u\n", clientId_);
	}
	if (logSub) {
		NVACC_LOG("NvidiaGpu: first submit cid=%u\n", clientId_);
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
	owner_->lock();
	unixnu::nv::NvidiaAcceleratorCore *core = owner_->activeCore();
	if (!core || !core->isAttached()) {
		owner_->unlock();
		return kIOReturnNotReady;
	}
	if (type == kNvFenceMemType) {
		auto *desc = static_cast<IOMemoryDescriptor *>(core->memory().fencePageBackingObj());
		if (desc) {
			desc->retain();
		}
		owner_->unlock();
		if (!desc) {
			return kIOReturnNotReady;
		}
		*options = kIOMapAnywhere | kIOMapReadOnly;
		*memory = desc;
		return kIOReturnSuccess;
	}
	if ((type & NATIVE_NV_BO_MEM_TYPE_FLAG) != 0U) {
		uint32_t boHandle = type & ~NATIVE_NV_BO_MEM_TYPE_FLAG;
		const unixnu::nv::NvidiaBoRecord *bo = core->memory().findBo(boHandle);
		IOMemoryDescriptor *desc = nullptr;
		if (bo && bo->ownerClientId == clientId_ && !bo->imported && bo->backingObj) {
			desc = static_cast<IOMemoryDescriptor *>(bo->backingObj);
			desc->retain();
		}
		owner_->unlock();
		if (!desc) {
			return kIOReturnNotFound;
		}
		*options = kIOMapAnywhere;
		*memory = desc;
		return kIOReturnSuccess;
	}
	owner_->unlock();
	return kIOReturnUnsupported;
}
#endif
