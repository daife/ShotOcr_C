#include "settings.h"
#include <windowsx.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <objbase.h>
#include <wincrypt.h>
#include <UIAutomation.h>
#include <wrl/client.h>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <chrono>

#ifndef _WIN64
#error ShotOcr supports Windows x64 only
#endif
using Microsoft::WRL::ComPtr;
namespace {
constexpr UINT TrayMessage = WM_APP + 1, DoneMessage = WM_APP + 2, CancelMessage = WM_APP + 3, StopMessage = WM_APP + 4;
enum class State { Idle, Selecting, Recording, Recognizing, Pasting };
struct Job { unsigned id; Bytes audio; Image image; bool voice; Profile profile; std::wstring key; XfyunKeys xf; std::atomic_bool cancelled{false}; };
struct Result { std::shared_ptr<Job> job; std::wstring text, error; };
struct Target {
    HWND root = nullptr, focus = nullptr;
    bool editable = false;
    ComPtr<IUIAutomationElement> element;
};
struct App {
    HINSTANCE instance{}; HWND host{}, overlay{}, tip{};
    HHOOK keyboard{}, mouse{}; NOTIFYICONDATAW tray{};
    State state = State::Idle; bool dragging = false;
    Settings settings;
    Image screen;
    std::atomic_bool keepAlive{true};
    bool swallowSpace = false, swallowEscape = false, swallowRight = false;
    unsigned serial = 0;
    Target target;
    ComPtr<IUIAutomation> automation;
    HBITMAP desktop{}; int x{}, y{}, width{}, height{}; POINT anchor{}, cursor{};
    HWAVEIN input{}; WAVEHDR audioHeader{}; Bytes audio;
    ULONGLONG recordingStart{}, tipUntil{};
    std::wstring tipText, pending, youdaoCookie;
    bool editing = false;
    DWORD clipboardSequence{};
    bool clipboardWritten = false;
    std::shared_ptr<Job> active;
    std::mutex mutex; std::condition_variable cv; std::deque<std::shared_ptr<Job>> queue;
    bool quitting = false; std::thread worker;
} a;

bool busy() { return a.state != State::Idle; }
bool modifiersDown() {
    for (int k : {VK_CONTROL, VK_SHIFT, VK_MENU, VK_LWIN, VK_RWIN}) if (GetAsyncKeyState(k) & 0x8000) return true;
    return false;
}
bool pasteKeysDown() { return modifiersDown() || (GetAsyncKeyState('V') & 0x8000); }

void tip(const std::wstring& text, unsigned duration = 0) {
    a.tipText = text; a.tipUntil = duration ? GetTickCount64() + duration : 0;
    MONITORINFO mi{sizeof(mi)}; POINT p{}; GetCursorPos(&p);
    GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
    UINT dpi = GetDpiForWindow(a.tip); int w = MulDiv(420, dpi, 96), h = MulDiv(48, dpi, 96);
    SetWindowPos(a.tip, HWND_TOPMOST, (mi.rcWork.left + mi.rcWork.right - w) / 2, mi.rcWork.bottom - h - 32, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(a.tip, nullptr, FALSE);
}
void dropDesktop() { if (a.desktop) { DeleteObject(a.desktop); a.desktop = nullptr; } }
Target rememberTarget() {
    Target t; t.root = GetForegroundWindow();
    GUITHREADINFO gi{sizeof(gi)};
    if (GetGUIThreadInfo(GetWindowThreadProcessId(t.root, nullptr), &gi)) {
        t.focus = gi.hwndFocus;
        // Custom editors may expose a focused window without a system caret.
        t.editable = t.focus && t.root != a.host;
    }
    if (a.automation && SUCCEEDED(a.automation->GetFocusedElement(&t.element)) && t.element) {
        CONTROLTYPEID type{}; t.element->get_CurrentControlType(&type);
        ComPtr<IUIAutomationValuePattern> value;
        if (SUCCEEDED(t.element->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&value))) && value) {
            BOOL readonly = FALSE;
            if (SUCCEEDED(value->get_CurrentIsReadOnly(&readonly)) && readonly) t.editable = false;
        }
        if (type == UIA_ButtonControlTypeId || type == UIA_MenuItemControlTypeId ||
            type == UIA_ListItemControlTypeId || type == UIA_TreeItemControlTypeId) t.editable = false;
    }
    // Desktop/shell surfaces have no input target even when their view owns focus.
    if (!t.root || t.root == GetDesktopWindow() || t.root == GetShellWindow()) t.editable = false;
    return t;
}
void restoreTarget() {
    if (!IsWindow(a.target.root)) return;
    SetForegroundWindow(a.target.root);
    DWORD thread = GetWindowThreadProcessId(a.target.root, nullptr), current = GetCurrentThreadId();
    if (GetForegroundWindow() == a.target.root && IsWindow(a.target.focus)) {
        bool attached = thread != current && AttachThreadInput(current, thread, TRUE);
        if (thread == current || attached) SetFocus(a.target.focus);
        if (attached) AttachThreadInput(current, thread, FALSE);
    }
}
bool targetStillFocused() {
    if (!a.target.editable || !IsWindow(a.target.root) || GetForegroundWindow() != a.target.root) return false;
    GUITHREADINFO gi{sizeof(gi)};
    if (!GetGUIThreadInfo(GetWindowThreadProcessId(a.target.root, nullptr), &gi) || gi.hwndFocus != a.target.focus) return false;
    if (a.target.element && a.automation) {
        ComPtr<IUIAutomationElement> now; BOOL same = FALSE;
        if (SUCCEEDED(a.automation->GetFocusedElement(&now)) && now &&
            SUCCEEDED(a.automation->CompareElements(a.target.element.Get(), now.Get(), &same)) && !same) return false;
    }
    return true;
}
void closeSelection() {
    a.dragging = false;
    ShowWindow(a.overlay, SW_HIDE); if (GetCapture() == a.overlay) ReleaseCapture();
    restoreTarget();
}
Bytes stopAudio(bool keep) {
    Bytes result;
    if (!a.input) return result;
    waveInReset(a.input);
    DWORD n = std::min<DWORD>(a.audioHeader.dwBytesRecorded, 16000 * 2 * 60);
    if (keep && n >= 2) result.assign(a.audio.begin(), a.audio.begin() + (n & ~1u));
    waveInUnprepareHeader(a.input, &a.audioHeader, sizeof(a.audioHeader)); waveInClose(a.input);
    a.input = nullptr; a.audio.clear(); a.audioHeader = {};
    return result;
}
void idle() {
    a.state = State::Idle; a.active.reset(); a.pending.clear(); a.clipboardWritten = false;
    a.target = {}; a.screen = {};
}
void cancel() {
    if (!busy()) return;
    if (a.active) a.active->cancelled = true;
    if (a.state == State::Selecting) closeSelection();
    stopAudio(false); dropDesktop(); ++a.serial; idle(); tip(L"已取消", 900);
}
void failed(const std::wstring& message) {
    if (a.active) a.active->cancelled = true;
    idle(); tip(message, 4000);
}
std::wstring errorText(const char* error) {
    int n = MultiByteToWideChar(CP_UTF8, 0, error, -1, nullptr, 0);
    std::wstring w(n, 0); MultiByteToWideChar(CP_UTF8, 0, error, -1, w.data(), n);
    if (!w.empty()) w.pop_back(); return L"识别失败：" + w;
}
void submit(Image image, Bytes audio = {}) {
    a.active = std::make_shared<Job>(); a.active->id = ++a.serial;
    a.active->voice = !audio.empty();
    a.active->image = std::move(image); a.active->audio = std::move(audio);
    a.active->profile = a.settings.profile;
    auto provider = a.active->voice ? a.settings.profile.voice : a.settings.profile.ocr;
    if (provider == Provider::Xfyun) a.active->xf = a.settings.xf;
    else a.active->key = provider == Provider::DeepSeek ? a.settings.deepKey : a.settings.key;
    a.state = State::Recognizing; tip(L"正在识别…  Esc / 右键取消");
    { std::lock_guard<std::mutex> lock(a.mutex); a.queue.push_back(a.active); }
    a.cv.notify_one();
}
std::wstring currentCookie() {
    std::lock_guard<std::mutex> lock(a.mutex);
    return a.youdaoCookie;
}
bool updateCookie(std::wstring& cookie, const std::wstring* previous = nullptr) {
    std::lock_guard<std::mutex> lock(a.mutex);
    if (previous && *previous != a.youdaoCookie) return false;
    if (!saveCookie(cookie)) return false;
    a.youdaoCookie = std::move(cookie);
    return true;
}
void worker() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        std::shared_ptr<Job> job;
        {
            std::unique_lock<std::mutex> lock(a.mutex);
            a.cv.wait_for(lock, std::chrono::hours(2), [] { return a.quitting || !a.queue.empty(); });
            if (a.quitting) break;
            if (!a.queue.empty()) { job = a.queue.front(); a.queue.pop_front(); }
        }
        if (job && job->cancelled) continue;
        const auto previous = currentCookie();
        auto cookie = previous;
        auto result = std::make_unique<Result>(); result->job = job;
        try {
            if (job) {
                const auto& p = job->profile;
                auto provider = job->voice ? p.voice : p.ocr;
                const auto& data = job->voice ? job->audio : job->image.bytes;
                if (provider == Provider::Xfyun)
                    result->text = xfyun(job->xf, data, job->cancelled);
                else if (provider == Provider::DeepSeek)
                    result->text = deepseek(job->key, data, job->voice, job->cancelled);
                else if (provider == Provider::Bailian)
                    result->text = bailian(p, job->key, job->image, job->audio, job->cancelled);
                else result->text = recognize(data, job->voice, p.english, cookie, job->cancelled);
            } else if (a.keepAlive && !cookie.empty()) refreshCookie(cookie);
        } catch (const std::exception& e) { result->error = errorText(e.what()); }
        if (cookie != previous) updateCookie(cookie, &previous);
        if (!job) continue;
        job->audio.clear(); job->image = {};
        if (!job->cancelled && PostMessageW(a.host, DoneMessage, 0, (LPARAM)result.get())) result.release();
    }
    CoUninitialize();
}
bool readyFor(Provider provider) {
    if (busy() || a.editing) return false;
    const auto& p = a.settings.profile;
    const auto& xf = a.settings.xf;
    if (provider == Provider::Xfyun && (xf.appId.empty() || xf.key.empty() || xf.secret.empty())) {
        failed(L"请在设置中填写讯飞 APPID、API Key 和 API Secret"); return false;
    }
    if (provider == Provider::DeepSeek && a.settings.deepKey.empty()) {
        failed(L"请在设置中填写 DeepSeek API Key"); return false;
    }
    if (provider == Provider::Bailian && (p.model.empty() || p.workspace.empty() || a.settings.key.empty())) {
        failed(L"请在设置中填写百炼 Model ID、WorkspaceId 和 API Key"); return false;
    }
    if (provider == Provider::Youdao && currentCookie().empty()) { failed(L"请在设置中填写有道 Cookie"); return false; }
    return true;
}
bool capture(int x, int y, int width, int height) {
    HDC screen = GetDC(nullptr), memory = CreateCompatibleDC(screen);
    a.desktop = CreateCompatibleBitmap(screen, width, height);
    HGDIOBJ old = SelectObject(memory, a.desktop);
    BOOL ok = a.desktop && BitBlt(memory, 0, 0, width, height, screen, x, y, SRCCOPY | CAPTUREBLT);
    SelectObject(memory, old); DeleteDC(memory); ReleaseDC(nullptr, screen);
    if (!ok) { dropDesktop(); failed(L"截图失败"); return false; }
    return true;
}
void startCapture() {
    if (!readyFor(a.settings.profile.ocr)) return;
    a.target = rememberTarget(); ShowWindow(a.tip, SW_HIDE);
    a.x = GetSystemMetrics(SM_XVIRTUALSCREEN); a.y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    a.width = GetSystemMetrics(SM_CXVIRTUALSCREEN); a.height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (!capture(a.x, a.y, a.width, a.height)) return;
    a.state = State::Selecting; a.dragging = false;
    SetWindowPos(a.overlay, HWND_TOPMOST, a.x, a.y, a.width, a.height, SWP_SHOWWINDOW);
    SetForegroundWindow(a.overlay); SetFocus(a.overlay); InvalidateRect(a.overlay, nullptr, FALSE);
}
void startRecording() {
    const auto& p = a.settings.profile;
    if (!readyFor(p.voice)) return;
    a.target = rememberTarget();
    WAVEFORMATEX format{WAVE_FORMAT_PCM, 1, 16000, 32000, 2, 16, 0};
    if (waveInOpen(&a.input, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        a.input = nullptr; failed(L"无法打开麦克风（16kHz 单声道 PCM）"); return;
    }
    a.audio.resize(16000 * 2 * 60); a.audioHeader = {};
    a.audioHeader.lpData = (LPSTR)a.audio.data(); a.audioHeader.dwBufferLength = (DWORD)a.audio.size();
    if (waveInPrepareHeader(a.input, &a.audioHeader, sizeof(a.audioHeader)) != MMSYSERR_NOERROR ||
        waveInAddBuffer(a.input, &a.audioHeader, sizeof(a.audioHeader)) != MMSYSERR_NOERROR ||
        waveInStart(a.input) != MMSYSERR_NOERROR) {
        stopAudio(false); failed(L"麦克风录音失败"); return;
    }
    a.recordingStart = GetTickCount64(); a.state = State::Recording;
    if (p.voice == Provider::Bailian && p.screen) {
        ShowWindow(a.tip, SW_HIDE);
        POINT point{}; GetCursorPos(&point);
        MONITORINFO monitor{sizeof(MONITORINFO)};
        GetMonitorInfoW(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST), &monitor);
        RECT r = monitor.rcMonitor;
        int w = r.right-r.left, h = r.bottom-r.top;
        if (!capture(r.left, r.top, w, h)) { stopAudio(false); return; }
        try { a.screen = encodeImage(a.desktop, {0,0,w,h}, p.screen); }
        catch (const std::exception& e) { dropDesktop(); stopAudio(false); failed(errorText(e.what())); return; }
        dropDesktop();
    }
    tip(p.voice == Provider::Xfyun ? L"录音中 · 讯飞  |  空格结束  Esc / 右键取消" :
        p.voice == Provider::DeepSeek ? L"录音中 · DeepSeek  |  空格结束  Esc / 右键取消" :
        p.voice == Provider::Bailian ? L"录音中 · 百炼  |  空格结束  Esc / 右键取消" : p.english ? L"录音中 · 英文  |  空格结束  Esc / 右键取消" : L"录音中 · 中文  |  空格结束  Esc / 右键取消");
}
void finishRecording() {
    if (a.state != State::Recording) return;
    Bytes pcm = stopAudio(true);
    if (pcm.empty()) { failed(L"没有录到声音"); return; }
    submit(std::move(a.screen), a.settings.profile.voice == Provider::Xfyun ? std::move(pcm) : wav(pcm));
}
bool writeClipboard(const std::wstring& text) {
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
    if (!memory) return false;
    void* ptr = GlobalLock(memory);
    if (!ptr) { GlobalFree(memory); return false; }
    memcpy(ptr, text.c_str(), (text.size() + 1) * sizeof(wchar_t)); GlobalUnlock(memory);
    if (!OpenClipboard(a.host)) { GlobalFree(memory); return false; }
    bool ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
    CloseClipboard(); if (!ok) GlobalFree(memory);
    return ok;
}
void deliver() {
    if (a.state != State::Pasting || !a.active || a.active->cancelled) return;
    if (a.target.editable && targetStillFocused() && pasteKeysDown()) return;
    // Commit clipboard once; a failed write must never paste stale contents.
    if (!a.clipboardWritten) {
        if (!writeClipboard(a.pending)) { failed(L"剪贴板写入失败"); return; }
        a.clipboardWritten = true; a.clipboardSequence = GetClipboardSequenceNumber();
    }
    if (!a.target.editable || !targetStillFocused() || GetClipboardSequenceNumber() != a.clipboardSequence) {
        idle(); tip(L"已复制", 1600); return;
    }
    if (pasteKeysDown()) return;
    INPUT keys[4]{};
    keys[0].type = keys[1].type = keys[2].type = keys[3].type = INPUT_KEYBOARD;
    keys[0].ki.wVk = VK_CONTROL; keys[1].ki.wVk = 'V';
    keys[2].ki.wVk = 'V'; keys[2].ki.dwFlags = KEYEVENTF_KEYUP;
    keys[3].ki.wVk = VK_CONTROL; keys[3].ki.dwFlags = KEYEVENTF_KEYUP;
    UINT sent = SendInput(4, keys, sizeof(INPUT));
    idle(); tip(sent == 4 ? L"已复制并粘贴" : L"已复制，自动粘贴未完成", 1800);
}
LRESULT CALLBACK keyboardHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        const auto& key = *(KBDLLHOOKSTRUCT*)lp;
        if (!(key.flags & LLKHF_INJECTED)) {
            bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
            bool up = wp == WM_KEYUP || wp == WM_SYSKEYUP;
            if (key.vkCode == VK_ESCAPE) {
                if (down && busy()) { a.swallowEscape = true; if (a.active) a.active->cancelled = true; PostMessageW(a.host, CancelMessage, 0, 0); return 1; }
                if (up && a.swallowEscape) { a.swallowEscape = false; return 1; }
            }
            if (key.vkCode == VK_SPACE) {
                if (down && (a.state == State::Recording || a.swallowSpace)) {
                    if (!a.swallowSpace) PostMessageW(a.host, StopMessage, 0, 0);
                    a.swallowSpace = true; return 1;
                }
                if (up && a.swallowSpace) { a.swallowSpace = false; return 1; }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}
LRESULT CALLBACK mouseHook(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && !(((MSLLHOOKSTRUCT*)lp)->flags & LLMHF_INJECTED)) {
        if (wp == WM_RBUTTONDOWN && busy()) {
            a.swallowRight = true; if (a.active) a.active->cancelled = true;
            PostMessageW(a.host, CancelMessage, 0, 0); return 1;
        }
        if (wp == WM_RBUTTONUP && a.swallowRight) { a.swallowRight = false; return 1; }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}
RECT selection() { return {std::min(a.anchor.x, a.cursor.x), std::min(a.anchor.y, a.cursor.y), std::max(a.anchor.x, a.cursor.x), std::max(a.anchor.y, a.cursor.y)}; }
LRESULT CALLBACK overlayProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    switch (message) {
    case WM_ERASEBKGND: return 1;
    case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_CROSS)); return TRUE;
    case WM_LBUTTONDOWN:
        a.anchor = a.cursor = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; a.dragging = true; SetCapture(hwnd); return 0;
    case WM_MOUSEMOVE:
        if (a.dragging) { a.cursor = {std::clamp(GET_X_LPARAM(lp), 0, a.width), std::clamp(GET_Y_LPARAM(lp), 0, a.height)}; InvalidateRect(hwnd, nullptr, FALSE); } return 0;
    case WM_LBUTTONUP:
        if (a.dragging) {
            a.cursor = {std::clamp(GET_X_LPARAM(lp), 0, a.width), std::clamp(GET_Y_LPARAM(lp), 0, a.height)};
            RECT r = selection(); closeSelection();
            if (r.right <= r.left || r.bottom <= r.top) { dropDesktop(); idle(); return 0; }
            try { Image image = encodeImage(a.desktop, r); dropDesktop(); submit(std::move(image)); }
            catch (const std::exception& e) { dropDesktop(); failed(errorText(e.what())); }
        } return 0;
    case WM_CAPTURECHANGED: if (a.dragging && a.state == State::Selecting) cancel(); return 0;
    case WM_ACTIVATE: if (LOWORD(wp) == WA_INACTIVE && a.state == State::Selecting && a.dragging) cancel(); return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{}; HDC dc = BeginPaint(hwnd, &ps);
        if (a.desktop) {
            HDC source = CreateCompatibleDC(dc); auto old = SelectObject(source, a.desktop);
            HDC buffer = CreateCompatibleDC(dc); HBITMAP bitmap = CreateCompatibleBitmap(dc, a.width, a.height); auto oldBuffer = SelectObject(buffer, bitmap);
            BitBlt(buffer, 0, 0, a.width, a.height, source, 0, 0, SRCCOPY);
            HDC black = CreateCompatibleDC(dc); HBITMAP pixel = CreateCompatibleBitmap(dc, 1, 1); auto oldBlack = SelectObject(black, pixel); SetPixel(black, 0, 0, RGB(0, 0, 0));
            BLENDFUNCTION blend{AC_SRC_OVER, 0, 90, 0}; AlphaBlend(buffer, 0, 0, a.width, a.height, black, 0, 0, 1, 1, blend);
            SelectObject(black, oldBlack); DeleteObject(pixel); DeleteDC(black);
            if (a.dragging) {
                RECT r = selection(); BitBlt(buffer, r.left, r.top, r.right - r.left, r.bottom - r.top, source, r.left, r.top, SRCCOPY);
                HBRUSH brush = CreateSolidBrush(RGB(72, 180, 255)); FrameRect(buffer, &r, brush); DeleteObject(brush);
            }
            BitBlt(dc, 0, 0, a.width, a.height, buffer, 0, 0, SRCCOPY);
            SelectObject(buffer, oldBuffer); DeleteObject(bitmap); DeleteDC(buffer); SelectObject(source, old); DeleteDC(source);
        }
        EndPaint(hwnd, &ps); return 0;
    }
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}
LRESULT CALLBACK tipProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    switch (message) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{}; HDC dc = BeginPaint(hwnd, &ps); RECT r{}; GetClientRect(hwnd, &r);
        HBRUSH brush = CreateSolidBrush(RGB(30, 34, 42)); FillRect(dc, &r, brush); DeleteObject(brush);
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(245, 247, 250));
        HFONT font = CreateFontW(-MulDiv(14, GetDpiForWindow(hwnd), 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
        auto old = SelectObject(dc, font); r.left += 10; r.right -= 10;
        DrawTextW(dc, a.tipText.c_str(), -1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_END_ELLIPSIS);
        SelectObject(dc, old); DeleteObject(font); EndPaint(hwnd, &ps); return 0;
    }
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}
void applyProfile() {
    const auto& p = a.settings.profile;
    a.keepAlive = p.ocr == Provider::Youdao || p.voice == Provider::Youdao;
}
void menu() {
    if (a.editing || busy()) return;
    auto names = profileNames();
    auto& p = a.settings.profile;
    HMENU menu = CreatePopupMenu(), list = CreatePopupMenu();
    for (size_t i = 0; i < names.size(); ++i)
        AppendMenuW(list, MF_STRING | (names[i] == a.settings.name ? MF_CHECKED : 0), 100+i, names[i].c_str());
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)list, L"配置文件");
    AppendMenuW(menu, MF_STRING, 17, L"设置…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 10, L"截图识别  Ctrl+Shift+S");
    AppendMenuW(menu, MF_STRING, 11, L"语音识别  Ctrl+Shift+H");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (p.voice == Provider::Youdao) {
        AppendMenuW(menu, MF_STRING | (!p.english ? MF_CHECKED : 0), 12, L"语音：中文");
        AppendMenuW(menu, MF_STRING | (p.english ? MF_CHECKED : 0), 13, L"语音：English");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(menu, MF_STRING | (!a.settings.profile.trayClickVoice ? MF_CHECKED : 0), 15, L"左键点击托盘图标：截图识别");
    AppendMenuW(menu, MF_STRING | (a.settings.profile.trayClickVoice ? MF_CHECKED : 0), 16, L"左键点击托盘图标：语音识别");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 14, L"退出");
    POINT point{}; GetCursorPos(&point); SetForegroundWindow(a.host);
    UINT id = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y, 0, a.host, nullptr);
    DestroyMenu(menu); PostMessageW(a.host, WM_NULL, 0, 0);
    // Menu invocation has no original input target. Global hotkeys preserve it.
    if (id == 10) startCapture(); if (id == 11) startRecording();
    if (id == 12 || id == 13) { p.english = id == 13; saveProfile(a.settings); }
    if (id == 15 || id == 16) { p.trayClickVoice = id == 16; saveProfile(a.settings); }
    if (id == 14) DestroyWindow(a.host);
    if (id >= 100) { selectProfile(a.settings, names.at(id-100)); applyProfile(); }
    if (id == 17) {
        a.editing = true;
        a.settings.cookie = currentCookie();
        auto previous = a.settings.cookie;
        if (editSettings(a.host, a.settings)) {
            if (previous != a.settings.cookie) {
                std::lock_guard<std::mutex> lock(a.mutex);
                a.youdaoCookie = a.settings.cookie;
            }
            applyProfile();
        }
        a.editing = false;
    }
}
LRESULT CALLBACK hostProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    static UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (message == taskbarCreated) { Shell_NotifyIconW(NIM_ADD, &a.tray); return 0; }
    switch (message) {
    case WM_HOTKEY: if (wp == 1) startCapture(); if (wp == 2) startRecording(); return 0;
    case CancelMessage: cancel(); return 0;
    case StopMessage: finishRecording(); return 0;
    case TrayMessage:
        if (lp == WM_LBUTTONUP) {
            if (a.settings.profile.trayClickVoice) startRecording();
            else startCapture();
        } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            try { menu(); }
            catch (const std::exception&) { a.editing = false; tip(L"配置文件读写失败",4000); }
        }
        return 0;
    case DoneMessage: {
        std::unique_ptr<Result> result((Result*)lp);
        if (!a.active || result->job != a.active || result->job->cancelled || result->job->id != a.serial) return 0;
        if (!result->error.empty()) { failed(result->error); return 0; }
        a.pending = std::move(result->text); a.state = State::Pasting; a.clipboardWritten = false;
        tip(L"识别完成，等待粘贴…  Esc / 右键取消"); return 0;
    }
    case WM_TIMER:
        if (a.state == State::Recording && (GetTickCount64() - a.recordingStart >= 60000 || (a.audioHeader.dwFlags & WHDR_DONE))) finishRecording();
        if (a.state == State::Pasting) deliver();
        if (a.tipUntil && GetTickCount64() >= a.tipUntil) { ShowWindow(a.tip, SW_HIDE); a.tipUntil = 0; }
        return 0;
    case WM_DESTROY: cancel(); Shell_NotifyIconW(NIM_DELETE, &a.tray); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\ShotOcr.Win32.x64");
    if (!single || GetLastError() == ERROR_ALREADY_EXISTS) { if (single) CloseHandle(single); return 0; }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); a.instance = instance;
    CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&a.automation));
    try { a.settings = loadSettings(); }
    catch (const std::exception&) {
        MessageBoxW(nullptr,L"无法读取 ShotOcr 配置文件。",L"ShotOcr",MB_ICONERROR);
        return 1;
    }
    a.youdaoCookie = a.settings.cookie;
    applyProfile();
    WNDCLASSW wc{}; wc.hInstance = instance; wc.lpfnWndProc = hostProc; wc.lpszClassName = L"ShotOcr.Host";
    RegisterClassW(&wc); wc.lpfnWndProc = overlayProc; wc.lpszClassName = L"ShotOcr.Selection"; wc.hCursor = LoadCursorW(nullptr, IDC_CROSS); RegisterClassW(&wc);
    wc.lpfnWndProc = tipProc; wc.lpszClassName = L"ShotOcr.Tip"; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); RegisterClassW(&wc);
    a.host = CreateWindowW(L"ShotOcr.Host", L"ShotOcr", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    a.overlay = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"ShotOcr.Selection", L"ShotOcr", WS_POPUP, 0, 0, 0, 0, a.host, nullptr, instance, nullptr);
    a.tip = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"ShotOcr.Tip", L"ShotOcr", WS_POPUP, 0, 0, 0, 0, a.host, nullptr, instance, nullptr);
    a.tray.cbSize = sizeof(a.tray); a.tray.hWnd = a.host; a.tray.uID = 1;
    a.tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP; a.tray.uCallbackMessage = TrayMessage;
    a.tray.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wcscpy_s(a.tray.szTip, L"ShotOcr · Ctrl+Shift+S 截图 · Ctrl+Shift+H 语音");
    a.keyboard = SetWindowsHookExW(WH_KEYBOARD_LL, keyboardHook, instance, 0);
    a.mouse = SetWindowsHookExW(WH_MOUSE_LL, mouseHook, instance, 0);
    bool ready = a.host && a.overlay && a.tip && a.keyboard && a.mouse && Shell_NotifyIconW(NIM_ADD, &a.tray);
    bool shot = RegisterHotKey(a.host, 1, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, 'S');
    bool voice = RegisterHotKey(a.host, 2, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, 'H');
    if (!ready || !shot || !voice) {
        UnregisterHotKey(a.host, 1); UnregisterHotKey(a.host, 2);
        // Startup failures remain visible without a confirmation dialog.
        a.tray.uFlags |= NIF_INFO; wcscpy_s(a.tray.szInfoTitle, L"ShotOcr 无法启动");
        wcscpy_s(a.tray.szInfo, !shot || !voice ? L"Ctrl+Shift+S 或 Ctrl+Shift+H 已被占用。退出占用程序后重新启动。" : L"托盘、窗口或输入钩子初始化失败。");
        a.tray.dwInfoFlags = NIIF_ERROR; Shell_NotifyIconW(NIM_MODIFY, &a.tray);
        tip(a.tray.szInfo, 5000); SetTimer(a.host, 2, 5000, [](HWND h, UINT, UINT_PTR, DWORD) { DestroyWindow(h); });
    } else { a.worker = std::thread(worker); }
    SetTimer(a.host, 1, 15, nullptr);
    MSG msg{}; while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    if (a.keyboard) UnhookWindowsHookEx(a.keyboard); if (a.mouse) UnhookWindowsHookEx(a.mouse);
    UnregisterHotKey(a.host, 1); UnregisterHotKey(a.host, 2);
    { std::lock_guard<std::mutex> lock(a.mutex); a.quitting = true; for (auto& job : a.queue) job->cancelled = true; }
    a.cv.notify_all(); if (a.worker.joinable()) a.worker.join();
    while (PeekMessageW(&msg, nullptr, DoneMessage, DoneMessage, PM_REMOVE)) delete (Result*)msg.lParam;
    DestroyWindow(a.tip); DestroyWindow(a.overlay); dropDesktop(); a.automation.Reset();
    if (SUCCEEDED(com)) CoUninitialize(); CloseHandle(single); return 0;
}
