#include "..\Driver.h"
#include "..\Core\DriverState.h"
#include "..\Edid\Edid.h"
#include "..\Edid\EdidLuminance.h"
#include "..\Logging\Logger.h"
#include "..\Util\StringConversion.h"
#include "DisplayModeHelpers.h"
#include "IndirectDeviceContext.h"
#include "IndirectDeviceContextWrapper.h"
#include "MonitorState.h"

#include <algorithm>
#include <climits>
#include <exception>
#include <sstream>
#include <tuple>
#include <vector>
#include <utility>

using namespace std;
using namespace Microsoft::IndirectDisp;

void CreateTargetMode2(IDDCX_TARGET_MODE2 &Mode, UINT Width, UINT Height, UINT VSyncNum, UINT VSyncDen);

static UINT32 RefreshRateFromMode(const tuple<int, int, int, int> &mode)
{
	const int num = get<2>(mode);
	const int den = get<3>(mode);
	if (num <= 0 || den <= 0)
	{
		return 0;
	}
	return static_cast<UINT32>((static_cast<double>(num) / static_cast<double>(den)) + 0.5);
}

bool IndirectDeviceContext::CreateMonitor(unsigned int index, const GUID *pClientGuid, float maxNits, float minNits, float maxFALL, float widthCm, float heightCm)
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);
	if (m_IdleRestart.Reserved())
		return false;
	if (VddEdid::UseDefaultLuminanceIfInvalid(maxNits, minNits, maxFALL))
	{
		VDD_LOG_WARNING("Invalid monitor luminance parameters; using defaults (max=1000, min=0.0001, MaxFALL=1000 nits)");
	}

	auto independentIt = m_IndependentDisplays.find(index);
	const bool isIndependent = independentIt != m_IndependentDisplays.end();
	if (isIndependent && independentIt->second.modes.empty())
	{
		VDD_LOG_ERROR_STREAM("CreateMonitor: independent display index=" << index << " has no modes; refusing to create");
		return false;
	}

	MonitorCreationParams requested = {
		pClientGuid != nullptr, pClientGuid ? *pClientGuid : GUID{},
		maxNits, minNits, maxFALL, widthCm, heightCm,
		isIndependent ? MonitorOwner::Independent : MonitorOwner::SunshineVdd};
	if (isIndependent)
	{
		requested.hasClientGuid = false;
		requested.clientGuid = independentIt->second.guid;
	}
	bool reuse;
	if (!PrepareMonitorLocked(index, requested, reuse))
	{
		VDD_LOG_ERROR_STREAM("Cannot replace monitor " << index << ": previous monitor is still present");
		return false;
	}
	if (reuse)
		return true;

	wstring logMessage = L"Creating Monitor: " + to_wstring(index + 1);
	string narrowLogMessage = WStringToString(logMessage);
	VDD_LOG_INFO(narrowLogMessage.c_str());

	VDD_LOG_DEBUG_LAZY([&]() -> string
	{
		stringstream ss;
		ss << "Monitor " << (index + 1) << " HDR settings - MaxNits: " << maxNits << ", MaxFALL: " << maxFALL << ", MinNits: " << minNits;
		if (widthCm > 0 && heightCm > 0)
		{
			ss << ", Physical size: " << widthCm << " x " << heightCm << " cm";
		}
		return ss.str();
	});

	WDF_OBJECT_ATTRIBUTES Attr;
	WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, IndirectDeviceContextWrapper);

	vector<tuple<int, int, int, int>> descriptionModes;
	vector<BYTE> edid;
	if (isIndependent)
	{
		descriptionModes = independentIt->second.modes;
		edid = independentIt->second.edid;
		if (edid.size() < 128)
		{
			edid = BuildIndependentDisplayEdid(independentIt->second.name,
			                                   independentIt->second.guid,
			                                   independentIt->second.physicalWidthCm,
			                                   independentIt->second.physicalHeightCm);
			independentIt->second.edid = edid;
		}
		VDD_LOG_INFO_STREAM("CreateMonitor: using independent display record index=" << index
		                    << " name=" << WStringToString(independentIt->second.name)
		                    << " modes=" << descriptionModes.size()
		                    << " edid=" << edid.size() << " bytes");
	}
	else
	{
		BYTE freeSyncMinHz = 48;
		BYTE freeSyncMaxHz = 60;
		{
			lock_guard<mutex> dataLock(g_DataMutex);
			descriptionModes = monitorModes;
			float maxHz = 0.0f;
			for (const auto &m : monitorModes)
			{
				int num = get<2>(m);
				int den = get<3>(m);
				if (den > 0)
				{
					float hz = static_cast<float>(num) / static_cast<float>(den);
					if (hz > maxHz)
					{
						maxHz = hz;
					}
				}
			}
			int rounded = static_cast<int>(maxHz + 0.5f);
			if (rounded < freeSyncMinHz)
			{
				rounded = freeSyncMinHz;
			}
			if (rounded > 255)
			{
				rounded = 255;
			}
			freeSyncMaxHz = static_cast<BYTE>(rounded);
		}

		// Keep each connector's description alive until departure, even if
		// another monitor is created with the same client GUID.
		edid = s_KnownMonitorEdid;
		if (edid.size() < 128 || edid.size() > UINT_MAX)
		{
			VDD_LOG_ERROR("Invalid monitor EDID size");
			return false;
		}
		if (pClientGuid)
			ModifyEdidSerialNumber(edid, *pClientGuid);
		UpdateEdidHdrMetadata(edid, maxNits, minNits, maxFALL);
		UpdateEdidFreeSyncRange(edid, freeSyncMinHz, freeSyncMaxHz);
		if (widthCm > 0 || heightCm > 0)
			UpdateEdidPhysicalSize(edid, widthCm, heightCm);
		edid[127] = CalculateEdidChecksum(edid);
	}
	if (edid.size() < 128 || edid.size() > UINT_MAX)
	{
		VDD_LOG_ERROR("Invalid monitor EDID size");
		return false;
	}

	IDDCX_MONITOR_INFO MonitorInfo = {};
	MonitorInfo.Size = sizeof(MonitorInfo);
	MonitorInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
	MonitorInfo.ConnectorIndex = index;
	MonitorInfo.MonitorDescription.Size = sizeof(MonitorInfo.MonitorDescription);
	MonitorInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
	MonitorInfo.MonitorDescription.DataSize = static_cast<UINT>(edid.size());
	MonitorInfo.MonitorDescription.pData = edid.data();

	if (isIndependent)
	{
		MonitorInfo.MonitorContainerId = independentIt->second.guid;
		VDD_LOG_DEBUG_STREAM("Using independent display record GUID as container ID for monitor " << (index + 1));
	}
	else if (pClientGuid != nullptr)
	{
		MonitorInfo.MonitorContainerId = *pClientGuid;
		VDD_LOG_DEBUG_STREAM("Using client-provided GUID as container ID for monitor " << (index + 1));
	}
	else
	{
		CoCreateGuid(&MonitorInfo.MonitorContainerId);
		VDD_LOG_DEBUG("Created container ID");
	}

	IDARG_IN_MONITORCREATE MonitorCreate = {};
	MonitorCreate.ObjectAttributes = &Attr;
	MonitorCreate.pMonitorInfo = &MonitorInfo;

	const auto edidKey = edid;
	if (isIndependent)
	{
		lock_guard<mutex> modeLock(s_MonitorModeMapMutex);
		s_DescriptionModes[edidKey] = descriptionModes;
	}

	IDDCX_MONITOR newMonitor = nullptr;
	{
		std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
		newMonitor = CreateAndArriveMonitorLocked(index, MonitorCreate, std::move(edid), isIndependent ? &descriptionModes : nullptr);
	}
	if (!newMonitor)
	{
		if (isIndependent)
		{
			lock_guard<mutex> modeLock(s_MonitorModeMapMutex);
			s_DescriptionModes.erase(edidKey);
		}
		return false;
	}

	m_MonitorCreationParams[index] = requested;
	m_MonitorDescriptionModes[index] = descriptionModes;
	m_PendingMonitorModeRecreation.erase(index);

	{
		lock_guard<mutex> hdrLock(s_HdrSettingsMutex);
		MonitorHdrSettings hdrSettings;
		hdrSettings.maxNits = maxNits;
		hdrSettings.minNits = minNits;
		hdrSettings.maxFALL = maxFALL;
		s_MonitorHdrSettingsMap[newMonitor] = hdrSettings;
	}

	VDD_LOG_DEBUG("Monitor arrival successfully reported.");
	return true;
}

