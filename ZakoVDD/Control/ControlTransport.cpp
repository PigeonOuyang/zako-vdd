#include "ControlTransport.h"

#include "CommandDispatcher.h"
#include "..\Device\IndirectDeviceContextWrapper.h"
#include "..\Logging\Logger.h"
#include "..\Util\RefreshRate.h"
#include "..\Util\StringConversion.h"

#include <cmath>
#include <cstddef>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>
#include <vdd_control_ioctl.h>
#include <vdd_display_ioctl.h>

using namespace std;

struct TargetProcessOpenContext
{
	DWORD pid = 0;
	HANDLE handle = nullptr;
	DWORD error = 0;
};

static void OpenTargetProcessAsRequestor(WDFREQUEST Request, PVOID Context)
{
	UNREFERENCED_PARAMETER(Request);

	auto* openContext = static_cast<TargetProcessOpenContext*>(Context);
	if (!openContext || openContext->pid == 0)
	{
		return;
	}

	openContext->handle = OpenProcess(PROCESS_DUP_HANDLE, FALSE, openContext->pid);
	if (!openContext->handle)
	{
		openContext->error = GetLastError();
	}
}

static NTSTATUS HandleQueryFrameChannelCaps(WDFREQUEST Request)
{
	PVOID pOutBuffer = nullptr;
	size_t outBufferLen = 0;
	NTSTATUS status = WdfRequestRetrieveOutputBuffer(
	    Request, sizeof(VDD_FRAME_CHANNEL_CAPS), &pOutBuffer, &outBufferLen);
	if (!NT_SUCCESS(status))
	{
		return status;
	}
	if (outBufferLen < sizeof(VDD_FRAME_CHANNEL_CAPS))
	{
		return STATUS_BUFFER_TOO_SMALL;
	}

	auto caps = Microsoft::IndirectDisp::SharedFrameExporter::FrameChannelCaps();
	RtlCopyMemory(pOutBuffer, &caps, sizeof(caps));
	WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(caps));
	return STATUS_SUCCESS;
}

static NTSTATUS HandleOpenFrameChannel(WDFDEVICE Device,
                                       WDFREQUEST Request,
                                       size_t InputBufferLength)
{
	if (InputBufferLength < sizeof(VDD_FRAME_CHANNEL_OPEN_REQUEST))
	{
		return STATUS_INVALID_BUFFER_SIZE;
	}

	PVOID pInBuffer = nullptr;
	size_t inBufferLen = 0;
	NTSTATUS status = WdfRequestRetrieveInputBuffer(
	    Request, sizeof(VDD_FRAME_CHANNEL_OPEN_REQUEST), &pInBuffer, &inBufferLen);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	PVOID pOutBuffer = nullptr;
	size_t outBufferLen = 0;
	status = WdfRequestRetrieveOutputBuffer(
	    Request, sizeof(VDD_FRAME_CHANNEL_OPEN_RESPONSE), &pOutBuffer, &outBufferLen);
	if (!NT_SUCCESS(status))
	{
		return status;
	}
	if (outBufferLen < sizeof(VDD_FRAME_CHANNEL_OPEN_RESPONSE))
	{
		return STATUS_BUFFER_TOO_SMALL;
	}

	auto request = *static_cast<VDD_FRAME_CHANNEL_OPEN_REQUEST*>(pInBuffer);
	if (request.Size < sizeof(VDD_FRAME_CHANNEL_OPEN_REQUEST) ||
	    request.Version != VDD_FRAME_CHANNEL_OPEN_VERSION)
	{
		return STATUS_INVALID_PARAMETER;
	}

	if (request.TargetProcessId == 0)
	{
		return STATUS_INVALID_PARAMETER;
	}
	const ULONG requestorProcessId = WdfRequestGetRequestorProcessId(Request);
	if (requestorProcessId == 0 || request.TargetProcessId != requestorProcessId)
	{
		VDD_LOG_WARNING_STREAM("[IOCTL] Rejected frame channel target pid="
		                       << request.TargetProcessId << " for requestor pid=" << requestorProcessId);
		return STATUS_ACCESS_DENIED;
	}

	auto* pContext = WdfObjectGet_IndirectDeviceContextWrapper(Device);
	if (!pContext || !pContext->pContext)
	{
		return STATUS_DEVICE_NOT_READY;
	}

	TargetProcessOpenContext openContext = {};
	openContext.pid = request.TargetProcessId;
	// Open the target process while impersonating the IOCTL caller. A caller can
	// only receive duplicated frame-channel handles for a process it can open.
	status = WdfRequestImpersonate(Request, SecurityImpersonation, OpenTargetProcessAsRequestor, &openContext);
	if (!NT_SUCCESS(status))
	{
		VDD_LOG_WARNING_STREAM("[IOCTL] WdfRequestImpersonate failed for frame channel open: 0x"
		                       << std::hex << status);
		return status;
	}
	if (!openContext.handle)
	{
		VDD_LOG_WARNING_STREAM("[IOCTL] OpenProcess(PROCESS_DUP_HANDLE) failed for frame channel pid="
		                       << request.TargetProcessId << " gle=" << openContext.error);
		return STATUS_ACCESS_DENIED;
	}

	VDD_FRAME_CHANNEL_OPEN_RESPONSE response = {};
	status = pContext->pContext->OpenFrameChannel(request, openContext.handle, response);
	CloseHandle(openContext.handle);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	RtlCopyMemory(pOutBuffer, &response, sizeof(response));
	WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(response));
	return STATUS_SUCCESS;
}

