#pragma once
// ProjectBCI (BROKE-296): flags a default render-device change (headphones
// plugged, user switches output) so the sink can ask the engine for a re-init
// on its next frame. The notification arrives on a system thread; it only
// stores the flag.
#if defined(_WIN32)
#include <atomic>
struct IMMDeviceEnumerator;
namespace bci_clock_sink
{
class DeviceWatch;
// Registers with the enumerator (which the watch AddRefs). nullptr on failure.
DeviceWatch* device_watch_start(IMMDeviceEnumerator* enumerator, std::atomic<bool>* changed_flag);
// Unregisters and releases. Safe with nullptr.
void device_watch_stop(DeviceWatch* watch);
} // namespace bci_clock_sink
#endif
