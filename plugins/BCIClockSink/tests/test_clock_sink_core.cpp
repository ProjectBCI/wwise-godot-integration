// ProjectBCI (BROKE-301): unit test of the BCI Clock Sink's platform-neutral
// core (BCIClockSinkMath.h, BCIClockSinkFifo.h). No Wwise SDK needed.
#include "../SoundEnginePlugin/BCIClockSinkFifo.h"
#include "../SoundEnginePlugin/BCIClockSinkMath.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static void test_mach_to_usec()
{
	using bci_clock_sink::mach_to_usec;
	CHECK(mach_to_usec(1000, 1, 1) == 1);                 // 1/1: ticks are ns
	CHECK(mach_to_usec(2999, 1, 1) == 2);
	CHECK(mach_to_usec(24000000, 125, 3) == 1000000);     // Apple Silicon: 24 MHz ticks
	const uint64_t month = 30ull * 24 * 3600 * 24000000ull;
	CHECK(mach_to_usec(month, 125, 3) == (int64_t)(30ll * 24 * 3600 * 1000000ll));
}

static void test_frames_to_usec()
{
	using bci_clock_sink::frames_to_usec;
	CHECK(frames_to_usec(48000, 48000.0) == 1000000);
	CHECK(frames_to_usec(512, 48000.0) == 10667);
	CHECK(frames_to_usec(512, 0.0) == 0);
}

static void test_fifo()
{
	float storage[8 * 2];
	bci_clock_sink::Fifo f(storage, 8, 2);   // 8 stereo frames
	CHECK(f.size() == 0);
	CHECK(f.space() == 8);

	float l[6] = { 1, 2, 3, 4, 5, 6 };
	float r[6] = { -1, -2, -3, -4, -5, -6 };
	const float* ch[2] = { l, r };
	CHECK(f.push_deinterleaved(ch, 2, 6, 1.0f, 0.0f) == 6);
	CHECK(f.size() == 6);

	float out[8 * 2] = {};
	CHECK(f.pop(out, 4) == 4);
	CHECK(out[0] == 1 && out[1] == -1 && out[6] == 4 && out[7] == -4);

	// Wraps: 2 left in the FIFO + 5 more = 7 <= 8.
	CHECK(f.push_deinterleaved(ch, 2, 5, 1.0f, 0.0f) == 5);
	CHECK(f.size() == 7);
	CHECK(f.pop(out, 8) == 7);   // only what is there
	CHECK(out[0] == 5 && out[2] == 6 && out[4] == 1 && out[12] == 5);

	// Full: a push that does not fit takes only the free space.
	CHECK(f.push_deinterleaved(ch, 2, 6, 1.0f, 0.0f) == 6);
	CHECK(f.push_deinterleaved(ch, 2, 6, 1.0f, 0.0f) == 2);
	CHECK(f.size() == 8);
}

static void test_fifo_gain_and_missing_channel()
{
	float storage[4 * 2];
	bci_clock_sink::Fifo f(storage, 4, 2);
	float mono[4] = { 1, 1, 1, 1 };
	const float* ch[1] = { mono };
	// One source channel for a stereo FIFO: the right channel is silence.
	// Gain ramps from 0 to 1 over the 4 frames: 0, .25, .5, .75.
	CHECK(f.push_deinterleaved(ch, 1, 4, 0.0f, 0.25f) == 4);
	float out[8] = {};
	CHECK(f.pop(out, 4) == 4);
	CHECK(std::fabs(out[0] - 0.0f) < 1e-6 && std::fabs(out[6] - 0.75f) < 1e-6);
	CHECK(out[1] == 0 && out[7] == 0);
}

static void test_pos_stamp()
{
	bci_clock_sink::PosStamp s;
	int64_t frames = 0, usec = 0;
	CHECK(!s.read(frames, usec));   // nothing published yet
	s.publish(1024, 5000000);
	CHECK(s.read(frames, usec) && frames == 1024 && usec == 5000000);
	s.publish(2048, 5021333);
	CHECK(s.read(frames, usec) && frames == 2048 && usec == 5021333);
}

int main()
{
	test_mach_to_usec();
	test_frames_to_usec();
	test_fifo();
	test_fifo_gain_and_missing_channel();
	test_pos_stamp();
	if (g_fail)
	{
		std::printf("test_clock_sink_core: %d failure(s)\n", g_fail);
		return 1;
	}
	std::printf("test_clock_sink_core: all passed\n");
	return 0;
}
