/*******************************************************************************
The content of this file includes portions of the AUDIOKINETIC Wwise Technology
released in source code form as part of the SDK installer package.

Commercial License Usage

Licensees holding valid commercial licenses to the AUDIOKINETIC Wwise Technology
may use this file in accordance with the end user license agreement provided
with the software or, alternatively, in accordance with the terms contained in a
written agreement between you and Audiokinetic Inc.

Apache License Usage

Alternatively, this file may be used under the Apache License, Version 2.0 (the
"Apache License"); you may not use this file except in compliance with the
Apache License. You may obtain a copy of the Apache License at
http://www.apache.org/licenses/LICENSE-2.0.

Unless required by applicable law or agreed to in writing, software distributed
under the Apache License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES
OR CONDITIONS OF ANY KIND, either express or implied. See the Apache License for
the specific language governing permissions and limitations under the License.

  Copyright (c) 2025 Audiokinetic Inc.
*******************************************************************************/

/*******************************************************************************
Modified by ProjectBCI (BROKE-296): BCI Clock Sink. See BCIClockSinkSink.h.

Plays the engine's output through a WASAPI shared-mode, event-driven stream on
the default render device (the event thread wakes the Wwise audio thread with
SignalAudioThread), and at the end of every audio frame pushes the stream clock
into bci_clock_sink::ring(): IAudioClock::GetPosition (frames + its QPC stamp),
frames written, current padding, the engine's sample tick. With those, the heard
time of any engine sample is:
    device_pos_qpc + (sample's stream frame - device_pos_frames) / rate.

Device handling:
- Primary output only: as a secondary output Init returns AK_NotCompatible.
- A default render-device change (BCIClockSinkDeviceWatch) makes the next
  IsDataNeeded return AK_Fail; the engine terms the sink and inits it again,
  which opens the new default device under a new ring session id.
- No render endpoint at all: Init returns AK_DeviceNotCompatible and the engine
  falls back to its dummy sink.
- Transient WASAPI failures (device invalidated / in use, audio service not
  running) return AK_Fail so the engine retries; any other failure returns
  AK_NotCompatible so the engine falls back to its default sink.
- macOS (BROKE-301): Core Audio AUHAL (HAL output unit pinned to the default
  output device read at Init) fed from a lock-free FIFO; the render callback
  stamps the device position (frames pulled before each buffer at its
  mHostTime + output latency). A default output-device change (a process-wide
  generation counter) re-inits the sink the same way.
- Other platforms (incl. iOS): Init returns AK_NotCompatible.

COM: Init and Term may run on different threads, so the sink never calls
CoInitializeEx/CoUninitialize on the caller's thread (that could force an
apartment on, or tear COM down under, the game's main thread). It keeps the
process MTA alive with CoIncrementMTAUsage instead.
*******************************************************************************/

#include "BCIClockSinkSink.h"
#include "../BCIClockSinkConfig.h"
#include "BCIClockSinkRing.h"

#include <AK/AkWwiseSDKVersion.h>
#if defined(BCI_CLOCK_SINK_IN_GAME)
#include <AK/SoundEngine/Common/AkSoundEngine.h>
#endif

#if defined(_WIN32)
#include <windows.h>
#include <objbase.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <devicetopology.h>
#include <propsys.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <avrt.h>
#pragma comment(lib, "avrt.lib")
#endif

#if defined(BCI_CLOCK_SINK_MACOS)
#include <cmath>
#include <mutex>
#include <vector>
#endif

#include <cstring>

AK::IAkPlugin* CreateBCIClockSinkSink(AK::IAkPluginMemAlloc* in_pAllocator)
{
    return AK_PLUGIN_NEW(in_pAllocator, BCIClockSinkSink());
}

AK::IAkPluginParam* CreateBCIClockSinkSinkParams(AK::IAkPluginMemAlloc* in_pAllocator)
{
    return AK_PLUGIN_NEW(in_pAllocator, BCIClockSinkSinkParams());
}

AK_IMPLEMENT_PLUGIN_FACTORY(BCIClockSinkSink, AkPluginTypeSink, BCIClockSinkConfig::CompanyID, BCIClockSinkConfig::PluginID)

#if defined(_WIN32)
namespace
{
// Init failure -> engine result. Transient conditions: AK_Fail, the engine
// tries again later. Anything else: AK_NotCompatible, the engine falls back.
AKRESULT InitFailureResult(HRESULT hr)
{
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_DEVICE_IN_USE || hr == AUDCLNT_E_SERVICE_NOT_RUNNING
        || hr == AUDCLNT_E_ENDPOINT_CREATE_FAILED)   // seen while an endpoint is torn down (device change)
        return AK_Fail;
    return AK_NotCompatible;
}

