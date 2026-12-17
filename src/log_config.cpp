#include "log_config.h"

#include <windows.h>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace app {
namespace {

FILE*                      g_logFile = nullptr;
std::mutex                 g_logMx;
std::string                g_dllDir;
std::string                g_dllDirAnsi;
std::string                g_subPluginDir;
std::once_flag             g_dirOnce;
std::mutex                 g_langMx;
char                       g_langSlots[16][16] = { "zh" };
std::atomic<std::uint32_t> g_langSlotIdx{0U};
std::atomic<std::uint32_t> g_langId{kMhwRngLangZh};
std::atomic<LanguageChangedSinkFn> g_langChangedSink{nullptr};

extern "C" IMAGE_DOS_HEADER __ImageBase;

void EnsureDirsInitialized() {
    std::call_once(g_dirOnce, []() {
        std::wstring buf(32768U, L'\0');
        const DWORD n = ::GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), buf.data(),
                                             static_cast<DWORD>(buf.size()));
        if (n == 0 || n >= buf.size()) {
            g_dllDir = ".";
            g_dllDirAnsi = ".";
        } else {
            buf.resize(n);
            const std::size_t slash = buf.find_last_of(L"\\/");
            const std::wstring dir = (slash == std::wstring::npos) ? L"." : buf.substr(0, slash);
            g_dllDir = WideToUtf8(dir);
            if (g_dllDir.empty()) g_dllDir = ".";
            g_dllDirAnsi = WideToAnsiPath(dir);
            if (g_dllDirAnsi.empty()) g_dllDirAnsi = g_dllDir;
        }
        g_subPluginDir = g_dllDir + "\\mhw_rng";
    });
}

std::string Trim(const std::string& s) {
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return s;
}

bool ParseBool(const std::string& raw, bool defVal) {
    const std::string v = ToLowerAscii(Trim(raw));
    if (v == "1" || v == "true" || v == "on" || v == "yes")  return true;
    if (v == "0" || v == "false" || v == "off" || v == "no") return false;
    return defVal;
}

int ParseVk(const std::string& raw, int defVal) {
    const std::string v = Trim(raw);
    if (v.empty()) return defVal;
    const std::string low = ToLowerAscii(v);
    if (low == "none" || low == "off" || low == "0") return 0;
    if (v == "`" || v == "~" || low == "tilde" || low == "grave" || low == "backtick" ||
        low == "oem3" || low == "oem_3" || low == "vk_oem_3") {
        return VK_OEM_3;
    }
    if (v == "-" || low == "minus" || low == "oem_minus" || low == "vk_oem_minus") return VK_OEM_MINUS;
    if (v == "=" || v == "+" || low == "plus" || low == "oem_plus" || low == "vk_oem_plus") return VK_OEM_PLUS;
    if (v == "\\" || low == "backslash" || low == "oem_5" || low == "vk_oem_5") return VK_OEM_5;
    if (v == "/" || low == "slash" || low == "oem_2" || low == "vk_oem_2") return VK_OEM_2;
    if (v == ";" || low == "semicolon" || low == "oem_1" || low == "vk_oem_1") return VK_OEM_1;
    if (low == "insert" || low == "ins") return VK_INSERT;
    if (low == "home") return VK_HOME;
    if (low == "end") return VK_END;
    if (low == "prior" || low == "pgup" || low == "pageup") return VK_PRIOR;
    if (low == "next" || low == "pgdn" || low == "pagedown") return VK_NEXT;
    if (v.size() == 1) {
        const unsigned char c = static_cast<unsigned char>(v[0]);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return c;
        if (c >= 'a' && c <= 'z') return c - ('a' - 'A');
    }
    if (low.size() >= 2 && low[0] == 'f' && std::isdigit(static_cast<unsigned char>(low[1]))) {
        const int fn = std::atoi(low.c_str() + 1);
        if (fn >= 1 && fn <= 24) return VK_F1 + (fn - 1);
    }
    std::uint64_t num = 0;
    if (ParseU64Auto(v.c_str(), num) && num < 256ULL) {
        return static_cast<int>(num);
    }
    return defVal;
}

