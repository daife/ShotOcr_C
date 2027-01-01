#include "settings.h"
#include <windowsx.h>
#include <wincrypt.h>
#include <commctrl.h>
#include <shlobj.h>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <map>

namespace fs = std::filesystem;
using std::wstring;
constexpr wchar_t SettingsKey[] = L"Software\\ShotOcr";
constexpr wchar_t CookieValue[] = L"OcrCookie";
constexpr wchar_t DeepKeyValue[] = L"DeepSeekApiKey";
constexpr wchar_t KeyValue[] = L"BailianApiKey";

std::wstring readSecret(const wchar_t* name) {
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, SettingsKey, name, RRF_RT_REG_BINARY, nullptr, nullptr, &size) != ERROR_SUCCESS || !size) return {};
    Bytes encrypted(size);
    if (RegGetValueW(HKEY_CURRENT_USER, SettingsKey, name, RRF_RT_REG_BINARY, nullptr, encrypted.data(), &size) != ERROR_SUCCESS) return {};
    DATA_BLOB input{size, encrypted.data()}, output{};
    if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)) return {};
    std::wstring cookie;
    if (output.cbData % sizeof(wchar_t) == 0)
        cookie.assign(reinterpret_cast<const wchar_t*>(output.pbData), output.cbData / sizeof(wchar_t));
    LocalFree(output.pbData);
    return cookie;
}
bool saveSecret(const wchar_t* name, std::wstring& cookie) {
    HKEY key{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, SettingsKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    LONG status = ERROR_INVALID_DATA;
    if (cookie.empty()) {
        status = RegDeleteValueW(key, name);
        if (status == ERROR_FILE_NOT_FOUND) status = ERROR_SUCCESS;
    } else {
        DATA_BLOB input{static_cast<DWORD>(cookie.size() * sizeof(wchar_t)), reinterpret_cast<BYTE*>(cookie.data())}, output{};
        if (CryptProtectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)) {
            status = RegSetValueExW(key, name, 0, REG_BINARY, output.pbData, output.cbData);
            LocalFree(output.pbData);
        }
    }
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

bool saveCookie(wstring& cookie) { return saveSecret(CookieValue, cookie); }

namespace {
fs::path folder;
fs::path file(const wstring& name) { return folder / (name + L".json"); }
void writeFile(const fs::path& path, const std::string& contents) {
    std::ofstream out;
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.open(path, std::ios::binary);
    out << contents;
    out.close();
}
Profile readProfile(const wstring& name) {
    std::ifstream in(file(name), std::ios::binary);
    return parseProfile(std::string(std::istreambuf_iterator<char>(in), {}));
}
void remember(const wstring& name) {
    writeFile(folder / "active.txt", fs::path(name).u8string());
}
}
std::vector<wstring> profileNames() {
    std::vector<wstring> names;
    for (const auto& entry : fs::directory_iterator(folder))
        if (entry.is_regular_file() && entry.path().extension() == L".json")
            names.push_back(entry.path().stem().wstring());
    std::sort(names.begin(), names.end());
    return names;
}
void saveProfile(const Settings& s) { writeFile(file(s.name), serialize(s.profile)); }
void selectProfile(Settings& s, const wstring& name) {
    auto profile = readProfile(name);
    remember(name);
    s.name = name;
    s.profile = std::move(profile);
}
Settings loadSettings() {
    wchar_t local[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local)))
        throw std::runtime_error("LocalAppData");
    folder = fs::path(local) / "ShotOcr" / "Profiles";
    fs::create_directories(folder);
    Settings s;
    s.cookie = readSecret(CookieValue);
    s.key = readSecret(KeyValue);
    s.deepKey = readSecret(DeepKeyValue);
    s.xf = {readSecret(L"XfyunAppId"), readSecret(L"XfyunApiKey"), readSecret(L"XfyunApiSecret")};
    auto names = profileNames();
    if (names.empty()) {
        s.name = L"默认";
        saveProfile(s);
        remember(s.name);
    } else {
        std::ifstream in(folder / "active.txt");
        std::string active; std::getline(in, active);
        auto name = fs::u8path(active).wstring();
        if (std::find(names.begin(), names.end(), name) == names.end()) name = names.front();
        selectProfile(s, name);
    }
    return s;
}

