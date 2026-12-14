#pragma once

#include <dinput.h>
#include <cfgmgr32.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// Contract
//
// * No DirectInput error ever reaches a caller. Unplugging, losing acquisition,
//   reacquire throttling, settling after reconnect, hotplug debouncing and
//   enumeration are all handled inside Update(). Callers see either the last
//   good data or neutral data.
//
// * One instance per thread, never shared:
//     GameInput   - emulator thread; opens only the devices its bindings
//                   resolve to (allowlist), fixed at construction. To apply a
//                   new config, destroy it and construct a new one.
//     ConfigInput - config-dialog thread; opens every device; lives as long as
//                   the dialog.
//   Each instance has its own IDirectInput8, its own device list and its own
//   enumeration worker. DEVICEIDs never cross instances: bindings cross threads
//   as DEVICEKEYs (what the INI stores), so a rebuild resolves them exactly as
//   an emulator restart would.
//
// * The only state shared between threads is HotplugWatcher (process-wide):
//   an atomic sequence number plus the time of the last event.
//
// * Within an instance, DEVICEID is an index into a device list that only grows,
//   in first-seen order. Product counters and FindByName's "similar" rule
//   depend on list position, so entries are never removed or reordered.
//   The system mouse stays outside the list (DEVICE_SYSMOUSE), as g_sysMouse
//   is today.
// ---------------------------------------------------------------------------

// Important note is that DInputDeviceSet only grows. In case of emulator loop,
// it is absolutely not a trouble because set of controllers in allowlisted.
// For config, we are just hoping that no one will plug 100000 controllers...

typedef int DEVICEID;
constexpr DEVICEID DEVICE_NONE = -1;
constexpr DEVICEID DEVICE_SYSMOUSE = -2;

constexpr LONG MINAXISVALUE = -32767;
constexpr LONG MAXAXISVALUE = 32767;

enum class RumbleType : BYTE
{
	None = 0,
	Constant = 1,
	Periodic = 2,
	Direct = 4,	  // Adaptoid, through IDirectInputDevice8::Escape
};

constexpr RumbleType operator|(RumbleType a, RumbleType b) { return RumbleType(BYTE(a) | BYTE(b)); }
constexpr RumbleType operator&(RumbleType a, RumbleType b) { return RumbleType(BYTE(a) & BYTE(b)); }
inline RumbleType &operator|=(RumbleType &a, RumbleType b) { return a = a | b; }

enum class AdaptoidPakStatus : BYTE
{
	NotInitialized = 0x01,
	NoPlugin = 0x02,
};

constexpr AdaptoidPakStatus operator|(AdaptoidPakStatus a, AdaptoidPakStatus b) { return AdaptoidPakStatus(BYTE(a) | BYTE(b)); }

union DEVICESTATE
{
	DIJOYSTATE joy;
	DIMOUSESTATE2 mouse;
	BYTE keys[256];
};

enum class DeviceKind : BYTE
{
	Pad = 0,
	Keyboard = 1,
	Mouse = 2,
};

struct DEVICEINFO
{
	GUID guidInstance;
	std::string productName;
	BYTE bProductCounter; // 0 = name is unique; otherwise 1, 2, 3... in first-seen order
	DeviceKind kind;
	RumbleType effType;
	bool fAdaptoid;
};

// For now I am not using GUID for an actual lookups. It is way too unreliable 
struct DEVICEKEY
{
	// GUID guid;
	std::string productName;
	BYTE bProductCounter;
	DeviceKind kind;
};

struct RUMBLETARGET
{
	GUID guid;		 // GUID_NULL = no rumble device (matched by GUID only, as InitiateControllers does today)
	RumbleType type;
	long lStrength;
};

struct GAMEINPUTDESC
{
	HWND hMainWindow;
	std::vector<DEVICEKEY> slotKeys; // slot i == slotKeys[i]; callers pass one key per distinct device
	RUMBLETARGET rumble[4];
	bool fMouseExclusive;
};

enum class RumbleTestResult
{
	Played,
	Busy,		 // another handle (the running game) holds the device exclusively; show a warning
	Unsupported,
};

