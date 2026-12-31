#pragma once

#include <map>
#include <mutex>
#include <tuple>
#include <vector>

#include "..\Driver.h"

struct GuidComparator
{
	bool operator()(const GUID& lhs, const GUID& rhs) const
	{
		if (lhs.Data1 != rhs.Data1)
		{
			return lhs.Data1 < rhs.Data1;
		}
		if (lhs.Data2 != rhs.Data2)
		{
			return lhs.Data2 < rhs.Data2;
		}
		if (lhs.Data3 != rhs.Data3)
		{
			return lhs.Data3 < rhs.Data3;
		}
		for (int i = 0; i < 8; i++)
		{
			if (lhs.Data4[i] != rhs.Data4[i])
			{
				return lhs.Data4[i] < rhs.Data4[i];
			}
		}
		return false;
	}
};

struct MonitorHdrSettings
{
	float maxNits;
	float minNits;
	float maxFALL;
};

extern std::map<GUID, std::vector<BYTE>, GuidComparator> s_ClientGuidEdidMap;
extern std::mutex s_EdidMapMutex;

extern std::map<IDDCX_MONITOR, MonitorHdrSettings> s_MonitorHdrSettingsMap;
extern std::mutex s_HdrSettingsMutex;

// Per-monitor mode lists for managed monitors (never populated for legacy
// monitors, which keep using the global monitorModes list).
// s_DescriptionModes is keyed by the exact EDID bytes handed to IddCx so
// EvtIddCxParseMonitorDescription(2) can recover the mode list of the managed
// monitor being parsed. s_TargetModes is keyed by the live IDDCX_MONITOR handle
// so EvtIddCxMonitorQueryTargetModes(2) can answer per monitor.
using MonitorModeList = std::vector<std::tuple<int, int, int, int>>;
extern std::map<std::vector<BYTE>, MonitorModeList> s_DescriptionModes;
extern std::map<IDDCX_MONITOR, MonitorModeList> s_TargetModes;
extern std::mutex s_MonitorModeMapMutex;