// Called with the lifecycle mutex held. A connector number alone does not
// identify a client. A failed departure may also have stopped its worker.
bool IndirectDeviceContext::PrepareMonitorLocked(unsigned int index, const MonitorCreationParams &requested, bool &reuse)
{
	reuse = false;
	const auto monitor = m_Monitors.find(index);
	if (monitor == m_Monitors.end())
		return true;
	if (!monitor->second.arrived)
		return false;

	const auto previous = m_MonitorCreationParams.find(index);
	if (!monitor->second.retryDeparture && previous != m_MonitorCreationParams.end())
	{
		const auto &current = previous->second;
		reuse = current.hasClientGuid == requested.hasClientGuid &&
		        (!requested.hasClientGuid || IsEqualGUID(current.clientGuid, requested.clientGuid)) &&
		        current.maxNits == requested.maxNits && current.minNits == requested.minNits &&
		        current.maxFALL == requested.maxFALL && current.widthCm == requested.widthCm &&
		        current.heightCm == requested.heightCm;
	}
	return reuse || DestroyMonitor(index);
}

IDDCX_MONITOR IndirectDeviceContext::CreateAndArriveMonitorLocked(unsigned int index, IDARG_IN_MONITORCREATE &create, std::vector<BYTE> edid, const std::vector<std::tuple<int, int, int, int>> *independentModes)
{
	// A duplicate command can follow a failed departure. Never overwrite the
	// original handle or its EDID. Allocate the registration before taking
	// ownership of a WDF object.
	auto inserted = m_Monitors.emplace(index, MonitorRegistration{nullptr, ++m_NextMonitorGeneration, false, std::move(edid)});
	if (!inserted.second)
	{
		VDD_LOG_DEBUG("Ignoring duplicate monitor creation");
		return nullptr;
	}

	auto &registration = inserted.first->second;
	IDARG_OUT_MONITORCREATE created = {};
	NTSTATUS status;
	bool publishedTargetModes = false;
	try
	{
		status = IddCxMonitorCreate(m_Adapter, &create, &created);
		if (NT_SUCCESS(status) && created.MonitorObject)
		{
			registration.handle = created.MonitorObject;
			auto *context = WdfObjectGet_IndirectDeviceContextWrapper(registration.handle);
			context->pContext = this;
			context->monitorGeneration = registration.generation;
			if (independentModes && !independentModes->empty())
			{
				lock_guard<mutex> modeLock(s_MonitorModeMapMutex);
				s_TargetModes[registration.handle] = *independentModes;
				publishedTargetModes = true;
			}
			IDARG_OUT_MONITORARRIVAL arrival = {};
			status = m_callbacks.Register(registration.handle, registration.generation)
				? IddCxMonitorArrival(registration.handle, &arrival) : STATUS_UNSUCCESSFUL;
			if (NT_SUCCESS(status))
			{
				registration.arrived = true;
				return registration.handle;
			}
		}
	}
	catch (...)
	{
		if (publishedTargetModes)
		{
			lock_guard<mutex> modeLock(s_MonitorModeMapMutex);
			s_TargetModes.erase(registration.handle);
		}
		if (registration.handle)
		{
			m_callbacks.Remove(registration.handle, registration.generation);
			WdfObjectDelete(registration.handle);
		}
		m_Monitors.erase(inserted.first);
		throw;
	}

	// Arrival failed before IddCx took ownership. There is no departure to
	// report for this object. Release it while the EDID is still alive.
	const bool failedArrival = registration.handle != nullptr;
	if (failedArrival)
	{
		if (publishedTargetModes)
		{
			lock_guard<mutex> modeLock(s_MonitorModeMapMutex);
			s_TargetModes.erase(registration.handle);
		}
		m_callbacks.Remove(registration.handle, registration.generation);
		WdfObjectDelete(registration.handle);
	}
	m_Monitors.erase(inserted.first);
	stringstream error;
	error << (failedArrival ? "Failed to report monitor arrival" : "Failed to create monitor")
	      << " (index " << index << ", status 0x" << hex << status << ")";
	VDD_LOG_ERROR(error.str().c_str());
	return nullptr;
}

