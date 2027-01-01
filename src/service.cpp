#include "service.h"
#include <winhttp.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <map>
#include <algorithm>
#include <stdexcept>
#include <cstring>
#include <cctype>

using Microsoft::WRL::ComPtr;
namespace {
void check(HRESULT hr) { if (FAILED(hr)) throw std::runtime_error("Windows image encoding failed"); }
std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    if (!n) throw std::runtime_error("Invalid UTF-8 response");
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), w.data(), n);
    return w;
}
// A complete JSON value parser keeps strings, escapes and nested response fields distinct.
struct Json {
    enum Kind { Null, String, Number, Bool, Array, Object } kind = Null;
    std::string text;
    std::vector<Json> array;
    std::map<std::string, Json> object;
    const Json& at(const char* key) const {
        static const Json empty;
        auto it = object.find(key); return it == object.end() ? empty : it->second;
    }
};
struct Parser {
    const std::string& s; size_t p = 0;
    [[noreturn]] void bad() { throw std::runtime_error("Invalid JSON response"); }
    void ws() { while (p < s.size() && std::isspace((unsigned char)s[p])) ++p; }
    bool take(char c) { ws(); if (p < s.size() && s[p] == c) { ++p; return true; } return false; }
    unsigned hex4() {
        unsigned v = 0;
        for (int i = 0; i < 4; ++i) {
            if (p == s.size()) bad();
            char c = s[p++]; v <<= 4;
            if (c >= '0' && c <= '9') v += c - '0';
            else if (c >= 'a' && c <= 'f') v += c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v += c - 'A' + 10;
            else bad();
        }
        return v;
    }
    void utf8(std::string& out, unsigned c) {
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xc0 | (c >> 6)); out += (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { out += (char)(0xe0 | (c >> 12)); out += (char)(0x80 | ((c >> 6) & 63)); out += (char)(0x80 | (c & 63)); }
        else { out += (char)(0xf0 | (c >> 18)); out += (char)(0x80 | ((c >> 12) & 63)); out += (char)(0x80 | ((c >> 6) & 63)); out += (char)(0x80 | (c & 63)); }
    }
    std::string string() {
        if (!take('"')) bad();
        std::string out;
        while (p < s.size()) {
            unsigned char c = s[p++];
            if (c == '"') return out;
            if (c < 0x20) bad();
            if (c != '\\') { out += (char)c; continue; }
            if (p == s.size()) bad();
            switch (s[p++]) {
            case '"': out += '"'; break; case '\\': out += '\\'; break; case '/': out += '/'; break;
            case 'b': out += '\b'; break; case 'f': out += '\f'; break; case 'n': out += '\n'; break;
            case 'r': out += '\r'; break; case 't': out += '\t'; break;
            case 'u': {
                unsigned u = hex4();
                if (u >= 0xd800 && u <= 0xdbff) {
                    if (p + 2 > s.size() || s[p++] != '\\' || s[p++] != 'u') bad();
                    unsigned lo = hex4(); if (lo < 0xdc00 || lo > 0xdfff) bad();
                    u = 0x10000 + ((u - 0xd800) << 10) + lo - 0xdc00;
                } else if (u >= 0xdc00 && u <= 0xdfff) bad();
                utf8(out, u); break;
            }
            default: bad();
            }
        }
        bad();
    }
    Json value(unsigned depth = 0) {
        if (depth > 64) bad(); ws(); if (p == s.size()) bad();
        Json j;
        if (s[p] == '"') { j.kind = Json::String; j.text = string(); }
        else if (take('{')) {
            j.kind = Json::Object;
            if (!take('}')) do { auto key = string(); if (!take(':')) bad(); j.object[key] = value(depth + 1); if (take('}')) return j; } while (take(',')); else return j;
            bad();
        } else if (take('[')) {
            j.kind = Json::Array;
            if (!take(']')) do { j.array.push_back(value(depth + 1)); if (take(']')) return j; } while (take(',')); else return j;
            bad();
        } else if (s.compare(p, 4, "null") == 0) { p += 4; }
        else if (s.compare(p, 4, "true") == 0) { p += 4; j.kind = Json::Bool; j.text = "true"; }
        else if (s.compare(p, 5, "false") == 0) { p += 5; j.kind = Json::Bool; j.text = "false"; }
        else {
            j.kind = Json::Number; size_t start = p;
            if (s[p] == '-') ++p;
            if (p == s.size()) bad();
            if (s[p] == '0') ++p;
            else { if (s[p] < '1' || s[p] > '9') bad(); while (p < s.size() && std::isdigit((unsigned char)s[p])) ++p; }
            if (p < s.size() && s[p] == '.') { ++p; size_t b = p; while (p < s.size() && std::isdigit((unsigned char)s[p])) ++p; if (p == b) bad(); }
            if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) { ++p; if (p < s.size() && (s[p] == '+' || s[p] == '-')) ++p; size_t b = p; while (p < s.size() && std::isdigit((unsigned char)s[p])) ++p; if (b == p) bad(); }
            j.text = s.substr(start, p - start);
        }
        return j;
    }
};
struct Internet {
    HINTERNET h;
    explicit Internet(HINTERNET value) : h(value) { if (!h) throw std::runtime_error("Network initialization failed"); }
    ~Internet() { WinHttpCloseHandle(h); }
    operator HINTERNET() const { return h; }
};
void network(BOOL ok) { if (!ok) throw std::runtime_error("Network request failed (" + std::to_string(GetLastError()) + ")"); }
void cancelled(const std::atomic_bool& c) { if (c.load()) throw std::runtime_error("Cancelled"); }
}

