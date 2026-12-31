#pragma once

#include "..\Driver.h"
#include "..\Rendering\SwapChainProcessor.h"
#include "MonitorState.h"

#include <vdd_display_ioctl.h>

#include <condition_variable>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace Microsoft
{
	namespace IndirectDisp
	{
		class IndirectDeviceContext
		{
		public:
			struct MonitorRecreationResult
			{
				std::size_t expected = 0;
				std::size_t recreated = 0;
			};

			IndirectDeviceContext(_In_ WDFDEVICE WdfDevice);
			virtual ~IndirectDeviceContext();

			void InitAdapter();
			void FinishInit();

			// Owner of a live monitor. Sunshine upstream VDD monitors are created by the Sunshine upstream VDD
			// IOCTL_VDD_COMMAND path (CREATEMONITOR) and use the global EDID/mode
			// list; independent displays are created from an m_IndependentDisplays record
			// via IOCTL_VDD_DISPLAY_CONTROL and own a per-monitor EDID/mode list.
			enum class MonitorOwner
			{
				SunshineVdd = 0,
				Independent = 1
			};

			// Persistent description of a independent display. Keyed by monitor index
			// (1..15) in m_IndependentDisplays; index 0 stays reserved for the Sunshine upstream VDD monitor
			// monitors. The record survives destroy/reload and is only removed by
			// an explicit DELETE. The stable GUID -> index mapping also keeps the
			// existing index-addressed frame channel (IOCTL_VDD_OPEN_FRAME_CHANNEL
			// Index in m_IndependentDisplays maps to the VDD frame channel monitor index without an ABI change.
			struct IndependentDisplayConfig
			{
				GUID guid{};
				std::wstring name;
				std::vector<std::tuple<int, int, int, int>> modes;
				std::vector<BYTE> edid;
				float physicalWidthCm = 0.0f;
				float physicalHeightCm = 0.0f;
			};

			void CreateMonitor(unsigned int index, const GUID *pClientGuid = nullptr, float maxNits = 1000.0f, float minNits = 0.0001f, float maxFALL = 0.0f, float widthCm = 0.0f, float heightCm = 0.0f);
			bool DestroyMonitor(unsigned int index);

			// Independent display control (IOCTL_VDD_DISPLAY_CONTROL). The caller has
			// already parsed and validated the request into config; response is
			// always filled for success statuses.
			NTSTATUS HandleDisplayControlRequest(UINT32 operation, const IndependentDisplayConfig &config, VDD_DISPLAY_RESPONSE &response);
			// Sunshine upstream VDD-only teardown used by DESTROYMONITOR; independent displays stay.
			void DestroySunshineVddMonitors();
			// Lowest index in 0..15 that is neither an independent display nor occupied by a
			// Sunshine upstream VDD monitor (or pending Sunshine upstream VDD recreation). Returns -1 if full.
			int AllocateSunshineVddIndex() const;
			// Creates every persisted independent display record that is not live.
			// Used after adapter (re)initialization; records are never dropped on
			// failure.
			std::size_t RestoreIndependentDisplays();

			void AssignSwapChain(IDDCX_MONITOR Monitor, IDDCX_SWAPCHAIN SwapChain, LUID RenderAdapter, HANDLE NewFrameEvent);
			void UnassignSwapChain(IDDCX_MONITOR Monitor);
			void CommitModes(const IDARG_IN_COMMITMODES *pInArgs);
			void CommitModes2(const IDARG_IN_COMMITMODES2 *pInArgs);
			void UpdateMonitorHdrLuminanceMetadata(IDDCX_MONITOR Monitor, float maxNits, float minNits, float maxFALL);
			NTSTATUS OpenFrameChannel(const VDD_FRAME_CHANNEL_OPEN_REQUEST& request,
			                          HANDLE targetProcess,
			                          VDD_FRAME_CHANNEL_OPEN_RESPONSE& response);

			bool HasActiveSwapChain() const { std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex); return !m_ProcessingThreads.empty(); }
			bool HasActiveMonitor() const { std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex); return !m_Monitors.empty(); }
			bool HasMonitor(unsigned int index) const { std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex); return m_Monitors.count(index) > 0; }
			bool HasIndependentDisplays() const { std::lock_guard<std::recursive_mutex> lock(m_monitorsMutex); return !m_IndependentDisplays.empty(); }
			void UnassignAllSwapChains();
			void DestroyAllMonitors();
			MonitorRecreationResult RecreateAllMonitors();

			int RefreshMonitorModes(bool refreshMonitorDescription, bool reuseLiveDescriptions = false);

		protected:
		// IddCx arms a watchdog of about 5 s around EvtIddCxMonitorAssignSwapChain
		// and EvtIddCxMonitorUnassignSwapChain and holds the monitor lock while
		// they run (upstream Virtual-Display-Driver #531, from dump analysis). A
		// worker blocked in WdfObjectDelete(swap chain) needs that lock to finish,
		// so these callbacks must never wait for a worker without a bound. Assign
		// also creates the D3D11 device, so its budget is tighter than Unassign's.
		static constexpr DWORD UnassignJoinTimeoutMs = 1000;
		static constexpr DWORD AssignJoinTimeoutMs = 500;
		// Control paths run under no IddCx watchdog, but they hold m_monitorsMutex,
		// so their wait is bounded too: a worker can only be stuck behind an IddCx
		// callback that itself needs this lock.
		static constexpr DWORD DestroyJoinTimeoutMs = 2000;
		// Nothing notifies when a retired worker finally exits, so a wait for its
		// retirement reaps in slices of this length instead of sleeping to its
		// deadline.
		static constexpr DWORD RetirementReapSliceMs = 10;

			struct MonitorCreationParams
			{
				bool hasClientGuid = false;
				GUID clientGuid{};
				float maxNits = 1000.0f;
				float minNits = 0.0001f;
				float maxFALL = 0.0f;
				float widthCm = 0.0f;
				float heightCm = 0.0f;
				MonitorOwner owner = MonitorOwner::SunshineVdd;
			};

			bool IsIndependentIndexLocked(unsigned int index) const;
			bool RecreateMonitor(unsigned int index);
			bool UpdateTargetModesWithinDescription(unsigned int index, const std::vector<std::tuple<int, int, int, int>> &modes);

		// Moves the processor for Monitor out of m_ProcessingThreads and counts it
		// as retiring. The caller holds m_monitorsMutex. The count stays in place
		// until the worker has actually exited, whether that happens inside
		// RetireProcessor() or later in ReapRetiredProcessors().
		std::unique_ptr<SwapChainProcessor> DetachProcessorLocked(IDDCX_MONITOR Monitor);
		// Stops the worker with a bounded wait and destroys it once it has exited.
		// Returns false if the worker was still busy; the processor is then kept in
		// m_RetiredProcessors and still counted as retiring. The join may run with
		// m_monitorsMutex held (control paths) or released (IddCx callbacks), but
		// never holds m_RetirementMutex.
		bool RetireProcessor(std::unique_ptr<SwapChainProcessor> processor, IDDCX_MONITOR Monitor, DWORD timeoutMs);
		// Waits up to timeoutMs until no processor for Monitor is retiring.
		bool WaitForProcessorRetirement(IDDCX_MONITOR Monitor, DWORD timeoutMs);
		// Joins retired processors whose worker has exited by now. Stops at the
		// caller's budget; busy workers never hold back the others.
		void ReapRetiredProcessors(DWORD timeoutMs);
		void FinishProcessorRetirement(IDDCX_MONITOR Monitor);
		// Closes the monitor's cursor event so a new one can be set up, unless a
		// worker that is still retiring may still wait on it. Returns whether the
		// caller may export the cursor for the new assignment. The caller holds
		// m_monitorsMutex.
		bool ReleaseCursorEventLocked(IDDCX_MONITOR Monitor, bool previousWorkerRetired);

			WDFDEVICE m_WdfDevice;
			IDDCX_ADAPTER m_Adapter;
			bool m_AdapterInitialized = false;
			mutable std::recursive_mutex m_monitorsMutex;
			// Persistent independent display records (index -> config, GUID -> index).
			// Unlike m_Monitors these are NOT cleared by DestroyMonitor or by
			// driver reload; only an explicit DELETE removes them.
			std::map<unsigned int, IndependentDisplayConfig> m_IndependentDisplays;
			std::map<GUID, unsigned int, GuidComparator> m_IndependentDisplayIndex;
			std::map<unsigned int, IDDCX_MONITOR> m_Monitors;
			std::map<unsigned int, GUID> m_MonitorGuids;
			std::map<unsigned int, MonitorCreationParams> m_MonitorCreationParams;
			// Mode list each live monitor was created with, i.e. the monitor
			// description Windows parsed on arrival.
			std::map<unsigned int, std::vector<std::tuple<int, int, int, int>>> m_MonitorDescriptionModes;
			// A failed recreation must be retried even if SETMODES repeats the
			// staged list. The old monitor may already have been quiesced.
			std::set<unsigned int> m_PendingMonitorModeRecreation;

			std::map<IDDCX_MONITOR, DISPLAYCONFIG_VIDEO_SIGNAL_INFO> m_CommittedTargetModes;
			// Presence in this map means CommitModes2 supplied an authoritative
			// target color space. The bool is true for HDR10 and false for SDR/WCG.
			std::map<IDDCX_MONITOR, bool> m_CommittedTargetHdrStates;
			std::map<IDDCX_MONITOR, std::unique_ptr<SwapChainProcessor>> m_ProcessingThreads;
			std::map<IDDCX_MONITOR, HANDLE> m_MouseEvents;
		// Processors whose worker outlived a bounded stop. Owned by the context
		// until ReapRetiredProcessors() can join them.
		std::vector<std::pair<IDDCX_MONITOR, std::unique_ptr<SwapChainProcessor>>> m_RetiredProcessors;
		// Detached processors per monitor whose worker has not exited yet. Guarded
		// by m_RetirementMutex, which is never held while joining a worker or while
		// taking m_monitorsMutex. Retirement therefore completes even while another
		// thread holds m_monitorsMutex and waits on m_RetirementCv.
		std::mutex m_RetirementMutex;
		std::condition_variable m_RetirementCv;
		std::map<IDDCX_MONITOR, unsigned int> m_RetiringProcessors;

		public:
			static const DISPLAYCONFIG_VIDEO_SIGNAL_INFO s_KnownMonitorModes[];
			static std::vector<BYTE> s_KnownMonitorEdid;
		};
	}
}