// BROKE-323: device identity. Local copies of the two property keys (the SDK
// headers only declare them unless INITGUID is defined, which would clash in
// the unity build).
const PROPERTYKEY kFriendlyName = { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };
const PROPERTYKEY kFormFactor = { { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 0 };

template <size_t N>
void wide_to_utf8(char (&dst)[N], const wchar_t* src)
{
    dst[0] = 0;
    if (!src)
        return;
    // Truncates to fit; WideCharToMultiByte fails rather than cut a sequence,
    // so retry shorter until it fits.
    for (int len = (int)wcslen(src); len > 0; len = len * 3 / 4)
    {
        const int n = WideCharToMultiByte(CP_UTF8, 0, src, len, dst, (int)N - 1, nullptr, nullptr);
        if (n > 0)
        {
            dst[n] = 0;
            return;
        }
    }
}

const char* FormFactorName(UINT v)
{
    switch (v)   // EndpointFormFactor
    {
    case 0: return "RemoteNetworkDevice";
    case 1: return "Speakers";
    case 2: return "LineLevel";
    case 3: return "Headphones";
    case 4: return "Microphone";
    case 5: return "Headset";
    case 6: return "Handset";
    case 7: return "UnknownDigitalPassthrough";
    case 8: return "SPDIF";
    case 9: return "DigitalAudioDisplayDevice";
    default: return "";
    }
}

// The enumerator of the adapter the endpoint is wired to, upper-cased: the
// first part of its device interface path, e.g.
// "{2}.\\?\hdaudio#func_01&ven_10ec...#{...}\elineouttopo" -> "HDAUDIO",
// "\\?\bthenum#{0000110b-...}..." -> "BTHENUM", "\\?\usb#vid_..." -> "USB".
// "" when the path has no "\\?\" part.
template <size_t N>
void AdapterEnumerator(char (&dst)[N], const wchar_t* adapterId)
{
    dst[0] = 0;
    if (!adapterId)
        return;
    const wchar_t* p = wcsstr(adapterId, L"\\\\?\\");
    if (!p)
        return;
    p += 4;
    size_t n = 0;
    while (p[n] && p[n] != L'#' && p[n] != L'\\' && n < N - 1)
    {
        const wchar_t c = p[n];
        dst[n] = (c < 128) ? (char)towupper(c) : '?';
        n++;
    }
    dst[n] = 0;
}

// Identity of `dev`; every field "" when it cannot be read. Never fails Init.
bci_clock_sink::DeviceInfo ReadDeviceInfo(IMMDevice* dev)
{
    bci_clock_sink::DeviceInfo info;
    if (!dev)
        return info;
    LPWSTR id = nullptr;
    if (SUCCEEDED(dev->GetId(&id)))
        wide_to_utf8(info.id, id);
    CoTaskMemFree(id);

    IPropertyStore* props = nullptr;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)))
    {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(props->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR)
            wide_to_utf8(info.name, v.pwszVal);
        PropVariantClear(&v);
        if (SUCCEEDED(props->GetValue(kFormFactor, &v)) && v.vt == VT_UI4)
            bci_clock_sink::copy_str(info.form_factor, FormFactorName(v.ulVal));
        PropVariantClear(&v);
        props->Release();
    }

    // Endpoint -> its connector -> the adapter's connector -> the adapter's
    // topology, whose device id is the adapter's interface path.
    IDeviceTopology* topo = nullptr;
    IConnector* conn = nullptr;
    IConnector* other = nullptr;
    IPart* part = nullptr;
    IDeviceTopology* adapter = nullptr;
    LPWSTR adapterId = nullptr;
    if (SUCCEEDED(dev->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, (void**)&topo))
        && SUCCEEDED(topo->GetConnector(0, &conn))
        && SUCCEEDED(conn->GetConnectedTo(&other))
        && SUCCEEDED(other->QueryInterface(__uuidof(IPart), (void**)&part))
        && SUCCEEDED(part->GetTopologyObject(&adapter))
        && SUCCEEDED(adapter->GetDeviceId(&adapterId)))
        AdapterEnumerator(info.bus, adapterId);
    CoTaskMemFree(adapterId);
    if (adapter) adapter->Release();
    if (part) part->Release();
    if (other) other->Release();
    if (conn) conn->Release();
    if (topo) topo->Release();
    return info;
}
} // namespace
#endif