class HotplugWatcher
{
public:
	static void ProcessAttach();
	static void ProcessDetach();

	static void AddRef();
	static void Release();

	static DWORD Sequence();
	static DWORD LastEventTick();

private:
	static DWORD CALLBACK OnNotify(HCMNOTIFICATION hNotify, PVOID pContext, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA pData, DWORD cbData);

	static CRITICAL_SECTION s_csRef;
	static LONG s_nRef;
	static HCMNOTIFICATION s_hNotify;
	static std::atomic<DWORD> s_dwSeq;
	static std::atomic<DWORD> s_dwLastEventTick;
};

class DInputDeviceSet
{
public:
	DInputDeviceSet(HINSTANCE hInst, HWND hWnd, bool fOpenAll, bool fCollectObjectNames);
	~DInputDeviceSet();
	DInputDeviceSet(const DInputDeviceSet &) = delete;
	DInputDeviceSet &operator=(const DInputDeviceSet &) = delete;

	void Update();
	DWORD Generation() const { return m_dwGeneration; }

	int Count() const { return (int)m_devices.size(); }
	const DEVICEINFO &Info(DEVICEID id) const { return DeviceAt(id).info; }
	bool IsConnected(DEVICEID id) const { return DeviceAt(id).phase != Phase::Disconnected; }
	bool IsActive(DEVICEID id) const { return DeviceAt(id).phase == Phase::Active; }
	const DEVICESTATE &State(DEVICEID id) const { return DeviceAt(id).state; }
	DWORD AcquireSerial(DEVICEID id) const { return DeviceAt(id).dwAcquireSerial; }
	std::string_view ObjectName(DEVICEID id, DWORD dwOffset) const;

	DEVICEID FindByGuid(REFGUID guid) const;
	DEVICEID FindByName(std::string_view productName, BYTE bProductCounter, bool fFindSimilar) const;
	DEVICEID FindByNameUnconnected(std::string_view productName) const;
	DEVICEID Resolve(const DEVICEKEY &key) const;
	DEVICEKEY KeyFor(DEVICEID id, DeviceKind kind) const;

	void SetWanted(DEVICEID id, DWORD dwCoopLevel);

	HRESULT AcquireNow(DEVICEID id);

	LPDIRECTINPUTDEVICE8 AcquiredHandle(DEVICEID id);

private:
	enum class Phase
	{
		Disconnected,
		Closed,
		Reacquiring,
		Settling,
		Active,
	};

	struct Device
	{
		DEVICEINFO info;
		std::vector<std::string> vObjectNames;

		LPDIRECTINPUTDEVICE8 pHandle;
		DWORD dwWantedCoop;
		DWORD dwCoopLevel;

		Phase phase;
		DWORD dwPhaseDeadline;
		DWORD dwAcquireSerial;

		DEVICESTATE state;
	};

	LPDIRECTINPUT8 m_pDI;
	HINSTANCE m_hInst;
	HWND m_hWnd;

	bool m_fOpenAll;
	bool m_fCollectObjectNames;

	std::vector<Device> m_devices; // !!!! only grows; DEVICEID == index
	Device m_sysMouse;
	DWORD m_dwGeneration;

	DWORD m_dwHotplugSeqSeen;

	std::thread m_enumThread;
	std::mutex m_enumMutex;
	std::condition_variable m_enumCv;
	bool enumStop_;
	bool m_fRescanRequested;
	bool m_fEnumResultReady;
	std::vector<DIDEVICEINSTANCE> m_vEnumResult;

	static const DEVICESTATE s_neutralJoy;
	static const DEVICESTATE s_neutralZero;

	Device &DeviceAt(DEVICEID id);
	const Device &DeviceAt(DEVICEID id) const;
	bool IsGamePad(const Device &dev) const;

	void EnumerateSync();
	void EnumThreadMain();
	void RequestRescan();
	bool CollectEnumerateAsync();
	void MergeEnumeration(const std::vector<DIDEVICEINSTANCE> &vFound);
	DEVICEID AddDevice(const DIDEVICEINSTANCE &ddi);
	void FillObjectNames(Device &dev);

