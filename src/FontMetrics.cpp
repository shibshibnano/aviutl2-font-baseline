// FontMetrics.mod2 - AviUtl ExEdit2 script module
// Returns DirectWrite font metrics to Lua so scripts can correct
// font-dependent vertical text offset automatically.
// SDK header module2.h: AviUtl ExEdit2 Plugin SDK (MIT, (c) 2025 Kenkun)
#include <windows.h>
#include <dwrite.h>
#include <string>
#include <map>
#include <mutex>
#include <cstring>
#include <cstdio>

#include "module2.h"

struct Metrics {
    bool found = false;
    double ascent = 0, descent = 0, lineGap = 0;
    double capHeight = 0, xHeight = 0, upem = 0;
    double glyphTop = 0, glyphBottom = 0; bool glyphFound = false;
    std::string matchedFamily;
};

static std::map<std::string, Metrics> g_cache;
static std::mutex g_mutex;
static IDWriteFactory* g_factory = nullptr;
static IDWriteFontCollection* g_collection = nullptr;
static std::string g_lastLogLine;

// Append to FontMetrics.log next to this .mod2.
// Win32 file IO only: no CRT fopen/fprintf (invalid-parameter fail-fast risk
// with ccs=UTF-8 narrow fprintf on some UCRT builds). Failures are silent.
static void appendLog(const std::string& line) {
    wchar_t path[1024]{};
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&appendLog), &self) || !self)
        return;
    DWORD n = GetModuleFileNameW(self, path, 1024);
    if (n == 0 || n >= 1024) return; // truncated path: skip logging
    std::wstring logPath(path, n);
    auto slash = logPath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    logPath = logPath.substr(0, slash + 1) + L"FontMetrics.log";
    SYSTEMTIME st{}; GetLocalTime(&st);
    char head[64]{};
    int hn = snprintf(head, sizeof(head), "[%04d-%02d-%02d %02d:%02d:%02d] ",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    if (hn <= 0) return;
    std::string out(head, (size_t)hn < sizeof(head) ? (size_t)hn : sizeof(head) - 1);
    out += line.substr(0, 4096);
    out += "\r\n";
    HANDLE h = CreateFileW(logPath.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, out.data(), (DWORD)out.size(), &written, nullptr);
    CloseHandle(h);
}

static std::wstring utf8ToWide(const char* s) {
    if (!s || !*s) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1 || n > 4096) return L"";
    std::wstring w(n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    return w;
}

static std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1 || n > 8192) return "";
    std::string s(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

static DWRITE_FONT_WEIGHT guessWeight(const std::wstring& name) {
    auto has = [&](const wchar_t* kw) { return name.find(kw) != std::wstring::npos; };
    if (has(L"ExtraBold") || has(L" EB") || has(L"Heavy") || has(L"Black")) return DWRITE_FONT_WEIGHT_EXTRA_BOLD;
    if (has(L"Bold") || has(L" B")) return DWRITE_FONT_WEIGHT_BOLD;
    if (has(L"SemiBold") || has(L"DemiBold")) return DWRITE_FONT_WEIGHT_SEMI_BOLD;
    if (has(L"Medium")) return DWRITE_FONT_WEIGHT_MEDIUM;
    if (has(L"Light")) return DWRITE_FONT_WEIGHT_LIGHT;
    if (has(L"Thin")) return DWRITE_FONT_WEIGHT_THIN;
    return DWRITE_FONT_WEIGHT_NORMAL;
}

static bool ensureFactory() {
    if (g_factory && g_collection) return true;
    if (!g_factory) {
        HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&g_factory));
        if (FAILED(hr) || !g_factory) return false;
    }
    if (!g_collection) {
        HRESULT hr = g_factory->GetSystemFontCollection(&g_collection, FALSE);
        if (FAILED(hr) || !g_collection) return false;
    }
    return true;
}

