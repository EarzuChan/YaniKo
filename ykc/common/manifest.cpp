#include "common/manifest.hpp"
#include "yklib_archive.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace yk {

namespace {

fs::path utf8Path(const std::string& s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string pathToUtf8(const fs::path& p) {
    auto u8 = p.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

struct YamlLine {
    uint32_t lineNo = 1;
    int indent = 0;
    std::string text;
};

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

// 剥离行尾注释（忽略单/双引号内的 #），同时拦截引号外非法锚点/标签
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
            outError = filePath + ":" + std::to_string(lineNo) + ": tabs are forbidden in yaniko.module.yaml; use spaces for indentation";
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
        outError = filePath + ":" + std::to_string(lineNo) + ": unterminated string literal in yaniko.module.yaml";
        return false;
    }
    outClean = clean;
    return true;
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
    // 非引号标量：拦截 YAML 锚点/别名、自定义标签
    if (s.front() == '&' || s.front() == '*') {
        outError = filePath + ":" + std::to_string(lineNo) + ": YAML anchors and aliases ('&'/'*') are forbidden in yaniko.module.yaml";
        return false;
    }
    if (s.front() == '!') {
        outError = filePath + ":" + std::to_string(lineNo) + ": YAML tags ('!'/'!!') are forbidden in yaniko.module.yaml";
        return false;
    }
    outStr = s;
    return true;
}

bool parseBoolField(const std::string& raw, uint32_t lineNo, const std::string& filePath, bool& outVal, std::string& outError) {
    std::string val;
    bool quoted = false;
    if (!parseScalarValue(raw, lineNo, filePath, val, quoted, outError)) {
        return false;
    }
    if (quoted) {
        outError = filePath + ":" + std::to_string(lineNo) + ": expected boolean true or false, got quoted string";
        return false;
    }
    if (val == "true") {
        outVal = true;
        return true;
    }
    if (val == "false") {
        outVal = false;
        return true;
    }
    if (isYaml11BoolWord(val)) {
        outError = filePath + ":" + std::to_string(lineNo) + ": YAML 1.1 boolean '" + val + "' is forbidden; use true or false";
        return false;
    }
    outError = filePath + ":" + std::to_string(lineNo) + ": invalid boolean value '" + val + "'";
    return false;
}

// 按引号感知查找顶层冒号（键值分隔符）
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

// 拆解内联序列 [a, b] 或内联映射 {k: v, ...} 的逗号分隔项
bool splitInlineItems(const std::string& inner, uint32_t lineNo, const std::string& filePath, std::vector<std::string>& outItems, std::string& outError) {
    outItems.clear();
    bool inSingle = false;
    bool inDouble = false;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < inner.size(); ++i) {
        char c = inner[i];
        if (inDouble) {
            if (c == '\\' && i + 1 < inner.size()) {
                ++i;
            } else if (c == '"') {
                inDouble = false;
            }
            continue;
        }
        if (inSingle) {
            if (c == '\'' && i + 1 < inner.size() && inner[i + 1] == '\'') {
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
        } else if (c == '[' || c == '{') {
            ++depth;
        } else if (c == ']' || c == '}') {
            --depth;
            if (depth < 0) {
                outError = filePath + ":" + std::to_string(lineNo) + ": unmatched closing bracket in inline collection";
                return false;
            }
        } else if (c == ',' && depth == 0) {
            std::string item = trimSpaces(inner.substr(start, i - start));
            if (!item.empty()) {
                outItems.push_back(std::move(item));
            }
            start = i + 1;
        }
    }
    if (depth != 0) {
        outError = filePath + ":" + std::to_string(lineNo) + ": unclosed bracket in inline collection";
        return false;
    }
    std::string tail = trimSpaces(inner.substr(start));
    if (!tail.empty()) {
        outItems.push_back(std::move(tail));
    }
    return true;
}

bool parseInlineDepMap(const std::string& depName, const std::string& rawMap, uint32_t lineNo, const std::string& filePath, DepSpec& outDep, std::string& outError) {
    if (rawMap.size() < 2 || rawMap.front() != '{' || rawMap.back() != '}') {
        outError = filePath + ":" + std::to_string(lineNo) + ": expected inline mapping '{ ... }' for dependency '" + depName + "'";
        return false;
    }
    std::vector<std::string> items;
    if (!splitInlineItems(rawMap.substr(1, rawMap.size() - 2), lineNo, filePath, items, outError)) {
        return false;
    }
    outDep.name = depName;
    outDep.line = lineNo;
    for (const auto& item : items) {
        size_t colon = findKeyColon(item);
        if (colon == std::string::npos) {
            outError = filePath + ":" + std::to_string(lineNo) + ": invalid key-value entry '" + item + "' in dependency '" + depName + "'";
            return false;
        }
        std::string k = trimSpaces(item.substr(0, colon));
        std::string v = trimSpaces(item.substr(colon + 1));
        if (k == "path") {
            bool quoted = false;
            if (!parseScalarValue(v, lineNo, filePath, outDep.path, quoted, outError)) {
                return false;
            }
        } else if (k == "api") {
            if (!parseBoolField(v, lineNo, filePath, outDep.isApi, outError)) {
                return false;
            }
        } else {
            outError = filePath + ":" + std::to_string(lineNo) + ": unknown dependency field '" + k + "'";
            return false;
        }
    }
    if (outDep.path.empty()) {
        outError = filePath + ":" + std::to_string(lineNo) + ": dependency '" + depName + "' missing required 'path' field";
        return false;
    }
    return true;
}

bool parseInlineStringList(const std::string& rawList, uint32_t lineNo, const std::string& filePath, std::vector<std::string>& outList, std::string& outError) {
    if (rawList.size() < 2 || rawList.front() != '[' || rawList.back() != ']') {
        outError = filePath + ":" + std::to_string(lineNo) + ": expected inline sequence '[ ... ]'";
        return false;
    }
    std::vector<std::string> items;
    if (!splitInlineItems(rawList.substr(1, rawList.size() - 2), lineNo, filePath, items, outError)) {
        return false;
    }
    for (const auto& item : items) {
        std::string s;
        bool quoted = false;
        if (!parseScalarValue(item, lineNo, filePath, s, quoted, outError)) {
            return false;
        }
        if (!quoted && isYaml11BoolWord(s)) {
            outError = filePath + ":" + std::to_string(lineNo) + ": YAML 1.1 boolean '" + s + "' is forbidden; quote it if a string was intended";
            return false;
        }
        outList.push_back(std::move(s));
    }
    return true;
}

} // namespace