static bool IsZeroGuid(const GUID &guid)
{
	return guid.Data1 == 0 && guid.Data2 == 0 && guid.Data3 == 0 &&
	       guid.Data4[0] == 0 && guid.Data4[1] == 0 && guid.Data4[2] == 0 && guid.Data4[3] == 0 &&
	       guid.Data4[4] == 0 && guid.Data4[5] == 0 && guid.Data4[6] == 0 && guid.Data4[7] == 0;
}

static bool IsValidDisplayMode(UINT32 width, UINT32 height, UINT32 refreshRate)
{
	if (width < VDD_DISPLAY_MIN_DIMENSION || width > VDD_DISPLAY_MAX_WIDTH || (width & 1u) != 0)
	{
		return false;
	}
	if (height < VDD_DISPLAY_MIN_DIMENSION || height > VDD_DISPLAY_MAX_HEIGHT || (height & 1u) != 0)
	{
		return false;
	}
	if (refreshRate < VDD_DISPLAY_MIN_REFRESH || refreshRate > VDD_DISPLAY_MAX_REFRESH)
	{
		return false;
	}
	return true;
}

static bool AppendDisplayMode(UINT32 width, UINT32 height, UINT32 refreshRate,
                              std::vector<std::tuple<int, int, int, int>> &modes)
{
	if (!IsValidDisplayMode(width, height, refreshRate))
	{
		return false;
	}
	int vsyncNum = 0;
	int vsyncDen = 1;
	float_to_vsync(static_cast<float>(refreshRate), vsyncNum, vsyncDen);
	modes.emplace_back(static_cast<int>(width), static_cast<int>(height), vsyncNum, vsyncDen);
	return true;
}

