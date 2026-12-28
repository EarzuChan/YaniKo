#include "common/types.hpp"
#include "yaniko/aot.h"
#include "yaniko/detail/type_id.h"

#include <algorithm>
#include <cctype>
#include <unordered_set>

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
    return yk_type_id_of(canonicalName.data(), canonicalName.size());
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
    m_unit = addBuiltin(TypeKind::Unit, "Unit", 1u, 1u, false);
    m_nothing = addBuiltin(TypeKind::Nothing, "Nothing", 0u, 1u, false);
    {
        TypeId nnId = static_cast<TypeId>(m_types.size());
        TypeInfo nn;
        nn.id = nnId;
        nn.kind = TypeKind::NullableNothing;
        nn.name = "Nothing?";
        nn.mangleName = "Nothing?";
        nn.typeHash = computeTypeHash("Nothing?");
        nn.size = 1u;
        nn.align = 1u;
        nn.hasRefs = false;
        m_types.push_back(std::move(nn));
        m_nullableNothing = nnId;
    }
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
    m_nativeHandle = addBuiltin(TypeKind::NativeHandle, "NativeHandle", 8u, 8u, true);
    m_types[m_nativeHandle].refOffsets.push_back(0u);
    m_typeWitness = addBuiltin(TypeKind::TypeWitness, YK_TYPE_WITNESS_NAME, sizeof(YkTypeWitness), alignof(YkTypeWitness), false);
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

    TypeId canonElem = canonicalOf(elemType);
    TypeId canonArrId = (canonElem != elemType) ? internArray(canonElem, len) : INVALID_TYPE_ID;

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
    ti.canonicalTypeId = canonArrId;
    ti.arrayLen = len;
    ti.elemStride = elemSize;
    ti.size = elemSize * len;
    ti.align = elemAlign;
    ti.hasRefs = elemInfo.hasRefs;
    ti.hasConditionalRefs = elemInfo.hasConditionalRefs;
    if (elemInfo.hasRefs && !elemInfo.hasConditionalRefs) {
        if (!elemInfo.refOffsets.empty()) {
            ti.refOffsets.reserve(static_cast<size_t>(len) * elemInfo.refOffsets.size());
            for (uint32_t i = 0; i < len; ++i) {
                uint32_t baseOff = i * elemSize;
                for (uint32_t ro : elemInfo.refOffsets) {
                    ti.refOffsets.push_back(baseOff + ro);
                }
            }
        }
        if (!elemInfo.subFields.empty()) {
            ti.subFields.push_back(GcSubFieldInfo{0u, len, elemSize, elemType});
        }
    }
    m_types.push_back(std::move(ti));
    m_arrayCache.emplace(key, id);
    return id;
}

