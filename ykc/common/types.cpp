#include "common/types.hpp"

#include <algorithm>

namespace yk {

namespace {

uint32_t alignUpU32(uint32_t v, uint32_t a) {
    if (a <= 1u) {
        return v;
    }
    return (v + a - 1u) & ~(a - 1u);
}

} // namespace

uint64_t TypeTable::computeTypeHash(const std::string& canonicalName) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char ch : canonicalName) {
        h ^= static_cast<uint64_t>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}

TypeTable::TypeTable() {
    TypeInfo inv;
    inv.id = 0;
    inv.kind = TypeKind::Invalid;
    inv.name = "<error>";
    inv.mangleName = "<error>";
    inv.typeHash = 0ULL;
    inv.size = 0u;
    inv.align = 1u;
    m_types.push_back(std::move(inv));
    m_unit = addBuiltin(TypeKind::Unit, "Unit", 0u, 1u, false);
    m_nothing = addBuiltin(TypeKind::Nothing, "Nothing", 0u, 1u, false);
    m_boolean = addBuiltin(TypeKind::Boolean, "Boolean", 1u, 1u, false);
    m_i8 = addBuiltin(TypeKind::I8, "Byte", 1u, 1u, false);
    m_i16 = addBuiltin(TypeKind::I16, "Short", 2u, 2u, false);
    m_i32 = addBuiltin(TypeKind::I32, "Int", 4u, 4u, false);
    m_i64 = addBuiltin(TypeKind::I64, "Long", 8u, 8u, false);
    m_u8 = addBuiltin(TypeKind::U8, "UByte", 1u, 1u, false);
    m_u16 = addBuiltin(TypeKind::U16, "UShort", 2u, 2u, false);
    m_u32 = addBuiltin(TypeKind::U32, "UInt", 4u, 4u, false);
    m_u64 = addBuiltin(TypeKind::U64, "ULong", 8u, 8u, false);
    // Windows x64 与 ARM64 均为 64 位指针（LLP64）
    m_nint = addBuiltin(TypeKind::NInt, "NInt", 8u, 8u, false);
    m_nuint = addBuiltin(TypeKind::NUInt, "NUInt", 8u, 8u, false);
    m_f32 = addBuiltin(TypeKind::F32, "Float", 4u, 4u, false);
    m_f64 = addBuiltin(TypeKind::F64, "Double", 8u, 8u, false);
    m_char = addBuiltin(TypeKind::Char, "Char", 4u, 4u, false);
    m_string = addBuiltin(TypeKind::String, "String", 8u, 8u, true);
    m_types[m_string].refOffsets.push_back(0u);
    m_anyRef = addBuiltin(TypeKind::AnyRef, "AnyRef", 8u, 8u, true);
    m_types[m_anyRef].refOffsets.push_back(0u);
}

TypeId TypeTable::addBuiltin(TypeKind kind, std::string name, uint32_t size, uint32_t align, bool hasRefs) {
    TypeId id = static_cast<TypeId>(m_types.size());
    TypeInfo ti;
    ti.id = id;
    ti.kind = kind;
    ti.typeHash = computeTypeHash(name);
    ti.mangleName = name;
    ti.name = std::move(name);
    ti.size = size;
    ti.align = align;
    ti.hasRefs = hasRefs;
    m_builtinsByName.emplace(ti.name, id);
    m_types.push_back(std::move(ti));
    return id;
}

TypeId TypeTable::lookupBuiltin(const std::string& name) const {
    auto it = m_builtinsByName.find(name);
    if (it == m_builtinsByName.end()) {
        return INVALID_TYPE_ID;
    }
    return it->second;
}