bool IndirectDeviceContext::DestroyMonitor(unsigned int index)
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);
	std::unique_lock<std::recursive_timed_mutex> lock(m_monitorsMutex);

	auto monIt = m_Monitors.find(index);
	if (monIt == m_Monitors.end())
	{
		m_MonitorCreationParams.erase(index);
		m_MonitorDescriptionModes.erase(index);
		m_PendingMonitorModeRecreation.erase(index);
		return true;
	}

	// The recursive mutex permits an inline callback from IddCx. Close
	// admission before stopping any worker, and roll it back on failure.
	auto &registration = monIt->second;
	if (!registration.arrived)
		return false;
	registration.arrived = false;
	const auto hMonitor = registration.handle;
	bool departed = false;
	try
	{
		// Detach while callbacks are excluded. The lifecycle mutex pins this
		// registration, but callbacks on other monitors can now proceed.
		auto worker = DetachProcessorLocked(hMonitor);
		m_DepartingGeneration.store(registration.generation);
		lock.unlock();
		if (RetireProcessor(std::move(worker), hMonitor, DestroyJoinTimeoutMs) &&
		    WaitForProcessorRetirement(hMonitor, DestroyJoinTimeoutMs))
			departed = DepartMonitor(index, hMonitor);
	}
	catch (...)
	{
		VDD_LOG_ERROR("Exception while stopping a monitor");
	}
	if (!lock.owns_lock())
		lock.lock();
	m_DepartingGeneration.store(0);
	if (!departed)
	{
		registration.arrived = true;
		registration.retryDeparture = true;
		VDD_LOG_WARNING_STREAM("Monitor " << index << " departure incomplete; retaining monitor for a later retry");
		return false;
	}
	// From this point no cleanup failure can make the old handle live again.
	m_callbacks.Remove(hMonitor, registration.generation);
	{
		lock_guard<mutex> modeLock(s_MonitorModeMapMutex);
		s_TargetModes.erase(hMonitor);
		if (IsIndependentIndexLocked(index) && !registration.edid.empty())
		{
			s_DescriptionModes.erase(registration.edid);
		}
	}
	m_Monitors.erase(monIt);
	ReleaseCursorEventLocked(hMonitor, true);
	CleanupDepartedMonitorLocked(index, hMonitor);
	return true;
}

