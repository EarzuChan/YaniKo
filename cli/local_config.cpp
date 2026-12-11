#include "local_config.hpp"

#include <cctype>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace fs = std::filesystem;

namespace yk::cli {

namespace {

std::string pathToUtf8Local(const fs::path& p) {
    auto u8 = p.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

fs::path utf8ToPathLocal(const std::string& s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string trimSpaces(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && s[start] == ' ') {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\r')) {
        --end;
    }
    return s.substr(start, end - start);
}

bool isYaml11BoolWord(const std::string& s) {
    std::string low;
    low.reserve(s.size());
    for (unsigned char c : s) {
        low.push_back(static_cast<char>(std::tolower(c)));
    }
    return low == "yes" || low == "no" || low == "on" || low == "off";
}

bool stripCommentAndValidate(const std::string& raw, uint32_t lineNo, const std::string& filePath, std::string& outClean, std::string& outError) {
    bool inSingle = false;
    bool inDouble = false;
    std::string clean;
    clean.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (c == '\r') {
            continue;
        }
        if (inDouble) {
            if (c == '\\' && i + 1 < raw.size()) {
                clean.push_back(c);
                clean.push_back(raw[++i]);
                continue;
            }
            if (c == '"') {
                inDouble = false;
            }
            clean.push_back(c);
            continue;
        }
        if (inSingle) {
            if (c == '\'' && i + 1 < raw.size() && raw[i + 1] == '\'') {
                clean.push_back(c);
                clean.push_back(raw[++i]);
                continue;
            }
            if (c == '\'') {
                inSingle = false;
            }
            clean.push_back(c);
            continue;
        }
        if (c == '\t') {
            outError = filePath + ":" + std::to_string(lineNo) + ": tabs are forbidden in yaniko.local.yaml; use spaces for indentation";
            return false;
        }
        if (c == '"') {
            inDouble = true;
            clean.push_back(c);
            continue;
        }
        if (c == '\'') {
            inSingle = true;
            clean.push_back(c);
            continue;
        }
        if (c == '#' && (i == 0 || raw[i - 1] == ' ')) {
            break;
        }
        clean.push_back(c);
    }
    if (inSingle || inDouble) {
        outError = filePath + ":" + std::to_string(lineNo) + ": unterminated string literal in yaniko.local.yaml";
        return false;
    }
    outClean = std::move(clean);
    return true;
}

size_t findKeyColon(const std::string& s) {
    bool inSingle = false;
    bool inDouble = false;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (inDouble) {
            if (c == '\\' && i + 1 < s.size()) {
                ++i;
            } else if (c == '"') {
                inDouble = false;
            }
            continue;
        }
        if (inSingle) {
            if (c == '\'' && i + 1 < s.size() && s[i + 1] == '\'') {
                ++i;
            } else if (c == '\'') {
                inSingle = false;
            }
            continue;
        }
        if (c == '"') {
            inDouble = true;
        } else if (c == '\'') {
            inSingle = true;
        } else if (c == ':' && (i + 1 == s.size() || s[i + 1] == ' ')) {
            return i;
        }
    }
    return std::string::npos;
}

bool parseScalarValue(const std::string& raw, uint32_t lineNo, const std::string& filePath, std::string& outStr, bool& outWasQuoted, std::string& outError) {
    std::string s = trimSpaces(raw);
    outWasQuoted = false;
    if (s.empty()) {
        outStr.clear();
        return true;
    }
    if (s.front() == '"') {
        if (s.size() < 2 || s.back() != '"') {
            outError = filePath + ":" + std::to_string(lineNo) + ": unterminated double-quoted string";
            return false;
        }
        outWasQuoted = true;
        std::string res;
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (s[i] == '\\' && i + 2 < s.size()) {
                char esc = s[++i];
                switch (esc) {
                case 'n':
                    res.push_back('\n');
                    break;
                case 'r':
                    res.push_back('\r');
                    break;
                case 't':
                    res.push_back('\t');
                    break;
                case '"':
                    res.push_back('"');
                    break;
                case '\\':
                    res.push_back('\\');
                    break;
                default:
                    outError = filePath + ":" + std::to_string(lineNo) + ": unsupported escape sequence in string";
                    return false;
                }
            } else {
                res.push_back(s[i]);
            }
        }
        outStr = std::move(res);
        return true;
    }
    if (s.front() == '\'') {
        if (s.size() < 2 || s.back() != '\'') {
            outError = filePath + ":" + std::to_string(lineNo) + ": unterminated single-quoted string";
            return false;
        }
        outWasQuoted = true;
        std::string res;
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (s[i] == '\'' && i + 2 < s.size() && s[i + 1] == '\'') {
                res.push_back('\'');
                ++i;
            } else {
                res.push_back(s[i]);
            }
        }
        outStr = std::move(res);
        return true;
    }
    if (s.front() == '&' || s.front() == '*') {
        outError = filePath + ":" + std::to_string(lineNo) + ": YAML anchors and aliases ('&'/'*') are forbidden in yaniko.local.yaml";
        return false;
    }
    if (s.front() == '!') {
        outError = filePath + ":" + std::to_string(lineNo) + ": YAML tags ('!'/'!!') are forbidden in yaniko.local.yaml";
        return false;
    }
    if (s.front() == '[' || s.front() == '{') {
        outError = filePath + ":" + std::to_string(lineNo) + ": expected string value, got inline collection";
        return false;
    }
    outStr = std::move(s);
    return true;
}

} // namespace