TypeId TypeTable::internArray(TypeId elemType, uint32_t len) {
    uint64_t key = (static_cast<uint64_t>(elemType) << 32u) | static_cast<uint64_t>(len);
    auto it = m_arrayCache.find(key);
    if (it != m_arrayCache.end()) {
        return it->second;
    }

    const TypeInfo& elemInfo = get(elemType);
    uint32_t elemSize = (elemInfo.size > 0u) ? elemInfo.size : 1u;
    uint32_t elemAlign = (elemInfo.align > 0u) ? elemInfo.align : 1u;

    TypeId id = static_cast<TypeId>(m_types.size());
    TypeInfo ti;
    ti.id = id;
    ti.kind = TypeKind::InlineArray;
    ti.name = "InlineArray<" + elemInfo.name + ", " + std::to_string(len) + ">";
    ti.mangleName = ti.name;
    ti.typeHash = computeTypeHash(ti.name);
    ti.elemType = elemType;
    ti.arrayLen = len;
    ti.size = elemSize * len;
    ti.align = elemAlign;
    ti.hasRefs = elemInfo.hasRefs;
    if (elemInfo.hasRefs) {
        ti.refOffsets.reserve(static_cast<size_t>(len) * elemInfo.refOffsets.size());
        for (uint32_t i = 0; i < len; ++i) {
            uint32_t baseOff = i * elemSize;
            for (uint32_t ro : elemInfo.refOffsets) {
                ti.refOffsets.push_back(baseOff + ro);
            }
        }
    }
    m_types.push_back(std::move(ti));
    m_arrayCache.emplace(key, id);
    return id;
}

TypeId TypeTable::internRange(TypeId elemType) {
    auto it = m_rangeCache.find(elemType);
    if (it != m_rangeCache.end()) {
        return it->second;
    }

    const TypeInfo& elemInfo = get(elemType);
    uint32_t elemSize = elemInfo.size;
    uint32_t elemAlign = elemInfo.align;

    // C 布局等价 struct { elem start; elem end; uint64_t step; uint8_t is_down; uint8_t is_empty; }
    uint32_t maxAlign = std::max<uint32_t>({elemAlign, 8u});
    uint32_t off = 0;
    off = alignUpU32(off, elemAlign) + elemSize; // start
    off = alignUpU32(off, elemAlign) + elemSize; // end
    off = alignUpU32(off, 8u) + 8u; // step (uint64_t)
    off += 1u; // is_down
    off += 1u; // is_empty
    uint32_t totalSize = alignUpU32(off, maxAlign);

    TypeId id = static_cast<TypeId>(m_types.size());
    TypeInfo ti;
    ti.id = id;
    ti.kind = TypeKind::Range;
    ti.name = elemInfo.name + "Range";
    ti.mangleName = ti.name;
    ti.typeHash = computeTypeHash(ti.name);
    ti.elemType = elemType;
    ti.size = totalSize;
    ti.align = maxAlign;
    ti.hasRefs = false;
    m_types.push_back(std::move(ti));
    m_rangeCache.emplace(elemType, id);
    return id;
}

TypeId TypeTable::reserveStruct(const std::string& name, bool isData, uint32_t explicitAlign, const std::string& mangleName) {
    TypeId id = static_cast<TypeId>(m_types.size());
    TypeInfo ti;
    ti.id = id;
    ti.kind = TypeKind::Struct;
    ti.name = name;
    ti.mangleName = mangleName.empty() ? name : mangleName;
    ti.typeHash = computeTypeHash("struct:" + ti.mangleName);
    ti.isDataStruct = isData;
    ti.explicitAlign = explicitAlign;
    ti.size = (explicitAlign > 1u) ? explicitAlign : 1u;
    ti.align = (explicitAlign > 1u) ? explicitAlign : 1u;
    ti.isEmptyStruct = true;
    m_types.push_back(std::move(ti));
    return id;
}