bool IndirectDeviceContext::DepartMonitor(unsigned int index, IDDCX_MONITOR hMonitor)
{
	constexpr int maxRetries = 3;
	for (int attempt = 1; attempt <= maxRetries; ++attempt)
	{
		const NTSTATUS status = IddCxMonitorDeparture(hMonitor);
		if (NT_SUCCESS(status))
			return true;

		stringstream errorStream;
		errorStream << "Monitor " << index << " departure failed on attempt " << attempt
		            << "/" << maxRetries << ". Status: 0x" << hex << status;
		VDD_LOG_WARNING(errorStream.str().c_str());
		if (attempt < maxRetries)
			Sleep(100);
	}
	return false;
}

void IndirectDeviceContext::CleanupDepartedMonitorLocked(unsigned int index, IDDCX_MONITOR hMonitor)
{
	// IddCxMonitorDeparture has destroyed the IDDCX_MONITOR. It is now safe to
	// discard all bookkeeping keyed by the former handle.
	{
		lock_guard<mutex> hdrLock(s_HdrSettingsMutex);
		if (s_MonitorHdrSettingsMap.erase(hMonitor) > 0)
		{
			VDD_LOG_DEBUG("Cleaned up HDR settings for monitor");
		}
	}

	m_CommittedTargetModes.erase(hMonitor);
	m_CommittedTargetHdrStates.erase(hMonitor);

	m_MonitorCreationParams.erase(index);
	m_MonitorDescriptionModes.erase(index);
	m_PendingMonitorModeRecreation.erase(index);
	VDD_LOG_INFO_STREAM("Monitor departed successfully (Index: " << index << ")");
}

bool IndirectDeviceContext::DestroyAllMonitors()
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	VDD_LOG_INFO("Destroying all monitors.");
	bool allDestroyed = true;
	vector<unsigned int> indices;
	for (const auto &pair : m_Monitors)
	{
		indices.push_back(pair.first);
	}
	// Also cancel retries for monitors whose previous creation failed.
	for (const auto &pair : m_MonitorCreationParams)
	{
		if (m_Monitors.count(pair.first) == 0)
		{
			indices.push_back(pair.first);
		}
	}
	for (unsigned int idx : indices)
	{
		if (!DestroyMonitor(idx))
			allDestroyed = false;
		if (!m_Monitors.empty())
		{
			Sleep(50);
		}
	}
	return allDestroyed;
}

IndirectDeviceContext::MonitorRecreationResult IndirectDeviceContext::RecreateAllMonitors()
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	vector<unsigned int> monitorIndices;
	monitorIndices.reserve(m_MonitorCreationParams.size());
	for (const auto &pair : m_MonitorCreationParams)
	{
		monitorIndices.push_back(pair.first);
	}

	vector<unsigned int> missingIndependent;
	for (const auto &pair : m_IndependentDisplays)
	{
		if (m_Monitors.count(pair.first) == 0 && m_MonitorCreationParams.count(pair.first) == 0)
		{
			missingIndependent.push_back(pair.first);
		}
	}

	MonitorRecreationResult result = {monitorIndices.size() + missingIndependent.size(), 0};
	for (unsigned int index : monitorIndices)
	{
		if (RecreateMonitor(index))
		{
			++result.recreated;
		}
	}
	for (unsigned int index : missingIndependent)
	{
		if (CreateMonitor(index))
		{
			++result.recreated;
		}
	}

	VDD_LOG_INFO_STREAM("RecreateAllMonitors: re-enumerated " << result.recreated << "/"
	                    << result.expected << " monitor(s)");
	return result;
}

