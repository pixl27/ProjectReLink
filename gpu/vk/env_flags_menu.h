#pragma once

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace env_flags_menu {

inline constexpr std::string_view bom = "\xef\xbb\xbf";

inline std::string_view assignment(std::string_view line, std::string_view key) {
    if (!line.empty()) line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
    if (!line.starts_with(key) || line.size() <= key.size() || line[key.size()] != '=') return {};
    return line.substr(key.size() + 1);
}

template <class F> void lines(std::string_view text, F visit) {
    if (text.starts_with(bom)) text.remove_prefix(bom.size());
    while (!text.empty()) {
        const auto length = std::min(text.find('\n'), text.size());
        const auto end = length + (length != text.size());
        visit(text.substr(0, end), text.substr(0, length));
        text.remove_prefix(end);
    }
}

inline std::string value(std::string_view text, std::string_view key) {
    std::string out;
    const std::string full_key = std::string(key) + "=";
    lines(text, [&](std::string_view, std::string_view line) {
        const auto first = line.find_first_not_of(" \t");
        if (first == line.npos || !line.substr(first).starts_with(full_key)) return;
        auto v = assignment(line, key);
        for (size_t i = 1; i < v.size(); ++i) {
            if (v[i] == '#' && (v[i - 1] == ' ' || v[i - 1] == '\t')) {
                v = v.substr(0, i);
                break;
            }
        }
        v = v.substr(0, v.find_last_not_of(" \t\r") + 1);
        out = v;
    });
    return out;
}

inline std::string rewrite(std::string_view text, std::string_view key, std::string_view chosen) {
    const std::string full_key = std::string(key) + "=";
    const std::string_view newline = text.find("\r\n") == text.npos ? "\n" : "\r\n";
    std::string out = text.starts_with(bom) ? std::string(bom) : "";
    lines(text, [&](std::string_view raw, std::string_view line) {
        const auto first = line.find_first_not_of(" \t");
        if (first == line.npos || !line.substr(first).starts_with(full_key)) out += raw;
    });
    if (!chosen.empty()) {
        if (!out.empty() && out != bom && out.back() != '\n') out += newline;
        out += full_key;
        out += chosen;
        out += newline;
    }
    return out;
}

inline bool read(const std::filesystem::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::error_code error;
        return !std::filesystem::exists(path, error) && !error;
    }
    // Read through the stream so that failures do not look like a complete file.
    char buffer[4096];
    while (in.read(buffer, sizeof buffer) || in.gcount()) {
        out.append(buffer, static_cast<size_t>(in.gcount()));
        if (out.size() > 1024 * 1024) return false;
    }
    return in.eof() && !in.bad();
}

inline bool save(const std::filesystem::path& path, std::string_view key, std::string_view chosen, unsigned process) {
    std::string before;
    if (!read(path, before)) return false;
    const auto updated = rewrite(before, key, chosen);
    if (updated == before) return true;
    auto temp = path;
    temp += ".red-tunic-" + std::to_string(process) + ".tmp";
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(updated.data(), static_cast<std::streamsize>(updated.size()));
    out.close();
    std::error_code error;
    std::string current;
    if (out && read(path, current) && current == before) {
        std::filesystem::rename(temp, path, error);
        if (!error) return true;
    }
    std::filesystem::remove(temp, error);
    return false;
}

}  // namespace env_flags_menu
