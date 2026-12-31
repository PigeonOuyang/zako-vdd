#include "MonitorState.h"

std::map<IDDCX_MONITOR, MonitorHdrSettings> s_MonitorHdrSettingsMap;
std::mutex s_HdrSettingsMutex;

std::map<std::vector<BYTE>, MonitorModeList> s_DescriptionModes;
std::map<IDDCX_MONITOR, MonitorModeList> s_TargetModes;
std::mutex s_MonitorModeMapMutex;
