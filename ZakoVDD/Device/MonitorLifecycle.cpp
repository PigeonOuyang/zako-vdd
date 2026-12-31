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

void IndirectDeviceContext::CreateMonitor(unsigned int index, const GUID *pClientGuid, float maxNits, float minNits, float maxFALL, float widthCm, float heightCm)
{
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);
	auto existingMonitor = m_Monitors.find(index);
	if (existingMonitor != m_Monitors.end() && existingMonitor->second != nullptr)
	{
		VDD_LOG_INFO_STREAM("Monitor " << (index + 1) << " already exists; treating duplicate create as success");
		return;
	}

	if (VddEdid::UseDefaultLuminanceIfInvalid(maxNits, minNits, maxFALL))
	{
		VDD_LOG_WARNING("Invalid monitor luminance parameters; using defaults (max=1000, min=0.0001, MaxFALL=1000 nits)");
	}

	// An index with a persistent independent display record is always created as that
	// independent display: its own EDID, mode list and GUID. Sunshine upstream VDD parameters
	// (client GUID, global modes, global HDR/FreeSync/physical-size patches)
	// are ignored for independent display indices.
	auto independentIt = m_IndependentDisplays.find(index);
	const bool isIndependent = independentIt != m_IndependentDisplays.end();
	if (isIndependent && independentIt->second.modes.empty())
	{
		VDD_LOG_ERROR_STREAM("CreateMonitor: independent display index=" << index << " has no modes; refusing to create");
		return;
	}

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
	vector<BYTE> independentEdid;
	vector<BYTE> *pMonitorEdid = nullptr;
	if (isIndependent)
	{
		descriptionModes = independentIt->second.modes;
		independentEdid = independentIt->second.edid;
		if (independentEdid.size() < 128)
		{
			independentEdid = BuildIndependentDisplayEdid(independentIt->second.name,
			                                      independentIt->second.guid,
			                                      independentIt->second.physicalWidthCm,
			                                      independentIt->second.physicalHeightCm);
			independentIt->second.edid = independentEdid;
		}
		pMonitorEdid = &independentEdid;
		VDD_LOG_INFO_STREAM("CreateMonitor: using independent display record index=" << index
		                    << " name=" << WStringToString(independentIt->second.name)
		                    << " modes=" << descriptionModes.size()
		                    << " edid=" << independentEdid.size() << " bytes");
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

		unique_lock<mutex> edidLock(s_EdidMapMutex, defer_lock);
		if (pClientGuid != nullptr)
		{
			edidLock.lock();
			auto it = s_ClientGuidEdidMap.find(*pClientGuid);
			if (it == s_ClientGuidEdidMap.end())
			{
				it = s_ClientGuidEdidMap.emplace(*pClientGuid, s_KnownMonitorEdid).first;
				ModifyEdidSerialNumber(it->second, *pClientGuid);
				VDD_LOG_DEBUG_STREAM("Created new EDID with serial number based on client GUID for monitor " << (index + 1));
			}
			else
			{
				VDD_LOG_DEBUG_STREAM("Using existing EDID for client GUID (monitor " << (index + 1) << ")");
			}
			pMonitorEdid = &it->second;
		}
		else
		{
			pMonitorEdid = &s_KnownMonitorEdid;
		}

		UpdateEdidHdrMetadata(*pMonitorEdid, maxNits, minNits, maxFALL);
		UpdateEdidFreeSyncRange(*pMonitorEdid, freeSyncMinHz, freeSyncMaxHz);
		if (widthCm > 0 || heightCm > 0)
		{
			UpdateEdidPhysicalSize(*pMonitorEdid, widthCm, heightCm);
		}

		(*pMonitorEdid)[127] = CalculateEdidChecksum(*pMonitorEdid);
	}

	IDDCX_MONITOR_INFO MonitorInfo = {};
	MonitorInfo.Size = sizeof(MonitorInfo);
	MonitorInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
	MonitorInfo.ConnectorIndex = index;
	MonitorInfo.MonitorDescription.Size = sizeof(MonitorInfo.MonitorDescription);
	MonitorInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
	if (pMonitorEdid->size() > UINT_MAX)
	{
		VDD_LOG_ERROR("Edid size passes UINT_Max, escape to prevent loading borked display");
	}
	else
	{
		MonitorInfo.MonitorDescription.DataSize = static_cast<UINT>(pMonitorEdid->size());
	}
	MonitorInfo.MonitorDescription.pData = pMonitorEdid->data();

	if (isIndependent)
	{
		// Independent displays always use their record GUID as ContainerId and never
		// touch the Sunshine upstream VDD client GUID EDID cache.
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

	IDARG_OUT_MONITORCREATE MonitorCreateOut;
	NTSTATUS Status = IddCxMonitorCreate(m_Adapter, &MonitorCreate, &MonitorCreateOut);
	if (NT_SUCCESS(Status))
	{
		VDD_LOG_DEBUG("Monitor created successfully.");
		IDDCX_MONITOR newMonitor = MonitorCreateOut.MonitorObject;

		if (newMonitor == nullptr)
		{
			VDD_LOG_ERROR("Invalid monitor handle");
			return;
		}

		auto *pContext = WdfObjectGet_IndirectDeviceContextWrapper(MonitorCreateOut.MonitorObject);
		pContext->pContext = this;

		if (isIndependent)
		{
			// Publish the per-monitor mode tables before arrival so the OS's
			// description/target-mode callbacks resolve this monitor to its own
			// mode list. Sunshine upstream VDD monitors never appear in these maps.
			lock_guard<mutex> modeLock(s_MonitorModeMapMutex);
			s_DescriptionModes[independentEdid] = descriptionModes;
			s_TargetModes[newMonitor] = descriptionModes;
		}

		IDARG_OUT_MONITORARRIVAL ArrivalOut;
		Status = IddCxMonitorArrival(newMonitor, &ArrivalOut);
		if (NT_SUCCESS(Status))
		{
			m_Monitors[index] = newMonitor;
			if (isIndependent)
			{
				// Independent display GUID identity lives in m_IndependentDisplays; keep the
				// Sunshine upstream VDD client-GUID bookkeeping untouched.
				m_MonitorGuids.erase(index);
			}
			else if (pClientGuid != nullptr)
			{
				m_MonitorGuids[index] = *pClientGuid;
			}
			else
			{
				m_MonitorGuids.erase(index);
			}

			MonitorCreationParams creationParams;
			creationParams.owner = isIndependent ? MonitorOwner::Independent : MonitorOwner::SunshineVdd;
			if (isIndependent)
			{
				creationParams.hasClientGuid = false;
				creationParams.clientGuid = independentIt->second.guid;
			}
			else if (pClientGuid != nullptr)
			{
				creationParams.hasClientGuid = true;
				creationParams.clientGuid = *pClientGuid;
			}
			creationParams.maxNits = maxNits;
			creationParams.minNits = minNits;
			creationParams.maxFALL = maxFALL;
			creationParams.widthCm = widthCm;
			creationParams.heightCm = heightCm;
			m_MonitorCreationParams[index] = creationParams;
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
		}
		else
		{
			VDD_LOG_ERROR_STREAM("Failed to report monitor arrival. Status: " << Status);
			if (isIndependent)
			{
				lock_guard<mutex> modeLock(s_MonitorModeMapMutex);
				s_DescriptionModes.erase(independentEdid);
				s_TargetModes.erase(newMonitor);
			}
			WdfObjectDelete(newMonitor);
		}
	}
	else
	{
		VDD_LOG_ERROR_STREAM("Failed to create monitor. Status: " << Status);
	}
}

