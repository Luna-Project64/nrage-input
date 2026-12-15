#include <windows.h>

#include "DirectInput.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <chrono>
#include <map>
#include <utility>

namespace
{

	constexpr DWORD REACQUIRE_INTERVAL_MS = 500;
	constexpr DWORD SETTLE_MS = 250;
	constexpr DWORD HOTPLUG_DEBOUNCE_MS = 500;
	constexpr DWORD HOTPLUG_POLL_MS = 10000;
	constexpr DWORD ENUM_POLL_INTERVAL_MS = 10000;

	DeviceKind KindOf(DWORD dwDevType)
	{
		switch (dwDevType & 0xFF)
		{
		case DI8DEVTYPE_KEYBOARD:
			return DeviceKind::Keyboard;
		case DI8DEVTYPE_MOUSE:
			return DeviceKind::Mouse;
		default:
			return DeviceKind::Pad;
		}
	}

	const DIDATAFORMAT *FormatOf(DeviceKind kind)
	{
		switch (kind)
		{
		case DeviceKind::Keyboard:
			return &c_dfDIKeyboard;
		case DeviceKind::Mouse:
			return &c_dfDIMouse2;
		default:
			return &c_dfDIJoystick;
		}
	}

	DWORD StateSizeOf(DeviceKind kind)
	{
		switch (kind)
		{
		case DeviceKind::Keyboard:
			return 256;
		case DeviceKind::Mouse:
			return sizeof(DIMOUSESTATE2);
		default:
			return sizeof(DIJOYSTATE);
		}
	}

	DEVICESTATE MakeNeutral(DeviceKind kind)
	{
		DEVICESTATE s;
		memset(&s, 0, sizeof(s));
		if (kind == DeviceKind::Pad)
			for (DWORD &pov : s.joy.rgdwPOV)
				pov = 0xFFFFFFFF;
		return s;
	}

	bool Due(DWORD now, DWORD deadline) { return (LONG)(now - deadline) >= 0; }

	bool ContainsNoCase(std::string_view hay, std::string_view needle)
	{
		std::string h(hay), n(needle);
		for (char &c : h)
			c = (char)tolower((unsigned char)c);
		for (char &c : n)
			c = (char)tolower((unsigned char)c);
		return h.find(n) != std::string::npos;
	}

	// Exclusive beats non-exclusive, background beats foreground.
	DWORD MergeCoop(DWORD a, DWORD b)
	{
		if (!a)
			return b;
		if (!b)
			return a;
		DWORD r = a | b;
		if (r & DISCL_EXCLUSIVE)
			r &= ~(DWORD)DISCL_NONEXCLUSIVE;
		if (r & DISCL_BACKGROUND)
			r &= ~(DWORD)DISCL_FOREGROUND;
		return r;
	}

	// Creates a looping rumble effect on an acquired device. The effect is not started.
	LPDIRECTINPUTEFFECT CreateRumbleEffect(LPDIRECTINPUTDEVICE8 pDev, RumbleType type, long lStrength)
	{
		if (!pDev)
			return nullptr;
		if (lStrength < 0)
			lStrength = 0;
		if (lStrength > DI_FFNOMINALMAX)
			lStrength = DI_FFNOMINALMAX;

		DWORD rgdwAxes[1] = {(DWORD)offsetof(DIJOYSTATE, lX)};
		LONG rglDirection[1] = {0};
		DICONSTANTFORCE constant = {lStrength};
		DIPERIODIC periodic = {(DWORD)lStrength, 0, 0, 100000};

		DIEFFECT eff;
		memset(&eff, 0, sizeof(eff));
		eff.dwSize = sizeof(eff);
		eff.dwFlags = DIEFF_OBJECTOFFSETS | DIEFF_CARTESIAN;
		eff.dwDuration = INFINITE;
		eff.dwGain = DI_FFNOMINALMAX;
		eff.dwTriggerButton = DIEB_NOTRIGGER;
		eff.cAxes = 1;
		eff.rgdwAxes = rgdwAxes;
		eff.rglDirection = rglDirection;
		if (type == RumbleType::Constant)
		{
			eff.cbTypeSpecificParams = sizeof(constant);
			eff.lpvTypeSpecificParams = &constant;
		}
		else
		{
			eff.cbTypeSpecificParams = sizeof(periodic);
			eff.lpvTypeSpecificParams = &periodic;
		}

		LPDIRECTINPUTEFFECT pEffect = nullptr;
		if (FAILED(pDev->CreateEffect(type == RumbleType::Constant ? GUID_ConstantForce : GUID_Sine, &eff, &pEffect, nullptr)))
			return nullptr;
		return pEffect;
	}

	void DestroyEffect(LPDIRECTINPUTEFFECT &pEffect)
	{
		if (!pEffect)
			return;
		pEffect->Stop();
		pEffect->Release();
		pEffect = nullptr;
	}

	enum : DWORD
	{
		ADAPTOID_CMD_RUMBLE = 0x7834BB08,	// DWORD 0 = stop, 1 = go
		ADAPTOID_CMD_STATUS = 0x7834BB0C,	// initialize pak, returns the pak status flags
		ADAPTOID_CMD_READ_PAK = 0x7834BB0D,	// DWORD address in, 32 bytes out
		ADAPTOID_CMD_WRITE_PAK = 0x7834BB0E, // DWORD address + 32 bytes in
	};

}