static bool tryFamily(const std::wstring& familyName, DWRITE_FONT_WEIGHT weight, Metrics& out) {
    UINT32 index = 0; BOOL exists = FALSE;
    if (FAILED(g_collection->FindFamilyName(familyName.c_str(), &index, &exists)) || !exists)
        return false;
    IDWriteFontFamily* family = nullptr;
    if (FAILED(g_collection->GetFontFamily(index, &family)) || !family) return false;
    IDWriteFont* font = nullptr;
    HRESULT hr = family->GetFirstMatchingFont(weight, DWRITE_FONT_STRETCH_NORMAL,
                                              DWRITE_FONT_STYLE_NORMAL, &font);
    family->Release();
    if (FAILED(hr) || !font) return false;
    IDWriteFontFace* face = nullptr;
    hr = font->CreateFontFace(&face);
    font->Release();
    if (FAILED(hr) || !face) return false;
    DWRITE_FONT_METRICS m{};
    face->GetMetrics(&m);
    // Glyph bbox for representative kana U+3042 (あ).
    // MS docs: verticalOriginY = topSideBearing + yMax (glyph top above baseline),
    // so glyphTop = verticalOriginY - topSideBearing.
    // bottomSideBearing = distance from black-box bottom to advanceHeight, and
    // advanceHeight - verticalOriginY is baseline-to-advance-end, so
    // glyphBottom (below baseline) = advanceHeight - verticalOriginY - bottomSideBearing.
    UINT32 cp = 0x3042; UINT16 glyphIndex = 0;
    if (m.designUnitsPerEm != 0 &&
        SUCCEEDED(face->GetGlyphIndices(&cp, 1, &glyphIndex)) && glyphIndex != 0) {
        DWRITE_GLYPH_METRICS gm{};
        if (SUCCEEDED(face->GetDesignGlyphMetrics(&glyphIndex, 1, &gm))) {
            double u = m.designUnitsPerEm;
            out.glyphTop = (gm.verticalOriginY - gm.topSideBearing) / u;
            out.glyphBottom = ((double)gm.advanceHeight - gm.verticalOriginY
                               - gm.bottomSideBearing) / u;
            out.glyphFound = true;
        }
    }
    face->Release();
    if (m.designUnitsPerEm == 0) return false;
    double upem = m.designUnitsPerEm;
    out.found = true;
    out.ascent = m.ascent / upem;
    out.descent = m.descent / upem;
    out.lineGap = m.lineGap / upem;
    out.capHeight = m.capHeight / upem;
    out.xHeight = m.xHeight / upem;
    out.upem = upem;
    return true;
}

static Metrics lookupLocked(const std::string& nameUtf8) {
    {
        auto it = g_cache.find(nameUtf8);
        if (it != g_cache.end()) return it->second;
    }
    Metrics result;
    if (ensureFactory()) {
        std::wstring name = utf8ToWide(nameUtf8.c_str());
        auto weight = guessWeight(name);
        // Try full name, then progressively strip trailing words
        // (style suffixes like "Pro EB", "Bold", etc.)
        std::wstring candidate = name;
        while (!candidate.empty()) {
            if (tryFamily(candidate, weight, result)) { result.matchedFamily = wideToUtf8(candidate); break; }
            auto pos = candidate.find_last_of(L" \t-");
            if (pos == std::wstring::npos || pos == 0) break;
            candidate = candidate.substr(0, pos);
            while (!candidate.empty() && (candidate.back() == L' ' || candidate.back() == L'-'))
                candidate.pop_back();
        }
    }
    g_cache[nameUtf8] = result;
    char buf[1024];
    double shift = result.found
        ? ((result.descent + result.lineGap - result.ascent)
           + (result.glyphFound ? (result.glyphTop - result.glyphBottom) : 0.88)) / 2.0
        : 0.0;
    snprintf(buf, sizeof(buf),
        "lookup font=\"%s\" found=%d matched=\"%s\" ascent=%.4f descent=%.4f lineGap=%.4f "
        "capHeight=%.4f glyphTop=%.4f glyphBottom=%.4f glyphFound=%d centerShift=%.4f",
        nameUtf8.c_str(), result.found ? 1 : 0, result.matchedFamily.c_str(),
        result.ascent, result.descent, result.lineGap, result.capHeight,
        result.glyphTop, result.glyphBottom, result.glyphFound ? 1 : 0, shift);
    appendLog(buf);
    return result;
}
static Metrics lookup(const std::string& nameUtf8) {
    if (nameUtf8.empty() || nameUtf8.size() > 1024) return Metrics{};
    std::lock_guard<std::mutex> lock(g_mutex);
    return lookupLocked(nameUtf8);
}