// IOCTL_VDD_DISPLAY_CONTROL: independent virtual display control.
// The request is parsed and validated here; the device context performs the
// actual monitor mutation. The response is the fixed 48-byte
// VDD_DISPLAY_RESPONSE.
static NTSTATUS HandleDisplayControl(WDFDEVICE Device, WDFREQUEST Request, size_t InputBufferLength)
{
	constexpr size_t kMaxInputBytes = sizeof(VDD_DISPLAY_REQUEST) + VDD_DISPLAY_MAX_MODES * sizeof(VDD_DISPLAY_MODE);

	if (InputBufferLength < sizeof(VDD_DISPLAY_REQUEST))
	{
		return STATUS_INVALID_BUFFER_SIZE;
	}
	if (InputBufferLength > kMaxInputBytes)
	{
		return STATUS_INVALID_BUFFER_SIZE;
	}

	PVOID pInBuffer = nullptr;
	size_t inBufferLen = 0;
	NTSTATUS status = WdfRequestRetrieveInputBuffer(Request, sizeof(VDD_DISPLAY_REQUEST), &pInBuffer, &inBufferLen);
	if (!NT_SUCCESS(status))
	{
		return status;
	}
	if (inBufferLen < sizeof(VDD_DISPLAY_REQUEST))
	{
		return STATUS_INVALID_BUFFER_SIZE;
	}
	if (inBufferLen > kMaxInputBytes)
	{
		inBufferLen = kMaxInputBytes;
	}

	std::vector<BYTE> input(inBufferLen);
	RtlCopyMemory(input.data(), pInBuffer, inBufferLen);

	PVOID pOutBuffer = nullptr;
	size_t outBufferLen = 0;
	status = WdfRequestRetrieveOutputBuffer(Request, sizeof(VDD_DISPLAY_RESPONSE), &pOutBuffer, &outBufferLen);
	if (!NT_SUCCESS(status))
	{
		return status;
	}
	if (outBufferLen < sizeof(VDD_DISPLAY_RESPONSE))
	{
		return STATUS_BUFFER_TOO_SMALL;
	}

	VDD_DISPLAY_REQUEST request = {};
	RtlCopyMemory(&request, input.data(), sizeof(request));
	if (request.Size > inBufferLen || request.Size < sizeof(VDD_DISPLAY_REQUEST))
	{
		return STATUS_INVALID_PARAMETER;
	}
	if (request.ModeCount > VDD_DISPLAY_MAX_MODES)
	{
		return STATUS_INVALID_PARAMETER;
	}
	const size_t needed = sizeof(VDD_DISPLAY_REQUEST) + static_cast<size_t>(request.ModeCount) * sizeof(VDD_DISPLAY_MODE);
	if (request.Size < needed || inBufferLen < needed)
	{
		return STATUS_INVALID_PARAMETER;
	}

	const UINT32 operation = request.Operation;
	if (operation > VDD_DISPLAY_DELETE)
	{
		return STATUS_INVALID_PARAMETER;
	}
	if (operation != VDD_DISPLAY_QUERY && IsZeroGuid(request.DisplayId))
	{
		return STATUS_INVALID_PARAMETER;
	}

	Microsoft::IndirectDisp::IndirectDeviceContext::IndependentDisplayConfig config{};
	config.guid = request.DisplayId;
	if (operation == VDD_DISPLAY_CREATE || operation == VDD_DISPLAY_CONFIGURE)
	{
		if (!std::isfinite(request.PhysicalWidthCm) || request.PhysicalWidthCm < 0.0f ||
		    !std::isfinite(request.PhysicalHeightCm) || request.PhysicalHeightCm < 0.0f)
		{
			return STATUS_INVALID_PARAMETER;
		}
		config.physicalWidthCm = request.PhysicalWidthCm;
		config.physicalHeightCm = request.PhysicalHeightCm;

		// Name must be NUL terminated within Name[VDD_DISPLAY_NAME_CHARS].
		bool nameTerminated = false;
		wchar_t nameBuffer[VDD_DISPLAY_NAME_CHARS + 1] = {};
		RtlCopyMemory(nameBuffer, request.Name, sizeof(request.Name));
		for (size_t i = 0; i < VDD_DISPLAY_NAME_CHARS; ++i)
		{
			if (nameBuffer[i] == L'\0')
			{
				nameTerminated = true;
				break;
			}
		}
		if (!nameTerminated)
		{
			return STATUS_INVALID_PARAMETER;
		}
		config.name = nameBuffer;

		if (request.ModeCount > 0)
		{
			const BYTE *modeBytes = input.data() + sizeof(VDD_DISPLAY_REQUEST);
			for (UINT32 i = 0; i < request.ModeCount; ++i)
			{
				VDD_DISPLAY_MODE mode = {};
				RtlCopyMemory(&mode, modeBytes + static_cast<size_t>(i) * sizeof(VDD_DISPLAY_MODE), sizeof(mode));
				if (!AppendDisplayMode(mode.Width, mode.Height, mode.RefreshRate, config.modes))
				{
					return STATUS_INVALID_PARAMETER;
				}
			}
		}
		else if (!AppendDisplayMode(request.Width, request.Height, request.RefreshRate, config.modes))
		{
			return STATUS_INVALID_PARAMETER;
		}
	}

	auto *pContext = WdfObjectGet_IndirectDeviceContextWrapper(Device);
	if (!pContext || !pContext->pContext)
	{
		return STATUS_DEVICE_NOT_READY;
	}

	VDD_DISPLAY_RESPONSE response = {};
	status = pContext->pContext->HandleDisplayControlRequest(operation, config, response);
	if (!NT_SUCCESS(status))
	{
		return status;
	}

	RtlCopyMemory(pOutBuffer, &response, sizeof(response));
	WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(response));
	return STATUS_SUCCESS;
}