CRITICAL_SECTION HotplugWatcher::s_csRef;
LONG HotplugWatcher::s_nRef = 0;
HCMNOTIFICATION HotplugWatcher::s_hNotify = nullptr;
std::atomic<DWORD> HotplugWatcher::s_dwSeq(0);
std::atomic<DWORD> HotplugWatcher::s_dwLastEventTick(0);

namespace
{
	typedef CONFIGRET(WINAPI *PFN_CM_Register_Notification)(PCM_NOTIFY_FILTER, PVOID, PCM_NOTIFY_CALLBACK, PHCMNOTIFICATION);
	typedef CONFIGRET(WINAPI *PFN_CM_Unregister_Notification)(HCMNOTIFICATION);
	HMODULE g_hCfgMgr = nullptr;
	PFN_CM_Unregister_Notification g_pfnUnregister = nullptr;
	bool g_fTimerSource = true;
}

void HotplugWatcher::ProcessAttach() { InitializeCriticalSection(&s_csRef); }
void HotplugWatcher::ProcessDetach() { DeleteCriticalSection(&s_csRef); }

void HotplugWatcher::AddRef()
{
	EnterCriticalSection(&s_csRef);
	if (s_nRef++ == 0)
	{
		g_hCfgMgr = LoadLibraryA("cfgmgr32.dll");
		auto pfnRegister = g_hCfgMgr ? (PFN_CM_Register_Notification)GetProcAddress(g_hCfgMgr, "CM_Register_Notification") : nullptr;
		g_pfnUnregister = g_hCfgMgr ? (PFN_CM_Unregister_Notification)GetProcAddress(g_hCfgMgr, "CM_Unregister_Notification") : nullptr;
		if (pfnRegister && g_pfnUnregister)
		{
			CM_NOTIFY_FILTER filter;
			memset(&filter, 0, sizeof(filter));
			filter.cbSize = sizeof(filter);
			filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
			filter.u.DeviceInterface.ClassGuid = {0x4d1e55b2, 0xf16f, 0x11cf, {0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}}; // GUID_DEVINTERFACE_HID
			if (pfnRegister(&filter, nullptr, OnNotify, &s_hNotify) == CR_SUCCESS)
				g_fTimerSource = false;
			else
				s_hNotify = nullptr;
		}
	}
	LeaveCriticalSection(&s_csRef);
}

void HotplugWatcher::Release()
{
	EnterCriticalSection(&s_csRef);
	if (--s_nRef == 0)
	{
		if (s_hNotify && g_pfnUnregister)
			g_pfnUnregister(s_hNotify);
		s_hNotify = nullptr;
		if (g_hCfgMgr)
			FreeLibrary(g_hCfgMgr);
		g_hCfgMgr = nullptr;
		g_pfnUnregister = nullptr;
		g_fTimerSource = true;
	}
	LeaveCriticalSection(&s_csRef);
}

DWORD HotplugWatcher::Sequence()
{
	return g_fTimerSource ? GetTickCount() / HOTPLUG_POLL_MS : s_dwSeq.load();
}

DWORD HotplugWatcher::LastEventTick()
{
	return g_fTimerSource ? (GetTickCount() / HOTPLUG_POLL_MS) * HOTPLUG_POLL_MS : s_dwLastEventTick.load();
}

DWORD CALLBACK HotplugWatcher::OnNotify(HCMNOTIFICATION, PVOID, CM_NOTIFY_ACTION action, PCM_NOTIFY_EVENT_DATA pData, DWORD)
{
	if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL)
	{
		s_dwLastEventTick = GetTickCount();
		s_dwSeq++;
	}
	return ERROR_SUCCESS;
}

const DEVICESTATE DInputDeviceSet::s_neutralJoy = MakeNeutral(DeviceKind::Pad);
const DEVICESTATE DInputDeviceSet::s_neutralZero = MakeNeutral(DeviceKind::Keyboard);

typedef HRESULT (*DirectInput8CreateFn)(HINSTANCE hinst, DWORD version, REFIID iid, void **out, IUnknown *outer);

DInputDeviceSet::DInputDeviceSet(HINSTANCE hInst, HWND hWnd, bool fOpenAll, bool fCollectObjectNames)
	: m_pDI(nullptr), m_hInst(hInst), m_hWnd(hWnd),
	  m_fOpenAll(fOpenAll), m_fCollectObjectNames(fCollectObjectNames),
	  m_sysMouse(), m_dwGeneration(1), m_dwHotplugSeqSeen(0),
	  enumStop_(false), m_fRescanRequested(false), m_fEnumResultReady(false)
{
	HotplugWatcher::AddRef();
	m_dwHotplugSeqSeen = HotplugWatcher::Sequence();

	if (FAILED(DirectInput8Create(hInst, DIRECTINPUT_VERSION, IID_IDirectInput8A, (void **)&m_pDI, nullptr)))
		abort();

	m_sysMouse.info.guidInstance = GUID_SysMouse;
	m_sysMouse.info.productName = "SysMouse"; // name the INI has always used for the system mouse
	m_sysMouse.info.kind = DeviceKind::Mouse;
	m_sysMouse.phase = Phase::Closed;
	m_sysMouse.state = s_neutralZero;
	if (m_fCollectObjectNames)
		FillObjectNames(m_sysMouse);

	EnumerateSync();
	m_enumThread = std::thread(&DInputDeviceSet::EnumThreadMain, this);
}

