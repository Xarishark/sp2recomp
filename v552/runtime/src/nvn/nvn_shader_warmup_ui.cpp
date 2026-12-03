#include "nvn_shader_warmup.h"
#include "platform.h"
#include <nx/runtime.h>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <exception>
#include <memory>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <thread>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace nx::nvn {
#ifdef _WIN32
namespace {
struct Dialog {
    HWND label = nullptr, button = nullptr;
    bool cancel = false;
};
LRESULT CALLBACK procedure(HWND window, UINT msg, WPARAM w, LPARAM l) {
    auto* dialog = reinterpret_cast<Dialog*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        dialog = static_cast<Dialog*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(dialog));
    }
    if (dialog) {
        if (msg == WM_CLOSE) { dialog->cancel = true; return 0; }
        if (msg == WM_COMMAND && (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL)) { dialog->cancel = true; return 0; }
    }
    return DefWindowProcW(window, msg, w, l);
}
std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    if (!size) return L"(unavailable path text)";
    std::wstring out(size, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), out.data(), size);
    return out;
}
// The portable helper owns the one launch window across scan, compilation,
// cache indexing and game startup. This mode supplies progress without opening
// a second native dialog. A per-launch file carries cancellation back to us.
ShaderPreparationResult streamed_preparation() {
    ShaderWarmupProgress final;
    auto result=ShaderPreparationResult::Fatal;
    bool cancelled=false;
    const char* cancel=std::getenv("NX_SHADER_PREPARATION_CANCEL");
    try {
        ShaderWarmup warmup;
        for(;;) {
            std::error_code ec;
            if(!cancelled&&cancel&&*cancel&&std::filesystem::exists(std::filesystem::u8path(cancel),ec)){warmup.cancel();cancelled=true;}
            final=warmup.progress();
            auto status=final.status;
            for(auto& c:status)if(c=='\r'||c=='\n'||c=='\t')c=' ';
            std::printf("SP2_SHADER_PROGRESS\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%u\t%u\t%u\t%s\n",
                (unsigned long long)final.scanned,(unsigned long long)final.files,(unsigned long long)final.unique,
                (unsigned long long)final.cached,(unsigned long long)final.built,(unsigned long long)final.failed,
                (unsigned long long)final.asset_errors,final.active,final.workers,final.queued,status.c_str());
            std::fflush(stdout);
            if(final.finished){result=cancelled?ShaderPreparationResult::Cancelled:final.fatal_error?ShaderPreparationResult::Fatal:final.failed||final.asset_errors?ShaderPreparationResult::Partial:ShaderPreparationResult::Complete;break;}
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }catch(const std::exception& e){log("shader warmup: startup error: %s",e.what());}
    log("shader preparation: %llu unique, %llu cached, %llu built, %llu failed, %llu asset errors; result %d (0 complete, 1 fatal, 2 partial, 3 cancelled)",
        (unsigned long long)final.unique,(unsigned long long)final.cached,(unsigned long long)final.built,
        (unsigned long long)final.failed,(unsigned long long)final.asset_errors,int(result));
    return result;
}
}
#endif