bool IndirectDeviceContext::RecreateMonitor(unsigned int index)
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	auto paramsIt = m_MonitorCreationParams.find(index);
	if (paramsIt == m_MonitorCreationParams.end())
	{
		VDD_LOG_ERROR_STREAM("RecreateMonitor: creation parameters missing for monitor index=" << index);
		return false;
	}

	const MonitorCreationParams params = paramsIt->second;
	const bool isIndependent = IsIndependentIndexLocked(index);
	VDD_LOG_INFO_STREAM("RecreateMonitor: re-enumerating monitor index=" << index
	                    << " so Windows reparses its monitor description");

	if (!DestroyMonitor(index))
	{
		if (!isIndependent)
		{
			m_PendingMonitorModeRecreation.insert(index);
		}
		VDD_LOG_ERROR_STREAM("RecreateMonitor: departure failed for monitor index=" << index);
		return false;
	}
	// DestroyMonitor clears creation and retry state. Preserve both until
	// CreateMonitor successfully reports arrival, including exceptional exits.
	m_MonitorCreationParams[index] = params;
	if (!isIndependent)
	{
		// Independent displays never join the Sunshine upstream VDD SETMODES retry set.
		m_PendingMonitorModeRecreation.insert(index);
	}
	Sleep(100);

	const GUID *pClientGuid = params.hasClientGuid ? &params.clientGuid : nullptr;
	CreateMonitor(index,
	              pClientGuid,
	              params.maxNits,
	              params.minNits,
	              params.maxFALL,
	              params.widthCm,
	              params.heightCm);

	const bool recreated = m_Monitors.count(index) > 0;
	if (!recreated)
	{
		VDD_LOG_ERROR_STREAM("RecreateMonitor: failed to re-enumerate monitor index=" << index);
	}
	return recreated;
}

bool IndirectDeviceContext::UpdateTargetModesWithinDescription(unsigned int index, const vector<tuple<int, int, int, int>> &modes)
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	if (IsIndependentIndexLocked(index))
	{
		// Independent displays own their mode list; Sunshine upstream VDD mode refreshes skip them.
		return false;
	}

	if (!IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorUpdateModes2))
	{
		return false;
	}

	auto monIt = m_Monitors.find(index);
	auto descIt = m_MonitorDescriptionModes.find(index);
	if (monIt == m_Monitors.end() || monIt->second.handle == nullptr ||
	    descIt == m_MonitorDescriptionModes.end() || descIt->second.empty() || modes.empty())
	{
		return false;
	}

	// Windows only offers modes that are also in the monitor description it
	// parsed on arrival, and that parse fixed the preferred mode (index 0).
	// If both still hold, a target-mode update is enough and the monitor does
	// not have to depart and arrive again.
	const auto &description = descIt->second;
	if (description.front() != modes.front())
	{
		return false;
	}
	for (const auto &mode : modes)
	{
		if (std::find(description.begin(), description.end(), mode) == description.end())
		{
			return false;
		}
	}

	vector<IDDCX_TARGET_MODE2> targetModes(modes.size());
	for (size_t i = 0; i < modes.size(); ++i)
	{
		CreateTargetMode2(targetModes[i],
			static_cast<UINT>(get<0>(modes[i])),
			static_cast<UINT>(get<1>(modes[i])),
			static_cast<UINT>(get<2>(modes[i])),
			static_cast<UINT>(get<3>(modes[i])));
	}

	IDARG_IN_UPDATEMODES2 inArgs = {};
	inArgs.Reason = IDDCX_UPDATE_REASON_OTHER;
	inArgs.TargetModeCount = static_cast<UINT>(targetModes.size());
	inArgs.pTargetModes = targetModes.data();

	NTSTATUS status = IddCxMonitorUpdateModes2(monIt->second.handle, &inArgs);
	if (!NT_SUCCESS(status))
	{
		VDD_LOG_WARNING_STREAM("RefreshMonitorModes: in-place target-mode update failed for monitor index=" << index
		                       << " status=0x" << hex << status << dec << "; re-creating the monitor instead");
		return false;
	}

	VDD_LOG_INFO_STREAM("RefreshMonitorModes: monitor index=" << index << " already describes all " << modes.size()
	                    << " modes; updated target modes without re-creation");
	return true;
}