DInputDeviceSet::~DInputDeviceSet()
{
	if (m_enumThread.joinable())
	{
		{
			std::lock_guard<std::mutex> lock(m_enumMutex);
			enumStop_ = true;
		}
		m_enumCv.notify_one();
		m_enumThread.join();
	}
	for (Device &dev : m_devices)
		CloseDevice(dev);
	CloseDevice(m_sysMouse);
	m_pDI->Release();
	HotplugWatcher::Release();
}

DInputDeviceSet::Device &DInputDeviceSet::DeviceAt(DEVICEID id)
{
	static Device s_none;
	if (id == DEVICE_SYSMOUSE)
		return m_sysMouse;
	if (id >= 0 && (size_t)id < m_devices.size())
		return m_devices[id];
	s_none = Device();
	s_none.state = s_neutralJoy;
	return s_none;
}

const DInputDeviceSet::Device &DInputDeviceSet::DeviceAt(DEVICEID id) const
{
	static Device s_none = []
	{ Device d = Device(); d.state = s_neutralJoy; return d; }();
	if (id == DEVICE_SYSMOUSE)
		return m_sysMouse;
	if (id >= 0 && (size_t)id < m_devices.size())
		return m_devices[id];
	return s_none;
}

bool DInputDeviceSet::IsGamePad(const Device &dev) const { return dev.info.kind == DeviceKind::Pad; }

std::string_view DInputDeviceSet::ObjectName(DEVICEID id, DWORD dwOffset) const
{
	const Device &dev = DeviceAt(id);
	if (dwOffset >= dev.vObjectNames.size())
		return {};
	return dev.vObjectNames[dwOffset];
}

DEVICEID DInputDeviceSet::FindByGuid(REFGUID guid) const
{
	if (IsEqualGUID(guid, GUID_NULL))
		return DEVICE_NONE;

	for (size_t i = 0; i < m_devices.size(); i++)
		if (IsEqualGUID(m_devices[i].info.guidInstance, guid))
			return (DEVICEID)i;

	return DEVICE_NONE;
}

DEVICEID DInputDeviceSet::FindByName(std::string_view productName, BYTE bProductCounter, bool fFindSimilar) const
{
	DEVICEID first = DEVICE_NONE, last = DEVICE_NONE;
	for (size_t i = 0; i < m_devices.size(); i++)
	{
		const DEVICEINFO &info = m_devices[i].info;
		if (info.productName != productName)
			continue;
		if (info.bProductCounter == bProductCounter)
			return (DEVICEID)i;
		if (first == DEVICE_NONE)
			first = (DEVICEID)i;

		last = (DEVICEID)i;
	}
	if (!fFindSimilar)
		return DEVICE_NONE;
	return bProductCounter > 0 ? last : first;
}

DEVICEID DInputDeviceSet::FindByNameUnconnected(std::string_view productName) const
{
	for (size_t i = 0; i < m_devices.size(); i++)
	{
		const DEVICEINFO &info = m_devices[i].info;
		if (info.productName != productName)
			continue;
		if (m_devices[i].pHandle == nullptr)
			return (DEVICEID)i;
	}

	return DEVICE_NONE;
}

DEVICEID DInputDeviceSet::Resolve(const DEVICEKEY &key) const
{
	if (key.kind == DeviceKind::Mouse)
		return DEVICE_SYSMOUSE;
	DEVICEID id = FindByName(key.productName, key.bProductCounter, false);
	if (id != DEVICE_NONE)
		return id;
	if (key.kind == DeviceKind::Keyboard)
	{
		id = FindByGuid(GUID_SysKeyboard);
		if (id != DEVICE_NONE)
			return id;
	}
	return FindByName(key.productName, key.bProductCounter, true);
}

DEVICEKEY DInputDeviceSet::KeyFor(DEVICEID id, DeviceKind kind) const
{
	const DEVICEINFO &info = DeviceAt(id).info;
	DEVICEKEY key = {};
	//key.guid = info.guidInstance;
	key.productName = info.productName;
	key.bProductCounter = info.bProductCounter;
	key.kind = kind;
	return key;
}