// getmetrics(fontname) -> table {found, ascent, descent, lineGap, capHeight, xHeight, upem}
// ascent etc. are ratios relative to em size (multiply by font size for px).
static const char* paramString(SCRIPT_MODULE_PARAM* param, int index) {
    if (!param || !param->get_param_num || !param->get_param_string) return nullptr;
    if (param->get_param_num() <= index) return nullptr;
    const char* s = param->get_param_string(index);
    if (!s || !*s) return nullptr;
    return s;
}
static void getmetrics(SCRIPT_MODULE_PARAM* param) {
    if (!param || !param->push_result_table_double) return;
    const char* name = paramString(param, 0);
    Metrics m = name ? lookup(name) : Metrics{};
    static LPCSTR keys[] = {"found", "ascent", "descent", "lineGap", "capHeight", "xHeight", "upem",
                            "glyphTop", "glyphBottom", "glyphFound"};
    double values[] = {m.found ? 1.0 : 0.0, m.ascent, m.descent, m.lineGap,
                       m.capHeight, m.xHeight, m.upem,
                       m.glyphTop, m.glyphBottom, m.glyphFound ? 1.0 : 0.0};
    param->push_result_table_double(keys, values, 10);
}

// offset(fontname, ref_ascent_ratio) -> ratio, found
// ratio = ref_ascent - font_ascent (positive = move text down by ratio*size)
static void offset(SCRIPT_MODULE_PARAM* param) {
    if (!param || !param->push_result_double || !param->push_result_int) return;
    const char* name = paramString(param, 0);
    double ref = (param->get_param_num && param->get_param_num() >= 2 && param->get_param_double)
                     ? param->get_param_double(1) : 0.88;
    Metrics m = name ? lookup(name) : Metrics{};
    param->push_result_double(m.found ? (ref - m.ascent) : 0.0);
    param->push_result_int(m.found ? 1 : 0);
}

// log(text): append script-side marker to FontMetrics.log (deduped, not per-frame spam)
static void logfn(SCRIPT_MODULE_PARAM* param) {
    if (!param || !param->push_result_int) return;
    const char* text = paramString(param, 0);
    if (text) {
        std::string line(text, strnlen(text, 2048));
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_lastLogLine != line) { g_lastLogLine = line; appendLog("script: " + line); }
    }
    param->push_result_int(1);
}

static SCRIPT_MODULE_FUNCTION functions[] = {
    {L"getmetrics", getmetrics},
    {L"offset", offset},
    {L"log", logfn},
    {nullptr}
};

static SCRIPT_MODULE_TABLE script_module_table = {
    L"FontMetrics version 1.1 by m4ya",
    functions
};

EXTERN_C __declspec(dllexport) SCRIPT_MODULE_TABLE* GetScriptModuleTable(void) {
    return &script_module_table;
}

EXTERN_C __declspec(dllexport) bool InitializePlugin(DWORD /*version*/) {
    return true;
}

EXTERN_C __declspec(dllexport) void UninitializePlugin() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cache.clear();
    if (g_collection) { g_collection->Release(); g_collection = nullptr; }
    if (g_factory) { g_factory->Release(); g_factory = nullptr; }
}
