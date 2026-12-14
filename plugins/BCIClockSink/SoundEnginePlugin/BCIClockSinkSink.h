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
Modified by ProjectBCI (BROKE-296): BCI Clock Sink, a WASAPI shared-mode audio
device sink for Wwise that also reports the output stream's clock. Generated
with the Wwise plug-in scaffolding (wp.py new --sink), then filled in.
Modified by ProjectBCI (BROKE-301): the macOS version, a Core Audio AUHAL
(HAL output unit) stream reporting the same clock rows.
*******************************************************************************/

#ifndef BCIClockSinkSink_H
#define BCIClockSinkSink_H

#include "BCIClockSinkSinkParams.h"

#include <atomic>

#if defined(_WIN32)
#include "BCIClockSinkDeviceWatch.h"
struct IMMDevice;
struct IMMDeviceEnumerator;
struct IAudioClient;
struct IAudioRenderClient;
struct IAudioClock;
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
// macOS only: the AUHAL output unit and the HAL property API do not
// exist on iOS, which keeps the System sink like every other platform.
#define BCI_CLOCK_SINK_MACOS 1
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include "BCIClockSinkFifo.h"
#include "BCIClockSinkMath.h"
#endif
#endif

/// See https://www.audiokinetic.com/library/edge/?source=SDK&id=soundengine__plugins__audiodevices.html
/// for the documentation about sink plug-ins
class BCIClockSinkSink
    : public AK::IAkSinkPlugin
{
public:
    BCIClockSinkSink();
    ~BCIClockSinkSink();

    AKRESULT Init(AK::IAkPluginMemAlloc* in_pAllocator, AK::IAkSinkPluginContext* in_pContext, AK::IAkPluginParam* in_pParams, AkAudioFormat& io_rFormat) override;
    AKRESULT Term(AK::IAkPluginMemAlloc* in_pAllocator) override;
    AKRESULT Reset() override;
    AKRESULT GetPluginInfo(AkPluginInfo& out_rPluginInfo) override;
    AKRESULT IsDataNeeded(AkUInt32& out_uNumFramesNeeded) override;
    void Consume(AkAudioBuffer* in_pInputBuffer, AkRamp in_gain) override;
    void OnFrameEnd() override;
    bool IsStarved() override;
    void ResetStarved() override;

private:
    void Release();
    void Record(bool starved_now);
#if defined(_WIN32)
    static unsigned long __stdcall EventThread(void* in_pThis);
#endif

    BCIClockSinkSinkParams* m_pParams;
    AK::IAkPluginMemAlloc* m_pAllocator;
    AK::IAkSinkPluginContext* m_pContext;
    bool m_bStarved;
    bool m_bDataReady;
    bool m_bStarvedThisFrame;
    AkUInt32 m_uFrameSize;     // engine frame (GetMaxBufferLength)
    AkUInt32 m_uChannels;
    AkUInt32 m_uRate;          // engine sample rate (GetSampleRate)
    long long m_iWritten;      // frames handed to WASAPI this session
    long long m_iSession;      // ring session id of this Init (0 = none)
    // Set by the device watch (system thread), read on the audio thread.
    // Windows only now: macOS compares a process-wide generation counter instead.
    std::atomic<bool> m_deviceChanged{ false };
#if defined(_WIN32)
    void* m_mtaCookie;              // CO_MTA_USAGE_COOKIE from CoIncrementMTAUsage
    IMMDeviceEnumerator* m_pEnum;   // kept alive while the watch is registered
    bci_clock_sink::DeviceWatch* m_pWatch;
    IMMDevice* m_pDevice;
    IAudioClient* m_pClient;
    IAudioRenderClient* m_pRender;
    IAudioClock* m_pClock;
    void* m_hEvent;
    void* m_hThread;
    std::atomic<bool> m_bQuit{ false };   // set by Release, read by the event thread
    unsigned int m_uBufferFrames;
    unsigned long long m_uClockFreq;   // IAudioClock::GetFrequency (position units per second)
#endif
#if defined(BCI_CLOCK_SINK_MACOS)
    static OSStatus RenderCallback(void* in_pRef, AudioUnitRenderActionFlags* io_pFlags, const AudioTimeStamp* in_pTime,
        UInt32 in_uBus, UInt32 in_uFrames, AudioBufferList* io_pData);
    static int64_t OutputLatencyUsec(AudioDeviceID in_device);

    AudioComponentInstance m_unit = nullptr;
    float* m_pFifoStorage = nullptr;
    bci_clock_sink::Fifo* m_pFifo = nullptr;
    unsigned int m_uBufferFrames = 0;
    int64_t m_latencyUsec = 0;                 // device + safety offset + stream latency + output unit (AU) latency
    uint64_t m_deviceGen = 0;                  // default-output generation when Init read the device
    std::atomic<int64_t> m_pulled{ 0 };        // real FIFO frames the render callback took
    std::atomic<bool> m_underrun{ false };     // a render callback ran short since the last frame
    bci_clock_sink::PosStamp m_pos;            // frames played by host time (render thread -> audio thread)
    int64_t m_lastPosFrames = -1;              // last stamp OnFrameEnd read (kept when a read loses the race)
    int64_t m_lastPosUsec = -1;
#endif
};

#endif // BCIClockSinkSink_H
