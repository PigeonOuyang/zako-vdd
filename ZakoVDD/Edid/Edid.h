#pragma once

#include <string>
#include <vector>
#include <windows.h>

bool IsKnownEdidProfileSetting(const std::wstring &settingValue);
void ApplyEdidProfileSetting(const std::wstring &settingValue);

void ModifyEdidSerialNumber(std::vector<BYTE> &edid, const GUID &clientGuid);
BYTE CalculateEdidChecksum(const std::vector<BYTE> &edid);
void UpdateEdidPhysicalSize(std::vector<BYTE> &edid, float widthCm, float heightCm);
void UpdateEdidHdrMetadata(std::vector<BYTE> &edid, float maxNits, float minNits, float maxFALL);
void UpdateEdidFreeSyncRange(std::vector<BYTE> &edid, BYTE minHz, BYTE maxHz);

// Builds a 256-byte EDID for a independent display. Always starts from the
// built-in default template (never from CustomEdid / s_KnownMonitorEdid), puts
// up to 13 ASCII bytes of `name` into the 0xFC descriptor, derives a unique
// product code + serial number from the full GUID, optionally patches the
// physical size, and recomputes the base and CEA checksums.
std::vector<BYTE> BuildIndependentDisplayEdid(const std::wstring &name, const GUID &guid, float widthCm, float heightCm);

int LoadKnownMonitorEdid();