namespace {
wstring value(HWND h, int id) {
    wstring str(GetWindowTextLengthW(GetDlgItem(h, id)) + 1, 0);
    str.resize(GetDlgItemTextW(h, id, str.data(), (int)str.size()));
    return str;
}
void set(HWND h, int id, const wstring& text) { SetDlgItemTextW(h, id, text.c_str()); }
int indexOf(HWND h, int id) { return ComboBox_GetCurSel(GetDlgItem(h, id)); }
void choose(HWND h, int id, int index) { ComboBox_SetCurSel(GetDlgItem(h, id), index); }
void items(HWND h, int id, std::initializer_list<const wchar_t*> labels) {
    for (auto label : labels) ComboBox_AddString(GetDlgItem(h, id), label);
}

// Native cue banners don't support multiline edits.
LRESULT CALLBACK hint(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR text) {
    auto result = DefSubclassProc(h, msg, wp, lp);
    if (msg == WM_PAINT && !GetWindowTextLengthW(h) && GetFocus() != h) {
        HDC dc = GetDC(h);
        auto old = SelectObject(dc, (HFONT)SendMessageW(h, WM_GETFONT, 0, 0));
        RECT r{}; SendMessageW(h, EM_GETRECT, 0, (LPARAM)&r);
        SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT)); SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, (LPCWSTR)text, -1, &r, DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old); ReleaseDC(h, dc);
    }
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) InvalidateRect(h, nullptr, TRUE);
    return result;
}
void layout(HWND h) {
    auto image = Provider(indexOf(h,105)), audio = Provider(indexOf(h,106));
    bool ocr = image == Provider::Bailian, voice = audio == Provider::Bailian;
    bool xf = audio == Provider::Xfyun;
    bool visible[] = {image == Provider::Youdao || audio == Provider::Youdao, audio == Provider::Youdao,
                       ocr || voice, ocr || voice, ocr || voice,
                      ocr, ocr, voice, voice, voice, voice, image == Provider::DeepSeek || audio == Provider::DeepSeek, xf, xf, xf};
    int y = 51;
    auto place = [&](int id, int top, bool show) {
        HWND control = GetDlgItem(h, id);
        RECT r{}; GetWindowRect(control, &r);
        POINT pt{r.left, r.top}; ScreenToClient(h, &pt);
        RECT offset{0, 0, 0, top}; MapDialogRect(h, &offset);
        SetWindowPos(control, nullptr, pt.x, offset.bottom, 0, 0, SWP_NOZORDER | SWP_NOSIZE |
                     SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    };
    place(207, y+2, ocr); place(107, y, ocr);
    place(208, y+2, voice); place(108, y, voice);
    if (ocr || voice) y += 20;
    for (int id = 110; id <= 124; ++id) {
        bool show = visible[id-110];
        place(id+100, y+2, show); place(id, y, show);
        if (show) y += (id >= 115 && id <= 118) || id == 120 ? 40 : 20;
    }
    place(IDOK, y+2, true); place(IDCANCEL, y+2, true);
    RECT bounds{}, client{}, size{0,0,0,y+25};
    GetWindowRect(h, &bounds); GetClientRect(h, &client); MapDialogRect(h, &size);
    int height = size.bottom + bounds.bottom - bounds.top - client.bottom;
    MONITORINFO monitor{sizeof(MONITORINFO)};
    GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &monitor);
    int top = std::max(monitor.rcWork.top, std::min(bounds.top, monitor.rcWork.bottom-height));
    SetWindowPos(h, nullptr, bounds.left, top, bounds.right-bounds.left, height, SWP_NOZORDER);
}
constexpr int edges[] = {0,720,1080,1440,1920,-1};
struct Editor {
    Settings& settings;
    std::map<wstring,Profile> profiles;
    std::map<wstring,std::string> original;
    wstring name;
    void collect(HWND h) {
        auto& p = profiles.at(name);
        p.ocr = Provider(indexOf(h,105)); p.voice = Provider(indexOf(h,106));
        p.ocrEffort = value(h,107); p.voiceEffort = value(h,108);
        p.english = indexOf(h,111)==1;
        p.model = value(h,112); p.workspace = value(h,113);
        p.ocrSystem = value(h,115); p.ocrUser = value(h,116);
        p.voiceSystem = value(h,117); p.before = value(h,118); p.after = value(h,120);
        p.screen = edges[indexOf(h,119)];
    }
    void display(HWND h) {
        auto& p = profiles.at(name);
        HWND combo = GetDlgItem(h,100);
        ComboBox_ResetContent(combo);
        for (auto& entry : profiles) {
            int i = ComboBox_AddString(combo, entry.first.c_str());
            if (entry.first == name) choose(h,100,i);
        }
        EnableWindow(GetDlgItem(h,104), profiles.size()>1);
        choose(h,105,int(p.ocr)); choose(h,106,int(p.voice)); choose(h,111,p.english);
        ComboBox_SelectString(GetDlgItem(h,107), -1, p.ocrEffort.c_str());
        ComboBox_SelectString(GetDlgItem(h,108), -1, p.voiceEffort.c_str());
        set(h,112,p.model); set(h,113,p.workspace);
        set(h,115,p.ocrSystem); set(h,116,p.ocrUser);
        set(h,117,p.voiceSystem); set(h,118,p.before); set(h,120,p.after);
        auto edge = std::find(std::begin(edges), std::end(edges), p.screen);
        choose(h,119,edge == std::end(edges) ? 3 : int(edge-edges));
        layout(h);
    }
};