std::string base64(const Bytes& bytes) {
    DWORD n = 0;
    if (!CryptBinaryToStringA(bytes.data(), (DWORD)bytes.size(), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n)) throw std::runtime_error("Base64 failed");
    std::string s(n, 0);
    if (!CryptBinaryToStringA(bytes.data(), (DWORD)bytes.size(), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, s.data(), &n)) throw std::runtime_error("Base64 failed");
    s.resize(n); return s;
}
std::string urlEncode(const std::string& s) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}
Image encodeImage(HBITMAP bitmap, RECT r, int jpegEdge) {
    ComPtr<IWICImagingFactory> factory;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
    ComPtr<IWICBitmap> source;
    check(factory->CreateBitmapFromHBITMAP(bitmap, nullptr, WICBitmapIgnoreAlpha, &source));
    ComPtr<IWICBitmapClipper> clip;
    check(factory->CreateBitmapClipper(&clip));
    WICRect wr{r.left, r.top, r.right - r.left, r.bottom - r.top};
    check(clip->Initialize(source.Get(), &wr));
    ComPtr<IWICBitmapSource> pixels = clip;
    int edge = std::max(wr.Width, wr.Height);
    if (jpegEdge > 0 && edge > jpegEdge) {
        wr.Width = MulDiv(wr.Width, jpegEdge, edge);
        wr.Height = MulDiv(wr.Height, jpegEdge, edge);
        ComPtr<IWICBitmapScaler> scaler;
        check(factory->CreateBitmapScaler(&scaler));
        check(scaler->Initialize(clip.Get(), wr.Width, wr.Height, WICBitmapInterpolationModeFant));
        pixels = scaler;
    }
    ComPtr<IStream> stream;
    check(CreateStreamOnHGlobal(nullptr, TRUE, &stream));
    ComPtr<IWICBitmapEncoder> encoder;
    check(factory->CreateEncoder(jpegEdge ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &encoder));
    check(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache));
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> options;
    check(encoder->CreateNewFrame(&frame, &options));
    if (jpegEdge) {
        PROPBAG2 property{}; wchar_t name[] = L"ImageQuality"; property.pstrName = name;
        VARIANT quality{}; quality.vt = VT_R4; quality.fltVal = 0.85f;
        check(options->Write(1, &property, &quality));
    }
    check(frame->Initialize(options.Get()));
    check(frame->SetSize(wr.Width, wr.Height));
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    check(frame->SetPixelFormat(&format));
    check(frame->WriteSource(pixels.Get(), nullptr)); check(frame->Commit()); check(encoder->Commit());
    STATSTG stat{}; check(stream->Stat(&stat, STATFLAG_NONAME));
    HGLOBAL memory{}; check(GetHGlobalFromStream(stream.Get(), &memory));
    auto ptr = static_cast<const unsigned char*>(GlobalLock(memory));
    if (!ptr) throw std::runtime_error("Image memory failed");
    Bytes data(ptr, ptr + stat.cbSize.LowPart); GlobalUnlock(memory);
    return {std::move(data), wr.Width * wr.Height > 1280 * 32 * 32};
}
Bytes wav(const Bytes& pcm) {
    Bytes out;
    auto text = [&](const char* s) { out.insert(out.end(), s, s + 4); };
    auto le = [&](unsigned v, unsigned n) { while (n--) { out.push_back((unsigned char)v); v >>= 8; } };
    text("RIFF"); le(36 + (unsigned)pcm.size(), 4); text("WAVE"); text("fmt "); le(16, 4);
    le(1, 2); le(1, 2); le(16000, 4); le(32000, 4); le(2, 2); le(16, 2);
    text("data"); le((unsigned)pcm.size(), 4); out.insert(out.end(), pcm.begin(), pcm.end()); return out;
}
struct Unauthorized : std::runtime_error { Unauthorized() : std::runtime_error("请在托盘菜单中更新有道 Cookie") {} };
std::wstring parseRecognition(const std::string& json, bool voice) {
    Parser parser{json}; Json j = parser.value(); parser.ws();
    if (parser.p != json.size() || j.kind != Json::Object) throw std::runtime_error("Invalid recognition response");
    if (j.at("code").text == "401") throw Unauthorized();
    const auto& code = j.at("errorCode");
    if (code.kind != Json::Null && code.text != "0") throw std::runtime_error("Youdao error: " + code.text);
    std::string text;
    if (voice) {
        const auto& result = j.at("result");
        if (result.kind == Json::String) text = result.text;
        else if (result.kind == Json::Array) for (const auto& line : result.array) {
            if (line.kind != Json::String) throw std::runtime_error("Invalid ASR result");
            if (!text.empty()) text += "\r\n"; text += line.text;
        }
    } else {
        const auto& lines = j.at("lines");
        if (lines.kind == Json::Array) for (size_t i = 0; i < lines.array.size(); ++i) {
            const auto& words = lines.array[i].at("words");
            if (words.kind != Json::String) throw std::runtime_error("Invalid OCR line");
            if (i) text += "\r\n"; text += words.text;
        }
    }
    if (text.empty()) throw std::runtime_error("No text recognized");
    if (text.find('\0') != std::string::npos) throw std::runtime_error("Invalid text response");
    return wide(text);
}
namespace {
void mergeCookie(std::wstring& cookie, const std::wstring& header) {
    auto pair = header.substr(0, header.find(L';'));
    auto eq = pair.find(L'=');
    if (!eq || eq == std::wstring::npos) return;
    auto name = pair.substr(0, eq + 1);
    std::wstring merged;
    for (size_t pos = 0; pos < cookie.size();) {
        auto end = cookie.find(L';', pos);
        if (cookie.compare(pos, name.size(), name) != 0) {
            if (!merged.empty()) merged += L"; ";
            merged.append(cookie, pos, end - pos);
        }
        if (end == std::wstring::npos) break;
        pos = cookie.find_first_not_of(L" \t", end + 1);
    }
    if (pair != name && header.find(L"; Max-Age=0") == std::wstring::npos) {
        if (!merged.empty()) merged += L"; ";
        merged += pair;
    }
    cookie = std::move(merged);
}

std::string sendRequest(const wchar_t* path, std::wstring content, std::string& body,
                        std::wstring* cookie, const std::atomic_bool& stop, const wchar_t* host = L"ai.youdao.com") {
    cancelled(stop);
    if (cookie) {
        if (cookie->empty()) throw Unauthorized();
        content += L"Cookie: " + *cookie + L"\r\n";
    }
    Internet session(WinHttpOpen(L"ShotOcr/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
    if (body.empty()) network(WinHttpSetTimeouts(session, 3000, 3000, 3000, 3000));
    else network(WinHttpSetTimeouts(session, 10000, 10000, 15000, cookie ? 15000 : 60000));
    Internet connection(WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0));
    Internet request(WinHttpOpenRequest(connection, body.empty() ? L"GET" : L"POST", path, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE));
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    network(WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects)));
    cancelled(stop);
    network(WinHttpSendRequest(request, content.c_str(), (DWORD)-1, body.data(), (DWORD)body.size(), (DWORD)body.size(), 0));
    cancelled(stop); network(WinHttpReceiveResponse(request, nullptr)); cancelled(stop);
    DWORD status = 0, size = sizeof(status);
    network(WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr));
    if (cookie && status == 401) throw Unauthorized();
    if (status != 200) throw std::runtime_error("HTTP " + std::to_string(status));
    for (DWORD index = 0; cookie;) {
        wchar_t header[8192];
        size = sizeof(header);
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_SET_COOKIE, nullptr, header, &size, &index)) break;
        mergeCookie(*cookie, header);
    }
    if (body.empty()) return {};
    std::string response;
    for (;;) {
        cancelled(stop); char buffer[8192]; DWORD read = 0;
        network(WinHttpReadData(request, buffer, sizeof(buffer), &read));
        if (!read) break;
        if (response.size() + read > 2 * 1024 * 1024) throw std::runtime_error("Response too large");
        response.append(buffer, read);
    }
    cancelled(stop); return response;
}
}