void TypeTable::finalizeStructLayout(TypeId structId, std::vector<StructFieldInfo> fields) {
    if (structId == INVALID_TYPE_ID || structId >= m_types.size()) {
        return;
    }

    uint32_t structExplicitAlign = m_types[structId].explicitAlign;
    uint32_t maxAlign = std::max<uint32_t>(1u, structExplicitAlign);
    uint32_t offset = 0;
    bool hasRefs = false;
    std::vector<uint32_t> refOffsets;

    if (fields.empty()) {
        m_types[structId].isEmptyStruct = true;
        m_types[structId].size = maxAlign;
        m_types[structId].align = maxAlign;
        m_types[structId].hasRefs = false;
        m_types[structId].fields.clear();
        m_types[structId].refOffsets.clear();
        return;
    }

    for (auto& f : fields) {
        const TypeInfo& fInfo = get(f.type);
        uint32_t fAlign = std::max<uint32_t>(fInfo.align, f.explicitAlign);
        if (fAlign == 0u) {
            fAlign = 1u;
        }
        maxAlign = std::max(maxAlign, fAlign);
        offset = alignUpU32(offset, fAlign);
        f.offset = offset;
        if (fInfo.hasRefs) {
            hasRefs = true;
            for (uint32_t ro : fInfo.refOffsets) {
                refOffsets.push_back(offset + ro);
            }
        }
        offset += fInfo.size;
    }

    uint32_t totalSize = alignUpU32(offset, maxAlign);
    if (totalSize == 0u) {
        totalSize = 1u;
    }

    m_types[structId].isEmptyStruct = false;
    m_types[structId].size = totalSize;
    m_types[structId].align = maxAlign;
    m_types[structId].hasRefs = hasRefs;
    m_types[structId].refOffsets = std::move(refOffsets);
    m_types[structId].fields = std::move(fields);
}

TypeId TypeTable::reserveClass(const std::string& displayName, const std::string& mangleName, bool isData, bool isObject, bool isCompanion, bool isAnonymous, bool isLocal) {
    TypeId id = static_cast<TypeId>(m_types.size());
    TypeInfo ti;
    ti.id = id;
    ti.kind = TypeKind::Class;
    ti.name = displayName;
    ti.mangleName = mangleName;
    ti.typeHash = computeTypeHash("class:" + mangleName);
    ti.size = 8u;
    ti.align = 8u;
    ti.hasRefs = true;
    ti.refOffsets.push_back(0u);
    ti.heapSize = 24u;
    ti.heapAlign = 8u;
    ti.isDataClass = isData;
    ti.isObject = isObject;
    ti.isCompanion = isCompanion;
    ti.isAnonymous = isAnonymous;
    ti.isLocal = isLocal;
    m_types.push_back(std::move(ti));
    return id;
}

void TypeTable::finalizeClassLayout(TypeId classId, std::vector<StructFieldInfo> fields) {
    if (classId == INVALID_TYPE_ID || classId >= m_types.size()) {
        return;
    }
    // 堆对象头：16B YkObjHeader + 4B uint32_t 身份哈希
    uint32_t offset = 20u;
    uint32_t maxAlign = 8u;
    std::vector<uint32_t> heapRefs;
    for (auto& f : fields) {
        const TypeInfo& fInfo = get(f.type);
        uint32_t fAlign = std::max<uint32_t>({1u, fInfo.align, f.explicitAlign});
        maxAlign = std::max(maxAlign, fAlign);
        offset = alignUpU32(offset, fAlign);
        f.offset = offset;
        if (fInfo.hasRefs) {
            for (uint32_t ro : fInfo.refOffsets) {
                heapRefs.push_back(offset + ro);
            }
        }
        offset += fInfo.size;
    }
    uint32_t totalHeap = alignUpU32(offset, maxAlign);
    if (totalHeap < 24u) {
        totalHeap = 24u;
    }
    m_types[classId].heapSize = totalHeap;
    m_types[classId].heapAlign = maxAlign;
    m_types[classId].heapRefOffsets = std::move(heapRefs);
    m_types[classId].fields = std::move(fields);
}

TypeId TypeTable::reserveInterface(const std::string& displayName, const std::string& mangleName, bool isSealed, bool isFun, bool isLocal) {
    TypeId id = static_cast<TypeId>(m_types.size());
    TypeInfo ti;
    ti.id = id;
    ti.kind = TypeKind::Interface;
    ti.name = displayName;
    ti.mangleName = mangleName;
    ti.typeHash = computeTypeHash("interface:" + mangleName);
    ti.size = 8u;
    ti.align = 8u;
    ti.hasRefs = true;
    ti.refOffsets.push_back(0u);
    ti.isSealed = isSealed;
    ti.isFunInterface = isFun;
    ti.isLocal = isLocal;
    m_types.push_back(std::move(ti));
    return id;
}