INT_PTR CALLBACK nameDialog(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITDIALOG) {
        SetWindowLongPtrW(h,DWLP_USER,lp);
        set(h,100,*reinterpret_cast<wstring*>(lp));
        return TRUE;
    }
    if (msg != WM_COMMAND) return FALSE;
    if (LOWORD(wp) == IDCANCEL) EndDialog(h,IDCANCEL);
    else if (LOWORD(wp) == IDOK) {
        auto name = value(h,100);
        if (name.empty() || name.find_first_of(L"\\/:*?\"<>|") != wstring::npos ||
            name.back() == '.' || name.back() == ' ') {
            MessageBoxW(h,L"请输入有效的文件名。",L"ShotOcr",MB_ICONWARNING);
            return TRUE;
        }
        *reinterpret_cast<wstring*>(GetWindowLongPtrW(h,DWLP_USER)) = name;
        EndDialog(h,IDOK);
    } else return FALSE;
    return TRUE;
}
INT_PTR CALLBACK dialog(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITDIALOG) SetWindowLongPtrW(h,DWLP_USER,lp);
    if (msg != WM_INITDIALOG && msg != WM_COMMAND) return FALSE;
    auto& e = *reinterpret_cast<Editor*>(GetWindowLongPtrW(h,DWLP_USER));
    auto& s = e.settings;
    if (msg == WM_INITDIALOG) {
        items(h,105,{L"有道",L"阿里百炼",L"DeepSeek"}); items(h,106,{L"有道",L"阿里百炼",L"DeepSeek",L"讯飞"});
        for (int id : {107,108}) items(h,id,{L"none",L"low",L"medium",L"xhigh"});
        items(h,111,{L"中文",L"English"});
        items(h,119,{L"不上传",L"720 px",L"1080 px",L"1440 px",L"1920 px",L"原图"});
        set(h,110,s.cookie); set(h,114,s.key); set(h,121,s.deepKey);
        set(h,122,s.xf.appId); set(h,123,s.xf.key); set(h,124,s.xf.secret);
        static const Profile defaults;
        auto cue = [&](int id, LPCWSTR str) { SetWindowSubclass(GetDlgItem(h,id),hint,1,(DWORD_PTR)str); };
        cue(115,defaults.ocrSystem.c_str()); cue(116,L"例如：保留表格结构和换行。");
        cue(117,defaults.voiceSystem.c_str());
        cue(118,L"业务场景：软件开发\r\n可能涉及词汇：Codex、GitHub、C++、ShotOcr");
        cue(120,L"请结合截图中的专业术语，纠正录音中的同音词。");
        e.display(h);
        return TRUE;
    }
    int id = LOWORD(wp);
    if (id == IDCANCEL) EndDialog(h,IDCANCEL);
    else if ((id == 105 || id == 106) && HIWORD(wp)==CBN_SELCHANGE) layout(h);
    else if (id == 100 && HIWORD(wp)==CBN_SELCHANGE) {
        e.collect(h); e.name = value(h,100); e.display(h);
    } else if (id >= 101 && id <= 103) {
        wstring name = id == 103 ? e.name : L"";
        if (DialogBoxParamW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(102),h,nameDialog,(LPARAM)&name)!=IDOK)
            return TRUE;
        for (auto& entry : e.profiles)
            if (!_wcsicmp(entry.first.c_str(),name.c_str())) {
                MessageBoxW(h,L"配置文件名称已存在。",L"ShotOcr",MB_ICONWARNING);
                return TRUE;
            }
        e.collect(h);
        e.profiles[name] = id == 101 ? Profile{} : e.profiles.at(e.name);
        if (id == 103) e.profiles.erase(e.name);
        e.name = name; e.display(h);
    } else if (id == 104) {
        e.profiles.erase(e.name); e.name = e.profiles.begin()->first; e.display(h);
    } else if (id == IDOK) {
        e.collect(h);
        auto cookie = value(h,110), key = value(h,114), deepKey = value(h,121);
        XfyunKeys xf{value(h,122), value(h,123), value(h,124)};
        try {
            if ((xf.appId != s.xf.appId && !saveSecret(L"XfyunAppId",xf.appId)) ||
                (xf.key != s.xf.key && !saveSecret(L"XfyunApiKey",xf.key)) ||
                (xf.secret != s.xf.secret && !saveSecret(L"XfyunApiSecret",xf.secret)) ||
                (deepKey != s.deepKey && !saveSecret(DeepKeyValue,deepKey)) ||
                (key != s.key && !saveSecret(KeyValue,key)) || (cookie != s.cookie && !saveCookie(cookie)))
                throw std::runtime_error("Credentials");
            for (auto& [name, profile] : e.profiles) {
                auto json = serialize(profile);
                auto old = e.original.find(name);
                if (old == e.original.end() || old->second != json) writeFile(file(name),json);
            }
            remember(e.name);
            for (auto& old : e.original) {
                bool retained = std::any_of(e.profiles.begin(), e.profiles.end(), [&](const auto& item) {
                    return !_wcsicmp(item.first.c_str(), old.first.c_str());
                });
                if (!retained) fs::remove(file(old.first));
            }
            s = {e.name,key,cookie,deepKey,xf,e.profiles.at(e.name)};
            EndDialog(h,IDOK);
        } catch (const std::exception&) {
            MessageBoxW(h,L"无法保存配置或凭据，请检查文件名和写入权限。",L"ShotOcr",MB_ICONERROR);
        }
    } else return FALSE;
    return TRUE;
}
}

bool editSettings(HWND owner, Settings& s) {
    Editor editor{s,{},{},s.name};
    for (auto& name : profileNames()) {
        auto profile = readProfile(name);
        editor.original.emplace(name,serialize(profile));
        editor.profiles.emplace(name,std::move(profile));
    }
    editor.profiles[s.name] = s.profile;
    return DialogBoxParamW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(101),owner,dialog,(LPARAM)&editor)==IDOK;
}
