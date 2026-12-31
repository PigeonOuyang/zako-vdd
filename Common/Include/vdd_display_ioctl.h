#pragma once
#include <Windows.h>
#include <winioctl.h>

/*
 * 独立虚拟显示器控制接口 (Independent Virtual Display control)
 *
 * 与 Sunshine 上游 VDD 通道 (IOCTL_VDD_COMMAND, 见 vdd_control_ioctl.h) 相互独立：
 *  - 上游通道（Sunshine 自带副屏/仅副屏、Zako HDR、index 0）保持原样，由
 *    SETMODES / CREATEMONITOR / DESTROYMONITOR / REFRESHMODES / RELOAD_DRIVER 管理；
 *  - 本接口按 DisplayId (GUID) 管理独立显示器（index 1..15），每块拥有自己的
 *    EDID（唯一序列号 + 0xFC ASCII 名称）、模式列表（首项为首选模式）、可选物理尺寸；
 *    上游命令不会创建、刷新、重载或销毁独立显示器，反之亦然。
 *
 * 说明：
 *  - 名称受 EDID 0xFC 描述符限制：最多 13 个 ASCII 字符 (0x20..0x7E)，更长的名称会被截断，
 *    非法字符替换为空格；需要中文/长名称时由主机或客户端 UI 自行维护别名。
 *  - DisplayId 同时用作 Windows MonitorContainerId；index 在显示器生命周期内保持稳定
 *    （CONFIGURE 不改变 index，DELETE 后释放），未来多虚拟屏管理可复用该接口。
 *  - 所有 CREATE/CONFIGURE/DELETE 均为按 GUID 操作；不会触碰 index 0 的 Sunshine 上游 VDD 显示器。
 */

// {DA9F8C2B-7E4F-49A1-9D4E-6F2B0E1A0C4D} VDD control device interface.
#define IOCTL_VDD_DISPLAY_CONTROL \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x806, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)

#define VDD_DISPLAY_QUERY 0u
#define VDD_DISPLAY_CREATE 1u
#define VDD_DISPLAY_CONFIGURE 2u
#define VDD_DISPLAY_DELETE 3u

#define VDD_DISPLAY_CAPACITY 16u
#define VDD_DISPLAY_MAX_MODES 32u
#define VDD_DISPLAY_NAME_CHARS 16u

#define VDD_DISPLAY_MIN_DIMENSION 256u
#define VDD_DISPLAY_MAX_WIDTH 8192u
#define VDD_DISPLAY_MAX_HEIGHT 4320u
#define VDD_DISPLAY_MIN_REFRESH 24u
#define VDD_DISPLAY_MAX_REFRESH 240u

typedef struct VDD_DISPLAY_MODE {
  UINT32 Width;
  UINT32 Height;
  UINT32 RefreshRate;
  UINT32 Reserved;
} VDD_DISPLAY_MODE;

/*
 * 请求头（96 字节）。CREATE/CONFIGURE 且 ModeCount > 0 时，输入缓冲区紧跟
 * ModeCount 个 VDD_DISPLAY_MODE；ModeCount == 0 时使用 Width/Height/RefreshRate
 * 作为单模式列表。Name 必须 NUL 结尾；空名称由驱动生成 "Display N"。
 */
typedef struct VDD_DISPLAY_REQUEST {
  UINT32 Size;        // 输入缓冲总字节数: sizeof(VDD_DISPLAY_REQUEST) + ModeCount*sizeof(VDD_DISPLAY_MODE)
  UINT32 Operation;   // QUERY / CREATE / CONFIGURE / DELETE
  UINT32 Reserved0;
  UINT32 Reserved1;
  GUID DisplayId;     // 稳定 GUID，同时作为 Windows ContainerId
  UINT32 Width;       // 首模式回退 / 响应摘要
  UINT32 Height;
  UINT32 RefreshRate;
  UINT32 Reserved2;
  WCHAR Name[VDD_DISPLAY_NAME_CHARS]; // ASCII，最多 13 字符用于 EDID 0xFC
  UINT32 ModeCount;   // 后续 VDD_DISPLAY_MODE 数量 (0..VDD_DISPLAY_MAX_MODES)
  UINT32 Reserved3;
  float PhysicalWidthCm;  // 可选 EDID 物理尺寸；0 表示沿用模板
  float PhysicalHeightCm;
} VDD_DISPLAY_REQUEST;

typedef struct VDD_DISPLAY_RESPONSE {
  UINT32 Size;
  UINT32 Capacity;    // VDD_DISPLAY_CAPACITY
  UINT32 ActiveMask;  // bit N 置位表示 index N 当前有活动的 VDD 显示器
  UINT32 Reserved;
  GUID DisplayId;
  UINT32 Index;       // 该 GUID 当前索引；不存在时为 UINT_MAX
  UINT32 Width;       // 该 GUID 首模式；不存在时为 0
  UINT32 Height;
  UINT32 RefreshRate;
} VDD_DISPLAY_RESPONSE;

#ifdef __cplusplus
static_assert(sizeof(VDD_DISPLAY_MODE) == 16, "VDD_DISPLAY_MODE layout must stay stable");
static_assert(sizeof(VDD_DISPLAY_REQUEST) == 96, "VDD_DISPLAY_REQUEST layout must stay stable");
static_assert(sizeof(VDD_DISPLAY_RESPONSE) == 48, "VDD_DISPLAY_RESPONSE layout must stay stable");
#endif
