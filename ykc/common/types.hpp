#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace yk {

using TypeId = uint32_t;
constexpr TypeId INVALID_TYPE_ID = 0;
constexpr uint32_t INVALID_LIR_ID = 0xFFFFFFFFu;

enum class ExternalParamMode : uint8_t {
    Value = 0,
    Ptr = 1,
    MutPtr = 2,
    WStr = 3,
    CStr = 4,
    PtrArray = 5,
    MutPtrArray = 6,
    PtrSlice = 7,
    MutPtrSlice = 8
};

enum class TypeKind : uint8_t {
    Invalid = 0,
    Unit,
    Nothing,
    Boolean,
    I8,
    I16,
    I32,
    I64,
    U8,
    U16,
    U32,
    U64,
    NInt,
    NUInt,
    F32,
    F64,
    Char,
    String,
    AnyRef,
    NativeHandle,
    Interface,
    Class,
    Struct,
    InlineArray,
    Range,
    Enum,
    Nullable,
    NullableNothing,
    Function,
    RawArray,
    TypeWitness
};

struct GcSubFieldInfo {
    uint32_t offset = 0;
    uint32_t count = 1;
    uint32_t stride = 0;
    TypeId type = INVALID_TYPE_ID;
};

struct EnumVariantFieldInfo {
    std::string name;
    TypeId type = INVALID_TYPE_ID;
    uint32_t offsetInVariant = 0;
    uint32_t offsetInEnum = 0;
    uint32_t physicalFieldIndex = 0;
};

struct EnumVariantLayoutInfo {
    std::string name;
    uint32_t ordinal = 0;
    uint32_t size = 0;
    uint32_t align = 1;
    bool hasRefs = false;
    bool hasConditionalRefs = false;
    std::vector<uint32_t> refOffsets;
    std::vector<GcSubFieldInfo> subFields;
    std::vector<EnumVariantFieldInfo> fields;
};

struct ITableInfo {
    uint64_t ifaceTypeHash = 0;
    std::vector<uint32_t> methodFuncIds;
};

struct StructFieldInfo {
    std::string name;
    TypeId type = INVALID_TYPE_ID;
    uint32_t offset = 0;
    uint32_t explicitAlign = 0;
    bool isVal = true;
    bool isPrimaryParam = false;
};

struct TypeInfo {
    TypeId id = INVALID_TYPE_ID;
    TypeKind kind = TypeKind::Invalid;
    std::string name;
    std::string runtimeName;
    std::string mangleName;
    uint64_t typeHash = 0;
    uint64_t equalityKey = 0;
    uint64_t equalityParamMask = 0;
    // 泛型实例元数据（B3-5 共享/特化）
    std::string genericBaseName;
    std::string genericDeclMangle;
    std::string declarationModule;
    std::string projectionSig;
    std::vector<TypeId> genericDisplayArgs;
    std::vector<bool> genericArgIsShared;
    std::vector<bool> genericIdentityErased;
    TypeId canonicalTypeId = INVALID_TYPE_ID;
    uint32_t size = 0;
    uint32_t align = 1;
    bool hasRefs = false;
    bool hasConditionalRefs = false;
    std::vector<uint32_t> refOffsets;
    std::vector<GcSubFieldInfo> subFields;

    // InlineArray / Range / Nullable 元素类型与长度
    TypeId elemType = INVALID_TYPE_ID;
    uint32_t arrayLen = 0;
    uint32_t elemStride = 0;
    bool isNullableValue = false;
    uint32_t nullableHasOffset = 0;

    // Enum 布局与变体元数据
    bool isPayloadEnum = false;
    uint32_t enumUnionOffset = 0;
    uint32_t enumUnionSize = 0;
    std::vector<EnumVariantLayoutInfo> enumVariants;

    // Struct / Class / Interface 元数据
    bool isDataStruct = false;
    bool isEmptyStruct = false;
    uint32_t explicitAlign = 0;
    std::vector<StructFieldInfo> fields;

    // Class 堆布局与面向对象元数据
    uint32_t heapSize = 0;
    uint32_t heapAlign = 8;
    std::vector<uint32_t> heapRefOffsets;
    bool isDataClass = false;
    bool isBuiltinArray = false;
    bool isObject = false;
    bool isCompanion = false;
    bool isAnonymous = false;
    bool isLocal = false;
    bool isClosureEnv = false;
    bool isSealed = false;
    bool isFunInterface = false;
    bool isIntersectionBound = false;
    std::vector<TypeId> implementedInterfaces;
    std::vector<uint64_t> interfaceTypeHashes;
    bool hasBaseVTable = false;
    uint32_t baseVTable[3] = {INVALID_LIR_ID, INVALID_LIR_ID, INVALID_LIR_ID};
    std::vector<ITableInfo> itable;