int IndirectDeviceContext::RefreshMonitorModes(bool refreshMonitorDescription, bool reuseLiveDescriptions)
{
	vector<tuple<int, int, int, int>> localModes;
	{
		lock_guard<mutex> dataLock(g_DataMutex);
		localModes = monitorModes;
	}

	if (localModes.empty())
	{
		VDD_LOG_WARNING("RefreshMonitorModes: monitorModes is empty, refusing to push");
		return 0;
	}

	int refreshed = 0;
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);
	if (refreshMonitorDescription || !m_PendingMonitorModeRecreation.empty())
	{
		vector<unsigned int> monitorIndices;
		if (refreshMonitorDescription)
		{
			monitorIndices.reserve(m_MonitorCreationParams.size());
			for (const auto &pair : m_MonitorCreationParams)
			{
				// Independent displays own their mode list; Sunshine upstream VDD SETMODES /
				// REFRESHMODES never touch them.
				if (!IsIndependentIndexLocked(pair.first))
				{
					monitorIndices.push_back(pair.first);
				}
			}
		}
		else
		{
			for (unsigned int index : m_PendingMonitorModeRecreation)
			{
				if (!IsIndependentIndexLocked(index))
				{
					monitorIndices.push_back(index);
				}
			}
		}

		// Updating target modes cannot add a mode that is absent from the
		// monitor-description list cached by Windows. Callers request this
		// path only when that description must be republished, unless they
		// allow reuse of a live description that already covers every mode.
		int updatedInPlace = 0;
		for (unsigned int index : monitorIndices)
		{
			// Departure failures can leave an arrived monitor with its workers
			// stopped. Finish recreating it instead of accepting an in-place update.
			if (reuseLiveDescriptions && m_PendingMonitorModeRecreation.count(index) == 0 &&
			    UpdateTargetModesWithinDescription(index, localModes))
			{
				++refreshed;
				++updatedInPlace;
				continue;
			}
			if (RecreateMonitor(index))
			{
				++refreshed;
			}
		}

		VDD_LOG_INFO_STREAM("RefreshMonitorModes: published " << localModes.size() << " modes to " << refreshed << "/"
		                    << monitorIndices.size() << " monitor(s); " << (refreshed - updatedInPlace)
		                    << " re-enumerated, " << updatedInPlace << " updated in place");
		return refreshed;
	}

	if (!IDD_IS_FUNCTION_AVAILABLE(IddCxMonitorUpdateModes2))
	{
		VDD_LOG_WARNING("RefreshMonitorModes: IddCxMonitorUpdateModes2 not available on this OS");
		return -1;
	}

	vector<IDDCX_TARGET_MODE2> targetModes(localModes.size());
	for (size_t i = 0; i < localModes.size(); ++i)
	{
		CreateTargetMode2(targetModes[i],
			static_cast<UINT>(get<0>(localModes[i])),
			static_cast<UINT>(get<1>(localModes[i])),
			static_cast<UINT>(get<2>(localModes[i])),
			static_cast<UINT>(get<3>(localModes[i])));
	}

	unsigned int sunshineVddMonitorCount = 0;
	for (const auto &pair : m_Monitors)
	{
		if (pair.second.handle == nullptr || IsIndependentIndexLocked(pair.first))
		{
			// Independent displays own their mode list and are skipped by the
			// Sunshine upstream VDD in-place target mode update.
			continue;
		}
		++sunshineVddMonitorCount;

		IDARG_IN_UPDATEMODES2 inArgs = {};
		inArgs.Reason = IDDCX_UPDATE_REASON_OTHER;
		inArgs.TargetModeCount = static_cast<UINT>(targetModes.size());
		inArgs.pTargetModes = targetModes.data();

		NTSTATUS status = IddCxMonitorUpdateModes2(pair.second.handle, &inArgs);
		if (NT_SUCCESS(status))
		{
			++refreshed;
			VDD_LOG_DEBUG_STREAM("RefreshMonitorModes: monitor index=" << pair.first
			                     << " status=0x" << hex << status << " modeCount=" << dec << targetModes.size());
		}
		else
		{
			m_PendingMonitorModeRecreation.insert(pair.first);
			VDD_LOG_WARNING_STREAM("RefreshMonitorModes: monitor index=" << pair.first
			                       << " status=0x" << hex << status << " modeCount=" << dec << targetModes.size());
		}
	}

	VDD_LOG_INFO_STREAM("RefreshMonitorModes: updated target modes for " << refreshed << "/"
	                    << sunshineVddMonitorCount << " Sunshine upstream VDD monitor(s) with " << targetModes.size() << " modes");
	return refreshed;
}

bool IndirectDeviceContext::IsIndependentIndexLocked(unsigned int index) const
{
	return m_IndependentDisplays.find(index) != m_IndependentDisplays.end();
}

void IndirectDeviceContext::DestroySunshineVddMonitors()
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	VDD_LOG_INFO("Destroying Sunshine upstream VDD monitors (independent displays are left untouched).");
	vector<unsigned int> indices;
	{
		std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
		for (const auto &pair : m_Monitors)
		{
			if (!IsIndependentIndexLocked(pair.first))
			{
				indices.push_back(pair.first);
			}
		}
		// Also cancel retries for Sunshine upstream VDD monitors whose previous creation failed.
		for (const auto &pair : m_MonitorCreationParams)
		{
			if (!IsIndependentIndexLocked(pair.first) && m_Monitors.count(pair.first) == 0)
			{
				indices.push_back(pair.first);
			}
		}
	}
	for (unsigned int idx : indices)
	{
		DestroyMonitor(idx);
		Sleep(50);
	}
}