void refreshCookie(std::wstring& cookie) {
    std::string empty;
    sendRequest(L"/new/product-ocr-print.s", L"", empty, &cookie, false);
}

std::wstring recognize(const Bytes& data, bool voice, bool english, std::wstring& cookie, const std::atomic_bool& stop) {
    cancelled(stop);
    std::string body;
    std::wstring path, content;
    if (voice) {
        const std::string boundary = "----ShotOcrWavBoundary";
        path = english ? L"/new/api/demo/asr?lang=en" : L"/new/api/demo/asr?lang=zh-CHS";
        content = L"Content-Type: multipart/form-data; boundary=----ShotOcrWavBoundary\r\n";
        content += L"Referer: https://ai.youdao.com/new/product-asr.s\r\n";
        body = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"audioData\"; filename=\"record.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
        body.append((const char*)data.data(), data.size()); body += "\r\n--" + boundary + "--\r\n";
    } else {
        path = L"/new/api/demo/ocrapi1";
        content = L"Content-Type: application/x-www-form-urlencoded; charset=UTF-8\r\n"
                  L"Referer: https://ai.youdao.com/new/product-ocr-print.s\r\n";
        body = "imgBase=" + urlEncode("data:image/png;base64," + base64(data)) + "&lang=&company=";
    }
    content += L"Accept: application/json\r\nOrigin: https://ai.youdao.com\r\n";
    auto attempt = [&] { return parseRecognition(sendRequest(path.c_str(), content, body, &cookie, stop), voice); };
    try { return attempt(); }
    catch (const Unauthorized&) {
        cancelled(stop);
        refreshCookie(cookie);
        return attempt();
    }
}