bool isValidModuleName(const std::string& name) {
    if (name.empty()) {
        return false;
    }
    if (name[0] < 'a' || name[0] > 'z') {
        return false;
    }
    for (char c : name) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool parseManifestYaml(const std::string& yamlText, const std::string& filePath, ModuleManifest& out, std::string& outError, bool allowStdName) {
    out = ModuleManifest{};
    out.manifestPath = filePath;
    if (!filePath.empty()) {
        fs::path p = utf8Path(filePath);
        if (p.has_parent_path()) {
            out.manifestDir = pathToUtf8(p.parent_path());
        }
    }

    std::vector<YamlLine> lines;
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
            outError = filePath + ":" + std::to_string(lineNo) + ": multi-document YAML markers ('---'/'...') are forbidden in yaniko.module.yaml";
            return false;
        }
        lines.push_back(YamlLine{lineNo, indent, std::move(trimmed)});
    }

    std::unordered_set<std::string> seenTopKeys;
    std::unordered_set<std::string> seenDeps;

    size_t i = 0;
    while (i < lines.size()) {
        const auto& ln = lines[i];
        if (ln.indent != 0) {
            outError = filePath + ":" + std::to_string(ln.lineNo) + ": unexpected indentation at top level";
            return false;
        }
        size_t colon = findKeyColon(ln.text);
        if (colon == std::string::npos) {
            outError = filePath + ":" + std::to_string(ln.lineNo) + ": expected 'key: value' mapping entry";
            return false;
        }
        std::string key = trimSpaces(ln.text.substr(0, colon));
        std::string val = trimSpaces(ln.text.substr(colon + 1));
        if (!seenTopKeys.insert(key).second) {
            outError = filePath + ":" + std::to_string(ln.lineNo) + ": duplicate top-level key '" + key + "'";
            return false;
        }

        if (key == "name" || key == "version" || key == "src") {
            std::string strVal;
            bool quoted = false;
            if (!parseScalarValue(val, ln.lineNo, filePath, strVal, quoted, outError)) {
                return false;
            }
            if (!quoted && isYaml11BoolWord(strVal)) {
                outError = filePath + ":" + std::to_string(ln.lineNo) + ": YAML 1.1 boolean '" + strVal + "' is forbidden";
                return false;
            }
            if (key == "name") {
                out.name = strVal;
            } else if (key == "version") {
                out.version = strVal;
            } else {
                out.srcDir = strVal;
            }
            ++i;
            continue;
        }

        if (key == "external_dirs") {
            if (!val.empty()) {
                if (!parseInlineStringList(val, ln.lineNo, filePath, out.externalDirs, outError)) {
                    return false;
                }
                ++i;
                continue;
            }
            ++i;
            int listIndent = -1;
            while (i < lines.size() && lines[i].indent > 0) {
                const auto& sub = lines[i];
                if (listIndent < 0) {
                    listIndent = sub.indent;
                } else if (sub.indent != listIndent) {
                    outError = filePath + ":" + std::to_string(sub.lineNo) + ": inconsistent indentation in external_dirs";
                    return false;
                }
                if (sub.text.size() < 2 || sub.text[0] != '-' || sub.text[1] != ' ') {
                    outError = filePath + ":" + std::to_string(sub.lineNo) + ": expected '- <dir>' sequence item in external_dirs";
                    return false;
                }
                std::string dirVal;
                bool quoted = false;
                if (!parseScalarValue(sub.text.substr(2), sub.lineNo, filePath, dirVal, quoted, outError)) {
                    return false;
                }
                out.externalDirs.push_back(std::move(dirVal));
                ++i;
            }
            continue;
        }

        if (key == "dependencies") {
            if (!val.empty()) {
                if (val == "{}") {
                    ++i;
                    continue;
                }
                outError = filePath + ":" + std::to_string(ln.lineNo) + ": dependencies must be a block mapping (or '{}')";
                return false;
            }
            ++i;
            int depIndent = -1;
            while (i < lines.size() && lines[i].indent > 0) {
                const auto& sub = lines[i];
                if (depIndent < 0) {
                    depIndent = sub.indent;
                } else if (sub.indent != depIndent) {
                    outError = filePath + ":" + std::to_string(sub.lineNo) + ": inconsistent indentation in dependencies";
                    return false;
                }
                size_t subColon = findKeyColon(sub.text);
                if (subColon == std::string::npos) {
                    outError = filePath + ":" + std::to_string(sub.lineNo) + ": expected '<dep_name>: <path | { path: ..., api: true }>'";
                    return false;
                }
                std::string depName = trimSpaces(sub.text.substr(0, subColon));
                std::string depVal = trimSpaces(sub.text.substr(subColon + 1));
                if (!isValidModuleName(depName)) {
                    outError = filePath + ":" + std::to_string(sub.lineNo) + ": invalid dependency module name '" + depName + "'";
                    return false;
                }
                if (depName == "std") {
                    outError = filePath + ":" + std::to_string(sub.lineNo) + ": 'std' is implicitly imported and must not be listed in dependencies";
                    return false;
                }
                if (!seenDeps.insert(depName).second) {
                    outError = filePath + ":" + std::to_string(sub.lineNo) + ": duplicate dependency '" + depName + "'";
                    return false;
                }
                DepSpec spec;
                spec.name = depName;
                spec.line = sub.lineNo;
                if (!depVal.empty()) {
                    if (depVal.front() == '{') {
                        if (!parseInlineDepMap(depName, depVal, sub.lineNo, filePath, spec, outError)) {
                            return false;
                        }
                    } else {
                        bool quoted = false;
                        if (!parseScalarValue(depVal, sub.lineNo, filePath, spec.path, quoted, outError)) {
                            return false;
                        }
                        if (!quoted && isYaml11BoolWord(spec.path)) {
                            outError = filePath + ":" + std::to_string(sub.lineNo) + ": YAML 1.1 boolean '" + spec.path + "' is forbidden";
                            return false;
                        }
                    }
                    out.dependencies.push_back(std::move(spec));
                    ++i;
                    continue;
                }
                // 块式依赖映射
                ++i;
                int fieldIndent = -1;
                while (i < lines.size() && lines[i].indent > depIndent) {
                    const auto& fl = lines[i];
                    if (fieldIndent < 0) {
                        fieldIndent = fl.indent;
                    } else if (fl.indent != fieldIndent) {
                        outError = filePath + ":" + std::to_string(fl.lineNo) + ": inconsistent indentation in dependency '" + depName + "'";
                        return false;
                    }
                    size_t fColon = findKeyColon(fl.text);
                    if (fColon == std::string::npos) {
                        outError = filePath + ":" + std::to_string(fl.lineNo) + ": expected 'key: value' inside dependency '" + depName + "'";
                        return false;
                    }
                    std::string fk = trimSpaces(fl.text.substr(0, fColon));
                    std::string fv = trimSpaces(fl.text.substr(fColon + 1));
                    if (fk == "path") {
                        bool quoted = false;
                        if (!parseScalarValue(fv, fl.lineNo, filePath, spec.path, quoted, outError)) {
                            return false;
                        }
                    } else if (fk == "api") {
                        if (!parseBoolField(fv, fl.lineNo, filePath, spec.isApi, outError)) {
                            return false;
                        }
                    } else {
                        outError = filePath + ":" + std::to_string(fl.lineNo) + ": unknown dependency field '" + fk + "'";
                        return false;
                    }
                    ++i;
                }
                if (spec.path.empty()) {
                    outError = filePath + ":" + std::to_string(spec.line) + ": dependency '" + depName + "' missing required 'path' field";
                    return false;
                }
                out.dependencies.push_back(std::move(spec));
            }
            continue;
        }

        if (key == "targets") {
            std::vector<std::string> rawTargets;
            if (!val.empty()) {
                if (!parseInlineStringList(val, ln.lineNo, filePath, rawTargets, outError)) {
                    return false;
                }
                ++i;
            } else {
                ++i;
                int listIndent = -1;
                while (i < lines.size() && lines[i].indent > 0) {
                    const auto& sub = lines[i];
                    if (listIndent < 0) {
                        listIndent = sub.indent;
                    } else if (sub.indent != listIndent) {
                        outError = filePath + ":" + std::to_string(sub.lineNo) + ": inconsistent indentation in targets";
                        return false;
                    }
                    if (sub.text.size() < 2 || sub.text[0] != '-' || sub.text[1] != ' ') {
                        outError = filePath + ":" + std::to_string(sub.lineNo) + ": expected '- <arch>' sequence item in targets";
                        return false;
                    }
                    std::string archVal;
                    bool quoted = false;
                    if (!parseScalarValue(sub.text.substr(2), sub.lineNo, filePath, archVal, quoted, outError)) {
                        return false;
                    }
                    rawTargets.push_back(std::move(archVal));
                    ++i;
                }
            }
            if (rawTargets.empty()) {
                outError = filePath + ":" + std::to_string(ln.lineNo) + ": 'targets' list cannot be empty (expected 'x64' and/or 'arm64')";
                return false;
            }
            std::unordered_set<std::string> seenTargets;
            for (const auto& t : rawTargets) {
                if (t != "x64" && t != "arm64") {
                    outError = filePath + ":" + std::to_string(ln.lineNo) + ": unsupported target architecture '" + t + "' in 'targets' (expected 'x64' or 'arm64')";
                    return false;
                }
                if (!seenTargets.insert(t).second) {
                    outError = filePath + ":" + std::to_string(ln.lineNo) + ": duplicate target architecture '" + t + "' in 'targets'";
                    return false;
                }
                out.targets.push_back(t);
            }
            continue;
        }

        if (key == "plugins") {
            // 预留字段（M5），跳过其块内容
            ++i;
            while (i < lines.size() && lines[i].indent > 0) {
                ++i;
            }
            continue;
        }

        outError = filePath + ":" + std::to_string(ln.lineNo) + ": unknown top-level field '" + key + "' in yaniko.module.yaml";
        return false;
    }

    if (out.name.empty()) {
        outError = filePath + ": missing required field 'name'";
        return false;
    }
    if (!isValidModuleName(out.name)) {
        outError = filePath + ": invalid module name '" + out.name + "' (must match [a-z][a-z0-9_]*)";
        return false;
    }
    if (out.name == "std" && !allowStdName) {
        outError = filePath + ": module name 'std' is reserved for the standard library";
        return false;
    }
    if (out.srcDir.empty()) {
        out.srcDir = "src";
    }
    return true;
}