bool ParseRawSlotRuleValue(const std::string& rhsRaw, RawSlotRuleConfig& ioRule) {
    const std::string rhs = Trim(rhsRaw);
    const std::string low = ToLowerAscii(rhs);
    if (low == "bypass" || low == "vanilla" || low == "passthrough") {
        ioRule.mode = kMhwRngSlotBypass;
        return true;
    }
    if (low == "derived" || low == "master" || low == "default") {
        ioRule.mode = kMhwRngSlotMasterDerived;
        return true;
    }
    if (low.rfind("fixed:", 0) == 0 || low.rfind("const:", 0) == 0) {
        const std::string valStr = Trim(rhs.substr(rhs.find(':') + 1U));
        std::uint64_t v = 0;
        if (!ParseU64Auto(valStr.c_str(), v)) return false;
        ioRule.mode       = kMhwRngSlotFixedValue;
        ioRule.fixedValue = static_cast<std::uint32_t>(v);
        return true;
    }
    if (low.rfind("seed:", 0) == 0) {
        const std::string valStr = Trim(rhs.substr(5U));
        std::uint64_t s = 0;
        if (!ParseU64Auto(valStr.c_str(), s)) return false;
        ioRule.mode       = kMhwRngSlotCustomSeed;
        ioRule.customSeed = s;
        return true;
    }
    if (low.rfind("seq:", 0) == 0) {
        std::string rest = Trim(rhs.substr(4U));
        ioRule.mode      = kMhwRngSlotSequence;
        ioRule.endPolicy = kMhwRngSeqLoop;

        const std::size_t colon2 = rest.find(':');
        if (colon2 != std::string::npos) {
            const std::string pol = ToLowerAscii(Trim(rest.substr(0, colon2)));
            if (pol == "loop")      ioRule.endPolicy = kMhwRngSeqLoop;
            else if (pol == "hold") ioRule.endPolicy = kMhwRngSeqHoldLast;
            else if (pol == "prng" || pol == "derived") ioRule.endPolicy = kMhwRngSeqFallbackDerived;
            rest = Trim(rest.substr(colon2 + 1U));
        }

        ioRule.sequence.clear();
        std::size_t pos = 0;
        while (pos < rest.size()) {
            const std::size_t comma = rest.find(',', pos);
            const std::string tok = Trim(rest.substr(pos, comma == std::string::npos ? std::string::npos : (comma - pos)));
            if (!tok.empty()) {
                std::uint64_t elem = 0;
                if (!ParseU64Auto(tok.c_str(), elem)) return false;
                ioRule.sequence.push_back(static_cast<std::uint32_t>(elem));
            }
            if (comma == std::string::npos) break;
            pos = comma + 1U;
        }
        return !ioRule.sequence.empty();
    }
    return false;
}

} // namespace

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) return {};
    int length = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                       text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length > 0) {
        std::wstring result(static_cast<std::size_t>(length), L'\0');
        if (::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                  static_cast<int>(text.size()), result.data(), length) == length) {
            return result;
        }
    }
    length = ::MultiByteToWideChar(CP_ACP, 0U, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    if (::MultiByteToWideChar(CP_ACP, 0U, text.data(),
                              static_cast<int>(text.size()), result.data(), length) != length) {
        return {};
    }
    return result;
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int length = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                              text.data(), static_cast<int>(text.size()), nullptr, 0,
                                              nullptr, nullptr);
    if (length <= 0) return {};
    std::string result(static_cast<std::size_t>(length), '\0');
    if (::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                              static_cast<int>(text.size()), result.data(), length,
                              nullptr, nullptr) != length) {
        return {};
    }
    return result;
}

std::string WideToAnsiPath(const std::wstring& text) {
    if (text.empty()) return {};
    auto tryAcp = [](const std::wstring& w, bool& usedDefault) -> std::string {
        usedDefault = false;
        BOOL defFlag = FALSE;
        const int len = ::WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS,
                                              w.data(), static_cast<int>(w.size()), nullptr, 0,
                                              nullptr, &defFlag);
        if (len <= 0) {
            usedDefault = true;
            return {};
        }
        std::string out(static_cast<std::size_t>(len), '\0');
        defFlag = FALSE;
        if (::WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS,
                                  w.data(), static_cast<int>(w.size()), out.data(), len,
                                  nullptr, &defFlag) != len) {
            usedDefault = true;
            return {};
        }
        usedDefault = (defFlag != FALSE);
        return out;
    };

    bool usedDefault = false;
    std::string acp = tryAcp(text, usedDefault);
    if (!acp.empty() && !usedDefault) return acp;

    const DWORD shortLen = ::GetShortPathNameW(text.c_str(), nullptr, 0U);
    if (shortLen > 1U && shortLen <= 32768U) {
        std::wstring shortBuf(shortLen, L'\0');
        const DWORD written = ::GetShortPathNameW(text.c_str(), shortBuf.data(), shortLen);
        if (written > 0U && written < shortLen) {
            shortBuf.resize(written);
            bool shortDef = false;
            std::string shortAcp = tryAcp(shortBuf, shortDef);
            if (!shortAcp.empty() && !shortDef) return shortAcp;
        }
    }
    return WideToUtf8(text);
}

