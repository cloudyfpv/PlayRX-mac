// While one of these lives, short waits are short (Windows). For opening an adapter: its bring-up waits a few
// hundred microseconds thousands of times, and Windows ends a sleep at its next timer tick, 15.6 ms apart by default.
// Measured on an RTL8812BU at USB 3 (Windows 11): 10.5 s to open, 2.1 s with 1 ms ticks. Windows ignores the request
// from a program it is power throttling (its window in the background, on battery, just after a wake), so that is off
// for as long too. Both go back to how they were at the end. Nothing on macOS and Linux, whose sleeps are exact.
//
// The idea and the fix are Uncle-Wade's (github.com/Uncle-Wade/PlayRX, GPL-2.0).
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>

#include <mutex>

namespace arx {
class BringUp {
public:
  BringUp() { hold(1); }
  ~BringUp() { hold(-1); }
  BringUp(const BringUp &) = delete;
  BringUp &operator=(const BringUp &) = delete;

private:
  static void hold(int delta) {  // counted: several adapters open at the same time
    static std::mutex m;
    static int n = 0;
    std::lock_guard<std::mutex> l(m);
    const bool was = n > 0;
    n += delta;
    if (was == (n > 0)) return;
    // PROCESS_POWER_THROTTLING_STATE, looked up at run time: older Windows 10 does not have all of it
    struct State { ULONG version, control, state; };
    using Set = BOOL(WINAPI *)(HANDLE, int, LPVOID, DWORD);
    static const auto set = reinterpret_cast<Set>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation")));
    constexpr int kPowerThrottling = 4;                       // PROCESS_INFORMATION_CLASS
    constexpr ULONG kSpeed = 0x1, kIgnoreTimerResolution = 0x4;
    State s{1, n > 0 ? kSpeed | kIgnoreTimerResolution : 0, 0};  // control 0: Windows decides again
    if (set) set(GetCurrentProcess(), kPowerThrottling, &s, sizeof s);
    if (n > 0) timeBeginPeriod(1);
    else timeEndPeriod(1);
  }
};
}  // namespace arx
#else
namespace arx {
struct BringUp {
  BringUp() {}
};
}  // namespace arx
#endif