    // Function 类型元数据
    bool isReceiverFunc = false;
    bool isSuspend = false;
    std::vector<TypeId> funcParamTypes;
    TypeId funcReturnType = INVALID_TYPE_ID;
};

class TypeTable {
public:
    TypeTable();

    TypeId invalidType() const {
        return INVALID_TYPE_ID;
    }
    TypeId unitType() const {
        return m_unit;
    }
    TypeId nothingType() const {
        return m_nothing;
    }
    TypeId nullableNothingType() const {
        return m_nullableNothing;
    }
    TypeId booleanType() const {
        return m_boolean;
    }
    TypeId byteType() const {
        return m_i8;
    }
    TypeId shortType() const {
        return m_i16;
    }
    TypeId intType() const {
        return m_i32;
    }
    TypeId longType() const {
        return m_i64;
    }
    TypeId ubyteType() const {
        return m_u8;
    }
    TypeId ushortType() const {
        return m_u16;
    }
    TypeId uintType() const {
        return m_u32;
    }
    TypeId ulongType() const {
        return m_u64;
    }
    TypeId nintType() const {
        return m_nint;
    }
    TypeId nuintType() const {
        return m_nuint;
    }
    TypeId floatType() const {
        return m_f32;
    }
    TypeId doubleType() const {
        return m_f64;
    }
    TypeId charType() const {
        return m_char;
    }
    TypeId stringType() const {
        return m_string;
    }
    TypeId anyRefType() const {
        return m_anyRef;
    }
    TypeId nativeHandleType() const {
        return m_nativeHandle;
    }
    TypeId typeWitnessType() const {
        return m_typeWitness;
    }

    TypeId lookupBuiltin(const std::string& name) const;
    TypeId internArray(TypeId elemType, uint32_t len);
    TypeId internRawArray(TypeId elemType);
    TypeId internRange(TypeId elemType);
    TypeId internNullable(TypeId elemType);
    TypeId internFunction(const std::vector<TypeId>& paramTypes, TypeId returnType, bool isReceiverFunc = false, bool isSuspend = false);
    TypeId reserveStruct(const std::string& name, bool isData, uint32_t explicitAlign, const std::string& mangleName = "");
    void finalizeStructLayout(TypeId structId, std::vector<StructFieldInfo> fields);
    TypeId reserveEnum(const std::string& displayName, const std::string& mangleName, bool isPayload, bool isLocal);
    void finalizeEnumLayout(TypeId enumId, std::vector<EnumVariantLayoutInfo> variants);
    TypeId reserveClass(const std::string& displayName, const std::string& mangleName, bool isData, bool isObject, bool isCompanion, bool isAnonymous, bool isLocal);
    TypeId reserveClosureEnv(const std::string& displayName, const std::string& mangleName);
    TypeId createSharedGenericView(TypeId canonicalId, const std::string& displayName, const std::string& genericBaseName, std::vector<TypeId> displayArgs, std::vector<bool> argIsShared);
    void setGenericMetadata(TypeId id, std::string genericBaseName, std::string runtimeName, std::vector<TypeId> displayArgs, std::vector<bool> argIsShared, std::string declMangle = "", std::vector<bool> identityErased = {});
    static std::string stripPrivateFileTag(const std::string& s);
    using LogicalTypeOverrideFn = bool (*)(void* ctx, TypeId id, bool stripPriv, std::string& outKey);
    std::string logicalTypeKey(TypeId id, bool stripPriv, LogicalTypeOverrideFn overrideFn = nullptr, void* overrideCtx = nullptr) const;
    TypeId canonicalOf(TypeId id) const;
    const std::string& runtimeNameOf(TypeId id) const;
    void finalizeClassLayout(TypeId classId, std::vector<StructFieldInfo> fields);
    void setBuiltinArrayElem(TypeId classId, TypeId elemType);
    TypeId builtinArrayElemType(TypeId id) const;
    TypeId reserveInterface(const std::string& displayName, const std::string& mangleName, bool isSealed, bool isFun, bool isLocal);
    void markIntersectionBound(TypeId typeId);
    void setTypeInterfaces(TypeId typeId, std::vector<TypeId> interfaces);
    void setTypeBaseVTable(TypeId typeId, uint32_t toStringFn, uint32_t hashCodeFn, uint32_t equalsFn);
    void setTypeITable(TypeId typeId, std::vector<ITableInfo> itable);
    void refreshCompositeLayouts();