bool parseLocalConfigYaml(const std::string& yamlText, const fs::path& configPath, LocalConfig& outConfig, std::string& outError) {
    outConfig = LocalConfig{};
    outConfig.found = true;
    outConfig.configPath = configPath;
    std::string filePath = pathToUtf8Local(configPath);

    std::unordered_set<std::string> seenKeys;
    std::istringstream iss(yamlText);
    std::string rawLine;
    uint32_t lineNo = 0;

    while (std::getline(iss, rawLine)) {
        ++lineNo;
        if (lineNo == 1 && rawLine.size() >= 3 && static_cast<unsigned char>(rawLine[0]) == 0xEF && static_cast<unsigned char>(rawLine[1]) == 0xBB && static_cast<unsigned char>(rawLine[2]) == 0xBF) {
            rawLine.erase(0, 3);
        }
        std::string clean;
        if (!stripCommentAndValidate(rawLine, lineNo, filePath, clean, outError)) {
            return false;
        }
        int indent = 0;
        while (indent < static_cast<int>(clean.size()) && clean[static_cast<size_t>(indent)] == ' ') {
            ++indent;
        }
        std::string trimmed = trimSpaces(clean.substr(static_cast<size_t>(indent)));
        if (trimmed.empty()) {
            continue;
        }
        if (indent == 0 && (trimmed == "---" || trimmed == "...")) {
            outError = filePath + ":" + std::to_string(lineNo) + ": multi-document YAML markers ('---'/'...') are forbidden in yaniko.local.yaml";
            return false;
        }
        if (indent != 0) {
            outError = filePath + ":" + std::to_string(lineNo) + ": unexpected indentation in yaniko.local.yaml";
            return false;
        }
        size_t colon = findKeyColon(trimmed);
        if (colon == std::string::npos) {
            outError = filePath + ":" + std::to_string(lineNo) + ": expected 'key: value' mapping entry";
            return false;
        }
        std::string key = trimSpaces(trimmed.substr(0, colon));
        std::string val = trimSpaces(trimmed.substr(colon + 1));
        if (!seenKeys.insert(key).second) {
            outError = filePath + ":" + std::to_string(lineNo) + ": duplicate top-level key '" + key + "' in yaniko.local.yaml";
            return false;
        }
        if (key == "llvm_dir") {
            std::string strVal;
            bool quoted = false;
            if (!parseScalarValue(val, lineNo, filePath, strVal, quoted, outError)) {
                return false;
            }
            if (!quoted && (isYaml11BoolWord(strVal) || strVal == "true" || strVal == "false" || strVal == "null" || strVal == "~")) {
                outError = filePath + ":" + std::to_string(lineNo) + ": 'llvm_dir' must be a directory path string";
                return false;
            }
            if (strVal.empty()) {
                outError = filePath + ":" + std::to_string(lineNo) + ": 'llvm_dir' must not be empty";
                return false;
            }
            fs::path resolved = utf8ToPathLocal(strVal);
            if (resolved.is_relative() && configPath.has_parent_path()) {
                resolved = configPath.parent_path() / resolved;
            }
            std::error_code ec;
            fs::path norm = fs::weakly_canonical(resolved, ec);
            outConfig.llvmDir = ec ? resolved.lexically_normal() : norm;
            outConfig.hasLlvmDir = true;
            continue;
        }

        outError = filePath + ":" + std::to_string(lineNo) + ": unknown key '" + key + "' in yaniko.local.yaml";
        return false;
    }

    return true;
}

bool discoverLocalConfig(const fs::path& startDir, LocalConfig& outConfig, std::string& outError) {
    outConfig = LocalConfig{};
    std::error_code ec;
    fs::path cur = startDir.empty() ? fs::current_path(ec) : startDir;
    if (cur.is_relative()) {
        cur = fs::absolute(cur, ec);
    }
    if (!fs::is_directory(cur, ec) && cur.has_parent_path()) {
        cur = cur.parent_path();
    }
    cur = cur.lexically_normal();

    while (!cur.empty()) {
        fs::path candidate = cur / "yaniko.local.yaml";
        if (fs::exists(candidate, ec) && fs::is_regular_file(candidate, ec)) {
            std::ifstream ifs(candidate, std::ios::binary);
            if (!ifs) {
                outError = "failed to open local config file: " + pathToUtf8Local(candidate);
                return false;
            }
            std::ostringstream oss;
            oss << ifs.rdbuf();
            return parseLocalConfigYaml(oss.str(), candidate, outConfig, outError);
        }
        fs::path parent = cur.parent_path();
        if (parent == cur) {
            break;
        }
        cur = parent;
    }

    return true;
}

} // namespace yk::cli
