// ProjectBCI (BROKE-296): IMMNotificationClient for the BCI Clock Sink.
// See BCIClockSinkDeviceWatch.h.
#include "BCIClockSinkDeviceWatch.h"
#if defined(_WIN32)
#include <windows.h>
#include <mmdeviceapi.h>

namespace bci_clock_sink
{
class DeviceWatch final : public IMMNotificationClient
{
public:
	DeviceWatch(IMMDeviceEnumerator* e, std::atomic<bool>* flag) : m_ref(1), m_enum(e), m_flag(flag) { m_enum->AddRef(); }
	~DeviceWatch() { m_enum->Release(); }
	ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG r = (ULONG)InterlockedDecrement(&m_ref);
		if (r == 0)
			delete this;
		return r;
	}
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
	{
		if (!out)
			return E_POINTER;
		if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient))
		{
			*out = static_cast<IMMNotificationClient*>(this);
			AddRef();
			return S_OK;
		}
		*out = nullptr;
		return E_NOINTERFACE;
	}
	HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override
	{
		// The sink opens eRender/eConsole, so only that default matters.
		if (flow == eRender && role == eConsole)
			m_flag->store(true);
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
	IMMDeviceEnumerator* enumerator() const { return m_enum; }

private:
	LONG m_ref;
	IMMDeviceEnumerator* m_enum;
	std::atomic<bool>* m_flag;
};

DeviceWatch* device_watch_start(IMMDeviceEnumerator* e, std::atomic<bool>* flag)
{
	if (!e || !flag)
		return nullptr;
	DeviceWatch* w = new DeviceWatch(e, flag);
	if (FAILED(e->RegisterEndpointNotificationCallback(w)))
	{
		w->Release();
		return nullptr;
	}
	return w;
}

void device_watch_stop(DeviceWatch* w)
{
	if (!w)
		return;
	w->enumerator()->UnregisterEndpointNotificationCallback(w);
	w->Release();
}
} // namespace bci_clock_sink
#endif
