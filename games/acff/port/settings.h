#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace circuit {

// The catalog itself is launcher/settings.json, scripts/gen_assets.py turns it into these.
enum class SettingKind { Choice, Slider, Key };
struct SettingRow {
    const char *key, *label, *help;
    SettingKind kind;
    const char *fallback;
    std::vector<const char *> values, labels;
    int min, max, step;
};
struct SettingTab { const char *title; const std::vector<SettingRow> *rows; };
const std::vector<SettingTab> &setting_tabs();

void load_settings(const std::filesystem::path &path);
// The value from pc_settings.ini, or the catalog's default.
const std::string &setting(const std::string &key);
void set_setting(const std::string &key, const std::string &value);

}  // namespace circuit