namespace {
std::string utf8(const std::wstring& value) {
    int n = WideCharToMultiByte(CP_UTF8, 0, value.data(), (int)value.size(), nullptr, 0, nullptr, nullptr);
    std::string bytes(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, value.data(), (int)value.size(), bytes.data(), n, nullptr, nullptr);
    return bytes;
}
std::string quoteJson(const std::wstring& value) {
    std::string out = "\"";
    for (unsigned char ch : utf8(value)) {
        if (ch < 32) {
            char escape[7]; sprintf_s(escape, "\\u%04x", ch); out += escape;
        } else {
            if (ch == '"' || ch == '\\') out += '\\';
            out += ch;
        }
    }
    return out + '"';
}
Json objectJson(const std::string& input) {
    Parser parser{input};
    auto value = parser.value(); parser.ws();
    if (parser.p != input.size() || value.kind != Json::Object) parser.bad();
    return value;
}
}

std::string serialize(const Profile& p) {
    auto name = [](Provider p) {
        if (p == Provider::Xfyun) return "xfyun";
        return p == Provider::DeepSeek ? "deepseek" : p == Provider::Bailian ? "bailian" : "youdao";
    };
    auto flag = [](bool b) { return b ? "true" : "false"; };
    return std::string("{\n") +
        "  \"ocrProvider\": \"" + name(p.ocr) + "\",\n" +
        "  \"voiceProvider\": \"" + name(p.voice) + "\",\n" +
        "  \"english\": " + flag(p.english) + ",\n" +
        "  \"trayClickVoice\": " + flag(p.trayClickVoice) + ",\n" +
        "  \"screen\": " + std::to_string(p.screen) + ",\n" +
        "  \"model\": " + quoteJson(p.model) + ",\n" +
        "  \"workspace\": " + quoteJson(p.workspace) + ",\n" +
        "  \"ocrEffort\": " + quoteJson(p.ocrEffort) + ",\n" +
        "  \"voiceEffort\": " + quoteJson(p.voiceEffort) + ",\n" +
        "  \"ocrSystem\": " + quoteJson(p.ocrSystem) + ",\n" +
        "  \"ocrUser\": " + quoteJson(p.ocrUser) + ",\n" +
        "  \"voiceSystem\": " + quoteJson(p.voiceSystem) + ",\n" +
        "  \"before\": " + quoteJson(p.before) + ",\n" +
        "  \"after\": " + quoteJson(p.after) + "\n}\n";
}
Profile parseProfile(const std::string& json) {
    auto j = objectJson(json);
    Profile p;
    auto provider = [&](const char* field, const char* legacy) {
        const auto& name = j.at(field).text;
        if (name == "deepseek") return Provider::DeepSeek;
        if (name == "bailian" || (name.empty() && j.at(legacy).text == "true")) return Provider::Bailian;
        return Provider::Youdao;
    };
    p.ocr = provider("ocrProvider", "ocrAli");
    p.voice = j.at("voiceProvider").text == "xfyun" ? Provider::Xfyun : provider("voiceProvider", "voiceAli");
    p.english = j.at("english").text == "true";
    p.trayClickVoice = j.at("trayClickVoice").text == "true";
    p.screen = std::stoi(j.at("screen").text);
    p.model = wide(j.at("model").text);
    p.workspace = wide(j.at("workspace").text);
    if (j.object.count("ocrEffort")) p.ocrEffort = wide(j.at("ocrEffort").text);
    if (j.object.count("voiceEffort")) p.voiceEffort = wide(j.at("voiceEffort").text);
    p.ocrSystem = wide(j.at("ocrSystem").text);
    p.ocrUser = wide(j.at("ocrUser").text);
    p.voiceSystem = wide(j.at("voiceSystem").text);
    p.before = wide(j.at("before").text);
    p.after = wide(j.at("after").text);
    return p;
}