    const TypeInfo& get(TypeId id) const;
    void setEqualityParamMask(TypeId id, uint64_t mask) {
        m_types.at(id).equalityParamMask = mask;
    }
    void setDispatchIdentity(TypeId id, uint64_t runtimeId, uint64_t equalityKey) {
        m_types.at(id).typeHash = runtimeId;
        m_types.at(id).equalityKey = equalityKey;
    }
    const std::string& nameOf(TypeId id) const;
    uint32_t sizeOf(TypeId id) const;
    uint32_t alignOf(TypeId id) const;
    bool isValid(TypeId id) const;

    bool isSignedInt(TypeId id) const;
    bool isUnsignedInt(TypeId id) const;
    bool isInteger(TypeId id) const;
    bool isFloat(TypeId id) const;
    bool isNumeric(TypeId id) const;
    bool isAggregate(TypeId id) const;
    bool isReference(TypeId id) const;
    bool isNullable(TypeId id) const;
    bool isNullableRef(TypeId id) const;
    bool isNullableValue(TypeId id) const;
    TypeId unwrapNullable(TypeId id) const;
    bool hasReferences(TypeId id) const;
    enum class TypeTraversal {
        Signature,
        Value
    };
    bool containsSuspendValue(TypeId root, TypeTraversal traversal = TypeTraversal::Value) const;
    bool hasConditionalReferences(TypeId id) const;
    bool isSubtype(TypeId sub, TypeId sup) const;
    uint32_t intBitWidth(TypeId id) const;
    std::string hostTypeSigOf(TypeId id) const;
    std::string contextSigOf(TypeId id, const std::function<std::string(TypeId)>& child = {}) const;
    void setDeclarationModule(TypeId id, const std::string& module) {
        m_types.at(id).declarationModule = module;
    }
    void setProjectionSig(TypeId id, const std::string& sig) {
        m_types.at(id).projectionSig = sig;
    }

    const std::vector<TypeInfo>& allTypes() const {
        return m_types;
    }

    static uint64_t computeTypeHash(const std::string& canonicalName);

private:
    TypeId addBuiltin(TypeKind kind, std::string name, uint32_t size, uint32_t align, bool hasRefs);

    std::string encodeType(TypeId id, bool internal, const std::function<std::string(TypeId)>& child) const;
    std::vector<TypeInfo> m_types;
    std::unordered_map<std::string, TypeId> m_builtinsByName;
    std::unordered_map<uint64_t, TypeId> m_arrayCache;
    std::unordered_map<TypeId, TypeId> m_rawArrayCache;
    std::unordered_map<TypeId, TypeId> m_rangeCache;
    std::unordered_map<TypeId, TypeId> m_nullableCache;
    std::unordered_map<std::string, TypeId> m_funcCache;

    TypeId m_unit = INVALID_TYPE_ID;
    TypeId m_nothing = INVALID_TYPE_ID;
    TypeId m_nullableNothing = INVALID_TYPE_ID;
    TypeId m_boolean = INVALID_TYPE_ID;
    TypeId m_i8 = INVALID_TYPE_ID;
    TypeId m_i16 = INVALID_TYPE_ID;
    TypeId m_i32 = INVALID_TYPE_ID;
    TypeId m_i64 = INVALID_TYPE_ID;
    TypeId m_u8 = INVALID_TYPE_ID;
    TypeId m_u16 = INVALID_TYPE_ID;
    TypeId m_u32 = INVALID_TYPE_ID;
    TypeId m_u64 = INVALID_TYPE_ID;
    TypeId m_nint = INVALID_TYPE_ID;
    TypeId m_nuint = INVALID_TYPE_ID;
    TypeId m_f32 = INVALID_TYPE_ID;
    TypeId m_f64 = INVALID_TYPE_ID;
    TypeId m_char = INVALID_TYPE_ID;
    TypeId m_string = INVALID_TYPE_ID;
    TypeId m_anyRef = INVALID_TYPE_ID;
    TypeId m_nativeHandle = INVALID_TYPE_ID;
    TypeId m_typeWitness = INVALID_TYPE_ID;
};