const std::string& DllDirectory() {
    EnsureDirsInitialized();
    return g_dllDir;
}

const std::string& DllDirectoryAnsi() {
    EnsureDirsInitialized();
    return g_dllDirAnsi;
}

const std::string& SubPluginDirectory() {
    EnsureDirsInitialized();
    return g_subPluginDir;
}

std::string IniPath() {
    return DllDirectory() + "\\mhw_rng.ini";
}

void InitLog() {
    std::lock_guard<std::mutex> lk(g_logMx);
    if (g_logFile) return;
    const std::wstring dir = Utf8ToWide(DllDirectory());
    std::wstring path = dir + L"\\mhw_rng.log";
    std::wstring prevPath = dir + L"\\mhw_rng.prev.log";
    ::MoveFileExW(path.c_str(), prevPath.c_str(), MOVEFILE_REPLACE_EXISTING);
    errno_t openRc = _wfopen_s(&g_logFile, path.c_str(), L"w");
    bool usingFallback = false;
    if (!g_logFile) {
        const DWORD envLength = ::GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0U);
        if (envLength > 1U && envLength <= 32768U) {
            std::wstring localAppData(envLength, L'\0');
            const DWORD written = ::GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData.data(), envLength);
            if (written > 0U && written < envLength) {
                localAppData.resize(written);
                const std::wstring fallbackDir = localAppData + L"\\mhw_rng";
                if (::CreateDirectoryW(fallbackDir.c_str(), nullptr) || ::GetLastError() == ERROR_ALREADY_EXISTS) {
                    path = fallbackDir + L"\\mhw_rng.log";
                    prevPath = fallbackDir + L"\\mhw_rng.prev.log";
                    ::MoveFileExW(path.c_str(), prevPath.c_str(), MOVEFILE_REPLACE_EXISTING);
                    openRc = _wfopen_s(&g_logFile, path.c_str(), L"w");
                    usingFallback = (g_logFile != nullptr);
                }
            }
        }
    }
    if (g_logFile) {
        SYSTEMTIME st{};
        ::GetLocalTime(&st);
        std::fprintf(g_logFile,
                     "=== MHW RNG Microkernel v3.7 (mhw_rng.dll) started %04d-%02d-%02d %02d:%02d:%02d ===\n",
                     st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        if (usingFallback) {
            const std::string pathUtf8 = WideToUtf8(path);
            std::fprintf(g_logFile, "[kernel] log: primary path unavailable; using '%s'\n", pathUtf8.c_str());
        }
        std::fflush(g_logFile);
    } else {
        char diag[512]{};
        const std::string pathUtf8 = WideToUtf8(path);
        std::snprintf(diag, sizeof(diag),
                      "[mhw_rng] failed to open log '%s' (_wfopen_s=%d, winerr=%lu)\n",
                      pathUtf8.c_str(), static_cast<int>(openRc),
                      static_cast<unsigned long>(::GetLastError()));
        ::OutputDebugStringA(diag);
    }
}

void CloseLog() {
    std::lock_guard<std::mutex> lk(g_logMx);
    if (g_logFile) {
        std::fclose(g_logFile);
        g_logFile = nullptr;
    }
}

void Log(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_logMx);
    if (!g_logFile) return;
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    std::fprintf(g_logFile, "[%02d:%02d:%02d.%03d] [kernel] ",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(g_logFile, fmt, ap);
    va_end(ap);
    std::fputc('\n', g_logFile);
    std::fflush(g_logFile);
}