std::wstring xfyun(const XfyunKeys& keys, const Bytes& pcm, const std::atomic_bool& stop) {
    cancelled(stop);
    const std::string host = "iat.cn-huabei-1.xf-yun.com";
    SYSTEMTIME now;
    GetSystemTime(&now);
    wchar_t time[WINHTTP_TIME_FORMAT_BUFSIZE];
    network(WinHttpTimeFromSystemTime(&now, time));
    auto date = utf8(time), secret = utf8(keys.secret);
    std::string source = "host: " + host + "\ndate: " + date + "\nGET /v1 HTTP/1.1";
    Bytes hash(32);
    if (BCryptHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, (PUCHAR)secret.data(), (ULONG)secret.size(),
                   (PUCHAR)source.data(), (ULONG)source.size(), hash.data(), (ULONG)hash.size()) < 0)
        throw std::runtime_error("Xfyun signature failed");
    auto auth = "api_key=" + quoteJson(keys.key) + ", algorithm=\"hmac-sha256\", headers=\"host date request-line\", signature=\"" + base64(hash) + "\"";
    auto path = wide("/v1?host=" + host + "&date=" + urlEncode(date) + "&authorization=" + urlEncode(base64(Bytes(auth.begin(), auth.end()))));

    Internet session(WinHttpOpen(L"ShotOcr/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
    network(WinHttpSetTimeouts(session, 10000, 10000, 15000, 15000));
    Internet connection(WinHttpConnect(session, wide(host).c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0));
    Internet request(WinHttpOpenRequest(connection, L"GET", path.c_str(), nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE));
    network(WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0));
    network(WinHttpSendRequest(request, nullptr, 0, nullptr, 0, 0, 0));
    network(WinHttpReceiveResponse(request, nullptr));
    Internet socket(WinHttpWebSocketCompleteUpgrade(request, 0));
    auto checkSocket = [](DWORD error) {
        if (error) throw std::runtime_error("Xfyun WebSocket error " + std::to_string(error));
    };
    auto header = "{\"header\":{\"app_id\":" + quoteJson(keys.appId) + ",\"status\":";
    for (size_t pos = 0; ; pos += 1024) {
        cancelled(stop);
        bool last = pos >= pcm.size();
        std::string status = last ? "2" : pos ? "1" : "0";
        std::string frame = header + status + "},";
        if (!pos) frame += R"("parameter":{"iat":{"domain":"spark_asr_v2","language":"zh_cn","accent":"mandarin","result":{"encoding":"utf8","compress":"raw","format":"json"}}},)";
        frame += R"("payload":{"audio":{"encoding":"raw","sample_rate":16000,"channels":1,"bit_depth":16,"seq":)" +
                 std::to_string(pos / 1024 + 1) + ",\"status\":" + status + ",\"audio\":\"";
        if (!last) frame += base64(Bytes(pcm.begin() + pos, pcm.begin() + std::min(pos + 1024, pcm.size())));
        frame += "\"}}}";
        checkSocket(WinHttpWebSocketSend(socket, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, frame.data(), (DWORD)frame.size()));
        if (last) break;
        Sleep(40);
    }

    std::string text, message;
    for (;;) {
        cancelled(stop);
        char buffer[8192];
        DWORD size;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
        checkSocket(WinHttpWebSocketReceive(socket, buffer, sizeof(buffer), &size, &type));
        if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) throw std::runtime_error("Xfyun connection closed");
        message.append(buffer, size);
        if (type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) continue;
        auto root = objectJson(message);
        message.clear();
        const auto& h = root.at("header");
        if (h.at("code").text != "0") throw std::runtime_error("Xfyun " + h.at("code").text + ": " + h.at("message").text);
        const auto& encoded = root.at("payload").at("result").at("text").text;
        if (!encoded.empty()) {
            DWORD n = (DWORD)encoded.size();
            std::string json(n, 0);
            if (!CryptStringToBinaryA(encoded.data(), n, CRYPT_STRING_BASE64, (BYTE*)json.data(), &n, nullptr, nullptr))
                throw std::runtime_error("Invalid Xfyun result");
            json.resize(n);
            auto result = objectJson(json);
            for (const auto& word : result.at("ws").array) {
                const auto& candidates = word.at("cw").array;
                if (!candidates.empty()) text += candidates.front().at("w").text;
            }
        }
        if (h.at("status").text == "2") break;
    }
    if (text.empty()) throw std::runtime_error("No text recognized");
    return wide(text);
}

