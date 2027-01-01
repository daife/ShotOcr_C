#pragma once
#include "service.h"

struct Settings {
    std::wstring name, key, cookie, deepKey;
    XfyunKeys xf;
    Profile profile;
};
Settings loadSettings();
std::vector<std::wstring> profileNames();
void selectProfile(Settings& settings, const std::wstring& name);
void saveProfile(const Settings& settings);
bool saveCookie(std::wstring& cookie);
bool editSettings(HWND owner, Settings& settings);