	bool WantsOpen(const Device &dev) const;
	bool OpenDevice(Device &dev);
	void CloseDevice(Device &dev);
	bool TryAcquire(Device &dev, bool fForce = false, HRESULT *phr = nullptr);
	void ReadDevice(Device &dev);
	void SetPhase(Device &dev, Phase phase);
	void Neutralize(Device &dev) const;
};

class GameInput
{
public:
	GameInput(HINSTANCE hInst, const GAMEINPUTDESC &desc);
	~GameInput();
	GameInput(const GameInput &) = delete;
	GameInput &operator=(const GameInput &) = delete;

	void Update();

	const DEVICESTATE &State(int iSlot) const;
	bool IsSlotConnected(int iSlot) const;

	void SetMouseExclusive(bool fExclusive);
	bool IsMouseExclusive() const;

	void Rumble(int iControl, bool fOn);

	bool IsAdaptoid(int iControl) const;
	BYTE AdaptoidStatus(int iControl);
	bool AdaptoidReadPak(int iControl, DWORD dwAddress, BYTE abData[32]);
	bool AdaptoidWritePak(int iControl, DWORD dwAddress, const BYTE abData[32]);

private:
	struct RumbleSlot
	{
		RUMBLETARGET target;
		DEVICEID id;
		bool fOn;
		DWORD dwAcquireSerial;
		LPDIRECTINPUTEFFECT pEffect;
	};

	DInputDeviceSet m_set;
	HWND m_hMainWindow;

	std::vector<DEVICEKEY> m_vSlotKeys;
	std::vector<DEVICEID> m_vSlotDevice;
	DWORD m_dwResolvedGeneration;

	RumbleSlot m_rumble[4];

	bool m_fMouseExclusive;

	void ResolveSlots();
	void ApplyMouseCoop();
	bool EnsureEffect(RumbleSlot &slot);
	void ReleaseEffect(RumbleSlot &slot);
	HRESULT AdaptoidEscape(int iControl, DWORD dwCommand, LPVOID pIn, DWORD cbIn, LPVOID pOut, DWORD cbOut);
};

class ConfigInput
{
public:
	ConfigInput(HINSTANCE hInst, HWND hDlg);
	~ConfigInput();
	ConfigInput(const ConfigInput &) = delete;
	ConfigInput &operator=(const ConfigInput &) = delete;

	void Update();
	DWORD Generation() const { return m_set.Generation(); }

	int Count() const { return m_set.Count(); }
	const DEVICEINFO &Info(DEVICEID id) const { return m_set.Info(id); }
	bool IsConnected(DEVICEID id) const { return m_set.IsConnected(id); }
	bool IsActive(DEVICEID id) const { return m_set.IsActive(id); }
	DEVICEID FindByGuid(REFGUID guid) const { return m_set.FindByGuid(guid); }
	DEVICEID FindByName(std::string_view productName, BYTE bProductCounter, bool fFindSimilar) const
	{
		return m_set.FindByName(productName, bProductCounter, fFindSimilar);
	}
	DEVICEID Resolve(const DEVICEKEY &key) const { return m_set.Resolve(key); }
	DEVICEKEY KeyFor(DEVICEID id, DeviceKind kind) const { return m_set.KeyFor(id, kind); }
	GUID GuidFor(DEVICEID id) const { return m_set.Info(id).guidInstance; }

	const DEVICESTATE &State(DEVICEID id) const { return m_set.State(id); }

	std::string ObjectName(DEVICEID id, DWORD dwOffset) const;

	RumbleTestResult TestRumble(DEVICEID id, RumbleType rumbleType, long lStrength);

private:
	DInputDeviceSet m_set;

	DEVICEID m_testId;
	RumbleType m_testType;
	long m_lTestStrength;
	DWORD m_dwTestAcquireSerial;
	LPDIRECTINPUTEFFECT m_pTestEffect;

	void ReleaseTestEffect();
};