void LogPlugin(const char* pluginTag, const char* msg) {
    std::lock_guard<std::mutex> lk(g_logMx);
    if (!g_logFile) return;
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    std::fprintf(g_logFile, "[%02d:%02d:%02d.%03d] [plugin:%s] %s\n",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                 pluginTag ? pluginTag : "?", msg ? msg : "");
    std::fflush(g_logFile);
}

bool ParseU64Auto(const char* str, std::uint64_t& outVal) noexcept {
    if (!str) return false;
    while (*str && std::isspace(static_cast<unsigned char>(*str))) ++str;
    if (*str == '\0' || *str == '-') return false;
    char* endPtr = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(str, &endPtr, 0);
    if (endPtr == str || errno == ERANGE) return false;
    while (*endPtr && std::isspace(static_cast<unsigned char>(*endPtr))) ++endPtr;
    if (*endPtr != '\0') return false;
    outVal = static_cast<std::uint64_t>(v);
    return true;
}

bool NormalizeLanguageTag(const char* raw, char outTag[16], MhwRngLangId& outId) noexcept {
    if (!raw || !outTag) return false;
    outTag[0] = '\0';
    outId = kMhwRngLangOther;

    while (*raw && std::isspace(static_cast<unsigned char>(*raw))) ++raw;
    if (*raw == '\0') return false;

    std::size_t n = 0U;
    char primary[12]{};
    while (raw[n] != '\0' && raw[n] != '-' && raw[n] != '_' &&
           !std::isspace(static_cast<unsigned char>(raw[n]))) {
        const unsigned char uc = static_cast<unsigned char>(raw[n]);
        if (!((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z'))) return false;
        if (n >= 8U) return false;
        primary[n] = (uc >= 'A' && uc <= 'Z') ? static_cast<char>(uc + ('a' - 'A')) : static_cast<char>(uc);
        ++n;
    }
    if (n < 2U) return false;
    primary[n] = '\0';

    const char* canonical = primary;
    MhwRngLangId cid = kMhwRngLangOther;
    if (std::strcmp(primary, "zh") == 0 || std::strcmp(primary, "cn") == 0 ||
        std::strcmp(primary, "chs") == 0 || std::strcmp(primary, "cht") == 0 ||
        std::strcmp(primary, "chinese") == 0) {
        canonical = "zh";
        cid = kMhwRngLangZh;
    } else if (std::strcmp(primary, "en") == 0 || std::strcmp(primary, "eng") == 0 ||
               std::strcmp(primary, "english") == 0) {
        canonical = "en";
        cid = kMhwRngLangEn;
    } else if (std::strcmp(primary, "ja") == 0 || std::strcmp(primary, "jp") == 0 ||
               std::strcmp(primary, "jpn") == 0 || std::strcmp(primary, "japanese") == 0) {
        canonical = "ja";
        cid = kMhwRngLangJa;
    } else if (std::strcmp(primary, "ko") == 0 || std::strcmp(primary, "kr") == 0 ||
               std::strcmp(primary, "kor") == 0 || std::strcmp(primary, "korean") == 0) {
        canonical = "ko";
        cid = kMhwRngLangKo;
    }

    std::size_t i = 0U;
    while (i + 1U < 16U && canonical[i] != '\0') {
        outTag[i] = canonical[i];
        ++i;
    }
    outTag[i] = '\0';
    outId = cid;
    return true;
}

void SetLanguageChangedSink(LanguageChangedSinkFn fn) noexcept {
    g_langChangedSink.store(fn, std::memory_order_release);
}

void SetLanguage(const char* lang) noexcept {
    char nextTag[16]{};
    MhwRngLangId nextId = kMhwRngLangOther;
    if (!NormalizeLanguageTag(lang, nextTag, nextId)) return;

    std::uint32_t prevId = kMhwRngLangZh;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(g_langMx);
        const std::uint32_t curIdx = g_langSlotIdx.load(std::memory_order_relaxed);
        const char* curTag = g_langSlots[curIdx];
        prevId = g_langId.load(std::memory_order_relaxed);
        if (std::strcmp(curTag, nextTag) != 0 || prevId != static_cast<std::uint32_t>(nextId)) {
            const std::uint32_t nextIdx = (curIdx + 1U) % 16U;
            std::memcpy(g_langSlots[nextIdx], nextTag, 16U);
            g_langId.store(static_cast<std::uint32_t>(nextId), std::memory_order_release);
            g_langSlotIdx.store(nextIdx, std::memory_order_release);
            changed = true;
        }
    }
    if (changed) {
        if (const auto sink = g_langChangedSink.load(std::memory_order_acquire)) {
            sink(prevId, static_cast<std::uint32_t>(nextId));
        }
    }
}

const char* GetLanguage() noexcept {
    const std::uint32_t idx = g_langSlotIdx.load(std::memory_order_acquire);
    return g_langSlots[idx % 16U];
}

std::uint32_t GetLanguageId() noexcept {
    return g_langId.load(std::memory_order_acquire);
}

bool IsEnglish() noexcept {
    return g_langId.load(std::memory_order_acquire) != static_cast<std::uint32_t>(kMhwRngLangZh);
}

Config LoadConfig() {
    Config cfg{};
    FILE* f = nullptr;
    const std::string path = IniPath();
    const std::wstring widePath = Utf8ToWide(path);
    const errno_t openRc = _wfopen_s(&f, widePath.c_str(), L"r");
    if (!f) {
        Log("config: failed to open %s (_wfopen_s=%d, winerr=%lu), using defaults (seed=0x%llX, takeover=%d)",
            path.c_str(),
            static_cast<int>(openRc),
            static_cast<unsigned long>(::GetLastError()),
            static_cast<unsigned long long>(cfg.masterSeed),
            cfg.takeoverOnBoot ? 1 : 0);
        return cfg;
    }

    std::string section;
    bool hasBootMode       = false;
    bool hasLegacyTakeover = false;
    char lineBuf[1024]{};
    while (std::fgets(lineBuf, sizeof(lineBuf), f)) {
        std::string line(lineBuf);
        if (line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (line[i] == ';') {
                line.resize(i);
                break;
            }
        }
        line = Trim(line);
        if (line.empty()) continue;

        if (line.front() == '[' && line.back() == ']') {
            section = ToLowerAscii(Trim(line.substr(1, line.size() - 2)));
            continue;
        }

        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key  = Trim(line.substr(0, eq));
        const std::string val  = Trim(line.substr(eq + 1U));
        const std::string klow = ToLowerAscii(key);

        if (section == "general") {
            if (klow == "enabled") {
                cfg.enabled = ParseBool(val, cfg.enabled);
            } else if (klow == "bootmode") {
                const std::string mlow = ToLowerAscii(val);
                if (mlow == "selective" || mlow == "sel" || mlow == "partial") {
                    cfg.bootMode = kMhwRngModeSelective;
                    hasBootMode  = true;
                } else if (mlow == "takeover" || mlow == "full" || mlow == "all" || mlow == "on" || mlow == "true" || mlow == "1") {
                    cfg.bootMode = kMhwRngModeTakeover;
                    hasBootMode  = true;
                } else if (mlow == "observe" || mlow == "obs" || mlow == "observeonly") {
                    cfg.bootMode = kMhwRngModeObserveOnly;
                    hasBootMode  = true;
                } else if (mlow == "off" || mlow == "none" || mlow == "false" || mlow == "0") {
                    cfg.bootMode = kMhwRngModeOff;
                    hasBootMode  = true;
                }
            } else if (klow == "takeoveronboot") {
                cfg.takeoverOnBoot = ParseBool(val, cfg.takeoverOnBoot);
                hasLegacyTakeover  = true;
            } else if (klow == "protectsaveseeds") {
                cfg.protectSaveSeeds = ParseBool(val, cfg.protectSaveSeeds);
            } else if (klow == "autoloadplugins") {
                cfg.autoLoadPlugins = ParseBool(val, cfg.autoLoadPlugins);
            } else if (klow == "consoleenabled") {
                cfg.consoleEnabled = ParseBool(val, cfg.consoleEnabled);
            } else if (klow == "showchatfeedback") {
                cfg.showChatFeedback = ParseBool(val, cfg.showChatFeedback);
            } else if (klow == "check") {
                cfg.checkEnabled = ParseBool(val, cfg.checkEnabled);
            } else if (klow == "selfcheck" || klow == "self_check") {
                cfg.selfCheckEnabled = ParseBool(val, cfg.selfCheckEnabled);
            } else if (klow == "chatprefix" && !val.empty()) {
                cfg.chatPrefix = val;
            } else if (klow == "language" || klow == "lang") {
                char normTag[16]{};
                MhwRngLangId normId = kMhwRngLangOther;
                if (NormalizeLanguageTag(val.c_str(), normTag, normId)) {
                    cfg.language = normTag;
                }
            } else if (klow == "autoexec") {
                cfg.autoExec = val;
            } else if (klow == "masterseed") {
                const std::string vlow = ToLowerAscii(val);
                if (vlow == "random" || vlow == "rand" || vlow == "auto") {
                    cfg.masterSeedRandom = true;
                    cfg.masterSeed       = MhwRng_GenerateRandomSeed();
                } else {
                    std::uint64_t s = 0;
                    if (ParseU64Auto(val.c_str(), s)) {
                        cfg.masterSeedRandom = false;
                        cfg.masterSeed       = s;
                    }
                }
            } else if (klow == "autoreseedonquest" || klow == "autoreseed") {
                cfg.autoReseedOnQuest = ParseBool(val, cfg.autoReseedOnQuest);
            }
        } else if (section == "hotkeys") {
            if (klow == "keytoggleconsole")       cfg.vkToggleConsole  = ParseVk(val, VK_OEM_3);
            else if (klow == "keytoggletakeover") cfg.vkToggleTakeover = ParseVk(val, 0);
            else if (klow == "keyresetepoch")     cfg.vkResetEpoch     = ParseVk(val, 0);
        } else if (section == "slotoverrides") {
            // Kernel [SlotOverrides] accepts numeric RVA/VA with optional `:condId`, e.g. `0x169BA15 = fixed:0` or `0x169BA15:1 = fixed:0`
            std::string addrPart = key;
            std::uint64_t cond = 0;
            const std::size_t colonPos = key.find(':');
            if (colonPos != std::string::npos) {
                addrPart = Trim(key.substr(0, colonPos));
                const std::string condPart = Trim(key.substr(colonPos + 1U));
                if (!ParseU64Auto(condPart.c_str(), cond)) continue;
            }
            std::uint64_t addr = 0;
            if (ParseU64Auto(addrPart.c_str(), addr)) {
                RawSlotRuleConfig rule{};
                rule.rawAddress = addr;
                rule.condId     = static_cast<std::uint32_t>(cond);
                if (ParseRawSlotRuleValue(val, rule)) {
                    cfg.rawSlotRules.push_back(std::move(rule));
                } else {
                    Log("config: invalid [SlotOverrides] rule '%s = %s'", key.c_str(), val.c_str());
                }
            } else {
                Log("config: skipped non-numeric [SlotOverrides] '%s' (domain names belong in plugins)", key.c_str());
            }
        }
    }

    std::fclose(f);
    if (!hasBootMode && hasLegacyTakeover) {
        cfg.bootMode = cfg.takeoverOnBoot ? kMhwRngModeSelective : kMhwRngModeOff;
    }
    Log("config: loaded %s (enabled=%d, bootMode=%u, protectSaveSeeds=%d, autoLoadPlugins=%d, lang=%s, autoExec='%s', masterSeed=0x%llX(random=%d), autoReseedOnQuest=%d, rawRules=%zu)",
        path.c_str(),
        cfg.enabled ? 1 : 0,
        static_cast<unsigned>(cfg.bootMode),
        cfg.protectSaveSeeds ? 1 : 0,
        cfg.autoLoadPlugins ? 1 : 0,
        cfg.language.c_str(),
        cfg.autoExec.c_str(),
        static_cast<unsigned long long>(cfg.masterSeed),
        cfg.masterSeedRandom ? 1 : 0,
        cfg.autoReseedOnQuest ? 1 : 0,
        cfg.rawSlotRules.size());
    return cfg;
}

} // namespace app

MHW_RNG_API const char* MhwRng_GetLanguage() {
    return app::GetLanguage();
}

MHW_RNG_API std::uint32_t MhwRng_GetLanguageId() {
    return app::GetLanguageId();
}

MHW_RNG_API void MhwRng_SetLanguage(const char* lang) {
    app::SetLanguage(lang);
}

MHW_RNG_API const char* MhwRng_SelectText(const MhwRngLocaleText* entries,
                                          std::size_t count,
                                          const char* fallbackText) {
    return MhwRng_SelectTextFallback(app::GetLanguage(), entries, count, fallbackText);
}