int IndirectDeviceContext::AllocateSunshineVddIndex() const
{
	std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
	// Sunshine upstream VDD monitors prefer index 0 and skip independent or occupied indices.
	for (unsigned int i = 0; i < VDD_DISPLAY_CAPACITY; ++i)
	{
		if (m_IndependentDisplays.count(i) != 0)
		{
			continue;
		}
		if (m_Monitors.count(i) != 0)
		{
			continue;
		}
		if (m_MonitorCreationParams.count(i) != 0)
		{
			continue;
		}
		return static_cast<int>(i);
	}
	return -1;
}

std::size_t IndirectDeviceContext::RestoreIndependentDisplays()
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	bool adapterReady = false;
	std::size_t restored = 0;
	std::vector<unsigned int> pending;
	{
		std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
		adapterReady = m_AdapterInitialized && m_Adapter != nullptr;
		if (!adapterReady)
		{
			VDD_LOG_WARNING_STREAM("RestoreIndependentDisplays: adapter not initialized; keeping "
			                       << m_IndependentDisplays.size() << " independent display record(s) for a later retry");
			return 0;
		}
		for (const auto &pair : m_IndependentDisplays)
		{
			if (m_Monitors.count(pair.first) != 0)
			{
				++restored;
			}
			else
			{
				pending.push_back(pair.first);
			}
		}
	}

	for (unsigned int index : pending)
	{
		VDD_LOG_INFO_STREAM("RestoreIndependentDisplays: creating independent display index=" << index);
		if (CreateMonitor(index))
		{
			++restored;
		}
		else
		{
			VDD_LOG_ERROR_STREAM("RestoreIndependentDisplays: failed to create independent display index=" << index
			                     << "; keeping its record for a later retry");
		}
	}
	VDD_LOG_INFO_STREAM("RestoreIndependentDisplays: " << restored << "/" << m_IndependentDisplays.size()
	                    << " independent display(s) active");
	return restored;
}