// 只读宿主类型契约与 @Native 强签名元数据（与 runtime.h / aot.h 二进制布局编码对齐）
enum class HostContractTypeKind : uint8_t {
    Struct = 1,
    Enum = 2,
    Class = 3,
    Interface = 4
};

constexpr uint32_t HOST_TYPE_FLAG_POD_VALUE = (1u << 0);
constexpr uint32_t HOST_TYPE_FLAG_HAS_GC_REFS = (1u << 1);
constexpr uint32_t HOST_TYPE_FLAG_HAS_INIT_BLOCK = (1u << 2);
constexpr uint32_t HOST_TYPE_FLAG_HAS_FIELD_DEFAULTS = (1u << 3);
constexpr uint32_t HOST_TYPE_FLAG_HAS_NON_PUBLIC_FIELDS = (1u << 4);
constexpr uint32_t HOST_TYPE_FLAG_HAS_NON_PUBLIC_CTOR = (1u << 5);
constexpr uint32_t HOST_TYPE_FLAG_HAS_CUSTOM_ACCESSORS = (1u << 6);
constexpr uint32_t HOST_TYPE_FLAG_HAS_NON_POD_FIELD = (1u << 7);

struct HostFieldContract {
    std::string name;
    std::string typeSig;
    uint32_t offset = 0;
    uint32_t size = 0;
    uint32_t align = 1;
    bool isMutable = false;
};

struct HostEnumVariantContract {
    std::string name;
    uint32_t ordinal = 0;
    std::vector<HostFieldContract> payloadFields;
};

struct HostCtorContract {
    std::vector<std::string> paramTypeSigs;
    std::string exportSymbolKey;
    bool hasHiddenContext = false;
};

struct HostPropContract {
    std::string name;
    std::string typeSig;
    bool hasPublicSetter = false;
    std::string getterSymbolKey;
    std::string setterSymbolKey;
    bool getterHasHiddenContext = false;
    bool setterHasHiddenContext = false;
};

struct HostMethodContract {
    std::string name;
    std::vector<std::string> paramTypeSigs;
    std::string retTypeSig;
    bool isMutating = false;
    std::string exportSymbolKey;
    bool hasHiddenContext = false;
};

struct HostTypeContract {
    std::string qualifiedName;
    HostContractTypeKind kind = HostContractTypeKind::Struct;
    uint32_t flags = 0;
    uint64_t typeId = 0;
    uint32_t size = 0;
    uint32_t align = 1;
    uint64_t layoutHash = 0;
    std::vector<HostFieldContract> fields;
    uint32_t enumPayloadOffset = 0;
    std::vector<HostEnumVariantContract> variants;
    std::vector<HostCtorContract> ctors;
    std::vector<HostPropContract> props;
    std::vector<HostMethodContract> methods;
    TypeId typeIdInModule = INVALID_TYPE_ID;
    TypeId valueArrayTypeId = INVALID_TYPE_ID;
};

struct HostValueArrayDesc {
    std::string elemTypeSig;
    TypeId arrayTypeId = INVALID_TYPE_ID;
};

struct HostNativeReq {
    std::string name;
    bool isVal = false;
    std::vector<std::string> paramTypeSigs;
    std::string retTypeSig;
};

struct HostExportFuncContract {
    std::string qualifiedName;
    std::string shortName;
    bool isRootNs = false;
    uint8_t visibility = 1; // 0=public, 1=internal(含 @PublishedApi), 2=private
    bool hasHiddenContext = false;
    std::vector<std::string> paramTypeSigs;
    std::string retTypeSig;
    std::string exportSymbolKey;
    uint64_t sigHash = 0;
};

struct ComputedCallbackParam {
    uint8_t runtimeKind = 0;
    uint8_t hfaKind = 0;
    uint8_t hfaCount = 0;
    uint8_t align = 1;
    uint16_t size = 0;
    uint16_t frameOffset = 0;
};

struct ComputedCallbackSig {
    uint8_t retRuntimeKind = 0;
    uint8_t retHfaKind = 0;
    uint8_t retHfaCount = 0;
    uint8_t retAlign = 1;
    uint16_t retSize = 0;
    uint16_t argsFrameSize = 0;
    uint16_t argsFrameAlign = 1;
    std::vector<ComputedCallbackParam> params;
};

ComputedCallbackSig computeCallbackSigDesc(const TypeTable& types, TypeId funcType);

} // namespace yk
