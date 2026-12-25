// SPDX-License-Identifier: BSD-2-Clause-Patent
// MIG-safe IOConnect selector dispatcher implementation.

#include "NvidiaClient.h"

#include <string.h>

namespace unixnu::nv {

bool NvidiaClient::init(NvidiaHal *hal, NvidiaMemoryManager *mem, NvidiaChannelManager *ch) {
	if (!hal || !mem || !ch) {
		return false;
	}
	hal_ = hal;
	mem_ = mem;
	ch_  = ch;
	return true;
}

int NvidiaClient::validateHeader(const void *inBuf, size_t inSize, uint32_t selector, size_t exactSize) const {
	if (!inBuf || inSize > NATIVE_NV_MIG_MAX_BYTES || inSize < sizeof(NativeNvidiaHeader) || inSize != exactSize) {
		return NNV_ERR_INVALID_ARG;
	}
	NativeNvidiaHeader hdr{};
	memcpy(&hdr, inBuf, sizeof(hdr));
	if (hdr.abiVersion != NATIVE_NV_ABI_VERSION) {
		return NNV_ERR_VERSION_MISMATCH;
	}
	if (hdr.selector != selector || hdr.structSize != exactSize) {
		return NNV_ERR_INVALID_ARG;
	}
	return NNV_OK;
}

int NvidiaClient::dispatch(uint32_t selector, const void *inBuf, size_t inSize, void *outBuf, size_t *outSizeInOut) {
	return dispatchForClient(0U, selector, inBuf, inSize, outBuf, outSizeInOut);
}

int NvidiaClient::dispatchForClient(uint32_t clientId, uint32_t selector, const void *inBuf, size_t inSize, void *outBuf, size_t *outSizeInOut) {
	if (!hal_ || !mem_ || !ch_ || selector >= NNV_SEL_MAX) {
		return NNV_ERR_INVALID_ARG;
	}
	bool enforceOwner = (clientId != 0U);
	size_t outCap = outSizeInOut ? *outSizeInOut : 0U;

	switch (selector) {
	case NNV_SEL_QUERY_CAPS: {
		if (!outBuf || outCap < sizeof(NativeNvidiaCaps)) {
			return NNV_ERR_INVALID_ARG;
		}
		memcpy(outBuf, &hal_->caps(), sizeof(NativeNvidiaCaps));
		*outSizeInOut = sizeof(NativeNvidiaCaps);
		return NNV_OK;
	}
	case NNV_SEL_ALLOC_BO: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaAllocBoReq));
		if (rc != NNV_OK || !outBuf || outCap < sizeof(NativeNvidiaAllocBoResp)) {
			return (rc != NNV_OK) ? rc : NNV_ERR_INVALID_ARG;
		}
		NativeNvidiaAllocBoReq req{};
		NativeNvidiaAllocBoResp resp{};
		memcpy(&req, inBuf, sizeof(req));
		resp.status = mem_->allocBo(req.sizeBytes, req.memFlags, req.alignBytes,
		                            &resp.boHandle, &resp.allocatedBytes, &resp.physAddrHint,
		                            clientId);
		memcpy(outBuf, &resp, sizeof(resp));
		*outSizeInOut = sizeof(resp);
		return resp.status;
	}
	case NNV_SEL_FREE_BO: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaFreeBoReq));
		if (rc != NNV_OK) return rc;
		NativeNvidiaFreeBoReq req{};
		memcpy(&req, inBuf, sizeof(req));
		if (outSizeInOut) *outSizeInOut = 0U;
		return mem_->freeBo(req.boHandle, clientId, enforceOwner);
	}
	case NNV_SEL_MAP_BO: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaMapBoReq));
		if (rc != NNV_OK || !outBuf || outCap < sizeof(NativeNvidiaMapBoResp)) {
			return (rc != NNV_OK) ? rc : NNV_ERR_INVALID_ARG;
		}
		NativeNvidiaMapBoReq req{};
		NativeNvidiaMapBoResp resp{};
		memcpy(&req, inBuf, sizeof(req));
		resp.status = mem_->mapBo(req.boHandle, req.pageSizeBytes, req.requestedGpuVa,
		                          req.offsetBytes, req.lengthBytes, req.mapFlags,
		                          &resp.gpuVa, &resp.mappedBytes, clientId, enforceOwner);
		memcpy(outBuf, &resp, sizeof(resp));
		*outSizeInOut = sizeof(resp);
		return resp.status;
	}
	case NNV_SEL_UNMAP_BO: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaUnmapBoReq));
		if (rc != NNV_OK) return rc;
		NativeNvidiaUnmapBoReq req{};
		memcpy(&req, inBuf, sizeof(req));
		if (outSizeInOut) *outSizeInOut = 0U;
		return mem_->unmapBo(req.gpuVa, req.lengthBytes, clientId, enforceOwner);
	}
	case NNV_SEL_CREATE_CHANNEL: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaCreateChannelReq));
		if (rc != NNV_OK || !outBuf || outCap < sizeof(NativeNvidiaCreateChannelResp)) {
			return (rc != NNV_OK) ? rc : NNV_ERR_INVALID_ARG;
		}
		NativeNvidiaCreateChannelReq req{};
		NativeNvidiaCreateChannelResp resp{};
		memcpy(&req, inBuf, sizeof(req));
		resp.fenceSlot = req.fenceSlot;
		resp.status = ch_->createChannel(req.engineClass, req.gpfifoEntries, req.fenceSlot,
		                                 &resp.channelHandle, &resp.hwChannelId,
		                                 &resp.gpfifoGpuVa, &resp.userdGpuVa, clientId);
		memcpy(outBuf, &resp, sizeof(resp));
		*outSizeInOut = sizeof(resp);
		return resp.status;
	}
	case NNV_SEL_DESTROY_CHANNEL: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaDestroyChannelReq));
		if (rc != NNV_OK) return rc;
		NativeNvidiaDestroyChannelReq req{};
		memcpy(&req, inBuf, sizeof(req));
		if (outSizeInOut) *outSizeInOut = 0U;
		return ch_->destroyChannel(req.channelHandle, clientId, enforceOwner);
	}
	case NNV_SEL_SUBMIT_GPFIFO: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaSubmitReq));
		if (rc != NNV_OK || !outBuf || outCap < sizeof(NativeNvidiaSubmitResp)) {
			return (rc != NNV_OK) ? rc : NNV_ERR_INVALID_ARG;
		}
		NativeNvidiaSubmitReq req{};
		NativeNvidiaSubmitResp resp{};
		memcpy(&req, inBuf, sizeof(req));
		resp.status = ch_->submitGpfifo(req.channelHandle, req.entries, req.entryCount,
		                                req.fenceValue, &resp.gpPut, clientId, enforceOwner);
		resp.submittedFence = req.fenceValue;
		memcpy(outBuf, &resp, sizeof(resp));
		*outSizeInOut = sizeof(resp);
		return resp.status;
	}
	case NNV_SEL_WAIT_FENCE: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaWaitFenceReq));
		if (rc != NNV_OK || !outBuf || outCap < sizeof(NativeNvidiaWaitFenceResp)) {
			return (rc != NNV_OK) ? rc : NNV_ERR_INVALID_ARG;
		}
		NativeNvidiaWaitFenceReq req{};
		NativeNvidiaWaitFenceResp resp{};
		memcpy(&req, inBuf, sizeof(req));
		const NativeNvidiaFencePage *fp = mem_->fencePage();
		if (!fp || req.fenceSlot >= NATIVE_NV_FENCE_SLOTS) {
			resp.status = NNV_ERR_INVALID_ARG;
		} else {
			resp.completedValue = fp->completed[req.fenceSlot];
			resp.status = (resp.completedValue >= req.targetValue) ? NNV_OK : NNV_ERR_TIMEOUT;
		}
		memcpy(outBuf, &resp, sizeof(resp));
		*outSizeInOut = sizeof(resp);
		return resp.status;
	}
	case NNV_SEL_IMPORT_USER_RANGE: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaImportUserRangeReq));
		if (rc != NNV_OK) return rc;
		if (!outBuf || outCap < sizeof(NativeNvidiaImportUserRangeResp)) {
			return NNV_ERR_UNSUPPORTED;
		}
		NativeNvidiaImportUserRangeResp resp{};
		resp.status = NNV_ERR_UNSUPPORTED;
		memcpy(outBuf, &resp, sizeof(resp));
		*outSizeInOut = sizeof(resp);
		return NNV_ERR_UNSUPPORTED;
	}
	case NNV_SEL_SYNC_BO: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaSyncBoReq));
		if (rc != NNV_OK || !outBuf || outCap < sizeof(NativeNvidiaSyncBoResp)) {
			return (rc != NNV_OK) ? rc : NNV_ERR_INVALID_ARG;
		}
		NativeNvidiaSyncBoReq req{};
		NativeNvidiaSyncBoResp resp{};
		memcpy(&req, inBuf, sizeof(req));
		resp.status = mem_->syncBo(req.boHandle, req.syncFlags, req.offsetBytes, req.lengthBytes,
		                           clientId, enforceOwner);
		memcpy(outBuf, &resp, sizeof(resp));
		*outSizeInOut = sizeof(resp);
		return resp.status;
	}
	case NNV_SEL_DEBUG_LOG: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaDebugLogReq));
		if (rc != NNV_OK) return rc;
		if (outSizeInOut) *outSizeInOut = 0U;
		return NNV_OK;
	}
	case NNV_SEL_WAIT_SEM: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaWaitSemReq));
		if (rc != NNV_OK || !outBuf || outCap < sizeof(NativeNvidiaWaitSemResp)) {
			return (rc != NNV_OK) ? rc : NNV_ERR_INVALID_ARG;
		}
		// Kernel IRQ wait is dispatched directly in AGXDeviceUserClient::externalMethod
		// (outside locks via nvgpu_wait_sem_kernel). Host fallback returns UNSUPPORTED.
		NativeNvidiaWaitSemResp resp{};
		resp.status = NNV_ERR_UNSUPPORTED;
		memcpy(outBuf, &resp, sizeof(resp));
		*outSizeInOut = sizeof(resp);
		return NNV_ERR_UNSUPPORTED;
	}
	case NNV_SEL_SET_PRIORITY: {
		int rc = validateHeader(inBuf, inSize, selector, sizeof(NativeNvidiaSetPriorityReq));
		if (rc != NNV_OK || !outBuf || outCap < sizeof(NativeNvidiaSetPriorityResp)) {
			return (rc != NNV_OK) ? rc : NNV_ERR_INVALID_ARG;
		}
		NativeNvidiaSetPriorityReq req{};
		NativeNvidiaSetPriorityResp resp{};
		memcpy(&req, inBuf, sizeof(req));
		resp.status = ch_->setPriority(req.channelId, req.priority, req.timesliceUs,
		                               &resp.appliedPriority, &resp.appliedTimesliceUs,
		                               clientId, enforceOwner);
		memcpy(outBuf, &resp, sizeof(resp));
		*outSizeInOut = sizeof(resp);
		return resp.status;
	}
	default:
		return NNV_ERR_UNSUPPORTED;
	}
}

} // namespace unixnu::nv