bool IndirectDeviceContext::DestroyMonitor(unsigned int index)
{
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);

	auto monIt = m_Monitors.find(index);
	if (monIt == m_Monitors.end() || monIt->second == nullptr)
	{
		VDD_LOG_WARNING_STREAM("Monitor handle for index " << index << " is already null or not found");
		m_MonitorCreationParams.erase(index);
		m_MonitorDescriptionModes.erase(index);
		m_PendingMonitorModeRecreation.erase(index);
		return true;
	}

	IDDCX_MONITOR hMonitor = monIt->second;

	VDD_LOG_DEBUG_STREAM("Destroying monitor (Index: " << index << ")");

	try
	{
		// Join processors whose bounded stop expired in an earlier callback and
		// have exited since. Without blocking: a worker for another monitor that
		// is still busy must not delay this monitor's destruction.
		ReapRetiredProcessors(0);

		// Nothing may call into IddCx for this monitor once it departs, so its
		// worker must be gone before IddCxMonitorDeparture. A worker can only be
		// stuck behind an IddCx callback for this monitor, and that callback
		// needs m_monitorsMutex, which this thread holds. Waiting without a bound
		// would therefore deadlock both; give up instead and keep the monitor for
		// a later retry, like a failed departure below.
		if (!WaitForProcessorRetirement(hMonitor, DestroyJoinTimeoutMs) ||
		    !RetireProcessor(DetachProcessorLocked(hMonitor), hMonitor, DestroyJoinTimeoutMs))
		{
			VDD_LOG_ERROR_STREAM("Swap-chain worker for monitor index " << index
			                     << " is still stopping; retaining monitor for a later retry");
			return false;
		}

		// Quiesce resources that can reference the monitor before asking IddCx
		// to destroy it. Persistent bookkeeping is retained until departure
		// succeeds so a failed attempt remains retryable.
		{
			auto meIt = m_MouseEvents.find(hMonitor);
			if (meIt != m_MouseEvents.end())
			{
				if (meIt->second != nullptr)
				{
					VDD_LOG_DEBUG("Cleaning up hardware cursor event handle");
					CloseHandle(meIt->second);
				}
				m_MouseEvents.erase(meIt);
				VDD_LOG_DEBUG("Hardware cursor event handle cleaned up");
			}
		}

		// The swap-chain worker was joined above, so nothing still holds the
		// monitor; a departure that fails anyway is retried below.
		NTSTATUS Status = STATUS_UNSUCCESSFUL;
		{
			VDD_LOG_DEBUG("Reporting monitor departure to system");
			int retryCount = 0;
			const int maxRetries = 3;

			while (retryCount < maxRetries)
			{
				Status = IddCxMonitorDeparture(hMonitor);
				if (NT_SUCCESS(Status))
				{
					VDD_LOG_DEBUG("Successfully reported monitor departure");
					break;
				}

				retryCount++;
				VDD_LOG_WARNING_STREAM("Failed to report monitor departure attempt " << retryCount
				                       << "/" << maxRetries << ". Status: 0x" << hex << Status);

				if (retryCount < maxRetries)
				{
					Sleep(100);
				}
			}
		}

		if (!NT_SUCCESS(Status))
		{
			// Keep the monitor registered so a later request can retry departure.
			// An arrived IDDCX_MONITOR must not be deleted directly.
			VDD_LOG_ERROR("All monitor departure attempts failed; retaining monitor for a later retry");
			return false;
		}
	}
	catch (const exception &e)
	{
		VDD_LOG_ERROR_STREAM("Exception during monitor destruction (Index: " << index
		                     << "); retaining monitor for a later retry: " << e.what());
		return false;
	}
	catch (...)
	{
		VDD_LOG_ERROR("Unknown exception during monitor destruction; retaining monitor for a later retry");
		return false;
	}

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

	{
		auto independentIt = m_IndependentDisplays.find(index);
		lock_guard<mutex> modeLock(s_MonitorModeMapMutex);
		s_TargetModes.erase(hMonitor);
		if (independentIt != m_IndependentDisplays.end() && !independentIt->second.edid.empty())
		{
			// Independent displays publish a per-EDID description mode table; drop it
			// when the monitor departs. The persistent m_IndependentDisplays record
			// itself is kept until an explicit DELETE.
			s_DescriptionModes.erase(independentIt->second.edid);
		}
	}

	{
		auto guidIt = m_MonitorGuids.find(index);
		if (guidIt != m_MonitorGuids.end())
		{
			lock_guard<mutex> edidLock(s_EdidMapMutex);
			s_ClientGuidEdidMap.erase(guidIt->second);
			m_MonitorGuids.erase(guidIt);
			VDD_LOG_DEBUG("Cleaned up EDID cache for monitor client GUID");
		}
	}

	m_Monitors.erase(monIt);
	m_MonitorCreationParams.erase(index);
	m_MonitorDescriptionModes.erase(index);
	m_PendingMonitorModeRecreation.erase(index);
	VDD_LOG_INFO_STREAM("Monitor departed successfully (Index: " << index << ")");
	return true;
}

