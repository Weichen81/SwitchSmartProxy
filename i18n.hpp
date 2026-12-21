#pragma once

#include <atomic>
#include <string>
#include <winsock2.h>
#include <windows.h>

namespace ssp {

enum class Lang : int {
    Zh = 0,
    En = 1
};

class I18n {
public:
    static Lang detect_system_lang() {
        LANGID id = GetUserDefaultUILanguage();
        WORD primary = PRIMARYLANGID(id);
        return (primary == LANG_CHINESE) ? Lang::Zh : Lang::En;
    }

    static Lang current() {
        return static_cast<Lang>(lang_.load(std::memory_order_relaxed));
    }

    static bool is_en() {
        return current() == Lang::En;
    }

    static void set(Lang l) {
        lang_.store(static_cast<int>(l), std::memory_order_relaxed);
    }

    static void apply_config_pref(const std::string& pref) {
        if (pref == "en" || pref == "EN") set(Lang::En);
        else if (pref == "zh" || pref == "ZH") set(Lang::Zh);
        else set(detect_system_lang());
    }

    static const wchar_t* w(const wchar_t* zh, const wchar_t* en) {
        return is_en() ? en : zh;
    }

    static const char* s(const char* zh, const char* en) {
        return is_en() ? en : zh;
    }

private:
    static inline std::atomic<int> lang_{static_cast<int>(Lang::Zh)};
};

inline const wchar_t* TRW(const wchar_t* zh, const wchar_t* en) { return I18n::w(zh, en); }
inline const char* TRS(const char* zh, const char* en) { return I18n::s(zh, en); }

} // namespace ssp