// IddCx redirects every IRP_MJ_DEVICE_CONTROL into its own internal queue
// before any default WDF queue ever sees it. The only way to receive a
// custom IOCTL in an IddCx driver is through this callback registered via
// IDD_CX_CLIENT_CONFIG.EvtIddCxDeviceIoControl. IddCx invokes this hook
// for IOCTLs it does not own; we recognise IOCTL_VDD_PING, IOCTL_VDD_COMMAND, IOCTL_VDD_DISPLAY_CONTROL
// and the frame-channel IOCTLs, and fall through with STATUS_NOT_SUPPORTED for
// everything else so unknown control codes don't hang the request queue.
_Use_decl_annotations_
VOID VirtualDisplayDriverIoDeviceControl(
	WDFDEVICE Device,
	WDFREQUEST Request,
	size_t OutputBufferLength,
	size_t InputBufferLength,
	ULONG IoControlCode)
{
	UNREFERENCED_PARAMETER(OutputBufferLength);

	switch (IoControlCode)
	{
	case IOCTL_VDD_PREPARE_IDLE_RESTART:
	case IOCTL_VDD_CANCEL_IDLE_RESTART:
	{
		auto* wrapper = WdfObjectGet_IndirectDeviceContextWrapper(Device);
		if (!wrapper || !wrapper->pContext)
		{
			WdfRequestComplete(Request, STATUS_DEVICE_NOT_READY);
			return;
		}
		const bool prepare = IoControlCode == IOCTL_VDD_PREPARE_IDLE_RESTART;
		PVOID output = nullptr;
		if (prepare)
		{
			const auto status = WdfRequestRetrieveOutputBuffer(Request, sizeof(VDD_IDLE_RESTART), &output, nullptr);
			if (!NT_SUCCESS(status))
			{
				WdfRequestComplete(Request, status);
				return;
			}
		}
		const auto pid = WdfRequestGetRequestorProcessId(Request);
		const bool granted = wrapper->pContext->RequestIdleRestart(pid, static_cast<VDD_IDLE_RESTART*>(output));
		WdfRequestCompleteWithInformation(Request, granted ? STATUS_SUCCESS : STATUS_DEVICE_BUSY,
		                                 granted && prepare ? sizeof(VDD_IDLE_RESTART) : 0);
		return;
	}

	case IOCTL_VDD_PING:
	{
		// Cheap "is the driver alive" probe used by Sunshine to decide
		// whether to short-circuit to disable_enable instead of waiting on
		// a slow command IOCTL.
		WdfRequestComplete(Request, STATUS_SUCCESS);
		return;
	}

	case IOCTL_VDD_QUERY_FRAME_CHANNEL_CAPS:
	{
		NTSTATUS status = HandleQueryFrameChannelCaps(Request);
		if (!NT_SUCCESS(status))
		{
			WdfRequestComplete(Request, status);
		}
		return;
	}

	case IOCTL_VDD_OPEN_FRAME_CHANNEL:
	{
		NTSTATUS status = HandleOpenFrameChannel(Device, Request, InputBufferLength);
		if (!NT_SUCCESS(status))
		{
			WdfRequestComplete(Request, status);
		}
		return;
	}

	case IOCTL_VDD_DISPLAY_CONTROL:
	{
		NTSTATUS status = HandleDisplayControl(Device, Request, InputBufferLength);
		if (!NT_SUCCESS(status))
		{
			WdfRequestComplete(Request, status);
		}
		return;
	}

	case IOCTL_VDD_COMMAND:
	{
		if (InputBufferLength == 0 || (InputBufferLength % sizeof(wchar_t)) != 0)
		{
			WdfRequestComplete(Request, STATUS_INVALID_BUFFER_SIZE);
			return;
		}

		// Commands are deliberately capped at 2048 wchar_t. Anything larger
		// is almost certainly malformed input.
		if (InputBufferLength > 2048 * sizeof(wchar_t))
		{
			WdfRequestComplete(Request, STATUS_BUFFER_OVERFLOW);
			return;
		}

		PVOID pInBuffer = nullptr;
		size_t inBufferLen = 0;
		NTSTATUS status = WdfRequestRetrieveInputBuffer(Request, sizeof(wchar_t), &pInBuffer, &inBufferLen);
		if (!NT_SUCCESS(status))
		{
			WdfRequestComplete(Request, status);
			return;
		}

		// Copy into a writable, NUL-terminated local buffer. METHOD_BUFFERED
		// already gives us a kernel-owned copy but the dispatch helpers
		// expect a wchar_t array they can scribble on (e.g. swscanf_s).
		wchar_t buffer[2048] = { 0 };
		size_t copyLen = inBufferLen;
		if (copyLen > sizeof(buffer) - sizeof(wchar_t))
		{
			copyLen = sizeof(buffer) - sizeof(wchar_t);
		}
		RtlCopyMemory(buffer, pInBuffer, copyLen);
		buffer[copyLen / sizeof(wchar_t)] = L'\0';
		bool dispatched = false;

		try
		{
			wstring bufferwstr(buffer);
			string bufferstr = WStringToString(bufferwstr);
			VDD_LOG_VERBOSE(("[IOCTL] " + bufferstr).c_str());

			dispatched = DispatchVddCommandBuffer(buffer);
		}
		catch (const std::exception &e)
		{
			VDD_LOG_ERROR_STREAM("Exception during IOCTL command dispatch: " << e.what());
		}
		catch (...)
		{
			VDD_LOG_ERROR("Unknown exception during IOCTL command dispatch");
		}

		WdfRequestCompleteWithInformation(Request, dispatched ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL, 0);
		return;
	}

	default:
		WdfRequestComplete(Request, STATUS_NOT_SUPPORTED);
		return;
	}
}

// 优先从环境变量读取配置路径，如果没有则回退到注册表读取
