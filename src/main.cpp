#include "app.h"

#include <commctrl.h>
#include <ole2.h>
#include <shellapi.h>

#include <cerrno>
#include <limits>

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, PWSTR, int) {
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) return 1;
  int command = 0;
  bool ready = true;
  if (argc == 2 && std::wstring_view(argv[1]) == L"--quit") command = kCmdExit;
  else if (argc == 2 && std::wstring_view(argv[1]) == L"--restart") command = kCmdRestart;
  else if (argc > 1 && std::wstring_view(argv[1]) == L"--restart-wait") {
    ready = false;
    if (argc == 3 && *argv[2] >= L'0' && *argv[2] <= L'9') {
      wchar_t* end = nullptr;
      errno = 0;
      const auto value = std::wcstoull(argv[2], &end, 10);
      if (errno == 0 && end && !*end && value != 0 &&
          value <= std::numeric_limits<uintptr_t>::max()) {
        HANDLE parent = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value));
        const DWORD pid = GetProcessId(parent);
        if (pid && pid != GetCurrentProcessId()) {
          ready = WaitForSingleObject(parent, 30000) == WAIT_OBJECT_0;
          CloseHandle(parent);
        }
      }
    }
  }
  LocalFree(argv);
  if (!ready) return 1;

  HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\ESN.Singleton");
  if (!mutex) return 1;
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    const UINT msg = RegisterWindowMessageW(L"ESN.Activate");
    HWND existing = FindWindowW(App::kMainClass, nullptr);
    if (existing) {
      if (command) PostMessageW(existing, WM_COMMAND, command, 0);
      else if (msg) PostMessageW(existing, msg, 0, 0);
    }
    CloseHandle(mutex);
    return 0;
  }
  if (command) {
    CloseHandle(mutex);
    return 0;
  }

  const BOOL dpi_ok = SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  logf(L"[main] dpi aware=%d err=%lu (manifest ignored if 1)", dpi_ok, GetLastError());

  const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_DATE_CLASSES};
  InitCommonControlsEx(&icc);

  int code = 0;
  App& app = App::get();
  if (!app.init(hinst)) {
    MessageBoxW(nullptr, L"ESN 启动失败。", L"ESN", MB_OK | MB_ICONERROR);
    code = 1;
  } else {
    code = app.run();
  }

  if (SUCCEEDED(com)) CoUninitialize();
  CloseHandle(mutex);
  return code;
}
