#include "settings.h"

#include "settings_catalog.h"

#include <fstream>
#include <map>

namespace circuit {
namespace {

std::map<std::string, std::string> g_values;
std::filesystem::path g_path;

std::string trim(const std::string &s) {
    const auto a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// The key a line sets, or nothing for comments and blank lines.
std::string key_of(const std::string &line) {
    const auto equals = line.find('=');
    return equals == std::string::npos || line[0] == '#' || line[0] == ';' ? "" : trim(line.substr(0, equals));
}

std::vector<std::string> read_lines() {
    std::vector<std::string> lines;
    std::ifstream in(g_path);
    for (std::string line; std::getline(in, line);) lines.push_back(line);
    return lines;
}

}  // namespace

const std::vector<SettingTab> &setting_tabs() { return kSettingTabs; }

void load_settings(const std::filesystem::path &path) {
    g_path = path;
    for (const auto &tab : kSettingTabs)
        for (const auto &row : *tab.rows) g_values[row.key] = row.fallback;
    for (const auto &line : read_lines())
        if (const std::string key = key_of(line); !key.empty()) g_values[key] = trim(line.substr(line.find('=') + 1));
}

const std::string &setting(const std::string &key) { return g_values[key]; }

void set_setting(const std::string &key, const std::string &value) {
    g_values[key] = value;
    // Only this key's line changes, so comments and settings from other tools survive.
    auto lines = read_lines();
    bool found = false;
    for (auto &line : lines) if (key_of(line) == key) { line = key + " = " + value; found = true; }
    if (!found) lines.push_back(key + " = " + value);
    const std::filesystem::path temporary = g_path.string() + ".tmp";
    {
        std::ofstream out(temporary, std::ios::trunc);
        for (const auto &line : lines) out << line << '\n';
        if (!out.flush()) return;
    }
    std::error_code ec;
    std::filesystem::rename(temporary, g_path, ec);
}

}  // namespace circuit