void TypeTable::setTypeInterfaces(TypeId typeId, std::vector<TypeId> interfaces) {
    if (typeId == INVALID_TYPE_ID || typeId >= m_types.size()) {
        return;
    }
    m_types[typeId].implementedInterfaces = std::move(interfaces);
    m_types[typeId].interfaceTypeHashes.clear();
    for (TypeId iid : m_types[typeId].implementedInterfaces) {
        m_types[typeId].interfaceTypeHashes.push_back(get(iid).typeHash);
    }
}

void TypeTable::setTypeVTable(TypeId typeId, std::vector<VTableSlotInfo> vtable) {
    if (typeId == INVALID_TYPE_ID || typeId >= m_types.size()) {
        return;
    }
    m_types[typeId].vtable = std::move(vtable);
}

const TypeInfo& TypeTable::get(TypeId id) const {
    if (id >= m_types.size()) {
        return m_types[0];
    }
    return m_types[id];
}

const std::string& TypeTable::nameOf(TypeId id) const {
    return get(id).name;
}

uint32_t TypeTable::sizeOf(TypeId id) const {
    return get(id).size;
}

uint32_t TypeTable::alignOf(TypeId id) const {
    return get(id).align;
}

bool TypeTable::isValid(TypeId id) const {
    return id != INVALID_TYPE_ID && id < m_types.size();
}

bool TypeTable::isSignedInt(TypeId id) const {
    switch (get(id).kind) {
    case TypeKind::I8:
    case TypeKind::I16:
    case TypeKind::I32:
    case TypeKind::I64:
    case TypeKind::NInt:
        return true;
    default:
        return false;
    }
}

bool TypeTable::isUnsignedInt(TypeId id) const {
    switch (get(id).kind) {
    case TypeKind::U8:
    case TypeKind::U16:
    case TypeKind::U32:
    case TypeKind::U64:
    case TypeKind::NUInt:
        return true;
    default:
        return false;
    }
}

bool TypeTable::isInteger(TypeId id) const {
    return isSignedInt(id) || isUnsignedInt(id);
}

bool TypeTable::isFloat(TypeId id) const {
    TypeKind k = get(id).kind;
    return k == TypeKind::F32 || k == TypeKind::F64;
}

bool TypeTable::isNumeric(TypeId id) const {
    return isInteger(id) || isFloat(id);
}

bool TypeTable::isAggregate(TypeId id) const {
    TypeKind k = get(id).kind;
    return k == TypeKind::Struct || k == TypeKind::InlineArray || k == TypeKind::Range;
}

bool TypeTable::isReference(TypeId id) const {
    TypeKind k = get(id).kind;
    return k == TypeKind::String || k == TypeKind::AnyRef || k == TypeKind::Interface || k == TypeKind::Class;
}

bool TypeTable::hasReferences(TypeId id) const {
    return get(id).hasRefs;
}

bool TypeTable::isSubtype(TypeId sub, TypeId sup) const {
    if (sub == INVALID_TYPE_ID || sup == INVALID_TYPE_ID) {
        return false;
    }
    if (sub == sup || sub == m_nothing) {
        return true;
    }
    if (isReference(sub) && sup == m_anyRef) {
        return true;
    }
    const TypeInfo& subInfo = get(sub);
    if ((subInfo.kind == TypeKind::Class || subInfo.kind == TypeKind::Interface) && get(sup).kind == TypeKind::Interface) {
        for (TypeId iid : subInfo.implementedInterfaces) {
            if (iid == sup) {
                return true;
            }
        }
    }
    return false;
}

uint32_t TypeTable::intBitWidth(TypeId id) const {
    switch (get(id).kind) {
    case TypeKind::I8:
    case TypeKind::U8:
        return 8u;
    case TypeKind::I16:
    case TypeKind::U16:
        return 16u;
    case TypeKind::I32:
    case TypeKind::U32:
        return 32u;
    case TypeKind::I64:
    case TypeKind::U64:
    case TypeKind::NInt:
    case TypeKind::NUInt:
        return 64u;
    default:
        return 32u;
    }
}

} // namespace yk
