#include "taskbarprogress.h"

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
    if (list != nullptr && hwnd != nullptr) {
        list->SetProgressState(hwnd, TBPF_NORMAL);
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
    list->SetProgressValue(hwnd, static_cast<ULONGLONG>(done), static_cast<ULONGLONG>(total));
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
