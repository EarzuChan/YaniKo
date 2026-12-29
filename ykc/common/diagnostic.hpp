#pragma once

#include <cstdint>
#include <string>
#include <vector>

#ifndef YK_NOINLINE
#if defined(_MSC_VER)
#define YK_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define YK_NOINLINE __attribute__((noinline))
#else
#define YK_NOINLINE
#endif
#endif

namespace yk {

struct SourceLoc {
    uint32_t line = 1;
    uint32_t column = 1;
    uint32_t offset = 0;
    uint32_t length = 0;
};

enum class DiagnosticKind : uint8_t {
    General,
    SuspendBoundary
};

struct Diagnostic {
    std::string file;
    uint32_t line = 1;
    uint32_t column = 1;
    bool isError = true;
    DiagnosticKind kind = DiagnosticKind::General;
    std::string message;
};

class DiagnosticEngine {
public:
    explicit DiagnosticEngine(std::string filePath) : m_filePath(std::move(filePath)) {}

    void error(const SourceLoc& loc, std::string message) {
        error(m_filePath, loc, std::move(message));
    }

    void error(const std::string& file, const SourceLoc& loc, std::string message, DiagnosticKind kind = DiagnosticKind::General) {
        m_items.push_back(Diagnostic{file, loc.line, loc.column, true, kind, std::move(message)});
        m_hasErrors = true;
    }

    void warning(const SourceLoc& loc, std::string message) {
        m_items.push_back(Diagnostic{m_filePath, loc.line, loc.column, false, DiagnosticKind::General, std::move(message)});
    }

    bool hasErrors() const {
        return m_hasErrors;
    }

    void prefixErrors(const std::string& prefix) {
        for (auto& item : m_items)
            if (item.isError)
                item.message.insert(0, prefix);
    }

    const std::vector<Diagnostic>& items() const {
        return m_items;
    }

    const std::string& filePath() const {
        return m_filePath;
    }

    std::vector<Diagnostic> takeItems() && {
        return std::move(m_items);
    }

    void truncate(size_t count) {
        if (count >= m_items.size()) {
            return;
        }
        m_items.resize(count);
        m_hasErrors = false;
        for (const auto& d : m_items) {
            if (d.isError) {
                m_hasErrors = true;
                break;
            }
        }
    }

private:
    std::string m_filePath;
    std::vector<Diagnostic> m_items;
    bool m_hasErrors = false;
};

} // namespace yk