bool loadManifestFile(const std::string& yamlPath, ModuleManifest& out, std::string& outError, bool allowStdName) {
    std::ifstream ifs(utf8Path(yamlPath), std::ios::binary);
    if (!ifs) {
        outError = "failed to open manifest file: " + yamlPath;
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return parseManifestYaml(oss.str(), yamlPath, out, outError, allowStdName);
}

bool collectModuleSourceFiles(const ModuleManifest& manifest, std::vector<std::string>& outFilePaths, std::string& outError) {
    outFilePaths.clear();
    fs::path baseDir = manifest.manifestDir.empty() ? fs::current_path() : utf8Path(manifest.manifestDir);
    fs::path srcRoot = utf8Path(manifest.srcDir);
    if (srcRoot.is_relative()) {
        srcRoot = baseDir / srcRoot;
    }
    std::error_code ec;
    if (!fs::exists(srcRoot, ec) || !fs::is_directory(srcRoot, ec)) {
        outError = "source directory not found for module '" + manifest.name + "': " + pathToUtf8(srcRoot);
        return false;
    }
    std::vector<std::pair<std::string, std::string>> relAndFull;
    for (auto it = fs::recursive_directory_iterator(srcRoot, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_regular_file(ec) && it->path().extension() == ".yk") {
            fs::path rel = fs::relative(it->path(), srcRoot, ec);
            std::string relKey = pathToUtf8(rel);
            relAndFull.push_back({relKey, pathToUtf8(it->path())});
        }
    }
    if (ec) {
        outError = "failed to scan source directory '" + pathToUtf8(srcRoot) + "': " + ec.message();
        return false;
    }
    std::sort(relAndFull.begin(), relAndFull.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    outFilePaths.reserve(relAndFull.size());
    for (auto& kv : relAndFull) {
        outFilePaths.push_back(std::move(kv.second));
    }
    return true;
}

bool loadModuleGraph(const std::string& entryDirOrYaml, const std::string& stdDir, std::vector<LoadedModuleNode>& outTopoOrder, std::string& outError) {
    outTopoOrder.clear();
    fs::path entryPath = utf8Path(entryDirOrYaml);
    std::error_code ec;
    if (fs::is_directory(entryPath, ec)) {
        entryPath /= "yaniko.module.yaml";
    }
    fs::path entryAbs = fs::weakly_canonical(entryPath, ec);
    if (ec) {
        entryAbs = fs::absolute(entryPath, ec);
    }

    struct GraphState {
        std::unordered_map<std::string, int> visitState; // 0=unvisited, 1=visiting, 2=done
        std::unordered_map<std::string, std::string> nameToYamlPath;
        std::unordered_map<std::string, std::pair<std::string, bool>> explicitDepPaths; // name -> (absPath, isYklib)
        std::vector<std::string> stack;
        std::vector<LoadedModuleNode> topo;
        std::string stdYamlAbs;
        bool hasStd = false;
    } state;

    auto isYklibFilePath = [](const fs::path& p) -> bool {
        std::string ext = pathToUtf8(p.extension());
        for (char& c : ext) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return ext == ".yklib";
    };

    if (!stdDir.empty()) {
        fs::path sp = utf8Path(stdDir);
        if (fs::is_directory(sp, ec)) {
            sp /= "yaniko.module.yaml";
        }
        if (fs::exists(sp, ec)) {
            fs::path spAbs = fs::weakly_canonical(sp, ec);
            state.stdYamlAbs = pathToUtf8(ec ? fs::absolute(sp) : spAbs);
            state.hasStd = true;
        }
    }

    // 预扫描可达源码清单中显式声明的依赖路径，供传递 .yklib 依赖按模块名优先匹配
    {
        std::unordered_set<std::string> preScanned;
        auto preScan = [&](auto&& self, const std::string& yamlAbs) -> void {
            if (!preScanned.insert(yamlAbs).second) {
                return;
            }
            ModuleManifest mm;
            std::string dummyErr;
            if (!loadManifestFile(yamlAbs, mm, dummyErr, true)) {
                return;
            }
            fs::path curDir = utf8Path(mm.manifestDir);
            for (const auto& dep : mm.dependencies) {
                if (dep.name == "std") {
                    continue;
                }
                fs::path dp = utf8Path(dep.path);
                if (dp.is_relative()) {
                    dp = curDir / dp;
                }
                bool isPkg = isYklibFilePath(dp);
                if (!isPkg && fs::is_directory(dp, ec)) {
                    dp /= "yaniko.module.yaml";
                }
                fs::path dpAbs = fs::weakly_canonical(dp, ec);
                if (ec) {
                    dpAbs = fs::absolute(dp, ec);
                }
                if (fs::exists(dpAbs, ec)) {
                    std::string dpStr = pathToUtf8(dpAbs);
                    state.explicitDepPaths.try_emplace(dep.name, std::make_pair(dpStr, isPkg));
                    if (!isPkg) {
                        self(self, dpStr);
                    }
                }
            }
        };
        preScan(preScan, pathToUtf8(entryAbs));
    }

    auto visitYklib = [&](auto&& selfVisit, auto&& selfYklib, const std::string& yklibAbsPath, const std::string& expectedName, const std::string& referrerLoc) -> bool {
        auto it = state.visitState.find(yklibAbsPath);
        if (it != state.visitState.end()) {
            if (it->second == 2) {
                return true;
            }
            if (it->second == 1) {
                std::string cycle;
                for (const auto& s : state.stack) {
                    if (!cycle.empty()) {
                        cycle += " -> ";
                    }
                    cycle += s;
                }
                cycle += " -> " + yklibAbsPath;
                outError = "cyclic module dependency detected: " + cycle;
                return false;
            }
        }

        std::ifstream ifs(utf8Path(yklibAbsPath), std::ios::binary | std::ios::ate);
        if (!ifs) {
            outError = referrerLoc + "failed to open precompiled package '" + yklibAbsPath + "'";
            return false;
        }
        std::streamsize fsz = ifs.tellg();
        if (fsz < 0) {
            outError = referrerLoc + "failed to read size of precompiled package '" + yklibAbsPath + "'";
            return false;
        }
        ifs.seekg(0, std::ios::beg);
        std::vector<uint8_t> bytes(static_cast<size_t>(fsz));
        if (fsz > 0 && !ifs.read(reinterpret_cast<char*>(bytes.data()), fsz)) {
            outError = referrerLoc + "failed to read precompiled package '" + yklibAbsPath + "'";
            return false;
        }

        YklibManifestContract mc;
        std::string mcErr;
        if (!inspectYklibManifest(bytes.data(), bytes.size(), mc, mcErr)) {
            outError = referrerLoc + "invalid precompiled package '" + yklibAbsPath + "': " + mcErr;
            return false;
        }
        if (!expectedName.empty() && mc.moduleName != expectedName) {
            outError = referrerLoc + "dependency key '" + expectedName + "' does not match .yklib module name '" + mc.moduleName + "'";
            return false;
        }

        auto existingName = state.nameToYamlPath.find(mc.moduleName);
        if (existingName != state.nameToYamlPath.end() && existingName->second != yklibAbsPath) {
            outError = "duplicate module name '" + mc.moduleName + "' at '" + yklibAbsPath + "' and '" + existingName->second + "'";
            return false;
        }
        state.nameToYamlPath[mc.moduleName] = yklibAbsPath;
        state.visitState[yklibAbsPath] = 1;
        state.stack.push_back(mc.moduleName);

        LoadedModuleNode node;
        node.isPrecompiledYklib = true;
        node.yklibPath = yklibAbsPath;
        node.yklibBytes = std::move(bytes);
        node.manifest.name = mc.moduleName;
        node.manifest.version = mc.moduleVersion;
        node.manifest.manifestPath = yklibAbsPath;
        fs::path pkgParent = utf8Path(yklibAbsPath).parent_path();
        node.manifest.manifestDir = pathToUtf8(pkgParent);

        if (mc.moduleName != "std" && state.hasStd) {
            if (!selfVisit(selfVisit, selfYklib, state.stdYamlAbs, true)) {
                return false;
            }
            node.directDeps.push_back({"std", true});
        }

        for (const auto& tdep : mc.directDeps) {
            if (tdep.name == "std") {
                continue;
            }
            bool resolvedDep = false;
            if (auto eit = state.explicitDepPaths.find(tdep.name); eit != state.explicitDepPaths.end()) {
                if (eit->second.second) {
                    if (!selfYklib(selfVisit, selfYklib, eit->second.first, tdep.name, yklibAbsPath + ": ")) {
                        return false;
                    }
                } else {
                    if (!selfVisit(selfVisit, selfYklib, eit->second.first, false)) {
                        return false;
                    }
                }
                resolvedDep = true;
            } else {
                fs::path sibCand = pkgParent / (tdep.name + ".yklib");
                if (fs::exists(sibCand, ec) && fs::is_regular_file(sibCand, ec)) {
                    fs::path sibAbs = fs::weakly_canonical(sibCand, ec);
                    std::string sibStr = pathToUtf8(ec ? fs::absolute(sibCand) : sibAbs);
                    if (!selfYklib(selfVisit, selfYklib, sibStr, tdep.name, yklibAbsPath + ": ")) {
                        return false;
                    }
                    resolvedDep = true;
                }
            }
            if (!resolvedDep && tdep.isApi) {
                outError = yklibAbsPath + ": precompiled package '" + mc.moduleName + "' requires transitive 'api: true' dependency '" + tdep.name + "', which was not found";
                return false;
            }
            node.directDeps.push_back({tdep.name, tdep.isApi});
        }

        state.stack.pop_back();
        state.visitState[yklibAbsPath] = 2;
        state.topo.push_back(std::move(node));
        return true;
    };

    auto visit = [&](auto&& self, auto&& selfYklib, const std::string& yamlAbsPath, bool allowStd) -> bool {
        auto it = state.visitState.find(yamlAbsPath);
        if (it != state.visitState.end()) {
            if (it->second == 2) {
                return true;
            }
            if (it->second == 1) {
                std::string cycle;
                for (const auto& s : state.stack) {
                    if (!cycle.empty()) {
                        cycle += " -> ";
                    }
                    cycle += s;
                }
                cycle += " -> " + yamlAbsPath;
                outError = "cyclic module dependency detected: " + cycle;
                return false;
            }
        }
        ModuleManifest manifest;
        if (!loadManifestFile(yamlAbsPath, manifest, outError, allowStd)) {
            return false;
        }
        auto existingName = state.nameToYamlPath.find(manifest.name);
        if (existingName != state.nameToYamlPath.end() && existingName->second != yamlAbsPath) {
            outError = "duplicate module name '" + manifest.name + "' at '" + yamlAbsPath + "' and '" + existingName->second + "'";
            return false;
        }
        state.nameToYamlPath[manifest.name] = yamlAbsPath;
        state.visitState[yamlAbsPath] = 1;
        state.stack.push_back(manifest.name);

        LoadedModuleNode node;
        node.manifest = manifest;
        if (!collectModuleSourceFiles(manifest, node.sourceFiles, outError)) {
            return false;
        }

        // 所有非 std 模块默认隐式 api: true 依赖 std
        if (manifest.name != "std" && state.hasStd) {
            if (!self(self, selfYklib, state.stdYamlAbs, true)) {
                return false;
            }
            node.directDeps.push_back({"std", true});
        }

        fs::path curDir = utf8Path(manifest.manifestDir);
        for (const auto& dep : manifest.dependencies) {
            if (dep.name == "std") {
                outError = manifest.manifestPath + ":" + std::to_string(dep.line) + ": 'std' is implicitly imported and must not be listed in dependencies";
                return false;
            }
            fs::path depPath = utf8Path(dep.path);
            if (depPath.is_relative()) {
                depPath = curDir / depPath;
            }
            if (isYklibFilePath(depPath)) {
                fs::path depAbs = fs::weakly_canonical(depPath, ec);
                if (ec) {
                    depAbs = fs::absolute(depPath, ec);
                }
                if (!fs::exists(depAbs, ec) || !fs::is_regular_file(depAbs, ec)) {
                    outError = manifest.manifestPath + ":" + std::to_string(dep.line) + ": dependency '" + dep.name + "' .yklib package not found at '" + pathToUtf8(depAbs) + "'";
                    return false;
                }
                std::string locPrefix = manifest.manifestPath + ":" + std::to_string(dep.line) + ": ";
                if (!selfYklib(self, selfYklib, pathToUtf8(depAbs), dep.name, locPrefix)) {
                    return false;
                }
                node.directDeps.push_back({dep.name, dep.isApi});
                continue;
            }

            if (fs::is_directory(depPath, ec)) {
                depPath /= "yaniko.module.yaml";
            }
            fs::path depAbs = fs::weakly_canonical(depPath, ec);
            if (ec) {
                depAbs = fs::absolute(depPath, ec);
            }
            if (!fs::exists(depAbs, ec)) {
                outError = manifest.manifestPath + ":" + std::to_string(dep.line) + ": dependency '" + dep.name + "' manifest not found at '" + pathToUtf8(depAbs) + "'";
                return false;
            }
            ModuleManifest depCheck;
            std::string depAbsStr = pathToUtf8(depAbs);
            if (!loadManifestFile(depAbsStr, depCheck, outError, false)) {
                return false;
            }
            if (depCheck.name != dep.name) {
                outError = manifest.manifestPath + ":" + std::to_string(dep.line) + ": dependency key '" + dep.name + "' does not match target module name '" + depCheck.name + "'";
                return false;
            }
            if (!self(self, selfYklib, depAbsStr, false)) {
                return false;
            }
            node.directDeps.push_back({dep.name, dep.isApi});
        }

        state.stack.pop_back();
        state.visitState[yamlAbsPath] = 2;
        state.topo.push_back(std::move(node));
        return true;
    };

    std::string entryAbsStr = pathToUtf8(entryAbs);
    if (isYklibFilePath(entryAbs)) {
        if (!visitYklib(visit, visitYklib, entryAbsStr, "", "")) {
            return false;
        }
        outTopoOrder = std::move(state.topo);
        return true;
    }

    bool entryIsStd = false;
    if (state.hasStd) {
        std::error_code eqEc;
        entryIsStd = (entryAbsStr == state.stdYamlAbs) || (fs::exists(entryAbs, eqEc) && fs::equivalent(entryAbs, utf8Path(state.stdYamlAbs), eqEc) && !eqEc);
    } else {
        // 未传入外部 stdDir 时（例如独立编译 std/ 自身），放行 name == "std"
        ModuleManifest probe;
        std::string dummyErr;
        if (loadManifestFile(entryAbsStr, probe, dummyErr, true) && probe.name == "std") {
            entryIsStd = true;
        }
    }
    if (!visit(visit, visitYklib, entryAbsStr, entryIsStd)) {
        return false;
    }

    outTopoOrder = std::move(state.topo);
    return true;
}

} // namespace yk