std::wstring deepseek(const std::wstring& key, const Bytes& data, bool voice, const std::atomic_bool& stop) {
    const std::string part = "------ShotOcrBoundary\r\nContent-Disposition: form-data; name=\"";
    std::string body;
    if (!voice) body = part + "purpose\"\r\n\r\ntext_recognition\r\n";
    body += part + "file\"; filename=\"";
    body += voice ? "record.wav\"\r\nContent-Type: audio/wav\r\n\r\n"
                  : "shot.png\"\r\nContent-Type: image/png\r\n\r\n";
    body.append((const char*)data.data(), data.size());
    body += "\r\n------ShotOcrBoundary--\r\n";
    auto root = objectJson(sendRequest(voice ? L"/v1/tools/asr" : L"/v1/tools/ocr",
        L"Content-Type: multipart/form-data; boundary=----ShotOcrBoundary\r\nAuthorization: Bearer " +
        key + L"\r\n", body, nullptr, stop, L"api.deepseek.com"));
    std::string text;
    if (voice) text = root.at("text").text;
    else for (const auto& page : root.at("pages").array) {
        if (page.at("finish_reason").text == "length") throw std::runtime_error("DeepSeek OCR 结果被截断");
        if (!text.empty()) text += '\n';
        text += page.at("text").text;
    }
    if (!voice) {
        auto strip = [&](const std::string& start, const std::string& end) {
            size_t pos = 0;
            while ((pos = text.find(start, pos)) != std::string::npos) {
                auto last = text.find(end, pos + start.size());
                if (last == std::string::npos) break;
                text.erase(pos, last + end.size() - pos);
            }
        };
        strip("<｜ref｜>", "<｜/ref｜>");
        strip("<｜box｜>", "<｜/box｜>");
    }
    if (text.find_first_not_of(" \r\n\t") == std::string::npos) throw std::runtime_error("未识别到内容");
    return wide(text);
}