void DInputDeviceSet::SetWanted(DEVICEID id, DWORD dwCoopLevel)
{
	if (id != DEVICE_SYSMOUSE && (id < 0 || (size_t)id >= m_devices.size()))
		return;
	Device &dev = DeviceAt(id);
	if (dev.dwWantedCoop == dwCoopLevel)
		return;
	dev.dwWantedCoop = dwCoopLevel;
	if (!dev.pHandle)
		return;

	DWORD want = dwCoopLevel ? dwCoopLevel : DWORD(DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
	if (dev.dwCoopLevel == want)
		return;

	// Raise/lower the level: it can only change while unacquired.
	dev.pHandle->Unacquire();
	HWND hWnd = m_hWnd ? m_hWnd : GetDesktopWindow();
	if (!m_hWnd)
		want = (want & ~(DWORD)DISCL_FOREGROUND) | DISCL_BACKGROUND;

	if (FAILED(dev.pHandle->SetCooperativeLevel(hWnd, want)))
	{
		CloseDevice(dev);
		return;
	}
	dev.dwCoopLevel = dwCoopLevel ? dwCoopLevel : DWORD(DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
	Neutralize(dev);
	SetPhase(dev, Phase::Reacquiring);
	dev.dwPhaseDeadline = 0;
}

HRESULT DInputDeviceSet::AcquireNow(DEVICEID id)
{
	if (id != DEVICE_SYSMOUSE && (id < 0 || (size_t)id >= m_devices.size()))
		return E_FAIL;

	Device &dev = DeviceAt(id);
	if (dev.phase == Phase::Disconnected)
		return E_FAIL;
	if (!dev.pHandle && !OpenDevice(dev))
		return E_FAIL;
	if (dev.phase == Phase::Settling || dev.phase == Phase::Active)
		return DI_OK;

	HRESULT hr = E_FAIL;
	TryAcquire(dev, true, &hr);
	return hr;
}

LPDIRECTINPUTDEVICE8 DInputDeviceSet::AcquiredHandle(DEVICEID id)
{
	if (id != DEVICE_SYSMOUSE && (id < 0 || (size_t)id >= m_devices.size()))
		return nullptr;

	Device &dev = DeviceAt(id);
	if (!dev.pHandle || (dev.phase != Phase::Settling && dev.phase != Phase::Active))
		return nullptr;

	return dev.pHandle;
}

void DInputDeviceSet::Update()
{
	DWORD now = GetTickCount();

	CollectEnumerateAsync();

	DWORD seq = HotplugWatcher::Sequence();
	if (seq != m_dwHotplugSeqSeen && Due(now, HotplugWatcher::LastEventTick() + HOTPLUG_DEBOUNCE_MS))
	{
		m_dwHotplugSeqSeen = seq;
		RequestRescan();
	}

	for (Device &dev : m_devices)
	{
		if (dev.phase == Phase::Disconnected)
			continue;
		if (dev.pHandle && !WantsOpen(dev))
			CloseDevice(dev);
		if (!dev.pHandle)
		{
			Neutralize(dev);
			if (!WantsOpen(dev) || !Due(now, dev.dwPhaseDeadline) || !OpenDevice(dev))
				continue;
		}
		switch (dev.phase)
		{
		case Phase::Reacquiring:
			TryAcquire(dev);
			break;
		case Phase::Settling:
			if (Due(now, dev.dwPhaseDeadline))
				SetPhase(dev, Phase::Active);
			break;
		case Phase::Active:
			ReadDevice(dev);
			break;
		default:
			break;
		}
	}

	Device &mouse = m_sysMouse;
	if (mouse.pHandle && !WantsOpen(mouse))
		CloseDevice(mouse);
	if (!mouse.pHandle)
	{
		Neutralize(mouse);
		if (WantsOpen(mouse) && Due(now, mouse.dwPhaseDeadline))
			OpenDevice(mouse);
	}
	if (mouse.pHandle)
	{
		switch (mouse.phase)
		{
		case Phase::Reacquiring:
			TryAcquire(mouse);
			break;
		case Phase::Settling:
			if (Due(now, mouse.dwPhaseDeadline))
				SetPhase(mouse, Phase::Active);
			break;
		case Phase::Active:
			ReadDevice(mouse);
			break;
		default:
			break;
		}
	}
}

namespace
{
	void EnumerateInto(LPDIRECTINPUT8 pDI, std::vector<DIDEVICEINSTANCE> &out)
	{
		auto cb = [](const DIDEVICEINSTANCE *inst, void *ref) -> BOOL
		{
			if (KindOf(inst->dwDevType) != DeviceKind::Mouse)
				static_cast<std::vector<DIDEVICEINSTANCE> *>(ref)->push_back(*inst);
			return DIENUM_CONTINUE;
		};
		pDI->EnumDevices(DI8DEVCLASS_ALL, cb, &out, DIEDFL_ATTACHEDONLY);
	}
}

void DInputDeviceSet::EnumerateSync()
{
	std::vector<DIDEVICEINSTANCE> found;
	EnumerateInto(m_pDI, found);
	MergeEnumeration(found);
}

void DInputDeviceSet::RequestRescan()
{
	{
		std::lock_guard<std::mutex> lock(m_enumMutex);
		m_fRescanRequested = true;
	}
	m_enumCv.notify_one();
}

void DInputDeviceSet::EnumThreadMain()
{
	LPDIRECTINPUT8 pDI = nullptr;
	if (FAILED(DirectInput8Create(m_hInst, DIRECTINPUT_VERSION, IID_IDirectInput8A, (void **)&pDI, nullptr)))
		return;

	std::unique_lock<std::mutex> lock(m_enumMutex);
	while (!enumStop_)
	{
		m_enumCv.wait(lock, [this] { return enumStop_ || m_fRescanRequested; });
		if (enumStop_)
			break;
		m_fRescanRequested = false;

		lock.unlock();
		std::vector<DIDEVICEINSTANCE> found;
		EnumerateInto(pDI, found);
		lock.lock();

		m_vEnumResult = std::move(found);
		m_fEnumResultReady = true;
	}
	lock.unlock();
	pDI->Release();
}

bool DInputDeviceSet::CollectEnumerateAsync()
{
	std::vector<DIDEVICEINSTANCE> found;
	{
		std::lock_guard<std::mutex> lock(m_enumMutex);
		if (!m_fEnumResultReady)
			return false;
		found = std::move(m_vEnumResult);
		m_vEnumResult.clear();
		m_fEnumResultReady = false;
	}
	MergeEnumeration(found);
	return true;
}

void DInputDeviceSet::MergeEnumeration(const std::vector<DIDEVICEINSTANCE> &vFound)
{
	std::vector<bool> seen(m_devices.size(), false);
	for (const DIDEVICEINSTANCE &ddi : vFound)
	{
		DEVICEID id = FindByGuid(ddi.guidInstance);
		if (id == DEVICE_NONE)
		{
            id = FindByNameUnconnected(ddi.tszProductName);
		}

		if (id == DEVICE_NONE)
		{
			AddDevice(ddi);
			seen.push_back(true);
			continue;
		}
		seen[id] = true;
		if (m_devices[id].phase == Phase::Disconnected)
			SetPhase(m_devices[id], Phase::Closed);
	}
	for (size_t i = 0; i < seen.size(); i++)
	{
		Device &dev = m_devices[i];
		if (seen[i] || dev.phase == Phase::Disconnected)
			continue;
		CloseDevice(dev);
		Neutralize(dev);
		SetPhase(dev, Phase::Disconnected);
	}
}

// Product counters: the first duplicate of a name turns the original's 0 into 1.
DEVICEID DInputDeviceSet::AddDevice(const DIDEVICEINSTANCE &ddi)
{
	Device dev = Device();
	dev.info.guidInstance = ddi.guidInstance;
	dev.info.productName = ddi.tszProductName;
	dev.info.kind = KindOf(ddi.dwDevType);
	dev.phase = Phase::Closed;
	dev.state = MakeNeutral(dev.info.kind);

	BYTE maxCounter = 0;
	bool dup = false;
	for (Device &other : m_devices)
	{
		if (other.info.productName != dev.info.productName)
			continue;
		dup = true;
		if (other.info.bProductCounter == 0)
			other.info.bProductCounter = 1;
		if (other.info.bProductCounter > maxCounter)
			maxCounter = other.info.bProductCounter;
	}
	dev.info.bProductCounter = dup ? (BYTE)(maxCounter + 1) : 0;

	FillObjectNames(dev); // also probes rumble capabilities
	m_devices.push_back(std::move(dev));
	m_dwGeneration++;
	return (DEVICEID)m_devices.size() - 1;
}

// Short-lived handle: rumble capabilities and, in config mode, object names.
void DInputDeviceSet::FillObjectNames(Device &dev)
{
	DeviceKind kind = dev.info.kind;
	LPDIRECTINPUTDEVICE8 pDev = nullptr;
	if (FAILED(m_pDI->CreateDevice(dev.info.guidInstance, &pDev, nullptr)))
		return;

	if (kind == DeviceKind::Pad)
	{
		DIDEVCAPS caps;
		memset(&caps, 0, sizeof(caps));
		caps.dwSize = sizeof(caps);
		if (SUCCEEDED(pDev->GetCapabilities(&caps)) && (caps.dwFlags & DIDC_FORCEFEEDBACK))
		{
			auto cb = [](const DIEFFECTINFO *info, void *ref) -> BOOL
			{
				RumbleType *pType = static_cast<RumbleType *>(ref);
				if (IsEqualGUID(info->guid, GUID_ConstantForce))
					*pType |= RumbleType::Constant;
				if (IsEqualGUID(info->guid, GUID_Sine))
					*pType |= RumbleType::Periodic;
				return DIENUM_CONTINUE;
			};
			pDev->EnumEffects(cb, &dev.info.effType, DIEFT_ALL);
		}
		if (ContainsNoCase(dev.info.productName, "adaptoid"))
		{
			dev.info.fAdaptoid = true;
			dev.info.effType |= RumbleType::Direct;
		}
	}

	if (m_fCollectObjectNames && SUCCEEDED(pDev->SetDataFormat(FormatOf(kind))))
	{
		dev.vObjectNames.assign(StateSizeOf(kind), std::string());
		auto cb = [](const DIDEVICEOBJECTINSTANCE *obj, void *ref) -> BOOL
		{
			auto *names = static_cast<std::vector<std::string> *>(ref);
			if (obj->dwOfs < names->size())
				(*names)[obj->dwOfs] = obj->tszName;
			return DIENUM_CONTINUE;
		};
		pDev->EnumObjects(cb, &dev.vObjectNames, DIDFT_ALL);
	}
	pDev->Release();
}

bool DInputDeviceSet::WantsOpen(const Device &dev) const
{
	return dev.phase != Phase::Disconnected && (m_fOpenAll || dev.dwWantedCoop);
}

bool DInputDeviceSet::OpenDevice(Device &dev)
{
	DeviceKind kind = dev.info.kind;
	dev.dwPhaseDeadline = GetTickCount() + REACQUIRE_INTERVAL_MS;
	if (FAILED(m_pDI->CreateDevice(dev.info.guidInstance, &dev.pHandle, nullptr)))
	{
		dev.pHandle = nullptr;
		return false;
	}
	if (FAILED(dev.pHandle->SetDataFormat(FormatOf(kind))))
	{
		CloseDevice(dev);
		return false;
	}
	if (kind == DeviceKind::Mouse)
	{
		DIPROPDWORD mode;
		memset(&mode, 0, sizeof(mode));
		mode.diph.dwSize = sizeof(mode);
		mode.diph.dwHeaderSize = sizeof(mode.diph);
		mode.diph.dwHow = DIPH_DEVICE;
		mode.dwData = DIPROPAXISMODE_REL;
		dev.pHandle->SetProperty(DIPROP_AXISMODE, &mode.diph);
	}

	DWORD coop = dev.dwWantedCoop ? dev.dwWantedCoop : DWORD(DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
	DWORD effective = coop;
	HWND hWnd = m_hWnd;
	if (!hWnd)
	{
		hWnd = GetDesktopWindow();
		effective = (coop & ~(DWORD)DISCL_FOREGROUND) | DISCL_BACKGROUND;
	}
	if (FAILED(dev.pHandle->SetCooperativeLevel(hWnd, effective)))
	{
		CloseDevice(dev);
		return false;
	}
	dev.dwCoopLevel = coop;
	SetPhase(dev, Phase::Reacquiring);
	dev.dwPhaseDeadline = 0;
	return true;
}

void DInputDeviceSet::CloseDevice(Device &dev)
{
	if (dev.pHandle)
	{
		dev.pHandle->Unacquire();
		dev.pHandle->Release();
		dev.pHandle = nullptr;
	}
	dev.dwCoopLevel = 0;
	if (dev.phase != Phase::Disconnected)
		dev.phase = Phase::Closed;
}

bool DInputDeviceSet::TryAcquire(Device &dev, bool fForce, HRESULT *phr)
{
	DWORD now = GetTickCount();
	if (!fForce && !Due(now, dev.dwPhaseDeadline))
		return false;

	if (IsGamePad(dev))
	{
		DIPROPRANGE range;
		memset(&range, 0, sizeof(range));
		range.diph.dwSize = sizeof(range);
		range.diph.dwHeaderSize = sizeof(range.diph);
		range.diph.dwHow = DIPH_BYID;
		range.lMin = MINAXISVALUE;
		range.lMax = MAXAXISVALUE;
		auto cb = [](const DIDEVICEOBJECTINSTANCE *obj, void *ref) -> BOOL
		{
			auto *ctx = static_cast<std::pair<LPDIRECTINPUTDEVICE8, DIPROPRANGE *> *>(ref);
			ctx->second->diph.dwObj = obj->dwType;
			ctx->first->SetProperty(DIPROP_RANGE, &ctx->second->diph);
			return DIENUM_CONTINUE;
		};
		std::pair<LPDIRECTINPUTDEVICE8, DIPROPRANGE *> ctx(dev.pHandle, &range);
		dev.pHandle->EnumObjects(cb, &ctx, DIDFT_AXIS);
	}

	HRESULT hr = dev.pHandle->Acquire();
	if (phr)
		*phr = hr;
	if (SUCCEEDED(hr))
	{
		dev.dwAcquireSerial++;
		Neutralize(dev);
		SetPhase(dev, Phase::Settling);
		dev.dwPhaseDeadline = now + SETTLE_MS;
		return true;
	}

	dev.dwPhaseDeadline = now + REACQUIRE_INTERVAL_MS;
	if (hr != DIERR_OTHERAPPHASPRIO)
	{
		CloseDevice(dev);
		Neutralize(dev);
		SetPhase(dev, Phase::Closed);
		RequestRescan();
	}

	return false;
}

void DInputDeviceSet::ReadDevice(Device &dev)
{
	DEVICESTATE s = {};
	HRESULT hr = dev.pHandle->Poll();
	if (DIERR_INPUTLOST == hr)
        goto fail;

	hr = dev.pHandle->GetDeviceState(StateSizeOf(dev.info.kind), &s);
	if (SUCCEEDED(hr))
	{
		dev.state = s;
		return;
	}

fail:
	DWORD now = GetTickCount();
	dev.dwPhaseDeadline = now + REACQUIRE_INTERVAL_MS;
	CloseDevice(dev);
	Neutralize(dev);
	SetPhase(dev, Phase::Closed);
	RequestRescan();
}

void DInputDeviceSet::SetPhase(Device &dev, Phase phase)
{
	if ((dev.phase == Phase::Disconnected) != (phase == Phase::Disconnected))
		m_dwGeneration++;

	dev.phase = phase;
}

void DInputDeviceSet::Neutralize(Device &dev) const
{
	dev.state = IsGamePad(dev) ? s_neutralJoy : s_neutralZero;
}

GameInput::GameInput(HINSTANCE hInst, const GAMEINPUTDESC &desc)
	: m_set(hInst, desc.hMainWindow, false, false),
	  m_hMainWindow(desc.hMainWindow),
	  m_dwResolvedGeneration(0),
	  m_fMouseExclusive(desc.fMouseExclusive)
{
	m_vSlotKeys = desc.slotKeys;
	m_vSlotDevice.assign(m_vSlotKeys.size(), DEVICE_NONE);
	for (int i = 0; i < 4; i++)
	{
		m_rumble[i].target = desc.rumble[i];
		m_rumble[i].id = DEVICE_NONE;
		m_rumble[i].fOn = false;
		m_rumble[i].dwAcquireSerial = 0;
		m_rumble[i].pEffect = nullptr;
	}
	ResolveSlots();
}

GameInput::~GameInput()
{
	for (RumbleSlot &slot : m_rumble)
		ReleaseEffect(slot);
}

void GameInput::Update()
{
	m_set.Update();
	if (m_set.Generation() != m_dwResolvedGeneration)
		ResolveSlots();
	for (RumbleSlot &slot : m_rumble)
	{
		if (slot.id == DEVICE_NONE || slot.target.type == RumbleType::Direct || slot.target.type == RumbleType::None)
			continue;
		if (EnsureEffect(slot) && slot.fOn)
			slot.pEffect->Start(1, 0);
	}
}

const DEVICESTATE &GameInput::State(int iSlot) const
{
	static const DEVICESTATE s_pad = MakeNeutral(DeviceKind::Pad);
	static const DEVICESTATE s_zero = MakeNeutral(DeviceKind::Keyboard);
	if (iSlot < 0 || (size_t)iSlot >= m_vSlotKeys.size())
		return s_pad;
	if (m_vSlotDevice[iSlot] != DEVICE_NONE)
		return m_set.State(m_vSlotDevice[iSlot]);
	return m_vSlotKeys[iSlot].kind == DeviceKind::Pad ? s_pad : s_zero;
}

bool GameInput::IsSlotConnected(int iSlot) const
{
	return iSlot >= 0 && (size_t)iSlot < m_vSlotDevice.size() && m_vSlotDevice[iSlot] != DEVICE_NONE && m_set.IsActive(m_vSlotDevice[iSlot]);
}

void GameInput::SetMouseExclusive(bool fExclusive)
{
	m_fMouseExclusive = fExclusive;
	ApplyMouseCoop();
}

bool GameInput::IsMouseExclusive() const { return m_fMouseExclusive; }

void GameInput::ApplyMouseCoop()
{
	std::map<DEVICEID, DWORD> wanted;
	for (size_t i = 0; i < m_vSlotDevice.size(); i++)
	{
		DEVICEID id = m_vSlotDevice[i];
		if (id == DEVICE_NONE)
			continue;
		DWORD coop;
		if (id == DEVICE_SYSMOUSE)
			coop = DISCL_FOREGROUND | (m_fMouseExclusive ? DISCL_EXCLUSIVE : DISCL_NONEXCLUSIVE);
		else if (m_vSlotKeys[i].kind == DeviceKind::Keyboard && m_hMainWindow)
			coop = DISCL_FOREGROUND | DISCL_NONEXCLUSIVE;
		else
			coop = DISCL_BACKGROUND | DISCL_NONEXCLUSIVE;
		wanted[id] = MergeCoop(wanted[id], coop);
	}
	for (const RumbleSlot &slot : m_rumble)
		if (slot.id != DEVICE_NONE)
			wanted[slot.id] = MergeCoop(wanted[slot.id], DISCL_BACKGROUND | DISCL_EXCLUSIVE);
	for (const auto &[id, coop] : wanted)
		m_set.SetWanted(id, coop);
}

void GameInput::ResolveSlots()
{
	m_dwResolvedGeneration = m_set.Generation();
	for (size_t i = 0; i < m_vSlotKeys.size(); i++)
		if (m_vSlotDevice[i] == DEVICE_NONE)
			m_vSlotDevice[i] = m_set.Resolve(m_vSlotKeys[i]);
	for (RumbleSlot &slot : m_rumble)
		if (slot.id == DEVICE_NONE)
			slot.id = m_set.FindByGuid(slot.target.guid);
	ApplyMouseCoop();
}

void GameInput::Rumble(int iControl, bool fOn)
{
	if (iControl < 0 || iControl >= 4)
		return;
	RumbleSlot &slot = m_rumble[iControl];
	slot.fOn = fOn;
	if (slot.target.type == RumbleType::Direct)
	{
		DWORD dwOn = fOn ? 1 : 0;
		AdaptoidEscape(iControl, ADAPTOID_CMD_RUMBLE, &dwOn, sizeof(dwOn), nullptr, 0);
		return;
	}
	EnsureEffect(slot);
	if (!slot.pEffect)
		return;
	if (fOn)
		slot.pEffect->Start(1, 0);
	else
		slot.pEffect->Stop();
}

bool GameInput::EnsureEffect(RumbleSlot &slot)
{
	if (slot.id == DEVICE_NONE)
		return false;
	LPDIRECTINPUTDEVICE8 pDev = m_set.AcquiredHandle(slot.id);
	if (!pDev)
	{
		slot.dwAcquireSerial = 0;
		return false;
	}
	DWORD serial = m_set.AcquireSerial(slot.id);
	if (slot.pEffect && slot.dwAcquireSerial == serial)
		return false;
	ReleaseEffect(slot);
	slot.pEffect = CreateRumbleEffect(pDev, slot.target.type, slot.target.lStrength);
	slot.dwAcquireSerial = serial;
	return slot.pEffect != nullptr;
}

void GameInput::ReleaseEffect(RumbleSlot &slot) { DestroyEffect(slot.pEffect); }

bool GameInput::IsAdaptoid(int iControl) const
{
	return iControl >= 0 && iControl < 4 && m_rumble[iControl].target.type == RumbleType::Direct;
}

BYTE GameInput::AdaptoidStatus(int iControl)
{
	BYTE bStatus = 0;
	if (!IsAdaptoid(iControl) || FAILED(AdaptoidEscape(iControl, ADAPTOID_CMD_STATUS, nullptr, 0, &bStatus, sizeof(bStatus))))
		return BYTE(AdaptoidPakStatus::NoPlugin | AdaptoidPakStatus::NotInitialized);
	return bStatus;
}

bool GameInput::AdaptoidReadPak(int iControl, DWORD dwAddress, BYTE abData[32])
{
	return IsAdaptoid(iControl) && SUCCEEDED(AdaptoidEscape(iControl, ADAPTOID_CMD_READ_PAK, &dwAddress, sizeof(dwAddress), abData, 32));
}

bool GameInput::AdaptoidWritePak(int iControl, DWORD dwAddress, const BYTE abData[32])
{
	if (!IsAdaptoid(iControl))
		return false;
	BYTE buf[4 + 32];
	memcpy(buf, &dwAddress, 4);
	memcpy(buf + 4, abData, 32);
	return SUCCEEDED(AdaptoidEscape(iControl, ADAPTOID_CMD_WRITE_PAK, buf, sizeof(buf), nullptr, 0));
}

HRESULT GameInput::AdaptoidEscape(int iControl, DWORD dwCommand, LPVOID pIn, DWORD cbIn, LPVOID pOut, DWORD cbOut)
{
	RumbleSlot &slot = m_rumble[iControl];
	LPDIRECTINPUTDEVICE8 pDev = slot.id != DEVICE_NONE ? m_set.AcquiredHandle(slot.id) : nullptr;
	if (!pDev)
		return E_FAIL;
	DIEFFESCAPE esc;
	memset(&esc, 0, sizeof(esc));
	esc.dwSize = sizeof(esc);
	esc.dwCommand = dwCommand;
	esc.lpvInBuffer = pIn;
	esc.cbInBuffer = cbIn;
	esc.lpvOutBuffer = pOut;
	esc.cbOutBuffer = cbOut;
	return pDev->Escape(&esc);
}

ConfigInput::ConfigInput(HINSTANCE hInst, HWND hDlg)
	: m_set(hInst, hDlg, true, true),
	  m_testId(DEVICE_NONE), m_testType(RumbleType::None), m_lTestStrength(0),
	  m_dwTestAcquireSerial(0), m_pTestEffect(nullptr)
{
}

ConfigInput::~ConfigInput() { ReleaseTestEffect(); }

void ConfigInput::Update()
{
	m_set.Update();
	if (m_pTestEffect && (!m_set.AcquiredHandle(m_testId) || m_set.AcquireSerial(m_testId) != m_dwTestAcquireSerial))
		ReleaseTestEffect();
}

std::string ConfigInput::ObjectName(DEVICEID id, DWORD dwOffset) const
{
	if (std::string_view name = m_set.ObjectName(id, dwOffset); !name.empty())
		return std::string(name);

	char buf[64];
	static const char *const axes[] = {"X Axis", "Y Axis", "Z Axis", "X Rotation", "Y Rotation", "Z Rotation"};
	DeviceKind kind = m_set.Info(id).kind;
	if (kind == DeviceKind::Keyboard)
		snprintf(buf, sizeof(buf), "Key 0x%02X", (unsigned)dwOffset);
	else if (kind == DeviceKind::Mouse)
	{
		if (dwOffset < offsetof(DIMOUSESTATE2, rgbButtons))
			snprintf(buf, sizeof(buf), "%s", dwOffset == 0 ? "X Axis" : dwOffset == 4 ? "Y Axis"
																					  : "Wheel");
		else
			snprintf(buf, sizeof(buf), "Button %u", (unsigned)(dwOffset - offsetof(DIMOUSESTATE2, rgbButtons) + 1));
	}
	else if (dwOffset < offsetof(DIJOYSTATE, rglSlider))
		snprintf(buf, sizeof(buf), "%s", axes[dwOffset / 4]);
	else if (dwOffset < offsetof(DIJOYSTATE, rgdwPOV))
		snprintf(buf, sizeof(buf), "Slider %u", (unsigned)((dwOffset - offsetof(DIJOYSTATE, rglSlider)) / 4 + 1));
	else if (dwOffset < offsetof(DIJOYSTATE, rgbButtons))
		snprintf(buf, sizeof(buf), "POV %u", (unsigned)((dwOffset - offsetof(DIJOYSTATE, rgdwPOV)) / 4 + 1));
	else
		snprintf(buf, sizeof(buf), "Button %u", (unsigned)(dwOffset - offsetof(DIJOYSTATE, rgbButtons) + 1));
	return buf;
}

RumbleTestResult ConfigInput::TestRumble(DEVICEID id, RumbleType rumbleType, long lStrength)
{
	ReleaseTestEffect();
	if (id < 0 || id >= m_set.Count() || !m_set.IsConnected(id))
		return RumbleTestResult::Unsupported;
	if (rumbleType == RumbleType::Direct || (m_set.Info(id).effType & rumbleType) == RumbleType::None)
		return RumbleTestResult::Unsupported;

	m_set.SetWanted(id, DISCL_BACKGROUND | DISCL_EXCLUSIVE);
	HRESULT hr = m_set.AcquireNow(id);
	LPDIRECTINPUTDEVICE8 pDev = m_set.AcquiredHandle(id);
	if (FAILED(hr) || !pDev)
	{
		m_set.SetWanted(id, 0);
		return RumbleTestResult::Busy;
	}
	m_testId = id; // from here ReleaseTestEffect() restores the cooperative level
	m_pTestEffect = CreateRumbleEffect(pDev, rumbleType, lStrength);
	if (!m_pTestEffect)
	{
		ReleaseTestEffect();
		return RumbleTestResult::Unsupported;
	}
	m_testType = rumbleType;
	m_lTestStrength = lStrength;
	m_dwTestAcquireSerial = m_set.AcquireSerial(id);
	m_pTestEffect->Start(1, 0);
	return RumbleTestResult::Played;
}

void ConfigInput::ReleaseTestEffect()
{
	DestroyEffect(m_pTestEffect);
	if (m_testId != DEVICE_NONE)
		m_set.SetWanted(m_testId, 0);
	m_testId = DEVICE_NONE;
}