NTSTATUS IndirectDeviceContext::HandleDisplayControlRequest(UINT32 operation, const IndependentDisplayConfig &config, VDD_DISPLAY_RESPONSE &response)
{
	std::lock_guard<std::recursive_mutex> lifecycle(m_lifecycleMutex);

	auto fillResponse = [&](const GUID &guid)
	{
		std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
		response = {};
		response.Size = sizeof(VDD_DISPLAY_RESPONSE);
		response.Reserved = 0;
		response.Capacity = VDD_DISPLAY_CAPACITY;
		response.ActiveMask = 0;
		for (const auto &pair : m_Monitors)
		{
			if (pair.second.handle != nullptr && pair.second.arrived && pair.first < VDD_DISPLAY_CAPACITY)
			{
				response.ActiveMask |= (1u << pair.first);
			}
		}
		response.DisplayId = guid;
		response.Index = UINT_MAX;
		response.Width = 0;
		response.Height = 0;
		response.RefreshRate = 0;

		auto guidIt = m_IndependentDisplayIndex.find(guid);
		if (guidIt != m_IndependentDisplayIndex.end())
		{
			auto recordIt = m_IndependentDisplays.find(guidIt->second);
			if (recordIt != m_IndependentDisplays.end())
			{
				response.Index = guidIt->second;
				if (!recordIt->second.modes.empty())
				{
					const auto &first = recordIt->second.modes.front();
					response.Width = static_cast<UINT32>(get<0>(first));
					response.Height = static_cast<UINT32>(get<1>(first));
					response.RefreshRate = RefreshRateFromMode(first);
				}
			}
		}
	};

	switch (operation)
	{
	case VDD_DISPLAY_QUERY:
	{
		fillResponse(config.guid);
		return STATUS_SUCCESS;
	}

	case VDD_DISPLAY_CREATE:
	{
		{
			std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
			if (!m_AdapterInitialized || m_Adapter == nullptr)
			{
				VDD_LOG_WARNING("Independent display CREATE: adapter not initialized");
				return STATUS_DEVICE_NOT_READY;
			}
			if (m_IndependentDisplayIndex.find(config.guid) != m_IndependentDisplayIndex.end())
			{
				VDD_LOG_WARNING("Independent display CREATE: GUID already exists");
				return STATUS_OBJECT_NAME_COLLISION;
			}
		}

		unsigned int index = VDD_DISPLAY_CAPACITY;
		{
			std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
			for (unsigned int candidate = 1; candidate < VDD_DISPLAY_CAPACITY; ++candidate)
			{
				if (m_IndependentDisplays.count(candidate) != 0 ||
				    m_Monitors.count(candidate) != 0 ||
				    m_MonitorCreationParams.count(candidate) != 0)
				{
					continue;
				}
				index = candidate;
				break;
			}
			if (index >= VDD_DISPLAY_CAPACITY)
			{
				VDD_LOG_ERROR("Independent display CREATE: no free independent display index in 1..15");
				return STATUS_INSUFFICIENT_RESOURCES;
			}

			IndependentDisplayConfig record = config;
			if (record.name.empty())
			{
				record.name = L"Display " + std::to_wstring(index);
			}
			record.edid = BuildIndependentDisplayEdid(record.name, record.guid, record.physicalWidthCm, record.physicalHeightCm);
			m_IndependentDisplays[index] = record;
			m_IndependentDisplayIndex[record.guid] = index;
			VDD_LOG_INFO_STREAM("Independent display CREATE: index=" << index << " name=" << WStringToString(record.name)
			                    << " modes=" << record.modes.size());
		}

		if (!CreateMonitor(index))
		{
			std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
			VDD_LOG_ERROR_STREAM("Independent display CREATE: failed to create monitor index=" << index << "; rolling back");
			m_IndependentDisplayIndex.erase(config.guid);
			m_IndependentDisplays.erase(index);
			fillResponse(config.guid);
			return STATUS_UNSUCCESSFUL;
		}
		fillResponse(config.guid);
		return STATUS_SUCCESS;
	}

	case VDD_DISPLAY_CONFIGURE:
	{
		IndependentDisplayConfig previous;
		unsigned int index = 0;
		bool wasLive = false;
		{
			std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
			if (!m_AdapterInitialized || m_Adapter == nullptr)
			{
				VDD_LOG_WARNING("Independent display CONFIGURE: adapter not initialized");
				return STATUS_DEVICE_NOT_READY;
			}
			auto guidIt = m_IndependentDisplayIndex.find(config.guid);
			if (guidIt == m_IndependentDisplayIndex.end())
			{
				return STATUS_OBJECT_NAME_NOT_FOUND;
			}
			index = guidIt->second;
			auto recordIt = m_IndependentDisplays.find(index);
			if (recordIt == m_IndependentDisplays.end())
			{
				return STATUS_OBJECT_NAME_NOT_FOUND;
			}
			previous = recordIt->second;
			IndependentDisplayConfig updated = previous;
			updated.name = config.name.empty() ? (L"Display " + std::to_wstring(index)) : config.name;
			updated.modes = config.modes;
			updated.physicalWidthCm = config.physicalWidthCm;
			updated.physicalHeightCm = config.physicalHeightCm;
			updated.edid = BuildIndependentDisplayEdid(updated.name, updated.guid, updated.physicalWidthCm, updated.physicalHeightCm);
			recordIt->second = updated;
			wasLive = m_Monitors.count(index) != 0 || m_MonitorCreationParams.count(index) != 0;
			VDD_LOG_INFO_STREAM("Independent display CONFIGURE: index=" << index << " name=" << WStringToString(updated.name)
			                    << " modes=" << updated.modes.size());
		}

		bool configured = wasLive ? RecreateMonitor(index) : CreateMonitor(index);
		if (!configured)
		{
			std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
			auto recordIt = m_IndependentDisplays.find(index);
			if (recordIt != m_IndependentDisplays.end() && m_Monitors.count(index) != 0)
			{
				// The live monitor still shows the previous configuration; keep its
				// record consistent with what Windows is still showing.
				recordIt->second = previous;
			}
			fillResponse(config.guid);
			return STATUS_UNSUCCESSFUL;
		}
		fillResponse(config.guid);
		return STATUS_SUCCESS;
	}

	case VDD_DISPLAY_DELETE:
	{
		unsigned int index = 0;
		{
			std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
			auto guidIt = m_IndependentDisplayIndex.find(config.guid);
			if (guidIt == m_IndependentDisplayIndex.end())
			{
				return STATUS_OBJECT_NAME_NOT_FOUND;
			}
			index = guidIt->second;
		}
		bool live = false;
		{
			std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
			live = m_Monitors.count(index) != 0;
		}
		if (live)
		{
			if (!DestroyMonitor(index))
			{
				VDD_LOG_ERROR_STREAM("Independent display DELETE: departure failed for index=" << index
				                     << "; keeping record for a later retry");
				fillResponse(config.guid);
				return STATUS_UNSUCCESSFUL;
			}
		}
		{
			std::lock_guard<std::recursive_timed_mutex> lock(m_monitorsMutex);
			m_MonitorCreationParams.erase(index);
			m_MonitorDescriptionModes.erase(index);
			m_PendingMonitorModeRecreation.erase(index);
			m_IndependentDisplayIndex.erase(config.guid);
			m_IndependentDisplays.erase(index);
			VDD_LOG_INFO_STREAM("Independent display DELETE: removed index=" << index);
		}
		fillResponse(config.guid);
		return STATUS_SUCCESS;
	}

	default:
		return STATUS_INVALID_PARAMETER;
	}
}
