// Shell UI translations.
//
// The shell ships its own small string table instead of depending on gettext:
// every user-facing string is looked up by its English source text, so a call
// site reads as `tr("Settings")` and an untranslated string simply falls back
// to English rather than showing a key. The choice lives in
// ~/.config/win11wm/language (a two-letter code) and is re-read whenever the
// shell reloads its settings, so the Settings app can change it live.
#pragma once

#include <string>
#include <vector>

namespace wm {
namespace i18n {

enum class Lang : int {
    English = 0,
    Spanish,
    French,
    German,
    Portuguese,
    Russian,
    Chinese,
};

struct Language {
    Lang lang;
    const char* code;    // "en", "es", ...
    const char* name;    // the language's own name: "Español", "Русский", ...
    const char* locale;  // locale for children: "zh_CN.UTF-8"
};

// Every language the table can render, English first. The bundled Roboto face
// covers Latin and Cyrillic; Chinese is drawn through the CJK fallback face that
// Text loads from fontconfig when one is installed.
const std::vector<Language>& languages();

Lang current();
void setCurrent(Lang lang);
const char* code(Lang lang);
const char* name(Lang lang);
// The locale name handed to child applications, e.g. "zh_CN.UTF-8".
const char* locale(Lang lang);
// Exports LANG/LC_MESSAGES/LANGUAGE for processes the shell launches, so apps
// such as Dolphin open in the same language as the shell, and clears LC_ALL
// (which would otherwise override the selection). Called by setCurrent().
void applyEnvironment(Lang lang);
// Parses "es", "es_ES.UTF-8" and similar. Unknown input is nether a language
// nor an error: it reads as English.
Lang fromCode(const std::string& code);

// The translation of `english`, or `english` itself when the table has no
// entry for the current language.
const char* tr(const char* english);
std::string tr(const std::string& english);

// printf-style variant, for strings whose word order differs per language
// ("No apps match “%s”"). Format specifiers carry over; argument types must
// match the English text.
std::string tf(const char* english, ...) __attribute__((format(printf, 1, 2)));

// Reads WIN11WM_LANG first (a per-launch override), then the saved choice,
// then the system locale from LC_ALL/LC_MESSAGES/LANG, then English.
Lang loadFromDisk();
// Writes the choice atomically. False when there is no config directory.
bool saveToDisk(Lang lang);

}  // namespace i18n
}  // namespace wm