TypeId TypeTable::internRawArray(TypeId elemType) {
    auto it = m_rawArrayCache.find(elemType);
    if (it != m_rawArrayCache.end()) {
        return it->second;
    }

    TypeId canonElem = canonicalOf(elemType);
    TypeId canonRawId = (canonElem != elemType) ? internRawArray(canonElem) : INVALID_TYPE_ID;

    const TypeInfo& elemInfo = get(elemType);
    uint32_t elemSize = (elemInfo.kind == TypeKind::Unit) ? 0u : ((elemInfo.size > 0u) ? elemInfo.size : 1u);
    uint32_t elemAlign = (elemInfo.align > 8u) ? elemInfo.align : 8u;

    TypeId id = static_cast<TypeId>(m_types.size());
    TypeInfo ti;
    ti.id = id;
    ti.kind = TypeKind::RawArray;
    ti.name = "RawArray<" + elemInfo.name + ">";
    ti.mangleName = "RawArray$" + elemInfo.mangleName;
    ti.typeHash = computeTypeHash("rawarray:" + elemInfo.mangleName);
    ti.elemType = elemType;
    ti.canonicalTypeId = canonRawId;
    ti.elemStride = elemSize;
    ti.size = 8u;
    ti.align = 8u;
    ti.heapSize = 24u;
    ti.heapAlign = elemAlign;
    ti.hasRefs = true;
    ti.refOffsets.push_back(0u);
    m_types.push_back(std::move(ti));
    m_rawArrayCache.emplace(elemType, id);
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

// 签名只展开类型实参，传值边界还要核对值类型字段。类的属性与方法各自按导出契约检查
bool TypeTable::containsSuspendValue(TypeId root, TypeTraversal traversal) const {
    std::unordered_set<TypeId> visited;
    auto walk = [&](auto& self, TypeId id) -> bool {
        if (!isValid(id))
            return false;
        const auto& t = get(id);
        if (t.isSuspend)
            return true;
        const bool container = t.kind == TypeKind::Nullable || t.kind == TypeKind::InlineArray || t.kind == TypeKind::RawArray || t.isBuiltinArray;
        const bool fields = traversal == TypeTraversal::Value && (t.kind == TypeKind::Struct || !t.enumVariants.empty());
        if (!container && !fields && t.kind != TypeKind::Function && t.genericDisplayArgs.empty())
            return false;
        if (!visited.insert(id).second)
            return false;
        auto child = [&](TypeId type) { return self(self, type); };
        if (std::ranges::any_of(t.genericDisplayArgs, child))
            return true;
        if (t.kind == TypeKind::Function)
            return child(t.funcReturnType) || std::ranges::any_of(t.funcParamTypes, child);
        if (container)
            return child(t.elemType);
        if (!fields)
            return false;
        if (t.kind == TypeKind::Struct)
            return std::ranges::any_of(t.fields, child, &StructFieldInfo::type);
        for (const auto& variant : t.enumVariants)
            if (std::ranges::any_of(variant.fields, child, &EnumVariantFieldInfo::type))
                return true;
        return false;
    };
    return walk(walk, root);
}

TypeId TypeTable::internNullable(TypeId elemType) {
    if (elemType == INVALID_TYPE_ID) {
        return INVALID_TYPE_ID;
    }
    if (elemType == m_nothing || elemType == m_nullableNothing) {
        return m_nullableNothing;
    }
    const TypeInfo& inner = get(elemType);
    if (inner.kind == TypeKind::Nullable) {
        return elemType;
    }
    auto it = m_nullableCache.find(elemType);
    if (it != m_nullableCache.end()) {
        return it->second;
    }

    bool elemIsRef = isReference(elemType);
    TypeId canonElem = canonicalOf(elemType);
    TypeId canonNullId = (!elemIsRef && canonElem != elemType) ? internNullable(canonElem) : INVALID_TYPE_ID;
    const TypeInfo& innerAfter = get(elemType);

    TypeId id = static_cast<TypeId>(m_types.size());
    TypeInfo ti;
    ti.id = id;
    ti.kind = TypeKind::Nullable;
    bool grouped = innerAfter.kind == TypeKind::Function && containsSuspendValue(elemType, TypeTraversal::Signature);
    auto nullable = [&](const std::string& inner) { return grouped ? "(" + inner + ")?" : inner + "?"; };
    ti.name = nullable(innerAfter.name);
    ti.mangleName = innerAfter.mangleName + "?";
    ti.typeHash = innerAfter.typeHash;
    ti.elemType = elemType;
    ti.canonicalTypeId = canonNullId;
    if (elemIsRef) {
        ti.isNullableValue = false;
        ti.size = 8u;
        ti.align = 8u;
        ti.hasRefs = true;
        ti.hasConditionalRefs = false;
        ti.refOffsets.push_back(0u);
    } else {
        ti.isNullableValue = true;
        if (innerAfter.kind == TypeKind::Unit) {
            ti.nullableHasOffset = 0u;
            ti.size = 1u;
            ti.align = 1u;
            ti.hasRefs = false;
            ti.hasConditionalRefs = false;
        } else {
            uint32_t innerSize = (innerAfter.size > 0u) ? innerAfter.size : 1u;
            uint32_t innerAlign = (innerAfter.align > 0u) ? innerAfter.align : 1u;
            ti.nullableHasOffset = innerSize;
            ti.align = innerAlign;
            ti.size = alignUpU32(innerSize + 1u, innerAlign);
            ti.hasRefs = innerAfter.hasRefs;
            ti.hasConditionalRefs = innerAfter.hasRefs;
        }
    }
    m_types.push_back(std::move(ti));
    m_nullableCache.emplace(elemType, id);
    return id;
}

TypeId TypeTable::internFunction(const std::vector<TypeId>& paramTypes, TypeId returnType, bool isReceiverFunc, bool isSuspend) {
    if (!isValid(returnType)) {
        return INVALID_TYPE_ID;
    }
    for (TypeId pt : paramTypes) {
        if (!isValid(pt)) {
            return INVALID_TYPE_ID;
        }
    }
    std::string key = std::string(isSuspend ? "S" : "") + (isReceiverFunc ? "R(" : "(");
    for (size_t i = 0; i < paramTypes.size(); ++i) {
        if (i > 0) {
            key += ",";
        }
        key += std::to_string(paramTypes[i]);
    }
    key += ")->" + std::to_string(returnType);
    auto it = m_funcCache.find(key);
    if (it != m_funcCache.end()) {
        return it->second;
    }

    TypeId id = static_cast<TypeId>(m_types.size());
    TypeInfo ti;
    ti.id = id;
    ti.kind = TypeKind::Function;
    ti.isReceiverFunc = isReceiverFunc && !paramTypes.empty();
    ti.isSuspend = isSuspend;
    ti.size = 8u;
    ti.align = 8u;
    ti.hasRefs = true;
    ti.refOffsets.push_back(0u);
    ti.funcParamTypes = paramTypes;
    ti.funcReturnType = returnType;
    m_types.push_back(std::move(ti));

    auto& fn = m_types[id];
    const bool experimental = containsSuspendValue(id, TypeTraversal::Signature);
    auto display = [&](TypeId type) {
        const auto& info = get(type);
        if (experimental && info.kind == TypeKind::Nullable && get(info.elemType).kind == TypeKind::Function)
            return "(" + get(info.elemType).name + ")?";
        return info.name;
    };
    if (isSuspend)
        fn.name = "suspend ";
    if (fn.isReceiverFunc)
        fn.name += display(fn.funcParamTypes[0]) + ".";
    fn.name += "(";
    const size_t first = fn.isReceiverFunc ? 1 : 0;
    for (size_t i = first; i < fn.funcParamTypes.size(); ++i)
        fn.name += (i == first ? "" : ", ") + display(fn.funcParamTypes[i]);
    fn.name += ") -> " + display(returnType);

    if (experimental) {
        // 嵌套函数的可空层次不能由显示名或末尾问号推断。复用完整逻辑类型键作为实验实例的物理标识
        fn.mangleName = "F" + logicalTypeKey(id, false);
        fn.typeHash = computeTypeHash("fn:" + fn.mangleName);
    } else {
        // ABI 29 的普通函数维持既有编码
        fn.mangleName = std::string(fn.isReceiverFunc ? "FR" : "F") + std::to_string(fn.funcParamTypes.size()) + "_";
        for (size_t i = 0; i < fn.funcParamTypes.size(); ++i)
            fn.mangleName += (i ? "_" : "") + get(fn.funcParamTypes[i]).mangleName;
        fn.mangleName += "_R_" + get(returnType).mangleName;
        fn.typeHash = computeTypeHash("fn:" + fn.name);
    }
    m_funcCache.emplace(std::move(key), id);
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
    bool hasCondRefs = false;
    std::vector<uint32_t> refOffsets;
    std::vector<GcSubFieldInfo> subFields;

    if (fields.empty()) {
        m_types[structId].isEmptyStruct = true;
        m_types[structId].size = maxAlign;
        m_types[structId].align = maxAlign;
        m_types[structId].hasRefs = false;
        m_types[structId].hasConditionalRefs = false;
        m_types[structId].fields.clear();
        m_types[structId].refOffsets.clear();
        m_types[structId].subFields.clear();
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
            if (fInfo.hasConditionalRefs || fInfo.kind == TypeKind::InlineArray || !fInfo.subFields.empty()) {
                if (fInfo.hasConditionalRefs) {
                    hasCondRefs = true;
                }
                if (fInfo.kind == TypeKind::InlineArray) {
                    subFields.push_back(GcSubFieldInfo{offset, fInfo.arrayLen, fInfo.elemStride, fInfo.elemType});
                } else {
                    subFields.push_back(GcSubFieldInfo{offset, 1u, 0u, f.type});
                }
            } else {
                for (uint32_t ro : fInfo.refOffsets) {
                    refOffsets.push_back(offset + ro);
                }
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
    m_types[structId].hasConditionalRefs = hasCondRefs;
    m_types[structId].refOffsets = std::move(refOffsets);
    m_types[structId].subFields = std::move(subFields);
    m_types[structId].fields = std::move(fields);
}

TypeId TypeTable::reserveEnum(const std::string& displayName, const std::string& mangleName, bool isPayload, bool isLocal) {
    TypeId id = static_cast<TypeId>(m_types.size());
    TypeInfo ti;
    ti.id = id;
    ti.kind = TypeKind::Enum;
    ti.name = displayName;
    ti.mangleName = mangleName;
    ti.typeHash = computeTypeHash("enum:" + mangleName);
    ti.isPayloadEnum = isPayload;
    ti.isLocal = isLocal;
    ti.size = 4u;
    ti.align = 4u;
    ti.hasRefs = false;
    ti.hasConditionalRefs = false;
    m_types.push_back(std::move(ti));
    return id;
}

void TypeTable::finalizeEnumLayout(TypeId enumId, std::vector<EnumVariantLayoutInfo> variants) {
    if (enumId == INVALID_TYPE_ID || enumId >= m_types.size()) {
        return;
    }
    bool hasPayload = false;
    for (const auto& v : variants) {
        if (!v.fields.empty()) {
            hasPayload = true;
            break;
        }
    }
    m_types[enumId].isPayloadEnum = hasPayload;
    if (!hasPayload) {
        m_types[enumId].size = 4u;
        m_types[enumId].align = 4u;
        m_types[enumId].hasRefs = false;
        m_types[enumId].hasConditionalRefs = false;
        m_types[enumId].enumUnionOffset = 0u;
        m_types[enumId].enumUnionSize = 0u;
        m_types[enumId].fields.clear();
        m_types[enumId].enumVariants = std::move(variants);
        return;
    }

    uint32_t unionAlign = 4u;
    uint32_t unionSize = 1u;
    bool anyRefs = false;
    for (auto& v : variants) {
        v.refOffsets.clear();
        v.subFields.clear();
        v.hasRefs = false;
        v.hasConditionalRefs = false;
        if (v.fields.empty()) {
            v.size = 0u;
            v.align = 1u;
            continue;
        }
        uint32_t vMaxAlign = 1u;
        uint32_t vOff = 0u;
        for (auto& vf : v.fields) {
            const TypeInfo& fi = get(vf.type);
            uint32_t fa = (fi.align > 0u) ? fi.align : 1u;
            vMaxAlign = std::max(vMaxAlign, fa);
            vOff = alignUpU32(vOff, fa);
            vf.offsetInVariant = vOff;
            if (fi.hasRefs) {
                v.hasRefs = true;
                anyRefs = true;
                if (fi.hasConditionalRefs || fi.kind == TypeKind::InlineArray || !fi.subFields.empty()) {
                    v.hasConditionalRefs = true;
                    if (fi.kind == TypeKind::InlineArray) {
                        v.subFields.push_back(GcSubFieldInfo{vOff, fi.arrayLen, fi.elemStride, fi.elemType});
                    } else {
                        v.subFields.push_back(GcSubFieldInfo{vOff, 1u, 0u, vf.type});
                    }
                } else {
                    for (uint32_t ro : fi.refOffsets) {
                        v.refOffsets.push_back(vOff + ro);
                    }
                }
            }
            vOff += fi.size;
        }
        v.align = vMaxAlign;
        v.size = std::max<uint32_t>(1u, alignUpU32(vOff, vMaxAlign));
        unionAlign = std::max(unionAlign, v.align);
        unionSize = std::max(unionSize, v.size);
    }

    uint32_t unionOffset = alignUpU32(4u, unionAlign);
    uint32_t totalSize = alignUpU32(unionOffset + unionSize, unionAlign);

    std::vector<StructFieldInfo> flatFields;
    for (auto& v : variants) {
        for (uint32_t& ro : v.refOffsets) {
            ro += unionOffset;
        }
        for (auto& sf : v.subFields) {
            sf.offset += unionOffset;
        }
        for (auto& vf : v.fields) {
            vf.offsetInEnum = unionOffset + vf.offsetInVariant;
            vf.physicalFieldIndex = static_cast<uint32_t>(flatFields.size());
            flatFields.push_back(StructFieldInfo{v.name + "." + vf.name, vf.type, vf.offsetInEnum, 0u, true, false});
        }
    }

    m_types[enumId].size = totalSize;
    m_types[enumId].align = unionAlign;
    m_types[enumId].hasRefs = anyRefs;
    m_types[enumId].hasConditionalRefs = anyRefs;
    m_types[enumId].enumUnionOffset = unionOffset;
    m_types[enumId].enumUnionSize = unionSize;
    m_types[enumId].fields = std::move(flatFields);
    m_types[enumId].enumVariants = std::move(variants);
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

TypeId TypeTable::reserveClosureEnv(const std::string& displayName, const std::string& mangleName) {
    TypeId id = reserveClass(displayName, mangleName, false, false, false, false, true);
    m_types[id].isClosureEnv = true;
    return id;
}

TypeId TypeTable::createSharedGenericView(TypeId canonicalId, const std::string& displayName, const std::string& genericBaseName, std::vector<TypeId> displayArgs, std::vector<bool> argIsShared) {
    TypeInfo view = get(canonicalId);
    TypeId id = static_cast<TypeId>(m_types.size());
    view.id = id;
    view.name = displayName;
    view.runtimeName.clear();
    view.genericBaseName = genericBaseName;
    view.genericDisplayArgs = std::move(displayArgs);
    view.genericArgIsShared = std::move(argIsShared);
    view.canonicalTypeId = canonicalId;
    m_types.push_back(std::move(view));
    return id;
}

void TypeTable::setGenericMetadata(TypeId id, std::string genericBaseName, std::string runtimeName, std::vector<TypeId> displayArgs, std::vector<bool> argIsShared, std::string declMangle, std::vector<bool> identityErased) {
    if (!isValid(id)) {
        return;
    }
    m_types[id].genericBaseName = std::move(genericBaseName);
    m_types[id].runtimeName = std::move(runtimeName);
    m_types[id].genericDisplayArgs = std::move(displayArgs);
    m_types[id].genericArgIsShared = std::move(argIsShared);
    if (!declMangle.empty()) {
        m_types[id].genericDeclMangle = std::move(declMangle);
    }
    if (!identityErased.empty()) {
        m_types[id].genericIdentityErased = std::move(identityErased);
    }
}

std::string TypeTable::stripPrivateFileTag(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (i + 2 < s.size() && s[i] == '$' && s[i + 1] == 'f' && std::isdigit(static_cast<unsigned char>(s[i + 2]))) {
            size_t j = i + 2;
            while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) {
                ++j;
            }
            if (j == s.size() || s[j] == '.' || s[j] == '$' || s[j] == '<' || s[j] == '>' || s[j] == ',' || s[j] == '?') {
                i = j;
                continue;
            }
        }
        out.push_back(s[i]);
        ++i;
    }
    return out;
}

std::string TypeTable::logicalTypeKey(TypeId id, bool stripPriv, LogicalTypeOverrideFn overrideFn, void* overrideCtx) const {
    if (!isValid(id)) {
        return "<invalid>";
    }
    std::string overridden;
    if (overrideFn != nullptr && overrideFn(overrideCtx, id, stripPriv, overridden)) {
        return overridden;
    }
    const TypeInfo& ti = get(id);
    switch (ti.kind) {
    case TypeKind::Nullable:
        return logicalTypeKey(ti.elemType, stripPriv, overrideFn, overrideCtx) + "?";
    case TypeKind::InlineArray:
        return "InlineArray<" + logicalTypeKey(ti.elemType, stripPriv, overrideFn, overrideCtx) + "," + std::to_string(ti.arrayLen) + ">";
    case TypeKind::Range:
        return "Range<" + logicalTypeKey(ti.elemType, stripPriv, overrideFn, overrideCtx) + ">";
    case TypeKind::RawArray:
        return "RawArray<" + logicalTypeKey(ti.elemType, stripPriv, overrideFn, overrideCtx) + ">";
    case TypeKind::Function: {
        std::string s = std::string(ti.isSuspend ? "suspend " : "") + (ti.isReceiverFunc ? "recv(" : "(");
        for (size_t i = 0; i < ti.funcParamTypes.size(); ++i) {
            if (i > 0) {
                s += ",";
            }
            s += logicalTypeKey(ti.funcParamTypes[i], stripPriv, overrideFn, overrideCtx);
        }
        s += ")->" + logicalTypeKey(ti.funcReturnType, stripPriv, overrideFn, overrideCtx);
        // 整个函数单独定界，区分函数可空与返回值可空
        return "(" + s + ")";
    }
    default:
        break;
    }
    if (ti.kind == TypeKind::Class && ti.isBuiltinArray) {
        return "std.Array<" + logicalTypeKey(builtinArrayElemType(id), stripPriv, overrideFn, overrideCtx) + ">";
    }
    if (!ti.genericBaseName.empty()) {
        std::string base = !ti.genericDeclMangle.empty() ? ti.genericDeclMangle : (!ti.mangleName.empty() ? ti.mangleName.substr(0, ti.mangleName.find('$')) : ti.genericBaseName);
        if (stripPriv) {
            base = stripPrivateFileTag(base);
        }
        std::string s = base + "<";
        for (size_t i = 0; i < ti.genericDisplayArgs.size(); ++i) {
            if (i > 0) {
                s += ",";
            }
            s += logicalTypeKey(ti.genericDisplayArgs[i], stripPriv, overrideFn, overrideCtx);
        }
        s += ">";
        return s;
    }
    std::string raw = ti.mangleName.empty() ? ti.name : ti.mangleName;
    return stripPriv ? stripPrivateFileTag(raw) : raw;
}

TypeId TypeTable::canonicalOf(TypeId id) const {
    if (!isValid(id)) {
        return id;
    }
    const TypeInfo& ti = m_types[id];
    if (ti.canonicalTypeId != INVALID_TYPE_ID) {
        return ti.canonicalTypeId;
    }
    return id;
}

const std::string& TypeTable::runtimeNameOf(TypeId id) const {
    const TypeInfo& ti = get(id);
    if (!ti.runtimeName.empty()) {
        return ti.runtimeName;
    }
    return ti.name;
}

void TypeTable::finalizeClassLayout(TypeId classId, std::vector<StructFieldInfo> fields) {
    if (classId == INVALID_TYPE_ID || classId >= m_types.size()) {
        return;
    }
    if (m_types[classId].isBuiltinArray) {
        setBuiltinArrayElem(classId, m_types[classId].elemType);
        return;
    }
    // 堆对象头：16B YkObjHeader + 4B uint32_t 身份哈希
    uint32_t offset = 20u;
    uint32_t maxAlign = 8u;
    std::vector<uint32_t> heapRefs;
    std::vector<GcSubFieldInfo> subFields;
    for (auto& f : fields) {
        const TypeInfo& fInfo = get(f.type);
        uint32_t fAlign = std::max<uint32_t>({1u, fInfo.align, f.explicitAlign});
        maxAlign = std::max(maxAlign, fAlign);
        offset = alignUpU32(offset, fAlign);
        f.offset = offset;
        if (fInfo.hasRefs) {
            if (fInfo.hasConditionalRefs || fInfo.kind == TypeKind::InlineArray || !fInfo.subFields.empty()) {
                if (fInfo.kind == TypeKind::InlineArray) {
                    subFields.push_back(GcSubFieldInfo{offset, fInfo.arrayLen, fInfo.elemStride, fInfo.elemType});
                } else {
                    subFields.push_back(GcSubFieldInfo{offset, 1u, 0u, f.type});
                }
            } else {
                for (uint32_t ro : fInfo.refOffsets) {
                    heapRefs.push_back(offset + ro);
                }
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
    m_types[classId].subFields = std::move(subFields);
    m_types[classId].fields = std::move(fields);
}

void TypeTable::setBuiltinArrayElem(TypeId classId, TypeId elemType) {
    if (classId == INVALID_TYPE_ID || classId >= m_types.size() || !isValid(elemType)) {
        return;
    }
    const TypeInfo& elemInfo = get(elemType);
    uint32_t eAlign = (elemInfo.align > 0u) ? elemInfo.align : 1u;
    uint32_t eSize = elemInfo.size;
    TypeInfo& ti = m_types[classId];
    ti.isBuiltinArray = true;
    ti.elemType = elemType;
    ti.elemStride = alignUpU32(eSize, eAlign);
    ti.heapSize = 24u;
    ti.heapAlign = std::max<uint32_t>(8u, eAlign);
    ti.heapRefOffsets.clear();
    ti.subFields.clear();
    ti.fields.clear();
}

TypeId TypeTable::builtinArrayElemType(TypeId id) const {
    if (!isValid(id)) {
        return INVALID_TYPE_ID;
    }
    const TypeInfo& ti = get(id);
    if (!ti.genericDisplayArgs.empty()) {
        return ti.genericDisplayArgs[0];
    }
    return ti.elemType;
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

void TypeTable::markIntersectionBound(TypeId typeId) {
    if (typeId == INVALID_TYPE_ID || typeId >= m_types.size()) {
        return;
    }
    m_types[typeId].isIntersectionBound = true;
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

void TypeTable::setTypeBaseVTable(TypeId typeId, uint32_t toStringFn, uint32_t hashCodeFn, uint32_t equalsFn) {
    if (typeId == INVALID_TYPE_ID || typeId >= m_types.size()) {
        return;
    }
    auto& ti = m_types[typeId];
    ti.hasBaseVTable = true;
    ti.baseVTable[0] = toStringFn;
    ti.baseVTable[1] = hashCodeFn;
    ti.baseVTable[2] = equalsFn;
}

void TypeTable::setTypeITable(TypeId typeId, std::vector<ITableInfo> itable) {
    if (typeId == INVALID_TYPE_ID || typeId >= m_types.size()) {
        return;
    }
    m_types[typeId].itable = std::move(itable);
}

void TypeTable::refreshCompositeLayouts() {
    const size_t maxPasses = m_types.size() + 4u;
    for (size_t pass = 0; pass < maxPasses; ++pass) {
        bool changed = false;
        for (TypeId tid = 1; tid < static_cast<TypeId>(m_types.size()); ++tid) {
            const TypeInfo before = m_types[tid];
            TypeKind k = before.kind;
            if (k == TypeKind::InlineArray) {
                TypeId et = m_types[tid].elemType;
                uint32_t len = m_types[tid].arrayLen;
                const TypeInfo& elemInfo = get(et);
                uint32_t elemSize = (elemInfo.size > 0u) ? elemInfo.size : 1u;
                uint32_t elemAlign = (elemInfo.align > 0u) ? elemInfo.align : 1u;
                m_types[tid].elemStride = elemSize;
                m_types[tid].size = elemSize * len;
                m_types[tid].align = elemAlign;
                m_types[tid].hasRefs = elemInfo.hasRefs;
                m_types[tid].hasConditionalRefs = elemInfo.hasConditionalRefs;
                m_types[tid].refOffsets.clear();
                m_types[tid].subFields.clear();
                if (elemInfo.hasRefs && !elemInfo.hasConditionalRefs) {
                    if (!elemInfo.refOffsets.empty()) {
                        m_types[tid].refOffsets.reserve(static_cast<size_t>(len) * elemInfo.refOffsets.size());
                        for (uint32_t i = 0; i < len; ++i) {
                            uint32_t baseOff = i * elemSize;
                            for (uint32_t ro : elemInfo.refOffsets) {
                                m_types[tid].refOffsets.push_back(baseOff + ro);
                            }
                        }
                    }
                    if (!elemInfo.subFields.empty()) {
                        m_types[tid].subFields.push_back(GcSubFieldInfo{0u, len, elemSize, et});
                    }
                }
            } else if (k == TypeKind::Nullable) {
                TypeId et = m_types[tid].elemType;
                const TypeInfo& inner = get(et);
                if (isReference(et)) {
                    m_types[tid].isNullableValue = false;
                    m_types[tid].size = 8u;
                    m_types[tid].align = 8u;
                    m_types[tid].hasRefs = true;
                    m_types[tid].hasConditionalRefs = false;
                } else if (inner.kind == TypeKind::Unit) {
                    m_types[tid].isNullableValue = true;
                    m_types[tid].nullableHasOffset = 0u;
                    m_types[tid].size = 1u;
                    m_types[tid].align = 1u;
                    m_types[tid].hasRefs = false;
                    m_types[tid].hasConditionalRefs = false;
                } else {
                    uint32_t innerSize = (inner.size > 0u) ? inner.size : 1u;
                    uint32_t innerAlign = (inner.align > 0u) ? inner.align : 1u;
                    m_types[tid].isNullableValue = true;
                    m_types[tid].nullableHasOffset = innerSize;
                    m_types[tid].align = innerAlign;
                    m_types[tid].size = alignUpU32(innerSize + 1u, innerAlign);
                    m_types[tid].hasRefs = inner.hasRefs;
                    m_types[tid].hasConditionalRefs = inner.hasRefs;
                }
            } else if (k == TypeKind::Struct) {
                finalizeStructLayout(tid, m_types[tid].fields);
            } else if (k == TypeKind::Enum) {
                finalizeEnumLayout(tid, m_types[tid].enumVariants);
            } else if (k == TypeKind::Class) {
                finalizeClassLayout(tid, m_types[tid].fields);
            } else {
                continue;
            }
            const TypeInfo& after = m_types[tid];
            if (after.size != before.size || after.align != before.align || after.elemStride != before.elemStride || after.nullableHasOffset != before.nullableHasOffset || after.heapSize != before.heapSize ||
                after.heapAlign != before.heapAlign || after.hasRefs != before.hasRefs || after.hasConditionalRefs != before.hasConditionalRefs || after.refOffsets != before.refOffsets || after.heapRefOffsets != before.heapRefOffsets ||
                after.subFields.size() != before.subFields.size()) {
                changed = true;
            } else {
                for (size_t si = 0; si < after.subFields.size(); ++si) {
                    if (after.subFields[si].offset != before.subFields[si].offset || after.subFields[si].count != before.subFields[si].count || after.subFields[si].stride != before.subFields[si].stride ||
                        after.subFields[si].type != before.subFields[si].type) {
                        changed = true;
                        break;
                    }
                }
            }
        }
        if (!changed) {
            break;
        }
    }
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
    const TypeInfo& ti = get(id);
    if (ti.kind == TypeKind::Nullable) {
        return ti.isNullableValue;
    }
    if (ti.kind == TypeKind::Enum) {
        return ti.isPayloadEnum;
    }
    return ti.kind == TypeKind::Struct || ti.kind == TypeKind::InlineArray || ti.kind == TypeKind::Range || ti.kind == TypeKind::TypeWitness;
}

bool TypeTable::isReference(TypeId id) const {
    const TypeInfo& ti = get(id);
    if (ti.kind == TypeKind::Nullable) {
        return !ti.isNullableValue;
    }
    return ti.kind == TypeKind::String || ti.kind == TypeKind::AnyRef || ti.kind == TypeKind::NativeHandle || ti.kind == TypeKind::Interface || ti.kind == TypeKind::Class || ti.kind == TypeKind::Function || ti.kind == TypeKind::RawArray;
}

bool TypeTable::isNullable(TypeId id) const {
    TypeKind k = get(id).kind;
    return k == TypeKind::Nullable || k == TypeKind::NullableNothing;
}

bool TypeTable::isNullableRef(TypeId id) const {
    const TypeInfo& ti = get(id);
    return (ti.kind == TypeKind::Nullable && !ti.isNullableValue) || ti.kind == TypeKind::NullableNothing;
}

bool TypeTable::isNullableValue(TypeId id) const {
    const TypeInfo& ti = get(id);
    return ti.kind == TypeKind::Nullable && ti.isNullableValue;
}

TypeId TypeTable::unwrapNullable(TypeId id) const {
    const TypeInfo& ti = get(id);
    if (ti.kind == TypeKind::Nullable) {
        return ti.elemType;
    }
    if (ti.kind == TypeKind::NullableNothing) {
        return m_nothing;
    }
    return id;
}

bool TypeTable::hasReferences(TypeId id) const {
    return get(id).hasRefs;
}

bool TypeTable::hasConditionalReferences(TypeId id) const {
    return get(id).hasConditionalRefs;
}

bool TypeTable::isSubtype(TypeId sub, TypeId sup) const {
    if (sub == INVALID_TYPE_ID || sup == INVALID_TYPE_ID) {
        return false;
    }
    if (sub == sup || sub == m_nothing) {
        return true;
    }
    if (sub == m_nullableNothing) {
        return isNullable(sup);
    }
    const TypeInfo& supInfo = get(sup);
    if (supInfo.kind == TypeKind::Nullable) {
        TypeId subBase = isNullable(sub) ? unwrapNullable(sub) : sub;
        return isSubtype(subBase, supInfo.elemType);
    }
    const TypeInfo& subInfo = get(sub);
    if (subInfo.kind == TypeKind::Nullable || subInfo.kind == TypeKind::NullableNothing) {
        return false;
    }
    if (isReference(sub) && sup == m_anyRef) {
        return true;
    }
    if ((subInfo.kind == TypeKind::Class || subInfo.kind == TypeKind::Interface || subInfo.kind == TypeKind::String) && supInfo.kind == TypeKind::Interface) {
        if (supInfo.isIntersectionBound) {
            if (supInfo.implementedInterfaces.empty()) {
                return true;
            }
            for (TypeId reqIface : supInfo.implementedInterfaces) {
                if (!isSubtype(sub, reqIface)) {
                    return false;
                }
            }
            return true;
        }
        TypeId supCanon = canonicalOf(sup);
        for (TypeId iid : subInfo.implementedInterfaces) {
            if (iid == sup || (sup == supCanon && canonicalOf(iid) == sup)) {
                return true;
            }
        }
    }
    // Scope.(P1...) -> R 与 (Scope, P1...) -> R 在类型系统与 ABI 上互相兼容，但 suspend 与非 suspend 严格不互通
    if (subInfo.kind == TypeKind::Function && supInfo.kind == TypeKind::Function) {
        if (subInfo.isSuspend == supInfo.isSuspend && subInfo.funcReturnType == supInfo.funcReturnType && subInfo.funcParamTypes == supInfo.funcParamTypes) {
            return true;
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

std::string TypeTable::hostTypeSigOf(TypeId id) const {
    if (!isValid(id)) {
        return "<invalid>";
    }
    const TypeInfo& ti = get(id);
    switch (ti.kind) {
    case TypeKind::Unit:
        return "Unit";
    case TypeKind::Nothing:
        return "Nothing";
    case TypeKind::NullableNothing:
        return "Nothing?";
    case TypeKind::Boolean:
        return "Boolean";
    case TypeKind::I8:
        return "Byte";
    case TypeKind::I16:
        return "Short";
    case TypeKind::I32:
        return "Int";
    case TypeKind::I64:
        return "Long";
    case TypeKind::U8:
        return "UByte";
    case TypeKind::U16:
        return "UShort";
    case TypeKind::U32:
        return "UInt";
    case TypeKind::U64:
        return "ULong";
    case TypeKind::NInt:
        return "NInt";
    case TypeKind::NUInt:
        return "NUInt";
    case TypeKind::F32:
        return "Float";
    case TypeKind::F64:
        return "Double";
    case TypeKind::Char:
        return "Char";
    case TypeKind::String:
        return "String";
    case TypeKind::AnyRef:
        return "AnyRef";
    case TypeKind::NativeHandle:
        return "NativeHandle";
    case TypeKind::Nullable: {
        std::string inner = hostTypeSigOf(ti.elemType);
        if (isValid(ti.elemType) && get(ti.elemType).kind == TypeKind::Function) {
            return "(" + inner + ")?";
        }
        return inner + "?";
    }
    case TypeKind::InlineArray:
        return "InlineArray<" + hostTypeSigOf(ti.elemType) + "," + std::to_string(ti.arrayLen) + ">";
    case TypeKind::RawArray:
        return "RawArray<" + hostTypeSigOf(ti.elemType) + ">";
    case TypeKind::Range:
        return "Range<" + hostTypeSigOf(ti.elemType) + ">";
    case TypeKind::Function: {
        std::string s = ti.isSuspend ? "SuspendFn(" : "Fn(";
        for (size_t i = 0; i < ti.funcParamTypes.size(); ++i) {
            if (i > 0) {
                s += ",";
            }
            s += hostTypeSigOf(ti.funcParamTypes[i]);
        }
        s += ")->" + hostTypeSigOf(ti.funcReturnType);
        return s;
    }
    default:
        break;
    }
    if (ti.kind == TypeKind::Class && ti.isBuiltinArray) {
        return "Array<" + hostTypeSigOf(builtinArrayElemType(id)) + ">";
    }
    if (!ti.genericBaseName.empty()) {
        std::string base = ti.mangleName.empty() ? ti.genericBaseName : ti.mangleName.substr(0, ti.mangleName.find('$'));
        std::string s = base + "<";
        for (size_t i = 0; i < ti.genericDisplayArgs.size(); ++i) {
            if (i > 0) {
                s += ",";
            }
            s += hostTypeSigOf(ti.genericDisplayArgs[i]);
        }
        s += ">";
        return s;
    }
    if (!ti.mangleName.empty()) {
        return ti.mangleName.substr(0, ti.mangleName.find("$f"));
    }
    return ti.name;
}

namespace {

uint8_t callbackRuntimeTypeKind(const TypeTable& types, TypeId id) {
    switch (types.get(id).kind) {
    case TypeKind::Unit:
        return 0u; // YK_TYPE_UNIT
    case TypeKind::Boolean:
        return 1u; // YK_TYPE_BOOL
    case TypeKind::I8:
        return 2u; // YK_TYPE_I8
    case TypeKind::I16:
        return 3u; // YK_TYPE_I16
    case TypeKind::I32:
        return 4u; // YK_TYPE_I32
    case TypeKind::I64:
    case TypeKind::NInt:
        return 5u; // YK_TYPE_I64
    case TypeKind::U8:
        return 6u; // YK_TYPE_U8
    case TypeKind::U16:
        return 7u; // YK_TYPE_U16
    case TypeKind::U32:
        return 8u; // YK_TYPE_U32
    case TypeKind::U64:
    case TypeKind::NUInt:
        return 9u; // YK_TYPE_U64
    case TypeKind::F32:
        return 10u; // YK_TYPE_F32
    case TypeKind::F64:
        return 11u; // YK_TYPE_F64
    case TypeKind::Char:
        return 12u; // YK_TYPE_CHAR
    case TypeKind::Struct:
        return 14u; // YK_TYPE_STRUCT
    default:
        return 0u;
    }
}

bool collectArm64HfaElements(const TypeTable& types, TypeId id, uint8_t& ioElemKind, uint32_t& ioCount) {
    if (!types.isValid(id)) {
        return false;
    }
    const TypeInfo& ti = types.get(id);
    if (ti.kind == TypeKind::F32 || ti.kind == TypeKind::F64) {
        uint8_t ek = (ti.kind == TypeKind::F32) ? 1u : 2u;
        if (ioElemKind == 0u) {
            ioElemKind = ek;
        } else if (ioElemKind != ek) {
            return false;
        }
        ioCount += 1u;
        return ioCount <= 4u;
    }
    if (ti.kind == TypeKind::InlineArray) {
        if (ti.arrayLen == 0u || ti.arrayLen > 4u) {
            return false;
        }
        for (uint32_t i = 0u; i < ti.arrayLen; ++i) {
            if (!collectArm64HfaElements(types, ti.elemType, ioElemKind, ioCount)) {
                return false;
            }
        }
        return true;
    }
    if (ti.kind == TypeKind::Struct) {
        if (ti.fields.empty()) {
            return false;
        }
        for (const auto& f : ti.fields) {
            if (!collectArm64HfaElements(types, f.type, ioElemKind, ioCount)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

void classifyArm64HfaType(const TypeTable& types, TypeId id, uint8_t& outKind, uint8_t& outCount) {
    outKind = 0u;
    outCount = 0u;
    if (!types.isValid(id) || types.get(id).kind != TypeKind::Struct) {
        return;
    }
    uint8_t ek = 0u;
    uint32_t cnt = 0u;
    if (!collectArm64HfaElements(types, id, ek, cnt) || cnt == 0u) {
        return;
    }
    uint32_t elemSz = (ek == 1u) ? 4u : 8u;
    if (((ek == 1u && cnt <= 4u) || (ek == 2u && cnt <= 2u)) && types.sizeOf(id) == cnt * elemSz) {
        outKind = ek;
        outCount = static_cast<uint8_t>(cnt);
    }
}

} // namespace

ComputedCallbackSig computeCallbackSigDesc(const TypeTable& types, TypeId funcType) {
    ComputedCallbackSig out;
    if (!types.isValid(funcType) || types.get(funcType).kind != TypeKind::Function) {
        return out;
    }
    const TypeInfo& fti = types.get(funcType);
    TypeId rt = fti.funcReturnType;
    out.retRuntimeKind = callbackRuntimeTypeKind(types, rt);
    if (types.isValid(rt) && rt != types.unitType()) {
        uint32_t rsz = types.sizeOf(rt);
        uint32_t ral = types.alignOf(rt);
        out.retSize = static_cast<uint16_t>(rsz > 0u ? rsz : 1u);
        out.retAlign = static_cast<uint8_t>(ral > 0u ? ral : 1u);
        classifyArm64HfaType(types, rt, out.retHfaKind, out.retHfaCount);
    }

    uint32_t curOff = 0u;
    uint32_t maxAlign = 1u;
    out.params.reserve(fti.funcParamTypes.size());
    for (TypeId pt : fti.funcParamTypes) {
        uint32_t sz = types.sizeOf(pt);
        uint32_t al = types.alignOf(pt);
        if (sz == 0u) {
            sz = 1u;
        }
        if (al == 0u) {
            al = 1u;
        }
        if (al > maxAlign) {
            maxAlign = al;
        }
        curOff = (curOff + al - 1u) & ~(al - 1u);
        ComputedCallbackParam cp;
        cp.runtimeKind = callbackRuntimeTypeKind(types, pt);
        classifyArm64HfaType(types, pt, cp.hfaKind, cp.hfaCount);
        cp.align = static_cast<uint8_t>(al);
        cp.size = static_cast<uint16_t>(sz);
        cp.frameOffset = static_cast<uint16_t>(curOff);
        out.params.push_back(cp);
        curOff += sz;
    }
    out.argsFrameAlign = static_cast<uint16_t>(maxAlign);
    out.argsFrameSize = fti.funcParamTypes.empty() ? 0u : static_cast<uint16_t>((curOff + maxAlign - 1u) & ~(maxAlign - 1u));
    return out;
}

} // namespace yk