ShaderPreparationResult prepare_shader_warmup() {
    // Explicit compile-only mode cannot report success merely because an old
    // warm-up/headless environment switch was inherited. Normal boot never calls
    // this entry point; its background first-use compiler remains unchanged.
#ifdef _WIN32
    if(const char* progress=std::getenv("NX_SHADER_PREPARATION_PROGRESS");progress&&std::strcmp(progress,"1")==0)
        return streamed_preparation();
    const auto instance = GetModuleHandleW(nullptr);
    const wchar_t* name = L"Sp2DevelopmentShaderWarmup";
    WNDCLASSEXW wc{sizeof(wc)};
    wc.hInstance = instance; wc.lpfnWndProc = procedure; wc.lpszClassName = name;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        fatal("cannot register shader warm-up window");
    Dialog dialog;
    RECT bounds{0, 0, 720, 315}, work{};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&bounds, style, FALSE);
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, name, L"Splatoon 2 - Preparing shaders", style,
        (work.right - bounds.right + bounds.left) / 2, (work.bottom - bounds.bottom + bounds.top) / 2,
        bounds.right - bounds.left, bounds.bottom - bounds.top, nullptr, nullptr, instance, &dialog);
    if (!window) fatal("cannot create shader warm-up window");
    dialog.label = CreateWindowExW(0, L"STATIC", L"Preparing shader warm-up...", WS_CHILD | WS_VISIBLE,
        24, 20, 670, 225, window, nullptr, instance, nullptr);
    dialog.button = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
        510, 262, 184, 32, window, reinterpret_cast<HMENU>(IDOK), instance, nullptr);
    if (!dialog.label || !dialog.button) fatal("cannot create shader warm-up controls");
    for (HWND control : {dialog.label, dialog.button})
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
    ShowWindow(window, SW_SHOW); UpdateWindow(window); SetFocus(dialog.button);
    bool cancelled = false;
    auto result = ShaderPreparationResult::Fatal;
    ShaderWarmupProgress final;
    try {
        ShaderWarmup warmup;
        for (;;) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) dialog.cancel = true;
                else if (!IsDialogMessageW(window, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            }
            if (dialog.cancel && !cancelled) {
                warmup.cancel(); cancelled = true;
                EnableWindow(dialog.button, FALSE);
            }
            final = warmup.progress();
            wchar_t counts[600];
            std::swprintf(counts, std::size(counts),
                L"%ls\n\nAssets scanned: %llu / %llu\nUnique shaders: %llu | already cached: %llu\n"
                L"Built and validated: %llu | failed: %llu | asset errors: %llu\n"
                L"Compiling: %u / %u | queued: %u\n\n",
                cancelled ? L"Cancelling and joining compiler workers..." : final.scanning ? L"Scanning game and installed Octo assets..." :
                final.finished ? L"Shader warm-up finished." : L"Building and validating remaining shaders...",
                (unsigned long long)final.scanned, (unsigned long long)final.files, (unsigned long long)final.unique,
                (unsigned long long)final.cached, (unsigned long long)final.built, (unsigned long long)final.failed,
                (unsigned long long)final.asset_errors, final.active, final.workers, final.queued);
            std::wstring text = counts;
            text += wide(final.status);
            text += L"\n\nThe game starts only after this separate process finishes. Cancel does not launch it.\n"
                    L"Shaders unavailable here can still build asynchronously during play.";
            SetWindowTextW(dialog.label, text.c_str());
            if (final.finished) {
                result = cancelled ? ShaderPreparationResult::Cancelled : final.fatal_error ? ShaderPreparationResult::Fatal :
                    final.failed || final.asset_errors ? ShaderPreparationResult::Partial : ShaderPreparationResult::Complete;
                break;
            }
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
        }
    } catch (const std::exception& e) {
        log("shader warmup: startup error: %s", e.what());
        MessageBoxW(window, wide(std::string("Shader warm-up could not run: ") + e.what()).c_str(),
                    L"Shader warm-up failed; game was not started", MB_OK | MB_ICONERROR);
        result = ShaderPreparationResult::Fatal;
    }
    DestroyWindow(window);
    log("shader preparation: %llu unique, %llu cached, %llu built, %llu failed, %llu asset errors; result %d (0 complete, 1 fatal, 2 partial, 3 cancelled)",
        (unsigned long long)final.unique, (unsigned long long)final.cached, (unsigned long long)final.built,
        (unsigned long long)final.failed, (unsigned long long)final.asset_errors, int(result));
    return result;
#else
    log("shader preparation: compile-only UI requires the Windows development build");
    return ShaderPreparationResult::Fatal;
#endif
}
} // namespace nx::nvn
