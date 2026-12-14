#include <windows.h>
#include <cstdint>
#include <cstring>

struct WMTDiagCall {
  uint64_t count;
  uint64_t ticks;
  const char *name;
};

static constexpr unsigned kWMTUnixCallCount = 224;

extern "C" __declspec(dllexport) void WMTDiagTimeCalls(void) {}

extern "C" __declspec(dllexport) void WMTDiagCallTotals(WMTDiagCall *calls) {
  if (!calls) return;
  memset(calls, 0, sizeof(WMTDiagCall) * kWMTUnixCallCount);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(instance);
    LoadLibraryW(L"wmorig.dll");
  }
  return TRUE;
}
