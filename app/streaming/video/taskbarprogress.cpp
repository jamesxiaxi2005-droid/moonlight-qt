#include "taskbarprogress.h"

#include <SDL_log.h>
#include <SDL_syswm.h>

#ifdef Q_OS_WIN32
#include <windows.h>
#include <shobjidl.h>

namespace {
// Created once and kept: CoCreateInstance per progress line would cost more
// than the bar is worth, and the object is stateless beyond the window.
ITaskbarList3* taskbarList()
{
    static ITaskbarList3* list = []() -> ITaskbarList3* {
        // This runs on the GUI thread, which nothing else here initialises for
        // COM. CoInitializeEx is per-thread and idempotent enough: RPC_E_CHANGED_MODE
        // only means someone already took this thread in another mode, which the
        // shell interfaces do not require us to change.
        const HRESULT comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool comUsable = SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE;
        if (!comUsable) {
            return nullptr;
        }
        ITaskbarList3* created = nullptr;
        if (FAILED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_ITaskbarList3, reinterpret_cast<void**>(&created)))) {
            return nullptr;
        }
        if (created != nullptr && FAILED(created->HrInit())) {
            created->Release();
            return nullptr;
        }
        return created;
    }();
    return list;
}

HWND windowHandle(SDL_Window* window)
{
    if (window == nullptr) {
        return nullptr;
    }
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_WINDOWS) {
        return nullptr;
    }
    return info.info.win.window;
}
} // namespace
#endif

namespace TaskbarProgress {

void begin(SDL_Window* window)
{
#ifdef Q_OS_WIN32
    ITaskbarList3* list = taskbarList();
    HWND hwnd = windowHandle(window);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "TaskbarProgress: begin list=%p hwnd=%p", (void*)list,
                (void*)hwnd);
    if (list != nullptr && hwnd != nullptr) {
        const HRESULT hr = list->SetProgressState(hwnd, TBPF_NORMAL);
        if (FAILED(hr)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "TaskbarProgress: SetProgressState failed 0x%08lX",
                        static_cast<unsigned long>(hr));
        }
    }
#else
    Q_UNUSED(window);
#endif
}

void update(SDL_Window* window, qint64 done, qint64 total)
{
#ifdef Q_OS_WIN32
    ITaskbarList3* list = taskbarList();
    HWND hwnd = windowHandle(window);
    // Logged because the only other symptom is a bar that never appears: an
    // interface that failed to create and a window handle that is not the one
    // the taskbar button belongs to look identical from the outside.
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "TaskbarProgress: update list=%p hwnd=%p done=%lld total=%lld", (void*)list,
                (void*)hwnd, (long long)done, (long long)total);
    if (list == nullptr || hwnd == nullptr || total <= 0) {
        return;
    }
    // Clamping keeps an over-reporting host from wrapping the bar back to empty.
    if (done < 0) {
        done = 0;
    }
    if (done > total) {
        done = total;
    }
    const HRESULT hr =
        list->SetProgressValue(hwnd, static_cast<ULONGLONG>(done), static_cast<ULONGLONG>(total));
    static int loggedFailures = 0;
    if (FAILED(hr) && loggedFailures < 5) {
        ++loggedFailures;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "TaskbarProgress: SetProgressValue failed 0x%08lX",
                    static_cast<unsigned long>(hr));
    }
#else
    Q_UNUSED(window);
    Q_UNUSED(done);
    Q_UNUSED(total);
#endif
}

void end(SDL_Window* window)
{
#ifdef Q_OS_WIN32
    ITaskbarList3* list = taskbarList();
    HWND hwnd = windowHandle(window);
    if (list != nullptr && hwnd != nullptr) {
        list->SetProgressState(hwnd, TBPF_NOPROGRESS);
    }
#else
    Q_UNUSED(window);
#endif
}

} // namespace TaskbarProgress
