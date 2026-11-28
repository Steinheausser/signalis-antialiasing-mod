#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <wrl/client.h>

#include <cstdio>
#include <string>

using Microsoft::WRL::ComPtr;

static void MutePid(DWORD pid) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) return;
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) return;
    ComPtr<IAudioSessionManager2> mgr;
    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&mgr))) return;
    ComPtr<IAudioSessionEnumerator> sessions;
    if (FAILED(mgr->GetSessionEnumerator(&sessions))) return;
    int count = 0;
    sessions->GetCount(&count);
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> ctrl;
        if (FAILED(sessions->GetSession(i, &ctrl))) continue;
        ComPtr<IAudioSessionControl2> ctrl2;
        if (FAILED(ctrl.As(&ctrl2))) continue;
        DWORD spid = 0;
        if (SUCCEEDED(ctrl2->GetProcessId(&spid)) && spid == pid) {
            ComPtr<ISimpleAudioVolume> vol;
            if (SUCCEEDED(ctrl.As(&vol))) {
                BOOL muted = FALSE;
                vol->GetMute(&muted);
                if (!muted) {
                    vol->SetMute(TRUE, nullptr);
                    vol->SetMasterVolume(0.0f, nullptr);
                }
            }
        }
    }
}

static BOOL CALLBACK HideWinProc(HWND hwnd, LPARAM lParam) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == (DWORD)lParam) {
        LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        LONG_PTR desiredEx = (ex | WS_EX_NOACTIVATE | WS_EX_LAYERED) & ~WS_EX_TOOLWINDOW;
        if (ex != desiredEx) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, desiredEx);
            SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
        }
        RECT rc = {};
        GetWindowRect(hwnd, &rc);
        if (rc.left > -10000 || rc.top > -10000) {
            SetWindowPos(hwnd, HWND_BOTTOM, -16000, -16000, 0, 0,
                SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    }
    return TRUE;
}

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    int timeoutSec = 25;
    if (argc >= 2) timeoutSec = _wtoi(argv[1]);
    if (timeoutSec < 5) timeoutSec = 5;

    // Pass optional extra env vars via args: KEY=VAL
    for (int i = 2; i < argc; ++i) {
        std::wstring kv = argv[i];
        auto eq = kv.find(L'=');
        if (eq != std::wstring::npos) {
            SetEnvironmentVariableW(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str());
        }
    }

    std::wstring cmd = L"\"D:\\Games\\SIGNALIS\\SIGNALIS.exe\" -screen-fullscreen 0 -screen-width 1280 -screen-height 720 -popupwindow";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USEPOSITION;
    si.wShowWindow = SW_SHOWNOACTIVATE;
    si.dwX = -16000;
    si.dwY = -16000;

    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, L"D:\\Games\\SIGNALIS", &si, &pi)) {
        printf("CreateProcessW failed: %lu\n", GetLastError());
        return 1;
    }
    printf("Launched SIGNALIS PID=%lu off-screen & muted (timeout=%ds)...\n", pi.dwProcessId, timeoutSec);
    fflush(stdout);

    ULONGLONG start = GetTickCount64();
    ULONGLONG deadline = start + (ULONGLONG)timeoutSec * 1000ULL;
    while (WaitForSingleObject(pi.hProcess, 5) == WAIT_TIMEOUT) {
        EnumWindows(HideWinProc, (LPARAM)pi.dwProcessId);
        MutePid(pi.dwProcessId);
        if (GetTickCount64() >= deadline) {
            printf("Watchdog timeout reached, terminating PID=%lu\n", pi.dwProcessId);
            TerminateProcess(pi.hProcess, 0);
            break;
        }
    }

    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    printf("SIGNALIS exited with code %lu after %llu ms\n", exitCode, (unsigned long long)(GetTickCount64() - start));
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CoUninitialize();
    return 0;
}
