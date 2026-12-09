#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace yk {

using TypeId = uint32_t;
constexpr TypeId INVALID_TYPE_ID = 0;

enum class TypeKind : uint8_t {
    Invalid = 0,
    Unit,
    Nothing,
    Boolean,
    Int
};

struct TypeInfo {
    TypeId id = INVALID_TYPE_ID;
    TypeKind kind = TypeKind::Invalid;
    std::string name;
};

class TypeTable {
public:
    TypeTable() {
        m_types.push_back(TypeInfo{0, TypeKind::Invalid, "<error>"});
        m_unit = addBuiltin(TypeKind::Unit, "Unit");
        m_nothing = addBuiltin(TypeKind::Nothing, "Nothing");
        m_boolean = addBuiltin(TypeKind::Boolean, "Boolean");
        m_int = addBuiltin(TypeKind::Int, "Int");
    }

    TypeId invalidType() const {
        return INVALID_TYPE_ID;
    }

    TypeId unitType() const {
        return m_unit;
    }

    TypeId nothingType() const {
        return m_nothing;
    }

    TypeId booleanType() const {
        return m_boolean;
    }

    TypeId intType() const {
        return m_int;
    }

    const TypeInfo& get(TypeId id) const {
        if (id >= m_types.size()) {
            return m_types[0];
        }
        return m_types[id];
    }

    const std::string& nameOf(TypeId id) const {
        return get(id).name;
    }

    bool isValid(TypeId id) const {
        return id != INVALID_TYPE_ID && id < m_types.size();
    }

    bool isNumeric(TypeId id) const {
        return get(id).kind == TypeKind::Int;
    }

private:
    TypeId addBuiltin(TypeKind kind, std::string name) {
        TypeId id = static_cast<TypeId>(m_types.size());
        m_types.push_back(TypeInfo{id, kind, std::move(name)});
        return id;
    }

    std::vector<TypeInfo> m_types;
    TypeId m_unit = INVALID_TYPE_ID;
    TypeId m_nothing = INVALID_TYPE_ID;
    TypeId m_boolean = INVALID_TYPE_ID;
    TypeId m_int = INVALID_TYPE_ID;
};

} // namespace yk