void IndirectDeviceContext::DestroyAllMonitors()
{
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);

	VDD_LOG_INFO("Destroying all monitors.");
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
		DestroyMonitor(idx);
		if (!m_Monitors.empty())
		{
			Sleep(50);
		}
	}
}

bool IndirectDeviceContext::IsIndependentIndexLocked(unsigned int index) const
{
	return m_IndependentDisplays.find(index) != m_IndependentDisplays.end();
}

void IndirectDeviceContext::DestroySunshineVddMonitors()
{
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);

	VDD_LOG_INFO("Destroying Sunshine upstream VDD monitors (independent displays are left untouched).");
	vector<unsigned int> indices;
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
	for (unsigned int idx : indices)
	{
		DestroyMonitor(idx);
		Sleep(50);
	}
}

int IndirectDeviceContext::AllocateSunshineVddIndex() const
{
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);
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
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);

	if (!m_AdapterInitialized || m_Adapter == nullptr)
	{
		VDD_LOG_WARNING_STREAM("RestoreIndependentDisplays: adapter not initialized; keeping "
		                       << m_IndependentDisplays.size() << " independent display record(s) for a later retry");
		return 0;
	}

	std::size_t restored = 0;
	for (const auto &pair : m_IndependentDisplays)
	{
		const unsigned int index = pair.first;
		if (m_Monitors.count(index) != 0)
		{
			++restored;
			continue;
		}
		VDD_LOG_INFO_STREAM("RestoreIndependentDisplays: creating independent display index=" << index);
		CreateMonitor(index);
		if (m_Monitors.count(index) != 0)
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
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);

	auto fillResponse = [&](const GUID &guid)
	{
		response = {};
		response.Size = sizeof(VDD_DISPLAY_RESPONSE);
		response.Reserved = 0;
		response.Capacity = VDD_DISPLAY_CAPACITY;
		response.ActiveMask = 0;
		for (const auto &pair : m_Monitors)
		{
			if (pair.second != nullptr && pair.first < VDD_DISPLAY_CAPACITY)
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

		unsigned int index = VDD_DISPLAY_CAPACITY;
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

		CreateMonitor(index);
		if (m_Monitors.count(index) == 0)
		{
			VDD_LOG_ERROR_STREAM("Independent display CREATE: failed to create monitor index=" << index << "; rolling back");
			m_IndependentDisplayIndex.erase(record.guid);
			m_IndependentDisplays.erase(index);
			fillResponse(config.guid);
			return STATUS_UNSUCCESSFUL;
		}
		fillResponse(record.guid);
		return STATUS_SUCCESS;
	}

	case VDD_DISPLAY_CONFIGURE:
	{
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
		const unsigned int index = guidIt->second;
		auto recordIt = m_IndependentDisplays.find(index);
		if (recordIt == m_IndependentDisplays.end())
		{
			return STATUS_OBJECT_NAME_NOT_FOUND;
		}

		const IndependentDisplayConfig previous = recordIt->second;
		IndependentDisplayConfig updated = previous;
		updated.name = config.name.empty() ? (L"Display " + std::to_wstring(index)) : config.name;
		updated.modes = config.modes;
		updated.physicalWidthCm = config.physicalWidthCm;
		updated.physicalHeightCm = config.physicalHeightCm;
		updated.edid = BuildIndependentDisplayEdid(updated.name, updated.guid, updated.physicalWidthCm, updated.physicalHeightCm);
		recordIt->second = updated;
		VDD_LOG_INFO_STREAM("Independent display CONFIGURE: index=" << index << " name=" << WStringToString(updated.name)
		                    << " modes=" << updated.modes.size());

		bool configured = false;
		if (m_Monitors.count(index) != 0 || m_MonitorCreationParams.count(index) != 0)
		{
			configured = RecreateMonitor(index);
		}
		else
		{
			CreateMonitor(index);
			configured = m_Monitors.count(index) != 0;
		}
		if (!configured)
		{
			if (m_Monitors.count(index) != 0)
			{
				// The old monitor is still live (departure failed); keep its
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
		auto guidIt = m_IndependentDisplayIndex.find(config.guid);
		if (guidIt == m_IndependentDisplayIndex.end())
		{
			return STATUS_OBJECT_NAME_NOT_FOUND;
		}
		const unsigned int index = guidIt->second;
		if (m_Monitors.count(index) != 0)
		{
			if (!DestroyMonitor(index))
			{
				VDD_LOG_ERROR_STREAM("Independent display DELETE: departure failed for index=" << index
				                     << "; keeping record for a later retry");
				fillResponse(config.guid);
				return STATUS_UNSUCCESSFUL;
			}
		}
		m_MonitorCreationParams.erase(index);
		m_MonitorDescriptionModes.erase(index);
		m_PendingMonitorModeRecreation.erase(index);
		m_IndependentDisplayIndex.erase(guidIt);
		m_IndependentDisplays.erase(index);
		VDD_LOG_INFO_STREAM("Independent display DELETE: removed index=" << index);
		fillResponse(config.guid);
		return STATUS_SUCCESS;
	}

	default:
		return STATUS_INVALID_PARAMETER;
	}
}

IndirectDeviceContext::MonitorRecreationResult IndirectDeviceContext::RecreateAllMonitors()
{
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);

	vector<unsigned int> monitorIndices;
	monitorIndices.reserve(m_MonitorCreationParams.size());
	for (const auto &pair : m_MonitorCreationParams)
	{
		monitorIndices.push_back(pair.first);
	}
	// Independent display records whose monitor is not live (e.g. an earlier creation
	// failed) are recreated too; RecreateMonitor covers live Sunshine VDD + independent displays.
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
		CreateMonitor(index);
		if (m_Monitors.count(index) != 0)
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
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);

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
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);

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
	if (monIt == m_Monitors.end() || monIt->second == nullptr ||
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

	NTSTATUS status = IddCxMonitorUpdateModes2(monIt->second, &inArgs);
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
	std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex);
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
		if (pair.second == nullptr || IsIndependentIndexLocked(pair.first))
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

		NTSTATUS status = IddCxMonitorUpdateModes2(pair.second, &inArgs);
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