std::wstring bailian(const Profile& p, const std::wstring& key, const Image& image,
                     const Bytes& audio, const std::atomic_bool& stop) {
    bool voice = !audio.empty();
    const char* field = voice ? "transcript" : "text";
    std::wstring system = voice ? p.voiceSystem : p.ocrSystem;
    const std::wstring format = voice ? L"仅输出 JSON，格式为 {\"transcript\":\"转写结果\"}。"
                                      : L"仅输出 JSON，格式为 {\"text\":\"识别结果\"}。";
    if (system.find(format) == std::wstring::npos) {
        if (!system.empty()) system += L"\n";
        system += format;
    }
    std::string body = "{\"model\":" + quoteJson(p.model) +
        R"(,"reasoning_effort":)" + quoteJson(voice ? p.voiceEffort : p.ocrEffort) +
        R"(,"response_format":{"type":"json_object"},)";
    if (image.high) body += R"("vl_high_resolution_images":true,)";
    body += R"("messages":[{"role":"system","content":)" + quoteJson(system) +
            R"(},{"role":"user","content":[)";
    auto text = [&](const std::wstring& prompt) {
        if (!prompt.empty()) body += R"({"type":"text","text":)" + quoteJson(prompt) + "},";
    };
    text(voice ? p.before : p.ocrUser);
    if (!image.bytes.empty()) {
        body += R"({"type":"image_url","image_url":{"url":"data:image/)";
        body += voice ? "jpeg" : "png";
        body += ";base64," + base64(image.bytes) + "\"}},";
    }
    if (voice) {
        text(p.after);
        body += R"({"type":"input_audio","input_audio":{"format":"wav","data":"data:audio/wav;base64,)" +
                base64(audio) + "\"}},";
    }
    body.pop_back();
    body += "]}]}";
    auto host = p.workspace + L".cn-beijing.maas.aliyuncs.com";
    auto response = sendRequest(L"/compatible-mode/v1/chat/completions",
        L"Content-Type: application/json\r\nAuthorization: Bearer " + key + L"\r\n", body, nullptr, stop, host.c_str());
    auto root = objectJson(response);
    auto& choices = root.at("choices").array;
    if (choices.empty()) throw std::runtime_error("百炼未返回结果");
    auto result = objectJson(choices.front().at("message").at("content").text);
    if (result.at(field).kind != Json::String) throw std::runtime_error("百炼返回字段不匹配");
    if (result.at(field).text.empty()) throw std::runtime_error("未识别到内容");
    return wide(result.at(field).text);
}