#if defined(BCI_CLOCK_SINK_MACOS)
namespace
{
// Default output-device changes, counted for the whole process. The HAL
// listener is process-wide (null client data), not per sink, so it never
// points at a sink that Term has freed; each sink compares the generation it
// saw in Init. It is removed only when this library unloads (see below).
static std::atomic<uint64_t> g_defaultOutputGen{ 0 };
static std::mutex g_defaultOutputListenerMutex;
static std::atomic<bool> g_defaultOutputListening{ false };   // registration succeeded

OSStatus DefaultOutputChanged(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void*)
{
    g_defaultOutputGen.fetch_add(1);
    return noErr;
}

// Registers the listener on the first Init; a failed registration is retried
// on every later Init until it succeeds.
void EnsureDefaultOutputListener()
{
    std::lock_guard<std::mutex> lock(g_defaultOutputListenerMutex);
    if (g_defaultOutputListening.load())
        return;
    AudioObjectPropertyAddress defAddr = { kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    if (AudioObjectAddPropertyListener(kAudioObjectSystemObject, &defAddr, &DefaultOutputChanged, nullptr) != noErr)
        return;
    g_defaultOutputListening.store(true);
    // Removes the listener when static objects are destroyed: at process exit
    // or when this library is dlclosed, so the HAL never calls into unmapped
    // code. Being a function-local static built after the first HAL call, it
    // is constructed after the HAL's own lazily built statics and therefore
    // destroyed before them.
    struct ListenerGuard
    {
        ~ListenerGuard()
        {
            AudioObjectPropertyAddress addr = { kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &addr, &DefaultOutputChanged, nullptr);
        }
    };
    static ListenerGuard s_listenerGuard;
    (void)s_listenerGuard;
}

// Init failure -> engine result. Transient HAL conditions (audio server not
// running, device gone or invalid mid-init): AK_Fail, the engine tries again
// later. Anything else: AK_NotCompatible, the engine falls back.
// kAudioHardwareUnspecifiedError is a generic catch-all, not transient (as E_FAIL on Windows).
AKRESULT InitFailureResult(OSStatus st)
{
    if (st == kAudioHardwareNotRunningError || st == kAudioHardwareBadDeviceError
        || st == kAudioHardwareBadObjectError)
        return AK_Fail;
    return AK_NotCompatible;
}

// BROKE-323: device identity. A CFString property of `dev` as UTF-8 ("" when
// unreadable); the HAL returns a +1 reference.
template <size_t N>
void CFStringProperty(char (&dst)[N], AudioObjectID dev, AudioObjectPropertySelector sel)
{
    dst[0] = 0;
    AudioObjectPropertyAddress a = { sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    CFStringRef s = nullptr;
    UInt32 sz = sizeof(s);
    if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &sz, &s) != noErr || !s)
        return;
    if (!CFStringGetCString(s, dst, (CFIndex)N, kCFStringEncodingUTF8))
    {
        // Too long for dst: keep as many whole characters as fit.
        CFIndex used = 0;
        const CFIndex got = CFStringGetBytes(s, CFRangeMake(0, CFStringGetLength(s)), kCFStringEncodingUTF8, 0, false,
            (UInt8*)dst, (CFIndex)N - 1, &used);
        dst[got > 0 ? used : 0] = 0;
    }
    CFRelease(s);
}

// kAudioDevicePropertyTransportType -> the names Audio matches on ("" unknown).
const char* TransportName(UInt32 t)
{
    switch (t)
    {
    case kAudioDeviceTransportTypeBluetooth: return "Bluetooth";
    case kAudioDeviceTransportTypeBluetoothLE: return "BluetoothLE";
    case kAudioDeviceTransportTypeBuiltIn: return "BuiltIn";
    case kAudioDeviceTransportTypeUSB: return "USB";
    case kAudioDeviceTransportTypeHDMI: return "HDMI";
    case kAudioDeviceTransportTypeDisplayPort: return "DisplayPort";
    case kAudioDeviceTransportTypeThunderbolt: return "Thunderbolt";
    case kAudioDeviceTransportTypePCI: return "PCI";
    case kAudioDeviceTransportTypeFireWire: return "FireWire";
    case kAudioDeviceTransportTypeAirPlay: return "AirPlay";
    case kAudioDeviceTransportTypeAVB: return "AVB";
    case kAudioDeviceTransportTypeAggregate: return "Aggregate";
    case kAudioDeviceTransportTypeAutoAggregate: return "Aggregate";
    case kAudioDeviceTransportTypeVirtual: return "Virtual";
    default: return "";
    }
}

// Identity of `dev`; every field "" when it cannot be read. Never fails Init.
bci_clock_sink::DeviceInfo ReadDeviceInfo(AudioDeviceID dev)
{
    bci_clock_sink::DeviceInfo info;
    CFStringProperty(info.id, dev, kAudioDevicePropertyDeviceUID);
    CFStringProperty(info.name, dev, kAudioObjectPropertyName);
    UInt32 transport = 0;
    UInt32 sz = sizeof(transport);
    AudioObjectPropertyAddress ta = { kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    if (AudioObjectGetPropertyData(dev, &ta, 0, nullptr, &sz, &transport) != noErr)
        transport = 0;
    bci_clock_sink::copy_str(info.bus, TransportName(transport));
    // Built-in output only: the jack's data source at Init. Plugging
    // headphones in later changes the data source, not the device, so this is
    // not refreshed until the next session.
    if (transport == kAudioDeviceTransportTypeBuiltIn)
    {
        UInt32 source = 0;
        sz = sizeof(source);
        AudioObjectPropertyAddress da = { kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain };
        if (AudioObjectGetPropertyData(dev, &da, 0, nullptr, &sz, &source) == noErr)
        {
            if (source == 'hdpn')
                bci_clock_sink::copy_str(info.form_factor, "Headphones");
            else if (source == 'ispk')
                bci_clock_sink::copy_str(info.form_factor, "Speakers");
        }
    }
    return info;
}
} // namespace

int64_t BCIClockSinkSink::OutputLatencyUsec(AudioDeviceID in_device)
{
    // Frames between the render callback's timestamp and the speaker:
    // device latency + safety offset + the first output stream's latency,
    // at the device's nominal rate.
    auto u32 = [&](AudioObjectPropertySelector sel, AudioObjectPropertyScope scope) -> UInt32 {
        AudioObjectPropertyAddress a = { sel, scope, kAudioObjectPropertyElementMain };
        UInt32 v = 0, sz = sizeof(v);
        return AudioObjectGetPropertyData(in_device, &a, 0, nullptr, &sz, &v) == noErr ? v : 0;
    };
    UInt32 frames = u32(kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput)
        + u32(kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput);
    AudioObjectPropertyAddress sa = { kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain };
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(in_device, &sa, 0, nullptr, &sz) == noErr && sz >= sizeof(AudioStreamID))
    {
        std::vector<AudioStreamID> streams(sz / sizeof(AudioStreamID));
        if (AudioObjectGetPropertyData(in_device, &sa, 0, nullptr, &sz, streams.data()) == noErr && sz >= sizeof(AudioStreamID))
        {
            AudioObjectPropertyAddress la = { kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            UInt32 lat = 0, lsz = sizeof(lat);
            if (AudioObjectGetPropertyData(streams[0], &la, 0, nullptr, &lsz, &lat) == noErr)
                frames += lat;
        }
    }
    Float64 rate = 0;
    AudioObjectPropertyAddress ra = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    UInt32 rsz = sizeof(rate);
    if (AudioObjectGetPropertyData(in_device, &ra, 0, nullptr, &rsz, &rate) != noErr)
        rate = 0;   // frames_to_usec returns 0 for an unknown rate
    return bci_clock_sink::frames_to_usec((int64_t)frames, (double)rate);
}

// Core Audio IO thread, real time: no locks, allocation, logging or Objective-C.
OSStatus BCIClockSinkSink::RenderCallback(void* in_pRef, AudioUnitRenderActionFlags*, const AudioTimeStamp* in_pTime,
    UInt32, UInt32 in_uFrames, AudioBufferList* io_pData)
{
    BCIClockSinkSink* self = (BCIClockSinkSink*)in_pRef;
    // Everything pulled before this buffer has played by the moment this
    // buffer's first frame reaches the speaker: the callback's host time plus
    // the device's output latency. That pair is the device position.
    if (in_pTime && (in_pTime->mFlags & kAudioTimeStampHostTimeValid))
        self->m_pos.publish(self->m_pulled.load(std::memory_order_relaxed),
            bci_clock_sink::host_ticks_to_usec(in_pTime->mHostTime) + self->m_latencyUsec);
    if (!io_pData || io_pData->mNumberBuffers < 1 || !io_pData->mBuffers[0].mData)
        return noErr;
    float* out = (float*)io_pData->mBuffers[0].mData;   // interleaved (our stream format)
    // Never write past the buffer the unit handed us.
    UInt32 frames = in_uFrames;
    const UInt32 capacity = io_pData->mBuffers[0].mDataByteSize / (UInt32)(sizeof(float) * self->m_uChannels);
    if (frames > capacity)
        frames = capacity;
    const UInt32 got = self->m_pFifo ? self->m_pFifo->pop(out, frames) : 0;
    if (got < frames)
    {
        std::memset(out + got * self->m_uChannels, 0, sizeof(float) * self->m_uChannels * (frames - got));
        self->m_underrun.store(true, std::memory_order_relaxed);
    }
    self->m_pulled.fetch_add(got, std::memory_order_relaxed);
    if (self->m_pContext)
        self->m_pContext->SignalAudioThread();
    return noErr;
}
#endif

BCIClockSinkSink::BCIClockSinkSink()
    : m_pParams(nullptr)
    , m_pAllocator(nullptr)
    , m_pContext(nullptr)
    , m_bStarved(false)
    , m_bDataReady(false)
    , m_bStarvedThisFrame(false)
    , m_uFrameSize(1024)
    , m_uChannels(2)
    , m_uRate(48000)
    , m_iWritten(0)
    , m_iSession(0)
#if defined(_WIN32)
    , m_mtaCookie(nullptr)
    , m_pEnum(nullptr)
    , m_pWatch(nullptr)
    , m_pDevice(nullptr)
    , m_pClient(nullptr)
    , m_pRender(nullptr)
    , m_pClock(nullptr)
    , m_hEvent(nullptr)
    , m_hThread(nullptr)
    , m_uBufferFrames(0)
    , m_uClockFreq(0)
#endif
{
}

BCIClockSinkSink::~BCIClockSinkSink()
{
}

AKRESULT BCIClockSinkSink::Init(AK::IAkPluginMemAlloc* in_pAllocator, AK::IAkSinkPluginContext* in_pCtx, AK::IAkPluginParam* in_pParams, AkAudioFormat& io_rFormat)
{
    m_pParams = (BCIClockSinkSinkParams*)in_pParams;
    m_pAllocator = in_pAllocator;
    m_pContext = in_pCtx;

    // The ring has one writer: this sink must never run as a secondary output.
    if (!in_pCtx->IsPrimary())
        return AK_NotCompatible;

    m_uFrameSize = in_pCtx->GlobalContext()->GetMaxBufferLength();
    m_uRate = in_pCtx->GlobalContext()->GetSampleRate();
    const AkUInt32 rate = m_uRate;

    // Ask for stereo. The engine still hands Consume() its native deinterleaved
    // float buffers; Consume interleaves for WASAPI (as the SDK's AkSinkXAudio does).
    AkChannelConfig channelConfig;
    channelConfig.SetStandard(AK_SPEAKER_SETUP_STEREO);
    m_uChannels = channelConfig.uNumChannels;
    io_rFormat.channelConfig = channelConfig;

#if defined(_WIN32)
    bci_clock_sink::Ring& ring = bci_clock_sink::ring();
    CO_MTA_USAGE_COOKIE cookie = nullptr;
    HRESULT hr = CoIncrementMTAUsage(&cookie);
    if (SUCCEEDED(hr))
        m_mtaCookie = (void*)cookie;

    // The enumerator stays alive for the whole session: the device watch is
    // registered on it. The watch starts before the default device is looked
    // up, so a change that lands while this Init runs still re-inits the sink.
    m_deviceChanged.store(false);
    if (SUCCEEDED(hr))
        hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&m_pEnum);
    if (SUCCEEDED(hr))
    {
        m_pWatch = bci_clock_sink::device_watch_start(m_pEnum, &m_deviceChanged);
        hr = m_pEnum->GetDefaultAudioEndpoint(eRender, eConsole, &m_pDevice);
    }
    if (hr == E_NOTFOUND)
    {
        ring.init_hresult.store((int64_t)(uint32_t)hr);
        Release();
        return AK_DeviceNotCompatible;   // no render endpoint: the engine uses the dummy sink
    }
    if (SUCCEEDED(hr))
        hr = m_pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&m_pClient);

    WAVEFORMATEXTENSIBLE fmt = {};
    fmt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt.Format.nChannels = (WORD)m_uChannels;
    fmt.Format.nSamplesPerSec = rate;
    fmt.Format.wBitsPerSample = 32;
    fmt.Format.nBlockAlign = (WORD)(m_uChannels * 4);
    fmt.Format.nAvgBytesPerSec = rate * fmt.Format.nBlockAlign;
    fmt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    fmt.Samples.wValidBitsPerSample = 32;
    fmt.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    fmt.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

    // Buffer = max(2, uNumRefillsInVoice) engine frames: room for the engine's
    // refill queue. This is the latency knob (4 refills x 1024 = 4096 frames).
    AkUInt32 refills = in_pCtx->GetNumRefillsInVoice();
    if (refills < 2)
        refills = 2;
    const REFERENCE_TIME duration = (REFERENCE_TIME)(10000000.0 * refills * m_uFrameSize / rate);
    if (SUCCEEDED(hr))
        hr = m_pClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            duration, 0, (WAVEFORMATEX*)&fmt, nullptr);
    if (SUCCEEDED(hr))
        hr = m_pClient->GetBufferSize(&m_uBufferFrames);
    if (SUCCEEDED(hr))
        hr = m_pClient->GetService(__uuidof(IAudioRenderClient), (void**)&m_pRender);
    if (SUCCEEDED(hr))
        hr = m_pClient->GetService(__uuidof(IAudioClock), (void**)&m_pClock);
    if (SUCCEEDED(hr))
        hr = m_pClock->GetFrequency(&m_uClockFreq);
    if (SUCCEEDED(hr))
    {
        m_hEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hr = m_hEvent ? m_pClient->SetEventHandle((HANDLE)m_hEvent) : E_FAIL;
    }
    ring.init_hresult.store((int64_t)(uint32_t)hr);
    if (FAILED(hr))
    {
        Release();
        return InitFailureResult(hr);
    }
    ring.buffer_frames.store((int64_t)m_uBufferFrames);
    ring.rate.store((int64_t)rate);

    // Prefill silence so the stream starts without an underrun. The written
    // count only includes it when both calls succeed; otherwise retry later.
    BYTE* data = nullptr;
    hr = m_pRender->GetBuffer(m_uBufferFrames, &data);
    if (SUCCEEDED(hr))
        hr = m_pRender->ReleaseBuffer(m_uBufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
    if (FAILED(hr))
    {
        ring.init_hresult.store((int64_t)(uint32_t)hr);
        Release();
        return AK_Fail;
    }
    m_iWritten = m_uBufferFrames;

    m_bQuit.store(false);
    m_hThread = CreateThread(nullptr, 0, &BCIClockSinkSink::EventThread, this, 0, nullptr);
    hr = m_hThread ? m_pClient->Start() : E_FAIL;
    if (FAILED(hr))
    {
        ring.init_hresult.store((int64_t)(uint32_t)hr);
        Release();
        return InitFailureResult(hr);
    }

    // Identity before any row of the session exists (rows come from
    // OnFrameEnd), so a reader never sees this session's rows without it.
    bci_clock_sink::DeviceInfo info = ReadDeviceInfo(m_pDevice);
    m_iSession = ring.session.fetch_add(1) + 1;
    info.session = m_iSession;
    ring.set_device(info);
    ring.active.store(true);
    return AK_Success;
#elif defined(BCI_CLOCK_SINK_MACOS)
    bci_clock_sink::Ring& ring = bci_clock_sink::ring();
    // Initializes the cached mach timebase here, off the real-time render
    // thread (BCIClockSinkMath.h: the first call is not real-time safe).
    (void)bci_clock_sink::host_now_usec();
    // The listener is registered, and the generation recorded, before the
    // default device is read (as on Windows), so a change that lands while
    // this Init runs still re-inits the sink. While registration keeps
    // failing (retried on each Init), default-device changes go unnoticed (no
    // logging here): the sink keeps playing on the device it pinned until
    // something else re-inits it.
    EnsureDefaultOutputListener();
    m_deviceGen = g_defaultOutputGen.load();
    AudioObjectPropertyAddress defAddr = { kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 dsz = sizeof(dev);
    OSStatus st = AudioObjectGetPropertyData(kAudioObjectSystemObject, &defAddr, 0, nullptr, &dsz, &dev);
    if (st != noErr)
    {
        // e.g. kAudioHardwareNotRunningError while coreaudiod restarts: retry.
        ring.init_hresult.store((int64_t)st);
        Release();
        return InitFailureResult(st);
    }
    if (dev == kAudioObjectUnknown)
    {
        ring.init_hresult.store((int64_t)kAudioHardwareBadDeviceError);
        Release();
        return AK_DeviceNotCompatible;   // no output device: the engine uses the dummy sink
    }

    // Buffer = max(2, uNumRefillsInVoice) engine frames, as on Windows.
    AkUInt32 refills = in_pCtx->GetNumRefillsInVoice();
    if (refills < 2)
        refills = 2;
    m_uBufferFrames = refills * m_uFrameSize;
    m_pFifoStorage = (float*)AK_PLUGIN_ALLOC(in_pAllocator, sizeof(float) * m_uBufferFrames * m_uChannels);
    if (m_pFifoStorage)
        m_pFifo = AK_PLUGIN_NEW(in_pAllocator, bci_clock_sink::Fifo(m_pFifoStorage, m_uBufferFrames, m_uChannels));
    if (!m_pFifoStorage || !m_pFifo)
    {
        ring.init_hresult.store(-1);
        Release();
        return AK_NotCompatible;   // the engine falls back to the System sink
    }
    m_pulled.store(0);
    m_underrun.store(false);
    m_lastPosFrames = -1;
    m_lastPosUsec = -1;
    m_latencyUsec = OutputLatencyUsec(dev);

    AudioComponentDescription desc = {};
    desc.componentType = kAudioUnitType_Output;
    // HAL output unit pinned to `dev` (not the DefaultOutput unit, which would
    // follow the default on its own): the device only changes via a re-init.
    desc.componentSubType = kAudioUnitSubType_HALOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
    st = comp ? AudioComponentInstanceNew(comp, &m_unit) : (OSStatus)kAudioUnitErr_NoConnection;
    if (st == noErr)
        st = AudioUnitSetProperty(m_unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof(dev));

    AudioStreamBasicDescription fmt = {};
    fmt.mSampleRate = (Float64)rate;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    fmt.mChannelsPerFrame = m_uChannels;
    fmt.mBitsPerChannel = 32;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = 4 * m_uChannels;
    fmt.mBytesPerPacket = fmt.mBytesPerFrame;
    if (st == noErr)
        st = AudioUnitSetProperty(m_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof(fmt));
    AURenderCallbackStruct cb = { &BCIClockSinkSink::RenderCallback, this };
    if (st == noErr)
        st = AudioUnitSetProperty(m_unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof(cb));
    if (st == noErr)
        st = AudioUnitInitialize(m_unit);
    if (st == noErr)
    {
        // The output unit's own latency (sample-rate conversion when the engine rate differs from the device's).
        Float64 auLatency = 0;
        UInt32 auLatencySize = sizeof(auLatency);
        if (AudioUnitGetProperty(m_unit, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &auLatency, &auLatencySize) == noErr
            && auLatency >= 0)
            m_latencyUsec += (int64_t)std::llround(auLatency * 1e6);
    }

    // Prefill silence so the stream starts without an underrun; it counts as written.
    m_iWritten = m_pFifo->push_silence(m_uBufferFrames);

    if (st == noErr)
        st = AudioOutputUnitStart(m_unit);
    ring.init_hresult.store((int64_t)st);
    if (st != noErr)
    {
        Release();
        return InitFailureResult(st);   // transient: retry later; otherwise the engine falls back to the System sink
    }
    ring.buffer_frames.store((int64_t)m_uBufferFrames);
    ring.rate.store((int64_t)rate);
    // Identity before any row of the session exists (as on Windows).
    bci_clock_sink::DeviceInfo info = ReadDeviceInfo(dev);
    m_iSession = ring.session.fetch_add(1) + 1;
    info.session = m_iSession;
    ring.set_device(info);
    ring.active.store(true);
    return AK_Success;
#else
    (void)rate;
    return AK_NotCompatible;   // Windows (WASAPI) and macOS (Core Audio) only; other platforms keep the System sink
#endif
}

#if defined(_WIN32)
unsigned long __stdcall BCIClockSinkSink::EventThread(void* in_pThis)
{
    BCIClockSinkSink* self = (BCIClockSinkSink*)in_pThis;
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    if (!mmcss)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    while (!self->m_bQuit.load())
    {
        if (WaitForSingleObject((HANDLE)self->m_hEvent, 200) == WAIT_OBJECT_0 && !self->m_bQuit.load())
            self->m_pContext->SignalAudioThread();
    }
    if (mmcss)
        AvRevertMmThreadCharacteristics(mmcss);
    return 0;
}
#endif

void BCIClockSinkSink::Release()
{
    // Only the session that set `active` clears it: on a device change the
    // engine may init the new sink before it terms the old one.
    bci_clock_sink::Ring& ring = bci_clock_sink::ring();
    if (m_iSession > 0 && ring.session.load() == m_iSession)
        ring.active.store(false);
#if defined(_WIN32)
    bci_clock_sink::device_watch_stop(m_pWatch);
    m_pWatch = nullptr;
    if (m_hThread)
    {
        // The loop wakes on SetEvent and at least every 200 ms, so this returns.
        m_bQuit.store(true);
        if (m_hEvent)
            SetEvent((HANDLE)m_hEvent);
        WaitForSingleObject((HANDLE)m_hThread, INFINITE);
        CloseHandle((HANDLE)m_hThread);
        m_hThread = nullptr;
    }
    if (m_pClient)
        m_pClient->Stop();
    if (m_pClock) { m_pClock->Release(); m_pClock = nullptr; }
    if (m_pRender) { m_pRender->Release(); m_pRender = nullptr; }
    if (m_pClient) { m_pClient->Release(); m_pClient = nullptr; }
    if (m_pDevice) { m_pDevice->Release(); m_pDevice = nullptr; }
    if (m_hEvent) { CloseHandle((HANDLE)m_hEvent); m_hEvent = nullptr; }
    // Last COM object out: the watch was registered on it.
    if (m_pEnum) { m_pEnum->Release(); m_pEnum = nullptr; }
    if (m_mtaCookie) { CoDecrementMTAUsage((CO_MTA_USAGE_COOKIE)m_mtaCookie); m_mtaCookie = nullptr; }
#endif
#if defined(BCI_CLOCK_SINK_MACOS)
    if (m_unit)
    {
        // Stop halts IO; Uninitialize and Dispose end rendering, so no render
        // callback can touch the FIFO or this sink after this block.
        AudioOutputUnitStop(m_unit);
        AudioUnitUninitialize(m_unit);
        AudioComponentInstanceDispose(m_unit);
        m_unit = nullptr;
    }
    if (m_pFifo) { AK_PLUGIN_DELETE(m_pAllocator, m_pFifo); m_pFifo = nullptr; }
    if (m_pFifoStorage) { AK_PLUGIN_FREE(m_pAllocator, m_pFifoStorage); m_pFifoStorage = nullptr; }
#endif
    m_iSession = 0;
}

AKRESULT BCIClockSinkSink::Term(AK::IAkPluginMemAlloc* in_pAllocator)
{
    Release();
    AK_PLUGIN_DELETE(in_pAllocator, this);
    return AK_Success;
}

AKRESULT BCIClockSinkSink::Reset()
{
    return AK_Success;
}

AKRESULT BCIClockSinkSink::GetPluginInfo(AkPluginInfo& out_rPluginInfo)
{
    out_rPluginInfo.eType = AkPluginTypeSink;
    out_rPluginInfo.bIsInPlace = true;
    out_rPluginInfo.uBuildVersion = AK_WWISESDK_VERSION_COMBINED;
    return AK_Success;
}

AKRESULT BCIClockSinkSink::IsDataNeeded(AkUInt32& out_uNumFramesNeeded)
{
    out_uNumFramesNeeded = 0;
    if (m_deviceChanged.load())
        return AK_Fail;   // default device changed: the engine terms and re-inits this sink
#if defined(_WIN32)
    if (!m_pClient)
        return AK_Fail;
    UINT32 padding = 0;
    if (FAILED(m_pClient->GetCurrentPadding(&padding)))
        return AK_Fail;   // device lost: the engine re-inits the sink
    if (padding == 0)
        m_bStarvedThisFrame = true;
    out_uNumFramesNeeded = (m_uBufferFrames - padding) / m_uFrameSize;
#elif defined(BCI_CLOCK_SINK_MACOS)
    if (g_defaultOutputGen.load() != m_deviceGen)
        return AK_Fail;   // default device changed: the engine terms and re-inits this sink
    if (!m_pFifo)
        return AK_Fail;
    if (m_pFifo->size() == 0)
        m_bStarvedThisFrame = true;
    out_uNumFramesNeeded = m_pFifo->space() / m_uFrameSize;
#endif
    return AK_Success;
}

void BCIClockSinkSink::Consume(AkAudioBuffer* in_pInputBuffer, AkRamp in_gain)
{
#if defined(_WIN32)
    if (!m_pRender || in_pInputBuffer->uValidFrames == 0)
        return;
    const AkUInt32 frames = in_pInputBuffer->uValidFrames;
    BYTE* data = nullptr;
    if (FAILED(m_pRender->GetBuffer(frames, &data)))
        return;
    // The engine buffer is deinterleaved (one block per channel, pipeline
    // order); WASAPI wants interleaved frames. Missing channels are silence.
    const AkChannelConfig cfg = in_pInputBuffer->GetChannelConfig();
    float* dst = (float*)data;
    const float g0 = in_gain.fPrev;
    const float dg = (in_gain.fNext - in_gain.fPrev) / (float)frames;
    for (AkUInt32 c = 0; c < m_uChannels; c++)
    {
        if (c < cfg.uNumChannels)
        {
            const AkSampleType* s = in_pInputBuffer->GetChannel(AkAudioBuffer::StandardToPipelineIndex(cfg, c));
            for (AkUInt32 f = 0; f < frames; f++)
                dst[f * m_uChannels + c] = (float)s[f] * (g0 + dg * (float)f);
        }
        else
        {
            for (AkUInt32 f = 0; f < frames; f++)
                dst[f * m_uChannels + c] = 0.0f;
        }
    }
    m_pRender->ReleaseBuffer(frames, 0);
    m_iWritten += frames;
    m_bDataReady = true;
#elif defined(BCI_CLOCK_SINK_MACOS)
    if (!m_pFifo || in_pInputBuffer->uValidFrames == 0)
        return;
    const AkUInt32 frames = in_pInputBuffer->uValidFrames;
    // Deinterleaved engine buffer (pipeline order) -> interleaved FIFO frames;
    // missing channels are silence.
    const AkChannelConfig cfg = in_pInputBuffer->GetChannelConfig();
    const float* channels[8] = {};
    AkUInt32 src = cfg.uNumChannels < m_uChannels ? (AkUInt32)cfg.uNumChannels : m_uChannels;
    if (src > 8)   // defensive only: m_uChannels is fixed at 2 (stereo) in Init
        src = 8;
    for (AkUInt32 c = 0; c < src; c++)
        channels[c] = (const float*)in_pInputBuffer->GetChannel(AkAudioBuffer::StandardToPipelineIndex(cfg, c));
    const float dg = (in_gain.fNext - in_gain.fPrev) / (float)frames;
    m_iWritten += m_pFifo->push_deinterleaved(channels, src, frames, in_gain.fPrev, dg);
    m_bDataReady = true;
#else
    (void)in_pInputBuffer;
    (void)in_gain;
#endif
}

void BCIClockSinkSink::OnFrameEnd()
{
#if defined(_WIN32)
    // Consume is not called for a silent frame: write the silence ourselves.
    if (!m_bDataReady && m_pRender)
    {
        BYTE* data = nullptr;
        if (SUCCEEDED(m_pRender->GetBuffer(m_uFrameSize, &data)))
        {
            m_pRender->ReleaseBuffer(m_uFrameSize, AUDCLNT_BUFFERFLAGS_SILENT);
            m_iWritten += m_uFrameSize;
        }
    }
    if (m_bStarvedThisFrame)
        m_bStarved = true;
    Record(m_bStarvedThisFrame);
    m_bStarvedThisFrame = false;
#elif defined(BCI_CLOCK_SINK_MACOS)
    // Consume is not called for a silent frame: queue the silence ourselves.
    if (!m_bDataReady && m_pFifo)
        m_iWritten += m_pFifo->push_silence(m_uFrameSize);
    if (m_underrun.exchange(false))
        m_bStarvedThisFrame = true;
    if (m_bStarvedThisFrame)
        m_bStarved = true;
    Record(m_bStarvedThisFrame);
    m_bStarvedThisFrame = false;
#endif
    m_bDataReady = false;
}

void BCIClockSinkSink::Record(bool starved_now)
{
#if defined(_WIN32)
    if (m_iSession <= 0)
        return;
    bci_clock_sink::Row r{};
    r.session = (int64_t)m_iSession;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    r.qpc_now = (int64_t)now.QuadPart;
    r.written_frames = (int64_t)m_iWritten;
    UINT32 padding = 0;
    if (m_pClient && SUCCEEDED(m_pClient->GetCurrentPadding(&padding)))
        r.padding_frames = (int64_t)padding;
    else
        r.padding_frames = -1;
    UINT64 pos = 0, pos_qpc = 0;
    if (m_pClock && SUCCEEDED(m_pClock->GetPosition(&pos, &pos_qpc)) && m_uClockFreq > 0)
    {
        r.device_pos_frames = (int64_t)(pos * (UINT64)m_uRate / m_uClockFreq);
        r.device_pos_qpc_100ns = (int64_t)pos_qpc;
    }
    else
    {
        r.device_pos_frames = -1;
        r.device_pos_qpc_100ns = -1;
    }
#if defined(BCI_CLOCK_SINK_IN_GAME)
    r.sample_tick = (int64_t)AK::SoundEngine::GetSampleTick();
#else
    r.sample_tick = -1;
#endif
    r.starved = starved_now ? 1 : 0;
    bci_clock_sink::ring().push(r);
#elif defined(BCI_CLOCK_SINK_MACOS)
    if (m_iSession <= 0)
        return;
    bci_clock_sink::Row r{};
    r.session = (int64_t)m_iSession;
    // Host (mach) microseconds x 10 on macOS; Windows stores raw QPC ticks.
    // Nothing reads this field today.
    r.qpc_now = bci_clock_sink::host_now_usec() * 10;
    r.written_frames = (int64_t)m_iWritten;
    r.padding_frames = m_pFifo ? (int64_t)m_pFifo->size() : -1;
    // A read that loses the race with the render thread keeps the last good
    // stamp (PosStamp::read: false = never published OR lost the race).
    int64_t pos = 0, pos_usec = 0;
    if (m_pos.read(pos, pos_usec))
    {
        m_lastPosFrames = pos;
        m_lastPosUsec = pos_usec;
    }
    r.device_pos_frames = m_lastPosFrames;
    r.device_pos_qpc_100ns = m_lastPosUsec >= 0 ? m_lastPosUsec * 10 : -1;
#if defined(BCI_CLOCK_SINK_IN_GAME)
    r.sample_tick = (int64_t)AK::SoundEngine::GetSampleTick();
#else
    r.sample_tick = -1;
#endif
    r.starved = starved_now ? 1 : 0;
    bci_clock_sink::ring().push(r);
#else
    (void)starved_now;
#endif
}

bool BCIClockSinkSink::IsStarved()
{
    return m_bStarved;
}

void BCIClockSinkSink::ResetStarved()
{
    m_bStarved = false;
}
