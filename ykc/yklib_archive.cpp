#include "yklib_archive.hpp"

#include "backend/bytecode_emitter.hpp"
#include "backend/c11_emitter.hpp"
#include "compile_result_internal.hpp"
#include "core/image_meta.h"
#include "core/yklib_format.h"
#include "frontend/hir_slots.hpp"
#include "frontend/lexer.hpp"
#include "frontend/parser.hpp"
#include "lowering/lowering.hpp"
#include "vm/ykb_format.h"
#include "yaniko/aot.h"
#include "yaniko/runtime.h"
#include "yk_std_sources.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <exception>
#include <filesystem>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace yk {

static_assert(YK_YKLIB_FORMAT_VERSION == 1u, "YK_YKLIB_FORMAT_VERSION mismatch");
static_assert(YK_YKLIB_EXPECTED_COMPILER_ABI == YK_COMPILER_ABI_VERSION, "YK_YKLIB_EXPECTED_COMPILER_ABI mismatch");
static_assert(YK_YKLIB_EXPECTED_YKB_MINOR == YK_YKB_FORMAT_MINOR, "YK_YKLIB_EXPECTED_YKB_MINOR mismatch");
static_assert(YK_YKLIB_EXPECTED_PLUGIN_ABI == YK_PLUGIN_ABI_VERSION, "YK_YKLIB_EXPECTED_PLUGIN_ABI mismatch");

namespace {

constexpr uint32_t MAX_CODEC_DEPTH = 256u;

class BinWriter {
public:
    std::vector<uint8_t> m_buf;

    void writeU8(uint8_t v) {
        m_buf.push_back(v);
    }
    void writeBool(bool v) {
        m_buf.push_back(v ? 1u : 0u);
    }
    void writeU16(uint16_t v) {
        m_buf.push_back(static_cast<uint8_t>(v & 0xFFu));
        m_buf.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
    }
    void writeU32(uint32_t v) {
        for (unsigned i = 0; i < 4u; ++i) {
            m_buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
        }
    }
    void writeI32(int32_t v) {
        writeU32(static_cast<uint32_t>(v));
    }
    void writeU64(uint64_t v) {
        for (unsigned i = 0; i < 8u; ++i) {
            m_buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
        }
    }
    void writeI64(int64_t v) {
        writeU64(static_cast<uint64_t>(v));
    }
    void writeF64(double v) {
        writeU64(std::bit_cast<uint64_t>(v));
    }
    void writeStr(const std::string& s) {
        writeU32(static_cast<uint32_t>(s.size()));
        m_buf.insert(m_buf.end(), s.begin(), s.end());
    }
    void writeLoc(const SourceLoc& loc) {
        writeU32(loc.line);
        writeU32(loc.column);
        writeU32(loc.offset);
        writeU32(loc.length);
    }
};

class BinReader {
public:
    const uint8_t* m_data = nullptr;
    size_t m_size = 0;
    size_t m_pos = 0;
    std::string m_err;

    BinReader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}

    size_t remaining() const {
        return (m_pos <= m_size) ? (m_size - m_pos) : 0u;
    }

    bool fail(std::string msg) {
        if (m_err.empty()) {
            m_err = std::move(msg);
        }
        return false;
    }

    bool skip(size_t n) {
        if (remaining() < n) {
            return fail("unexpected EOF in binary stream");
        }
        m_pos += n;
        return true;
    }

    bool readU8(uint8_t& out) {
        if (remaining() < 1u) {
            return fail("unexpected EOF reading u8");
        }
        out = m_data[m_pos++];
        return true;
    }

    bool readBool(bool& out) {
        uint8_t v = 0;
        if (!readU8(v)) {
            return false;
        }
        if (v > 1u) {
            return fail("invalid boolean byte in .yklib section");
        }
        out = (v != 0u);
        return true;
    }

    bool readU16(uint16_t& out) {
        if (remaining() < 2u) {
            return fail("unexpected EOF reading u16");
        }
        out = static_cast<uint16_t>(m_data[m_pos]) | static_cast<uint16_t>(static_cast<uint16_t>(m_data[m_pos + 1u]) << 8u);
        m_pos += 2u;
        return true;
    }

    bool readU32(uint32_t& out) {
        if (remaining() < 4u) {
            return fail("unexpected EOF reading u32");
        }
        out = static_cast<uint32_t>(m_data[m_pos]) | (static_cast<uint32_t>(m_data[m_pos + 1u]) << 8u) | (static_cast<uint32_t>(m_data[m_pos + 2u]) << 16u) | (static_cast<uint32_t>(m_data[m_pos + 3u]) << 24u);
        m_pos += 4u;
        return true;
    }

    bool readI32(int32_t& out) {
        uint32_t v = 0;
        if (!readU32(v)) {
            return false;
        }
        out = static_cast<int32_t>(v);
        return true;
    }

    bool readU64(uint64_t& out) {
        if (remaining() < 8u) {
            return fail("unexpected EOF reading u64");
        }
        uint64_t v = 0;
        for (unsigned i = 0; i < 8u; ++i) {
            v |= static_cast<uint64_t>(m_data[m_pos + i]) << (i * 8u);
        }
        m_pos += 8u;
        out = v;
        return true;
    }

    bool readI64(int64_t& out) {
        uint64_t v = 0;
        if (!readU64(v)) {
            return false;
        }
        out = static_cast<int64_t>(v);
        return true;
    }

    bool readF64(double& out) {
        uint64_t bits = 0;
        if (!readU64(bits)) {
            return false;
        }
        out = std::bit_cast<double>(bits);
        return true;
    }

    bool readStr(std::string& out) {
        uint32_t len = 0;
        if (!readU32(len)) {
            return false;
        }
        if (remaining() < len) {
            return fail("truncated string in .yklib section");
        }
        out.assign(reinterpret_cast<const char*>(m_data + m_pos), len);
        m_pos += len;
        return true;
    }

    bool readLoc(SourceLoc& out) {
        return readU32(out.line) && readU32(out.column) && readU32(out.offset) && readU32(out.length);
    }

    bool readCount(uint32_t& out, size_t minBytesPerElem = 1u) {
        if (!readU32(out)) {
            return false;
        }
        if (minBytesPerElem > 0u && static_cast<size_t>(out) > remaining() / minBytesPerElem) {
            return fail("corrupted element count exceeds .yklib section bounds");
        }
        return true;
    }
};

class StringPool {
public:
    std::vector<std::string> m_list;
    std::unordered_map<std::string, uint32_t> m_index;

    StringPool() {
        intern("");
    }

    uint32_t intern(const std::string& s) {
        auto it = m_index.find(s);
        if (it != m_index.end()) {
            return it->second;
        }
        uint32_t id = static_cast<uint32_t>(m_list.size());
        m_list.push_back(s);
        m_index.emplace(s, id);
        return id;
    }
};

// ============================================================================
// 段 1：清单与二进制契约段编解码
// ============================================================================

void serializeManifestSection(const YklibManifestContract& mc, std::vector<uint8_t>& outBytes) {
    BinWriter w;
    w.writeStr(mc.moduleName);
    w.writeStr(mc.moduleVersion);
    w.writeU32(YK_YKLIB_MANIFEST_SEC_VERSION);

    w.writeU32(static_cast<uint32_t>(mc.directDeps.size()));
    for (const auto& d : mc.directDeps) {
        w.writeStr(d.name);
        w.writeBool(d.isApi);
    }

    w.writeU32(static_cast<uint32_t>(mc.externalImports.size()));
    for (const auto& ext : mc.externalImports) {
        w.writeStr(ext.dllName);
        w.writeStr(ext.symbolName);
    }

    w.writeU32(static_cast<uint32_t>(mc.exportedFuncs.size()));
    for (const auto& fn : mc.exportedFuncs) {
        w.writeStr(fn.symbolKey);
        w.writeU64(fn.sigHash);
    }

    w.writeU32(static_cast<uint32_t>(mc.exportedTypeContracts.size()));
    for (const auto& tc : mc.exportedTypeContracts) {
        w.writeStr(tc.key);
        w.writeU64(tc.hash);
    }

    w.writeU32(static_cast<uint32_t>(mc.exportedBodyContracts.size()));
    for (const auto& bc : mc.exportedBodyContracts) {
        w.writeStr(bc.key);
        w.writeU64(bc.hash);
    }

    auto writeFieldContract = [&](const HostFieldContract& f) {
        w.writeStr(f.name);
        w.writeStr(f.typeSig);
        w.writeU32(f.offset);
        w.writeU32(f.size);
        w.writeU32(f.align);
        w.writeBool(f.isMutable);
    };

    w.writeU32(static_cast<uint32_t>(mc.hostTypeContracts.size()));
    for (const auto& ht : mc.hostTypeContracts) {
        w.writeStr(ht.qualifiedName);
        w.writeU8(static_cast<uint8_t>(ht.kind));
        w.writeU32(ht.flags);
        w.writeU64(ht.typeId);
        w.writeU32(ht.size);
        w.writeU32(ht.align);
        w.writeU64(ht.layoutHash);
        w.writeU32(ht.enumPayloadOffset);
        w.writeU32(static_cast<uint32_t>(ht.fields.size()));
        for (const auto& f : ht.fields) {
            writeFieldContract(f);
        }
        w.writeU32(static_cast<uint32_t>(ht.variants.size()));
        for (const auto& v : ht.variants) {
            w.writeStr(v.name);
            w.writeU32(v.ordinal);
            w.writeU32(static_cast<uint32_t>(v.payloadFields.size()));
            for (const auto& vf : v.payloadFields) {
                writeFieldContract(vf);
            }
        }
        w.writeU32(static_cast<uint32_t>(ht.ctors.size()));
        for (const auto& c : ht.ctors) {
            w.writeU32(static_cast<uint32_t>(c.paramTypeSigs.size()));
            for (const auto& ps : c.paramTypeSigs) {
                w.writeStr(ps);
            }
            w.writeStr(c.exportSymbolKey);
            w.writeBool(c.hasHiddenContext);
        }
        w.writeU32(static_cast<uint32_t>(ht.props.size()));
        for (const auto& p : ht.props) {
            w.writeStr(p.name);
            w.writeStr(p.typeSig);
            w.writeBool(p.hasPublicSetter);
            w.writeStr(p.getterSymbolKey);
            w.writeStr(p.setterSymbolKey);
            w.writeBool(p.getterHasHiddenContext);
            w.writeBool(p.setterHasHiddenContext);
        }
        w.writeU32(static_cast<uint32_t>(ht.methods.size()));
        for (const auto& m : ht.methods) {
            w.writeStr(m.name);
            w.writeU32(static_cast<uint32_t>(m.paramTypeSigs.size()));
            for (const auto& ps : m.paramTypeSigs) {
                w.writeStr(ps);
            }
            w.writeStr(m.retTypeSig);
            w.writeBool(m.isMutating);
            w.writeStr(m.exportSymbolKey);
            w.writeBool(m.hasHiddenContext);
        }
    }

    w.writeU32(static_cast<uint32_t>(mc.nativeRequirements.size()));
    for (const auto& nr : mc.nativeRequirements) {
        w.writeStr(nr.name);
        w.writeBool(nr.isVal);
        w.writeBool(nr.isSuspend);
        w.writeU32(static_cast<uint32_t>(nr.paramTypeSigs.size()));
        for (const auto& ps : nr.paramTypeSigs) {
            w.writeStr(ps);
        }
        w.writeStr(nr.retTypeSig);
    }

    w.writeU32(static_cast<uint32_t>(mc.exportedTemplates.size()));
    for (const auto& tl : mc.exportedTemplates) {
        w.writeStr(tl.contractKey);
        w.writeStr(tl.name);
        w.writeStr(tl.sourceFile);
        w.writeU32(tl.line);
        w.writeU32(tl.column);
        w.writeU32(tl.offset);
        w.writeBool(tl.isType);
    }

    outBytes = std::move(w.m_buf);
}

bool readNativeRequirement(BinReader& r, HostNativeReq& nr) {
    uint32_t pCount = 0;
    if (!r.readStr(nr.name) || !r.readBool(nr.isVal) || !r.readBool(nr.isSuspend) || !r.readCount(pCount, 4u)) {
        return false;
    }
    if (nr.isVal && (nr.isSuspend || pCount)) {
        return r.fail("invalid suspension or parameters on a native value in .yklib");
    }
    nr.paramTypeSigs.resize(pCount);
    for (auto& param : nr.paramTypeSigs) {
        if (!r.readStr(param)) {
            return false;
        }
    }
    return r.readStr(nr.retTypeSig);
}

bool readSectionVersion(BinReader& r, const char* name, uint32_t expected) {
    uint32_t ver = 0;
    if (!r.readU32(ver)) {
        return false;
    }
    if (ver != expected) {
        return r.fail("unsupported .yklib " + std::string(name) + " section version " + std::to_string(ver) + " (expected " + std::to_string(expected) + "); repack the module with a matching toolchain");
    }
    return true;
}

bool deserializeManifestSection(const uint8_t* data, size_t size, YklibManifestContract& out, std::string& outErr) {
    BinReader r(data, size);
    if (!r.readStr(out.moduleName) || !r.readStr(out.moduleVersion) || !readSectionVersion(r, "manifest contract", YK_YKLIB_MANIFEST_SEC_VERSION)) {
        outErr = r.m_err;
        return false;
    }
    if (out.moduleName.empty()) {
        outErr = "corrupted .yklib manifest section: empty module name";
        return false;
    }

    uint32_t count = 0;
    if (!r.readCount(count, 5u)) {
        outErr = r.m_err;
        return false;
    }
    out.directDeps.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!r.readStr(out.directDeps[i].name) || !r.readBool(out.directDeps[i].isApi)) {
            outErr = r.m_err;
            return false;
        }
    }

    if (!r.readCount(count, 8u)) {
        outErr = r.m_err;
        return false;
    }
    out.externalImports.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!r.readStr(out.externalImports[i].dllName) || !r.readStr(out.externalImports[i].symbolName)) {
            outErr = r.m_err;
            return false;
        }
    }

    if (!r.readCount(count, 12u)) {
        outErr = r.m_err;
        return false;
    }
    out.exportedFuncs.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        out.exportedFuncs[i].moduleName = out.moduleName;
        if (!r.readStr(out.exportedFuncs[i].symbolKey) || !r.readU64(out.exportedFuncs[i].sigHash)) {
            outErr = r.m_err;
            return false;
        }
    }

    if (!r.readCount(count, 12u)) {
        outErr = r.m_err;
        return false;
    }
    out.exportedTypeContracts.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        out.exportedTypeContracts[i].moduleName = out.moduleName;
        if (!r.readStr(out.exportedTypeContracts[i].key) || !r.readU64(out.exportedTypeContracts[i].hash)) {
            outErr = r.m_err;
            return false;
        }
    }

    if (!r.readCount(count, 12u)) {
        outErr = r.m_err;
        return false;
    }
    out.exportedBodyContracts.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        out.exportedBodyContracts[i].moduleName = out.moduleName;
        if (!r.readStr(out.exportedBodyContracts[i].key) || !r.readU64(out.exportedBodyContracts[i].hash)) {
            outErr = r.m_err;
            return false;
        }
    }

    auto readFieldContract = [&](HostFieldContract& f) -> bool { return r.readStr(f.name) && r.readStr(f.typeSig) && r.readU32(f.offset) && r.readU32(f.size) && r.readU32(f.align) && r.readBool(f.isMutable); };

    if (!r.readCount(count, 32u)) {
        outErr = r.m_err;
        return false;
    }
    out.hostTypeContracts.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto& ht = out.hostTypeContracts[i];
        uint8_t kindByte = 0;
        if (!r.readStr(ht.qualifiedName) || !r.readU8(kindByte) || !r.readU32(ht.flags) || !r.readU64(ht.typeId) || !r.readU32(ht.size) || !r.readU32(ht.align) || !r.readU64(ht.layoutHash) || !r.readU32(ht.enumPayloadOffset)) {
            outErr = r.m_err;
            return false;
        }
        if (kindByte < 1u || kindByte > 4u) {
            outErr = "invalid host contract type kind in .yklib";
            return false;
        }
        ht.kind = static_cast<HostContractTypeKind>(kindByte);

        uint32_t subCount = 0;
        if (!r.readCount(subCount, 21u)) {
            outErr = r.m_err;
            return false;
        }
        ht.fields.resize(subCount);
        for (uint32_t j = 0; j < subCount; ++j) {
            if (!readFieldContract(ht.fields[j])) {
                outErr = r.m_err;
                return false;
            }
        }

        if (!r.readCount(subCount, 12u)) {
            outErr = r.m_err;
            return false;
        }
        ht.variants.resize(subCount);
        for (uint32_t j = 0; j < subCount; ++j) {
            uint32_t vfCount = 0;
            if (!r.readStr(ht.variants[j].name) || !r.readU32(ht.variants[j].ordinal) || !r.readCount(vfCount, 21u)) {
                outErr = r.m_err;
                return false;
            }
            ht.variants[j].payloadFields.resize(vfCount);
            for (uint32_t k = 0; k < vfCount; ++k) {
                if (!readFieldContract(ht.variants[j].payloadFields[k])) {
                    outErr = r.m_err;
                    return false;
                }
            }
        }

        if (!r.readCount(subCount, 9u)) {
            outErr = r.m_err;
            return false;
        }
        ht.ctors.resize(subCount);
        for (uint32_t j = 0; j < subCount; ++j) {
            uint32_t pCount = 0;
            if (!r.readCount(pCount, 4u)) {
                outErr = r.m_err;
                return false;
            }
            ht.ctors[j].paramTypeSigs.resize(pCount);
            for (uint32_t k = 0; k < pCount; ++k) {
                if (!r.readStr(ht.ctors[j].paramTypeSigs[k])) {
                    outErr = r.m_err;
                    return false;
                }
            }
            if (!r.readStr(ht.ctors[j].exportSymbolKey) || !r.readBool(ht.ctors[j].hasHiddenContext)) {
                outErr = r.m_err;
                return false;
            }
        }

        if (!r.readCount(subCount, 19u)) {
            outErr = r.m_err;
            return false;
        }
        ht.props.resize(subCount);
        for (uint32_t j = 0; j < subCount; ++j) {
            auto& p = ht.props[j];
            if (!r.readStr(p.name) || !r.readStr(p.typeSig) || !r.readBool(p.hasPublicSetter) || !r.readStr(p.getterSymbolKey) || !r.readStr(p.setterSymbolKey) || !r.readBool(p.getterHasHiddenContext) ||
                !r.readBool(p.setterHasHiddenContext)) {
                outErr = r.m_err;
                return false;
            }
        }

        if (!r.readCount(subCount, 18u)) {
            outErr = r.m_err;
            return false;
        }
        ht.methods.resize(subCount);
        for (uint32_t j = 0; j < subCount; ++j) {
            auto& m = ht.methods[j];
            uint32_t pCount = 0;
            if (!r.readStr(m.name) || !r.readCount(pCount, 4u)) {
                outErr = r.m_err;
                return false;
            }
            m.paramTypeSigs.resize(pCount);
            for (uint32_t k = 0; k < pCount; ++k) {
                if (!r.readStr(m.paramTypeSigs[k])) {
                    outErr = r.m_err;
                    return false;
                }
            }
            if (!r.readStr(m.retTypeSig) || !r.readBool(m.isMutating) || !r.readStr(m.exportSymbolKey) || !r.readBool(m.hasHiddenContext)) {
                outErr = r.m_err;
                return false;
            }
        }
    }

    if (!r.readCount(count, 14u)) {
        outErr = r.m_err;
        return false;
    }
    out.nativeRequirements.resize(count);
    for (auto& nr : out.nativeRequirements) {
        if (!readNativeRequirement(r, nr)) {
            outErr = r.m_err;
            return false;
        }
    }

    if (!r.readCount(count, 25u)) {
        outErr = r.m_err;
        return false;
    }
    out.exportedTemplates.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto& tl = out.exportedTemplates[i];
        if (!r.readStr(tl.contractKey) || !r.readStr(tl.name) || !r.readStr(tl.sourceFile) || !r.readU32(tl.line) || !r.readU32(tl.column) || !r.readU32(tl.offset) || !r.readBool(tl.isType)) {
            outErr = r.m_err;
            return false;
        }
    }

    if (r.remaining() != 0u) {
        outErr = "corrupted .yklib manifest section: trailing unconsumed bytes";
        return false;
    }
    return true;
}

// ============================================================================
// 段 2：无源码二进制 Typed-HIR 与展开前模板段编解码（零 .yk 源码文本）
// ============================================================================

struct TypedHirSerializer {
    StringPool m_pool;
    BinWriter m_body;

    void writePoolStr(const std::string& s) {
        m_body.writeU32(m_pool.intern(s));
    }

    void writeU8Vec(const std::vector<uint8_t>& vec) {
        m_body.writeU32(static_cast<uint32_t>(vec.size()));
        for (uint8_t b : vec) {
            m_body.writeU8(b);
        }
    }

    void writePrecomputedConst(const AstPrecomputedConst& pc) {
        m_body.writeU8(static_cast<uint8_t>(pc.kind));
        switch (pc.kind) {
        case AstPrecomputedConst::Kind::None:
            break;
        case AstPrecomputedConst::Kind::Int:
            m_body.writeI64(pc.intVal);
            break;
        case AstPrecomputedConst::Kind::UInt:
            m_body.writeU64(pc.uintVal);
            break;
        case AstPrecomputedConst::Kind::Float:
            m_body.writeF64(pc.floatVal);
            break;
        case AstPrecomputedConst::Kind::Bool:
            m_body.writeBool(pc.boolVal);
            break;
        case AstPrecomputedConst::Kind::Char:
            m_body.writeU32(pc.charVal);
            break;
        case AstPrecomputedConst::Kind::String:
            writePoolStr(pc.strVal);
            break;
        }
    }

    void writeTypeName(const AstTypeName& tn) {
        m_body.writeLoc(tn.loc);
        writePoolStr(tn.name);
        writePoolStr(tn.precomputedLogicalSig);
        m_body.writeBool(tn.isNullable);
        m_body.writeBool(tn.isFuncType);
        m_body.writeBool(tn.isReceiverFuncType);
        m_body.writeBool(tn.isSuspend);
        m_body.writeU32(static_cast<uint32_t>(tn.typeArgs.size()));
        for (const auto& ta : tn.typeArgs) {
            writeTypeName(ta);
        }
        writeOptExpr(tn.arrayLenExpr.get());
        m_body.writeBool(tn.receiverType != nullptr);
        if (tn.receiverType) {
            writeTypeName(*tn.receiverType);
        }
        m_body.writeU32(static_cast<uint32_t>(tn.funcParamTypes.size()));
        for (const auto& pt : tn.funcParamTypes) {
            writeTypeName(pt);
        }
        m_body.writeBool(tn.funcReturnType != nullptr);
        if (tn.funcReturnType) {
            writeTypeName(*tn.funcReturnType);
        }
    }

    void writeTypeParam(const AstTypeParam& tp) {
        m_body.writeLoc(tp.loc);
        writePoolStr(tp.name);
        m_body.writeBool(tp.hasUpperBound);
        if (tp.hasUpperBound) {
            writeTypeName(tp.upperBound);
        }
    }

    void writeWhereConstraint(const AstWhereConstraint& wc) {
        m_body.writeLoc(wc.loc);
        writePoolStr(wc.paramName);
        writeTypeName(wc.bound);
    }

    void writeCallArg(const AstCallArg& ca) {
        m_body.writeLoc(ca.loc);
        writePoolStr(ca.name);
        m_body.writeBool(ca.isSpread);
        writeOptExpr(ca.value.get());
    }

    void writeAnnotation(const AstAnnotation& ann) {
        m_body.writeLoc(ann.loc);
        writePoolStr(ann.name);
        m_body.writeU32(static_cast<uint32_t>(ann.args.size()));
        for (const auto& ca : ann.args) {
            writeCallArg(ca);
        }
    }

    void writeAnnotations(const std::vector<AstAnnotation>& anns) {
        m_body.writeU32(static_cast<uint32_t>(anns.size()));
        for (const auto& ann : anns) {
            writeAnnotation(ann);
        }
    }

    void writeDestructureItem(const AstDestructureItem& di) {
        m_body.writeLoc(di.loc);
        writePoolStr(di.name);
        m_body.writeBool(di.isWildcard);
        m_body.writeBool(di.hasTypeAnnot);
        if (di.hasTypeAnnot) {
            writeTypeName(di.typeAnnot);
        }
    }

    void writeLambdaParam(const AstLambdaParam& lp) {
        m_body.writeLoc(lp.loc);
        writePoolStr(lp.name);
        m_body.writeBool(lp.hasTypeAnnot);
        if (lp.hasTypeAnnot) {
            writeTypeName(lp.typeAnnot);
        }
        m_body.writeBool(lp.isDestructure);
        m_body.writeU32(static_cast<uint32_t>(lp.destructureItems.size()));
        for (const auto& di : lp.destructureItems) {
            writeDestructureItem(di);
        }
    }

    void writeWhenCondition(const AstWhenCondition& wc) {
        m_body.writeU8(static_cast<uint8_t>(wc.kind));
        m_body.writeLoc(wc.loc);
        writeOptExpr(wc.expr.get());
        if (wc.kind == AstWhenCondition::Kind::IsType || wc.kind == AstWhenCondition::Kind::NotIsType) {
            writeTypeName(wc.typeAnnot);
        }
    }

    void writeWhenEntry(const AstWhenEntry& we) {
        m_body.writeLoc(we.loc);
        m_body.writeBool(we.isElse);
        m_body.writeU32(static_cast<uint32_t>(we.conditions.size()));
        for (const auto& wc : we.conditions) {
            writeWhenCondition(wc);
        }
        writeOptExpr(we.body.get());
    }

    void writeOptExpr(const AstExpr* e) {
        m_body.writeBool(e != nullptr);
        if (e != nullptr) {
            writeExpr(*e);
        }
    }

    void writeExpr(const AstExpr& e) {
        m_body.writeU8(static_cast<uint8_t>(e.kind));
        m_body.writeLoc(e.loc);
        m_body.writeU64(e.intMagnitude);
        m_body.writeBool(e.hasNegSign);
        m_body.writeU8(static_cast<uint8_t>(e.intSuffix));
        m_body.writeBool(e.intOverflow);
        m_body.writeF64(e.floatValue);
        m_body.writeBool(e.isFloat32);
        m_body.writeBool(e.floatOverflow);
        m_body.writeBool(e.boolValue);
        m_body.writeU32(e.charValue);
        writePoolStr(e.stringValue);

        m_body.writeU32(static_cast<uint32_t>(e.templateParts.size()));
        for (const auto& tp : e.templateParts) {
            writePoolStr(tp);
        }
        m_body.writeU32(static_cast<uint32_t>(e.templateExprs.size()));
        for (const auto& te : e.templateExprs) {
            writeOptExpr(te.get());
        }

        writePoolStr(e.name);
        writeOptExpr(e.object.get());
        writeOptExpr(e.indexExpr.get());
        m_body.writeU32(static_cast<uint32_t>(e.indexArgs.size()));
        for (const auto& ia : e.indexArgs) {
            writeOptExpr(ia.get());
        }

        m_body.writeU8(static_cast<uint8_t>(e.unaryOp));
        writeOptExpr(e.operand.get());

        m_body.writeU8(static_cast<uint8_t>(e.binaryOp));
        writePoolStr(e.infixName);
        writeOptExpr(e.lhs.get());
        writeOptExpr(e.rhs.get());
        m_body.writeBool(e.isNegatedCheck);
        m_body.writeBool(e.isSafeCast);
        writeTypeName(e.targetType);

        writeOptExpr(e.callee.get());
        m_body.writeU32(static_cast<uint32_t>(e.callTypeArgs.size()));
        for (const auto& cta : e.callTypeArgs) {
            writeTypeName(cta);
        }
        writeOptExpr(e.callArrayLenExpr.get());
        m_body.writeU32(static_cast<uint32_t>(e.callArgs.size()));
        for (const auto& ca : e.callArgs) {
            writeCallArg(ca);
        }
        writeOptExpr(e.trailingLambda.get());

        writePoolStr(e.label);
        m_body.writeBool(e.hasExplicitArrow);
        m_body.writeU32(static_cast<uint32_t>(e.lambdaParams.size()));
        for (const auto& lp : e.lambdaParams) {
            writeLambdaParam(lp);
        }
        writeOptExpr(e.lambdaBody.get());
        m_body.writeBool(e.hasQualifier);
        m_body.writeU32(static_cast<uint32_t>(e.funcRefTypeArgs.size()));
        for (const auto& fta : e.funcRefTypeArgs) {
            writeTypeName(fta);
        }

        writeOptExpr(e.cond.get());
        writeOptExpr(e.thenBranch.get());
        writeOptExpr(e.elseBranch.get());

        m_body.writeBool(e.hasWhenSubject);
        m_body.writeBool(e.hasWhenSubjectVal);
        writePoolStr(e.whenSubjectValName);
        writeOptExpr(e.whenSubject.get());
        m_body.writeU32(static_cast<uint32_t>(e.whenEntries.size()));
        for (const auto& we : e.whenEntries) {
            writeWhenEntry(we);
        }

        m_body.writeU32(static_cast<uint32_t>(e.stmts.size()));
        for (const auto& st : e.stmts) {
            m_body.writeBool(st != nullptr);
            if (st) {
                writeStmt(*st);
            }
        }
        writeOptExpr(e.tailExpr.get());

        writePoolStr(e.targetLabel);
        writeOptExpr(e.returnValue.get());

        m_body.writeBool(e.objectDecl != nullptr);
        if (e.objectDecl) {
            writeTypeDecl(*e.objectDecl);
        }
    }

    void writeStmt(const AstStmt& s) {
        m_body.writeU8(static_cast<uint8_t>(s.kind));
        m_body.writeLoc(s.loc);
        m_body.writeBool(s.isVal);
        m_body.writeBool(s.isLateinit);
        writeAnnotations(s.annotations);
        writePoolStr(s.varName);
        m_body.writeBool(s.hasTypeAnnot);
        if (s.hasTypeAnnot) {
            writeTypeName(s.typeAnnot);
        }
        writeOptExpr(s.initExpr.get());
        writeOptExpr(s.delegateExpr.get());
        m_body.writeU32(static_cast<uint32_t>(s.destructureItems.size()));
        for (const auto& di : s.destructureItems) {
            writeDestructureItem(di);
        }
        m_body.writeU8(static_cast<uint8_t>(s.assignOp));
        m_body.writeBool(s.isIncrement);
        m_body.writeBool(s.isPrefixIncDec);
        writeOptExpr(s.target.get());
        writeOptExpr(s.value.get());
        writePoolStr(s.label);
        writeOptExpr(s.cond.get());
        writeOptExpr(s.body.get());
        m_body.writeBool(s.forIsDestructure);
        writeOptExpr(s.iterable.get());
        m_body.writeBool(s.localFunc != nullptr);
        if (s.localFunc) {
            writeFuncDecl(*s.localFunc);
        }
        m_body.writeBool(s.localType != nullptr);
        if (s.localType) {
            writeTypeDecl(*s.localType);
        }
        writeOptExpr(s.expr.get());
    }

    void writeParam(const AstParam& p) {
        m_body.writeLoc(p.loc);
        writePoolStr(p.name);
        writeTypeName(p.type);
        writeOptExpr(p.defaultValue.get());
        m_body.writeBool(p.hasValVar);
        m_body.writeBool(p.isVal);
        m_body.writeBool(p.isOverride);
        m_body.writeBool(p.isNoinline);
        m_body.writeBool(p.isCrossinline);
        m_body.writeBool(p.isVararg);
        m_body.writeU8(static_cast<uint8_t>(p.visibility));
        writeAnnotations(p.annotations);
    }

    void writeAccessor(const AstPropertyAccessor& acc) {
        m_body.writeBool(acc.present);
        if (!acc.present) {
            return;
        }
        m_body.writeLoc(acc.loc);
        m_body.writeBool(acc.hasExplicitVis);
        m_body.writeU8(static_cast<uint8_t>(acc.visibility));
        writePoolStr(acc.paramName);
        m_body.writeBool(acc.isExprBody);
        m_body.writeBool(acc.hasStrippedBody);
        writeOptExpr(acc.body.get());
    }

    void writeFuncDecl(const AstFuncDecl& f) {
        m_body.writeLoc(f.loc);
        writePoolStr(f.sourceFile);
        m_body.writeU8(static_cast<uint8_t>(f.visibility));
        m_body.writeBool(f.isMutating);
        m_body.writeBool(f.isOverride);
        m_body.writeBool(f.isOperator);
        m_body.writeBool(f.isInfix);
        m_body.writeBool(f.isInline);
        m_body.writeBool(f.isSuspend);
        m_body.writeBool(f.isPrelude);
        writeAnnotations(f.annotations);
        m_body.writeU32(static_cast<uint32_t>(f.typeParams.size()));
        for (const auto& tp : f.typeParams) {
            writeTypeParam(tp);
        }
        m_body.writeU32(static_cast<uint32_t>(f.whereConstraints.size()));
        for (const auto& wc : f.whereConstraints) {
            writeWhereConstraint(wc);
        }
        m_body.writeBool(f.hasReceiver);
        if (f.hasReceiver) {
            writeTypeName(f.receiverType);
        }
        writePoolStr(f.name);
        m_body.writeU32(static_cast<uint32_t>(f.params.size()));
        for (const auto& p : f.params) {
            writeParam(p);
        }
        m_body.writeBool(f.hasReturnType);
        if (f.hasReturnType) {
            writeTypeName(f.returnType);
        }
        m_body.writeBool(f.isExprBody);
        writeOptExpr(f.body.get());
        writePoolStr(f.strippedInferredReturnSig);
        writePoolStr(f.strippedInferredReturnTypeName);
        m_body.writeBool(f.hasStrippedDefaultBody);
        writeU8Vec(f.precomputedForceSpecialize);
        writeU8Vec(f.precomputedNeedsWitness);
    }

    void writeGlobalVarDecl(const AstGlobalVarDecl& g) {
        m_body.writeLoc(g.loc);
        m_body.writeU8(static_cast<uint8_t>(g.visibility));
        m_body.writeBool(g.isVal);
        m_body.writeBool(g.isConst);
        m_body.writeBool(g.isLateinit);
        writeAnnotations(g.annotations);
        m_body.writeU32(static_cast<uint32_t>(g.typeParams.size()));
        for (const auto& tp : g.typeParams) {
            writeTypeParam(tp);
        }
        m_body.writeU32(static_cast<uint32_t>(g.whereConstraints.size()));
        for (const auto& wc : g.whereConstraints) {
            writeWhereConstraint(wc);
        }
        m_body.writeBool(g.hasReceiver);
        if (g.hasReceiver) {
            writeTypeName(g.receiverType);
        }
        writePoolStr(g.name);
        m_body.writeBool(g.hasTypeAnnot);
        if (g.hasTypeAnnot) {
            writeTypeName(g.typeAnnot);
        }
        writeOptExpr(g.initExpr.get());
        writeOptExpr(g.delegateExpr.get());
        writeAccessor(g.getter);
        writeAccessor(g.setter);
        writePrecomputedConst(g.precomputedConst);
    }

    void writeTypeAliasDecl(const AstTypeAliasDecl& ta) {
        m_body.writeLoc(ta.loc);
        m_body.writeU8(static_cast<uint8_t>(ta.visibility));
        writeAnnotations(ta.annotations);
        writePoolStr(ta.name);
        m_body.writeU32(static_cast<uint32_t>(ta.typeParams.size()));
        for (const auto& tp : ta.typeParams) {
            writeTypeParam(tp);
        }
        writeTypeName(ta.targetType);
    }

    void writeSecondaryCtor(const AstSecondaryCtor& sc) {
        m_body.writeLoc(sc.loc);
        m_body.writeU8(static_cast<uint8_t>(sc.visibility));
        writeAnnotations(sc.annotations);
        m_body.writeU32(static_cast<uint32_t>(sc.params.size()));
        for (const auto& p : sc.params) {
            writeParam(p);
        }
        m_body.writeBool(sc.hasDelegateThis);
        m_body.writeU32(static_cast<uint32_t>(sc.delegateArgs.size()));
        for (const auto& da : sc.delegateArgs) {
            writeCallArg(da);
        }
        writeOptExpr(sc.body.get());
    }

    void writeStructFieldDecl(const AstStructFieldDecl& bf) {
        m_body.writeLoc(bf.loc);
        m_body.writeU8(static_cast<uint8_t>(bf.visibility));
        m_body.writeBool(bf.isVal);
        m_body.writeBool(bf.isConst);
        m_body.writeBool(bf.isOverride);
        m_body.writeBool(bf.isLateinit);
        writeAnnotations(bf.annotations);
        m_body.writeBool(bf.hasReceiver);
        if (bf.hasReceiver) {
            writeTypeName(bf.receiverType);
        }
        writePoolStr(bf.name);
        m_body.writeBool(bf.hasTypeAnnot);
        if (bf.hasTypeAnnot) {
            writeTypeName(bf.typeAnnot);
        }
        writeOptExpr(bf.initExpr.get());
        writeOptExpr(bf.delegateExpr.get());
        writeAccessor(bf.getter);
        writeAccessor(bf.setter);
        writePrecomputedConst(bf.precomputedConst);
        m_body.writeU8(bf.precomputedBackingMode);
        m_body.writeBool(bf.hasStrippedDefault);
        writePoolStr(bf.strippedDelegateTypeSig);
    }

    void writeTypeDecl(const AstTypeDecl& td) {
        m_body.writeU8(static_cast<uint8_t>(td.kind));
        m_body.writeLoc(td.loc);
        m_body.writeU8(static_cast<uint8_t>(td.visibility));
        m_body.writeBool(td.isData);
        m_body.writeBool(td.isSealed);
        m_body.writeBool(td.isFunInterface);
        m_body.writeBool(td.isAnnotation);
        m_body.writeBool(td.isAnonymous);
        writeAnnotations(td.annotations);
        writePoolStr(td.name);
        m_body.writeU32(static_cast<uint32_t>(td.typeParams.size()));
        for (const auto& tp : td.typeParams) {
            writeTypeParam(tp);
        }
        m_body.writeU32(static_cast<uint32_t>(td.whereConstraints.size()));
        for (const auto& wc : td.whereConstraints) {
            writeWhereConstraint(wc);
        }
        m_body.writeBool(td.hasPrimaryCtor);
        m_body.writeU32(static_cast<uint32_t>(td.primaryParams.size()));
        for (const auto& pp : td.primaryParams) {
            writeParam(pp);
        }
        m_body.writeU32(static_cast<uint32_t>(td.superInterfaces.size()));
        for (const auto& si : td.superInterfaces) {
            writeTypeName(si);
        }
        m_body.writeU32(static_cast<uint32_t>(td.superDelegates.size()));
        for (const auto& sd : td.superDelegates) {
            writeOptExpr(sd.get());
        }
        m_body.writeU32(static_cast<uint32_t>(td.bodyFields.size()));
        for (const auto& bf : td.bodyFields) {
            writeStructFieldDecl(bf);
        }
        m_body.writeU32(static_cast<uint32_t>(td.initBlocks.size()));
        for (const auto& ib : td.initBlocks) {
            writeOptExpr(ib.get());
        }
        m_body.writeU32(static_cast<uint32_t>(td.initOrder.size()));
        for (const auto& io : td.initOrder) {
            m_body.writeU8(static_cast<uint8_t>(io.kind));
            m_body.writeU32(static_cast<uint32_t>(io.index));
        }
        m_body.writeU32(static_cast<uint32_t>(td.secondaryCtors.size()));
        for (const auto& sc : td.secondaryCtors) {
            writeSecondaryCtor(sc);
        }
        m_body.writeU32(static_cast<uint32_t>(td.enumVariants.size()));
        for (const auto& ev : td.enumVariants) {
            m_body.writeLoc(ev.loc);
            writePoolStr(ev.name);
            m_body.writeBool(ev.hasParens);
            m_body.writeU32(static_cast<uint32_t>(ev.params.size()));
            for (const auto& p : ev.params) {
                writeParam(p);
            }
        }
        m_body.writeU32(static_cast<uint32_t>(td.methods.size()));
        for (const auto& m : td.methods) {
            writeFuncDecl(m);
        }
        m_body.writeBool(td.companion != nullptr);
        if (td.companion) {
            writeTypeDecl(*td.companion);
        }
        m_body.writeU32(static_cast<uint32_t>(td.nestedTypes.size()));
        for (const auto& nt : td.nestedTypes) {
            writeTypeDecl(*nt);
        }
        m_body.writeBool(td.hasStrippedInitBlock);
        m_body.writeBool(td.hasHiddenSealedSubtype);
        writeU8Vec(td.hasStrippedSuperDelegates);
        writeU8Vec(td.precomputedNeedsRuntimeType);
    }

    void writeAstModule(const AstModule& mod) {
        m_body.writeBool(mod.hasNamespace);
        m_body.writeLoc(mod.namespaceLoc);
        writePoolStr(mod.namespaceName);
        m_body.writeU32(static_cast<uint32_t>(mod.imports.size()));
        for (const auto& imp : mod.imports) {
            m_body.writeLoc(imp.loc);
            writePoolStr(imp.path);
            writePoolStr(imp.alias);
            m_body.writeBool(imp.isWildcard);
        }
        m_body.writeU32(static_cast<uint32_t>(mod.globals.size()));
        for (const auto& g : mod.globals) {
            writeGlobalVarDecl(g);
        }
        m_body.writeU32(static_cast<uint32_t>(mod.functions.size()));
        for (const auto& f : mod.functions) {
            writeFuncDecl(f);
        }
        m_body.writeU32(static_cast<uint32_t>(mod.structs.size()));
        for (const auto& s : mod.structs) {
            writeTypeDecl(s);
        }
        m_body.writeU32(static_cast<uint32_t>(mod.typeAliases.size()));
        for (const auto& ta : mod.typeAliases) {
            writeTypeAliasDecl(ta);
        }
        m_body.writeU32(static_cast<uint32_t>(mod.declOrder.size()));
        for (const auto& dr : mod.declOrder) {
            m_body.writeU8(static_cast<uint8_t>(dr.kind));
            m_body.writeU32(static_cast<uint32_t>(dr.index));
        }
    }

    void writeSymbolicExpr(const SymbolicExpr& se) {
        m_body.writeLoc(se.loc);
        m_body.writeU8(static_cast<uint8_t>(se.kind));
        m_body.writeU8(static_cast<uint8_t>(se.type.resolution));
        writeTypeName(se.type.spelling);
        writePoolStr(se.type.identity);
        writePoolStr(se.name);
        m_body.writeU64(se.integer);
        writePoolStr(se.stringValue);
        m_body.writeF64(se.floating);
        m_body.writeU8(static_cast<uint8_t>(se.binaryOp));
        m_body.writeU8(static_cast<uint8_t>(se.unaryOp));
        m_body.writeBool(se.localBinding);
        writePoolStr(se.boundGlobal);
        m_body.writeU32(static_cast<uint32_t>(se.typeArgs.size()));
        for (const auto& ta : se.typeArgs) {
            writeTypeName(ta);
        }
        m_body.writeU32(static_cast<uint32_t>(se.argumentNames.size()));
        for (const auto& an : se.argumentNames) {
            writePoolStr(an);
        }
        m_body.writeU32(static_cast<uint32_t>(se.spreads.size()));
        for (bool sp : se.spreads) {
            m_body.writeBool(sp);
        }
        m_body.writeU32(static_cast<uint32_t>(se.operands.size()));
        for (const auto& op : se.operands) {
            writeSymbolicExpr(op);
        }
    }

    void writeBuiltExpr(const BuiltExpr& be) {
        m_body.writeU8(static_cast<uint8_t>(be.op));
        m_body.writeI32(be.index);
        m_body.writeU32(be.target);
        writePoolStr(be.type);
        m_body.writeU32(static_cast<uint32_t>(be.operands.size()));
        for (const auto& op : be.operands) {
            writeBuiltExpr(op);
        }
    }

    void writeModulePlan(const ModulePlan& plan) {
        writePoolStr(plan.module);
        m_body.writeU32(static_cast<uint32_t>(plan.symbols.size()));
        for (const auto& s : plan.symbols) {
            writePoolStr(s);
        }
        m_body.writeU32(static_cast<uint32_t>(plan.edits.size()));
        for (const auto& ed : plan.edits) {
            writePoolStr(ed.key);
            m_body.writeBool(ed.replacement.has_value());
            if (ed.replacement.has_value()) {
                writeSymbolicExpr(*ed.replacement);
            }
            m_body.writeU32(static_cast<uint32_t>(ed.layers.size()));
            for (const auto& ly : ed.layers) {
                m_body.writeU8(static_cast<uint8_t>(ly.op));
                writeBuiltExpr(ly.value);
                m_body.writeBool(ly.condition.has_value());
                if (ly.condition.has_value()) {
                    writeBuiltExpr(*ly.condition);
                }
                writePoolStr(ly.source);
            }
            m_body.writeU32(ed.provider);
            m_body.writeBool(ed.propagate);
        }
    }

    std::vector<uint8_t> finish(const std::vector<YklibDeserializedFile>& files, const ModulePlan& plan) {
        m_body.writeU32(static_cast<uint32_t>(files.size()));
        for (const auto& f : files) {
            writePoolStr(f.ownerModule);
            writePoolStr(f.filePath);
            m_body.writeBool(f.isOpaquePrivateDepStub);
            writeAstModule(f.ast);
        }
        writeModulePlan(plan);

        BinWriter out;
        out.writeU32(YK_YKLIB_TYPED_HIR_SEC_VERSION);
        out.writeU32(static_cast<uint32_t>(m_pool.m_list.size()));
        for (const auto& s : m_pool.m_list) {
            out.writeStr(s);
        }
        out.m_buf.insert(out.m_buf.end(), m_body.m_buf.begin(), m_body.m_buf.end());
        return std::move(out.m_buf);
    }
};

struct TypedHirDeserializer {
    BinReader m_r;
    std::vector<std::string> m_pool;
    bool m_usesSuspend = false;

    TypedHirDeserializer(const uint8_t* data, size_t size) : m_r(data, size) {}

    bool readPoolStr(std::string& out) {
        uint32_t id = 0;
        if (!m_r.readU32(id)) {
            return false;
        }
        if (id >= m_pool.size()) {
            return m_r.fail("corrupted string table index in .yklib Typed-HIR section");
        }
        out = m_pool[id];
        return true;
    }

    bool readVis(AstVisibility& out) {
        uint8_t b = 0;
        if (!m_r.readU8(b)) {
            return false;
        }
        if (b > static_cast<uint8_t>(AstVisibility::Private)) {
            return m_r.fail("invalid visibility tag in .yklib Typed-HIR section");
        }
        out = static_cast<AstVisibility>(b);
        return true;
    }

    bool readU8Vec(std::vector<uint8_t>& out) {
        uint32_t n = 0;
        if (!m_r.readCount(n, 1u)) {
            return false;
        }
        out.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!m_r.readU8(out[i])) {
                return false;
            }
        }
        return true;
    }

    bool readPrecomputedConst(AstPrecomputedConst& out) {
        uint8_t k = 0;
        if (!m_r.readU8(k)) {
            return false;
        }
        if (k > static_cast<uint8_t>(AstPrecomputedConst::Kind::String)) {
            return m_r.fail("invalid precomputed const tag in .yklib Typed-HIR section");
        }
        out = AstPrecomputedConst{};
        out.kind = static_cast<AstPrecomputedConst::Kind>(k);
        switch (out.kind) {
        case AstPrecomputedConst::Kind::None:
            return true;
        case AstPrecomputedConst::Kind::Int:
            return m_r.readI64(out.intVal);
        case AstPrecomputedConst::Kind::UInt:
            return m_r.readU64(out.uintVal);
        case AstPrecomputedConst::Kind::Float:
            return m_r.readF64(out.floatVal);
        case AstPrecomputedConst::Kind::Bool:
            return m_r.readBool(out.boolVal);
        case AstPrecomputedConst::Kind::Char:
            return m_r.readU32(out.charVal);
        case AstPrecomputedConst::Kind::String:
            return readPoolStr(out.strVal);
        }
        return false;
    }

    bool readTypeName(AstTypeName& tn, uint32_t depth) {
        if (depth > MAX_CODEC_DEPTH) {
            return m_r.fail("exceeded maximum recursion depth in .yklib Typed-HIR section");
        }
        if (!m_r.readLoc(tn.loc) || !readPoolStr(tn.name) || !readPoolStr(tn.precomputedLogicalSig) || !m_r.readBool(tn.isNullable) || !m_r.readBool(tn.isFuncType) || !m_r.readBool(tn.isReceiverFuncType) || !m_r.readBool(tn.isSuspend)) {
            return false;
        }
        if (tn.isSuspend && !tn.isFuncType) {
            return m_r.fail("invalid suspend flag on a non-function type in .yklib Typed-HIR section");
        }
        m_usesSuspend |= tn.isSuspend;
        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        tn.typeArgs.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeName(tn.typeArgs[i], depth + 1u)) {
                return false;
            }
        }
        std::unique_ptr<AstExpr> arrLen;
        if (!readOptExpr(arrLen, depth + 1u)) {
            return false;
        }
        tn.arrayLenExpr = std::move(arrLen);

        bool hasRecv = false;
        if (!m_r.readBool(hasRecv)) {
            return false;
        }
        if (hasRecv) {
            auto rt = std::make_shared<AstTypeName>();
            if (!readTypeName(*rt, depth + 1u)) {
                return false;
            }
            tn.receiverType = std::move(rt);
        } else {
            tn.receiverType.reset();
        }

        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        tn.funcParamTypes.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeName(tn.funcParamTypes[i], depth + 1u)) {
                return false;
            }
        }

        bool hasRet = false;
        if (!m_r.readBool(hasRet)) {
            return false;
        }
        if (hasRet) {
            auto ft = std::make_shared<AstTypeName>();
            if (!readTypeName(*ft, depth + 1u)) {
                return false;
            }
            tn.funcReturnType = std::move(ft);
        } else {
            tn.funcReturnType.reset();
        }
        return true;
    }

    bool readTypeParam(AstTypeParam& tp, uint32_t depth) {
        if (!m_r.readLoc(tp.loc) || !readPoolStr(tp.name) || !m_r.readBool(tp.hasUpperBound)) {
            return false;
        }
        if (tp.hasUpperBound && !readTypeName(tp.upperBound, depth + 1u)) {
            return false;
        }
        return true;
    }

    bool readWhereConstraint(AstWhereConstraint& wc, uint32_t depth) {
        return m_r.readLoc(wc.loc) && readPoolStr(wc.paramName) && readTypeName(wc.bound, depth + 1u);
    }

    bool readCallArg(AstCallArg& ca, uint32_t depth) {
        return m_r.readLoc(ca.loc) && readPoolStr(ca.name) && m_r.readBool(ca.isSpread) && readOptExpr(ca.value, depth + 1u);
    }

    bool readAnnotation(AstAnnotation& ann, uint32_t depth) {
        if (!m_r.readLoc(ann.loc) || !readPoolStr(ann.name)) {
            return false;
        }
        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        ann.args.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readCallArg(ann.args[i], depth + 1u)) {
                return false;
            }
        }
        return true;
    }

    bool readAnnotations(std::vector<AstAnnotation>& anns, uint32_t depth) {
        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        anns.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readAnnotation(anns[i], depth + 1u)) {
                return false;
            }
        }
        return true;
    }

    bool readDestructureItem(AstDestructureItem& di, uint32_t depth) {
        if (!m_r.readLoc(di.loc) || !readPoolStr(di.name) || !m_r.readBool(di.isWildcard) || !m_r.readBool(di.hasTypeAnnot)) {
            return false;
        }
        if (di.hasTypeAnnot && !readTypeName(di.typeAnnot, depth + 1u)) {
            return false;
        }
        return true;
    }

    bool readLambdaParam(AstLambdaParam& lp, uint32_t depth) {
        if (!m_r.readLoc(lp.loc) || !readPoolStr(lp.name) || !m_r.readBool(lp.hasTypeAnnot)) {
            return false;
        }
        if (lp.hasTypeAnnot && !readTypeName(lp.typeAnnot, depth + 1u)) {
            return false;
        }
        if (!m_r.readBool(lp.isDestructure)) {
            return false;
        }
        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        lp.destructureItems.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readDestructureItem(lp.destructureItems[i], depth + 1u)) {
                return false;
            }
        }
        return true;
    }

    bool readWhenCondition(AstWhenCondition& wc, uint32_t depth) {
        uint8_t k = 0;
        if (!m_r.readU8(k)) {
            return false;
        }
        if (k > static_cast<uint8_t>(AstWhenCondition::Kind::NotIsType)) {
            return m_r.fail("invalid when-condition tag in .yklib Typed-HIR section");
        }
        wc.kind = static_cast<AstWhenCondition::Kind>(k);
        if (!m_r.readLoc(wc.loc) || !readOptExpr(wc.expr, depth + 1u)) {
            return false;
        }
        if ((wc.kind == AstWhenCondition::Kind::IsType || wc.kind == AstWhenCondition::Kind::NotIsType) && !readTypeName(wc.typeAnnot, depth + 1u)) {
            return false;
        }
        return true;
    }

    bool readWhenEntry(AstWhenEntry& we, uint32_t depth) {
        if (!m_r.readLoc(we.loc) || !m_r.readBool(we.isElse)) {
            return false;
        }
        uint32_t n = 0;
        if (!m_r.readCount(n, 18u)) {
            return false;
        }
        we.conditions.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readWhenCondition(we.conditions[i], depth + 1u)) {
                return false;
            }
        }
        return readOptExpr(we.body, depth + 1u);
    }

    bool readOptExpr(std::unique_ptr<AstExpr>& out, uint32_t depth) {
        bool present = false;
        if (!m_r.readBool(present)) {
            return false;
        }
        if (!present) {
            out.reset();
            return true;
        }
        out = std::make_unique<AstExpr>();
        return readExpr(*out, depth + 1u);
    }

    bool readExpr(AstExpr& e, uint32_t depth) {
        if (depth > MAX_CODEC_DEPTH) {
            return m_r.fail("exceeded maximum recursion depth in .yklib Typed-HIR section");
        }
        uint8_t k = 0;
        uint8_t suf = 0;
        if (!m_r.readU8(k)) {
            return false;
        }
        if (k > static_cast<uint8_t>(AstExpr::Kind::FuncRef)) {
            return m_r.fail("invalid expression kind tag in .yklib Typed-HIR section");
        }
        e.kind = static_cast<AstExpr::Kind>(k);
        if (!m_r.readLoc(e.loc) || !m_r.readU64(e.intMagnitude) || !m_r.readBool(e.hasNegSign) || !m_r.readU8(suf) || !m_r.readBool(e.intOverflow) || !m_r.readF64(e.floatValue) || !m_r.readBool(e.isFloat32) ||
            !m_r.readBool(e.floatOverflow) || !m_r.readBool(e.boolValue) || !m_r.readU32(e.charValue) || !readPoolStr(e.stringValue)) {
            return false;
        }
        if (suf > static_cast<uint8_t>(IntSuffix::UnsignedLong)) {
            return m_r.fail("invalid integer suffix tag in .yklib Typed-HIR section");
        }
        e.intSuffix = static_cast<IntSuffix>(suf);

        uint32_t n = 0;
        if (!m_r.readCount(n, 4u)) {
            return false;
        }
        e.templateParts.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readPoolStr(e.templateParts[i])) {
                return false;
            }
        }
        if (!m_r.readCount(n, 1u)) {
            return false;
        }
        e.templateExprs.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readOptExpr(e.templateExprs[i], depth + 1u)) {
                return false;
            }
        }

        if (!readPoolStr(e.name) || !readOptExpr(e.object, depth + 1u) || !readOptExpr(e.indexExpr, depth + 1u)) {
            return false;
        }
        if (!m_r.readCount(n, 1u)) {
            return false;
        }
        e.indexArgs.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readOptExpr(e.indexArgs[i], depth + 1u)) {
                return false;
            }
        }

        uint8_t uop = 0;
        if (!m_r.readU8(uop) || uop > static_cast<uint8_t>(UnaryOp::Not)) {
            return m_r.fail("invalid unary op tag in .yklib Typed-HIR section");
        }
        e.unaryOp = static_cast<UnaryOp>(uop);
        if (!readOptExpr(e.operand, depth + 1u)) {
            return false;
        }

        uint8_t bop = 0;
        if (!m_r.readU8(bop) || bop > static_cast<uint8_t>(BinaryOp::Or)) {
            return m_r.fail("invalid binary op tag in .yklib Typed-HIR section");
        }
        e.binaryOp = static_cast<BinaryOp>(bop);
        if (!readPoolStr(e.infixName) || !readOptExpr(e.lhs, depth + 1u) || !readOptExpr(e.rhs, depth + 1u) || !m_r.readBool(e.isNegatedCheck) || !m_r.readBool(e.isSafeCast) || !readTypeName(e.targetType, depth + 1u)) {
            return false;
        }

        if (!readOptExpr(e.callee, depth + 1u) || !m_r.readCount(n, 20u)) {
            return false;
        }
        e.callTypeArgs.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeName(e.callTypeArgs[i], depth + 1u)) {
                return false;
            }
        }
        std::unique_ptr<AstExpr> callArrLen;
        if (!readOptExpr(callArrLen, depth + 1u)) {
            return false;
        }
        e.callArrayLenExpr = std::move(callArrLen);
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        e.callArgs.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readCallArg(e.callArgs[i], depth + 1u)) {
                return false;
            }
        }
        if (!readOptExpr(e.trailingLambda, depth + 1u)) {
            return false;
        }

        if (!readPoolStr(e.label) || !m_r.readBool(e.hasExplicitArrow) || !m_r.readCount(n, 20u)) {
            return false;
        }
        e.lambdaParams.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readLambdaParam(e.lambdaParams[i], depth + 1u)) {
                return false;
            }
        }
        if (!readOptExpr(e.lambdaBody, depth + 1u) || !m_r.readBool(e.hasQualifier) || !m_r.readCount(n, 20u)) {
            return false;
        }
        e.funcRefTypeArgs.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeName(e.funcRefTypeArgs[i], depth + 1u)) {
                return false;
            }
        }

        if (!readOptExpr(e.cond, depth + 1u) || !readOptExpr(e.thenBranch, depth + 1u) || !readOptExpr(e.elseBranch, depth + 1u)) {
            return false;
        }

        if (!m_r.readBool(e.hasWhenSubject) || !m_r.readBool(e.hasWhenSubjectVal) || !readPoolStr(e.whenSubjectValName) || !readOptExpr(e.whenSubject, depth + 1u) || !m_r.readCount(n, 20u)) {
            return false;
        }
        e.whenEntries.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readWhenEntry(e.whenEntries[i], depth + 1u)) {
                return false;
            }
        }

        if (!m_r.readCount(n, 1u)) {
            return false;
        }
        e.stmts.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            bool hasSt = false;
            if (!m_r.readBool(hasSt)) {
                return false;
            }
            if (hasSt) {
                e.stmts[i] = std::make_unique<AstStmt>();
                if (!readStmt(*e.stmts[i], depth + 1u)) {
                    return false;
                }
            }
        }
        if (!readOptExpr(e.tailExpr, depth + 1u) || !readPoolStr(e.targetLabel) || !readOptExpr(e.returnValue, depth + 1u)) {
            return false;
        }

        bool hasObj = false;
        if (!m_r.readBool(hasObj)) {
            return false;
        }
        if (hasObj) {
            e.objectDecl = std::make_unique<AstTypeDecl>();
            if (!readTypeDecl(*e.objectDecl, depth + 1u)) {
                return false;
            }
        }
        return true;
    }

    bool readStmt(AstStmt& s, uint32_t depth) {
        if (depth > MAX_CODEC_DEPTH) {
            return m_r.fail("exceeded maximum recursion depth in .yklib Typed-HIR section");
        }
        uint8_t k = 0;
        if (!m_r.readU8(k) || k > static_cast<uint8_t>(AstStmt::Kind::Expr)) {
            return m_r.fail("invalid statement kind tag in .yklib Typed-HIR section");
        }
        s.kind = static_cast<AstStmt::Kind>(k);
        if (!m_r.readLoc(s.loc) || !m_r.readBool(s.isVal) || !m_r.readBool(s.isLateinit) || !readAnnotations(s.annotations, depth + 1u) || !readPoolStr(s.varName) || !m_r.readBool(s.hasTypeAnnot)) {
            return false;
        }
        if (s.hasTypeAnnot && !readTypeName(s.typeAnnot, depth + 1u)) {
            return false;
        }
        if (!readOptExpr(s.initExpr, depth + 1u) || !readOptExpr(s.delegateExpr, depth + 1u)) {
            return false;
        }
        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        s.destructureItems.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readDestructureItem(s.destructureItems[i], depth + 1u)) {
                return false;
            }
        }
        uint8_t aop = 0;
        if (!m_r.readU8(aop) || aop > static_cast<uint8_t>(AssignOp::RemAssign)) {
            return m_r.fail("invalid assign op tag in .yklib Typed-HIR section");
        }
        s.assignOp = static_cast<AssignOp>(aop);
        if (!m_r.readBool(s.isIncrement) || !m_r.readBool(s.isPrefixIncDec) || !readOptExpr(s.target, depth + 1u) || !readOptExpr(s.value, depth + 1u) || !readPoolStr(s.label) || !readOptExpr(s.cond, depth + 1u) ||
            !readOptExpr(s.body, depth + 1u) || !m_r.readBool(s.forIsDestructure) || !readOptExpr(s.iterable, depth + 1u)) {
            return false;
        }
        bool hasLf = false;
        if (!m_r.readBool(hasLf)) {
            return false;
        }
        if (hasLf) {
            s.localFunc = std::make_unique<AstFuncDecl>();
            if (!readFuncDecl(*s.localFunc, depth + 1u)) {
                return false;
            }
        }
        bool hasLt = false;
        if (!m_r.readBool(hasLt)) {
            return false;
        }
        if (hasLt) {
            s.localType = std::make_unique<AstTypeDecl>();
            if (!readTypeDecl(*s.localType, depth + 1u)) {
                return false;
            }
        }
        return readOptExpr(s.expr, depth + 1u);
    }

    bool readParam(AstParam& p, uint32_t depth) {
        return m_r.readLoc(p.loc) && readPoolStr(p.name) && readTypeName(p.type, depth + 1u) && readOptExpr(p.defaultValue, depth + 1u) && m_r.readBool(p.hasValVar) && m_r.readBool(p.isVal) && m_r.readBool(p.isOverride) &&
               m_r.readBool(p.isNoinline) && m_r.readBool(p.isCrossinline) && m_r.readBool(p.isVararg) && readVis(p.visibility) && readAnnotations(p.annotations, depth + 1u);
    }

    bool readAccessor(AstPropertyAccessor& acc, uint32_t depth) {
        if (!m_r.readBool(acc.present)) {
            return false;
        }
        if (!acc.present) {
            return true;
        }
        return m_r.readLoc(acc.loc) && m_r.readBool(acc.hasExplicitVis) && readVis(acc.visibility) && readPoolStr(acc.paramName) && m_r.readBool(acc.isExprBody) && m_r.readBool(acc.hasStrippedBody) && readOptExpr(acc.body, depth + 1u);
    }

    bool readFuncDecl(AstFuncDecl& f, uint32_t depth) {
        if (depth > MAX_CODEC_DEPTH) {
            return m_r.fail("exceeded maximum recursion depth in .yklib Typed-HIR section");
        }
        if (!m_r.readLoc(f.loc) || !readPoolStr(f.sourceFile) || !readVis(f.visibility) || !m_r.readBool(f.isMutating) || !m_r.readBool(f.isOverride) || !m_r.readBool(f.isOperator) || !m_r.readBool(f.isInfix) || !m_r.readBool(f.isInline) ||
            !m_r.readBool(f.isSuspend) || !m_r.readBool(f.isPrelude) || !readAnnotations(f.annotations, depth + 1u)) {
            return false;
        }
        m_usesSuspend |= f.isSuspend;
        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        f.typeParams.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeParam(f.typeParams[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        f.whereConstraints.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readWhereConstraint(f.whereConstraints[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readBool(f.hasReceiver)) {
            return false;
        }
        if (f.hasReceiver && !readTypeName(f.receiverType, depth + 1u)) {
            return false;
        }
        if (!readPoolStr(f.name) || !m_r.readCount(n, 20u)) {
            return false;
        }
        f.params.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readParam(f.params[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readBool(f.hasReturnType)) {
            return false;
        }
        if (f.hasReturnType && !readTypeName(f.returnType, depth + 1u)) {
            return false;
        }
        return m_r.readBool(f.isExprBody) && readOptExpr(f.body, depth + 1u) && readPoolStr(f.strippedInferredReturnSig) && readPoolStr(f.strippedInferredReturnTypeName) && m_r.readBool(f.hasStrippedDefaultBody) &&
               readU8Vec(f.precomputedForceSpecialize) && readU8Vec(f.precomputedNeedsWitness);
    }

    bool readGlobalVarDecl(AstGlobalVarDecl& g, uint32_t depth) {
        if (!m_r.readLoc(g.loc) || !readVis(g.visibility) || !m_r.readBool(g.isVal) || !m_r.readBool(g.isConst) || !m_r.readBool(g.isLateinit) || !readAnnotations(g.annotations, depth + 1u)) {
            return false;
        }
        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        g.typeParams.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeParam(g.typeParams[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        g.whereConstraints.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readWhereConstraint(g.whereConstraints[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readBool(g.hasReceiver)) {
            return false;
        }
        if (g.hasReceiver && !readTypeName(g.receiverType, depth + 1u)) {
            return false;
        }
        if (!readPoolStr(g.name) || !m_r.readBool(g.hasTypeAnnot)) {
            return false;
        }
        if (g.hasTypeAnnot && !readTypeName(g.typeAnnot, depth + 1u)) {
            return false;
        }
        return readOptExpr(g.initExpr, depth + 1u) && readOptExpr(g.delegateExpr, depth + 1u) && readAccessor(g.getter, depth + 1u) && readAccessor(g.setter, depth + 1u) && readPrecomputedConst(g.precomputedConst);
    }

    bool readTypeAliasDecl(AstTypeAliasDecl& ta, uint32_t depth) {
        if (!m_r.readLoc(ta.loc) || !readVis(ta.visibility) || !readAnnotations(ta.annotations, depth + 1u) || !readPoolStr(ta.name)) {
            return false;
        }
        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        ta.typeParams.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeParam(ta.typeParams[i], depth + 1u)) {
                return false;
            }
        }
        return readTypeName(ta.targetType, depth + 1u);
    }

    bool readSecondaryCtor(AstSecondaryCtor& sc, uint32_t depth) {
        if (!m_r.readLoc(sc.loc) || !readVis(sc.visibility) || !readAnnotations(sc.annotations, depth + 1u)) {
            return false;
        }
        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        sc.params.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readParam(sc.params[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readBool(sc.hasDelegateThis) || !m_r.readCount(n, 20u)) {
            return false;
        }
        sc.delegateArgs.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readCallArg(sc.delegateArgs[i], depth + 1u)) {
                return false;
            }
        }
        return readOptExpr(sc.body, depth + 1u);
    }

    bool readStructFieldDecl(AstStructFieldDecl& bf, uint32_t depth) {
        if (!m_r.readLoc(bf.loc) || !readVis(bf.visibility) || !m_r.readBool(bf.isVal) || !m_r.readBool(bf.isConst) || !m_r.readBool(bf.isOverride) || !m_r.readBool(bf.isLateinit) || !readAnnotations(bf.annotations, depth + 1u) ||
            !m_r.readBool(bf.hasReceiver)) {
            return false;
        }
        if (bf.hasReceiver && !readTypeName(bf.receiverType, depth + 1u)) {
            return false;
        }
        if (!readPoolStr(bf.name) || !m_r.readBool(bf.hasTypeAnnot)) {
            return false;
        }
        if (bf.hasTypeAnnot && !readTypeName(bf.typeAnnot, depth + 1u)) {
            return false;
        }
        return readOptExpr(bf.initExpr, depth + 1u) && readOptExpr(bf.delegateExpr, depth + 1u) && readAccessor(bf.getter, depth + 1u) && readAccessor(bf.setter, depth + 1u) && readPrecomputedConst(bf.precomputedConst) &&
               m_r.readU8(bf.precomputedBackingMode) && m_r.readBool(bf.hasStrippedDefault) && readPoolStr(bf.strippedDelegateTypeSig);
    }

    bool readTypeDecl(AstTypeDecl& td, uint32_t depth) {
        if (depth > MAX_CODEC_DEPTH) {
            return m_r.fail("exceeded maximum recursion depth in .yklib Typed-HIR section");
        }
        uint8_t k = 0;
        if (!m_r.readU8(k) || k > static_cast<uint8_t>(AstTypeDeclKind::Enum)) {
            return m_r.fail("invalid type declaration kind tag in .yklib Typed-HIR section");
        }
        td.kind = static_cast<AstTypeDeclKind>(k);
        if (!m_r.readLoc(td.loc) || !readVis(td.visibility) || !m_r.readBool(td.isData) || !m_r.readBool(td.isSealed) || !m_r.readBool(td.isFunInterface) || !m_r.readBool(td.isAnnotation) || !m_r.readBool(td.isAnonymous) ||
            !readAnnotations(td.annotations, depth + 1u) || !readPoolStr(td.name)) {
            return false;
        }
        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        td.typeParams.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeParam(td.typeParams[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        td.whereConstraints.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readWhereConstraint(td.whereConstraints[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readBool(td.hasPrimaryCtor) || !m_r.readCount(n, 20u)) {
            return false;
        }
        td.primaryParams.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readParam(td.primaryParams[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        td.superInterfaces.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeName(td.superInterfaces[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 1u)) {
            return false;
        }
        td.superDelegates.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readOptExpr(td.superDelegates[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        td.bodyFields.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readStructFieldDecl(td.bodyFields[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 1u)) {
            return false;
        }
        td.initBlocks.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readOptExpr(td.initBlocks[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 5u)) {
            return false;
        }
        td.initOrder.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            uint8_t ik = 0;
            uint32_t idx = 0;
            if (!m_r.readU8(ik) || !m_r.readU32(idx)) {
                return false;
            }
            if (ik > static_cast<uint8_t>(AstStructMemberItem::Kind::InitBlock)) {
                return m_r.fail("invalid struct member order tag in .yklib Typed-HIR section");
            }
            td.initOrder[i].kind = static_cast<AstStructMemberItem::Kind>(ik);
            td.initOrder[i].index = idx;
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        td.secondaryCtors.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readSecondaryCtor(td.secondaryCtors[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        td.enumVariants.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t pn = 0;
            if (!m_r.readLoc(td.enumVariants[i].loc) || !readPoolStr(td.enumVariants[i].name) || !m_r.readBool(td.enumVariants[i].hasParens) || !m_r.readCount(pn, 20u)) {
                return false;
            }
            td.enumVariants[i].params.resize(pn);
            for (uint32_t j = 0; j < pn; ++j) {
                if (!readParam(td.enumVariants[i].params[j], depth + 1u)) {
                    return false;
                }
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        td.methods.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readFuncDecl(td.methods[i], depth + 1u)) {
                return false;
            }
        }
        bool hasComp = false;
        if (!m_r.readBool(hasComp)) {
            return false;
        }
        if (hasComp) {
            td.companion = std::make_unique<AstTypeDecl>();
            if (!readTypeDecl(*td.companion, depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        td.nestedTypes.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            td.nestedTypes[i] = std::make_unique<AstTypeDecl>();
            if (!readTypeDecl(*td.nestedTypes[i], depth + 1u)) {
                return false;
            }
        }
        return m_r.readBool(td.hasStrippedInitBlock) && m_r.readBool(td.hasHiddenSealedSubtype) && readU8Vec(td.hasStrippedSuperDelegates) && readU8Vec(td.precomputedNeedsRuntimeType);
    }

    bool readAstModule(AstModule& mod) {
        m_usesSuspend = false;
        if (!m_r.readBool(mod.hasNamespace) || !m_r.readLoc(mod.namespaceLoc) || !readPoolStr(mod.namespaceName)) {
            return false;
        }
        uint32_t n = 0;
        if (!m_r.readCount(n, 25u)) {
            return false;
        }
        mod.imports.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!m_r.readLoc(mod.imports[i].loc) || !readPoolStr(mod.imports[i].path) || !readPoolStr(mod.imports[i].alias) || !m_r.readBool(mod.imports[i].isWildcard)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        mod.globals.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readGlobalVarDecl(mod.globals[i], 0u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        mod.functions.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readFuncDecl(mod.functions[i], 0u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        mod.structs.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeDecl(mod.structs[i], 0u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        mod.typeAliases.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeAliasDecl(mod.typeAliases[i], 0u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 5u)) {
            return false;
        }
        mod.declOrder.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            uint8_t dk = 0;
            uint32_t idx = 0;
            if (!m_r.readU8(dk) || !m_r.readU32(idx)) {
                return false;
            }
            if (dk > static_cast<uint8_t>(AstModule::DeclKind::TypeAlias)) {
                return m_r.fail("invalid declOrder tag in .yklib Typed-HIR section");
            }
            auto kind = static_cast<AstModule::DeclKind>(dk);
            size_t bound = 0;
            switch (kind) {
            case AstModule::DeclKind::Global:
                bound = mod.globals.size();
                break;
            case AstModule::DeclKind::Func:
                bound = mod.functions.size();
                break;
            case AstModule::DeclKind::Type:
                bound = mod.structs.size();
                break;
            case AstModule::DeclKind::TypeAlias:
                bound = mod.typeAliases.size();
                break;
            }
            if (idx >= bound) {
                return m_r.fail("out-of-bounds declOrder index in .yklib Typed-HIR section");
            }
            mod.declOrder[i] = AstModule::DeclRef{kind, idx};
        }
        mod.usesSuspend = m_usesSuspend;
        return true;
    }

    bool readSymbolicExpr(SymbolicExpr& se, uint32_t depth) {
        if (depth > MAX_CODEC_DEPTH) {
            return m_r.fail("exceeded maximum recursion depth in .yklib SymbolicExpr");
        }
        uint8_t k = 0;
        uint8_t res = 0;
        uint8_t bop = 0;
        uint8_t uop = 0;
        if (!m_r.readLoc(se.loc) || !m_r.readU8(k) || !m_r.readU8(res)) {
            return false;
        }
        if (k > static_cast<uint8_t>(AstExpr::Kind::FuncRef) || res > static_cast<uint8_t>(Resolution::PendingDiagnostic)) {
            return m_r.fail("invalid SymbolicExpr tag in .yklib Typed-HIR section");
        }
        se.kind = static_cast<AstExpr::Kind>(k);
        se.type.resolution = static_cast<Resolution>(res);
        if (!readTypeName(se.type.spelling, depth + 1u) || !readPoolStr(se.type.identity) || !readPoolStr(se.name) || !m_r.readU64(se.integer) || !readPoolStr(se.stringValue) || !m_r.readF64(se.floating) || !m_r.readU8(bop) ||
            !m_r.readU8(uop) || !m_r.readBool(se.localBinding) || !readPoolStr(se.boundGlobal)) {
            return false;
        }
        if (bop > static_cast<uint8_t>(BinaryOp::Or) || uop > static_cast<uint8_t>(UnaryOp::Not)) {
            return m_r.fail("invalid operator tag in .yklib SymbolicExpr");
        }
        se.binaryOp = static_cast<BinaryOp>(bop);
        se.unaryOp = static_cast<UnaryOp>(uop);

        uint32_t n = 0;
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        se.typeArgs.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readTypeName(se.typeArgs[i], depth + 1u)) {
                return false;
            }
        }
        if (!m_r.readCount(n, 4u)) {
            return false;
        }
        se.argumentNames.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readPoolStr(se.argumentNames[i])) {
                return false;
            }
        }
        if (!m_r.readCount(n, 1u)) {
            return false;
        }
        se.spreads.resize(n, false);
        for (uint32_t i = 0; i < n; ++i) {
            bool sp = false;
            if (!m_r.readBool(sp)) {
                return false;
            }
            se.spreads[i] = sp;
        }
        if (!m_r.readCount(n, 20u)) {
            return false;
        }
        se.operands.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readSymbolicExpr(se.operands[i], depth + 1u)) {
                return false;
            }
        }
        return true;
    }

    bool readBuiltExpr(BuiltExpr& be, uint32_t symBound, uint32_t depth) {
        if (depth > MAX_CODEC_DEPTH) {
            return m_r.fail("exceeded maximum recursion depth in .yklib BuiltExpr");
        }
        uint8_t op = 0;
        if (!m_r.readU8(op) || op > static_cast<uint8_t>(YK_BUILD_HIDDEN)) {
            return m_r.fail("invalid BuiltExpr op in .yklib Typed-HIR section");
        }
        be.op = static_cast<YkBuildOp>(op);
        if (!m_r.readI32(be.index) || !m_r.readU32(be.target) || !readPoolStr(be.type)) {
            return false;
        }
        if (be.op == YK_BUILD_CALL && be.target >= symBound) {
            return m_r.fail("out-of-bounds BuiltExpr call target in .yklib ModulePlan");
        }
        uint32_t n = 0;
        if (!m_r.readCount(n, 13u)) {
            return false;
        }
        be.operands.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!readBuiltExpr(be.operands[i], symBound, depth + 1u)) {
                return false;
            }
        }
        return true;
    }

    bool readModulePlan(ModulePlan& plan) {
        if (!readPoolStr(plan.module)) {
            return false;
        }
        uint32_t symCount = 0;
        if (!m_r.readCount(symCount, 4u)) {
            return false;
        }
        plan.symbols.resize(symCount);
        for (uint32_t i = 0; i < symCount; ++i) {
            if (!readPoolStr(plan.symbols[i])) {
                return false;
            }
        }
        uint32_t editCount = 0;
        if (!m_r.readCount(editCount, 14u)) {
            return false;
        }
        plan.edits.resize(editCount);
        for (uint32_t i = 0; i < editCount; ++i) {
            auto& ed = plan.edits[i];
            bool hasRep = false;
            if (!readPoolStr(ed.key) || !m_r.readBool(hasRep)) {
                return false;
            }
            if (hasRep) {
                SymbolicExpr se;
                if (!readSymbolicExpr(se, 0u)) {
                    return false;
                }
                ed.replacement = std::move(se);
            }
            uint32_t layerCount = 0;
            if (!m_r.readCount(layerCount, 18u)) {
                return false;
            }
            ed.layers.resize(layerCount);
            for (uint32_t j = 0; j < layerCount; ++j) {
                uint8_t lop = 0;
                bool hasCond = false;
                if (!m_r.readU8(lop) || lop > static_cast<uint8_t>(YK_BODY_RETURN_IF)) {
                    return m_r.fail("invalid BodyEdit op in .yklib ModulePlan");
                }
                ed.layers[j].op = static_cast<YkBodyOp>(lop);
                if (!readBuiltExpr(ed.layers[j].value, symCount, 0u) || !m_r.readBool(hasCond)) {
                    return false;
                }
                if (hasCond) {
                    BuiltExpr ce{};
                    if (!readBuiltExpr(ce, symCount, 0u)) {
                        return false;
                    }
                    ed.layers[j].condition = std::move(ce);
                }
                if (!readPoolStr(ed.layers[j].source)) {
                    return false;
                }
            }
            if (!m_r.readU32(ed.provider) || !m_r.readBool(ed.propagate)) {
                return false;
            }
            if (ed.provider != INVALID_LIR_ID && ed.provider >= symCount) {
                return m_r.fail("out-of-bounds context provider index in .yklib ModulePlan");
            }
        }
        return true;
    }

    bool deserialize(std::vector<YklibDeserializedFile>& outFiles, ModulePlan& outPlan) {
        if (!readSectionVersion(m_r, "Typed-HIR", YK_YKLIB_TYPED_HIR_SEC_VERSION)) {
            return false;
        }
        uint32_t poolCount = 0;
        if (!m_r.readCount(poolCount, 4u)) {
            return false;
        }
        m_pool.resize(poolCount);
        for (uint32_t i = 0; i < poolCount; ++i) {
            if (!m_r.readStr(m_pool[i])) {
                return false;
            }
        }
        uint32_t fileCount = 0;
        if (!m_r.readCount(fileCount, 30u)) {
            return false;
        }
        outFiles.resize(fileCount);
        for (uint32_t i = 0; i < fileCount; ++i) {
            if (!readPoolStr(outFiles[i].ownerModule) || !readPoolStr(outFiles[i].filePath) || !m_r.readBool(outFiles[i].isOpaquePrivateDepStub) || !readAstModule(outFiles[i].ast)) {
                return false;
            }
        }
        if (!readModulePlan(outPlan)) {
            return false;
        }
        if (m_r.remaining() != 0u) {
            return m_r.fail("corrupted .yklib Typed-HIR section: trailing unconsumed bytes");
        }
        return true;
    }
};

// ============================================================================
// 内嵌 .ykb / .ykn 契约一致性交叉校验
// ============================================================================

bool crossCheckEmbeddedYkb(const uint8_t* ykbData, size_t ykbSize, const YklibManifestContract& manifest, std::string& outErr) {
    BinReader r(ykbData, ykbSize);
    uint8_t m0 = 0, m1 = 0, m2 = 0, m3 = 0;
    uint16_t major = 0, minor = 0;
    if (!r.readU8(m0) || !r.readU8(m1) || !r.readU8(m2) || !r.readU8(m3) || !r.readU16(major) || !r.readU16(minor)) {
        outErr = "corrupted embedded .ykb header in .yklib";
        return false;
    }
    if (m0 != YK_YKB_MAGIC_0 || m1 != YK_YKB_MAGIC_1 || m2 != YK_YKB_MAGIC_2 || m3 != YK_YKB_MAGIC_3 || major != YK_YKB_FORMAT_MAJOR || minor > YK_YKB_FORMAT_MINOR) {
        outErr = "invalid embedded .ykb magic or format version in .yklib";
        return false;
    }
    std::string ykbModName;
    if (!r.readStr(ykbModName) || ykbModName != manifest.moduleName) {
        outErr = "embedded .ykb module name mismatch in .yklib";
        return false;
    }
    uint32_t count = 0;
    if (!r.readCount(count, 4u)) {
        outErr = "corrupted embedded .ykb file table";
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        std::string tmp;
        if (!r.readStr(tmp)) {
            outErr = "corrupted embedded .ykb file entry";
            return false;
        }
    }

    uint32_t typeCount = 0;
    if (!r.readCount(typeCount, 60u)) {
        outErr = "corrupted embedded .ykb type table";
        return false;
    }
    for (uint32_t ti = 0; ti < typeCount; ++ti) {
        uint64_t th = 0;
        std::string rname;
        uint8_t rkind = 0, flags = 0;
        uint32_t fCount = 0, refCount = 0, ifaceCount = 0, itableCount = 0, subCount = 0, evCount = 0, dummy32 = 0;
        if (!r.readU64(th) || !r.readStr(rname) || !r.readU8(rkind) || !r.skip(24u) || !r.readU32(fCount) || !r.readU32(refCount) || !r.readU32(ifaceCount) || !r.readU8(flags) || !r.readU32(itableCount) || !r.readU32(dummy32) ||
            !r.readU32(dummy32) || !r.readU32(subCount) || !r.readU32(evCount)) {
            outErr = "corrupted embedded .ykb type entry";
            return false;
        }
        if ((flags & YK_YKB_TYPE_EQUALITY_KEY) != 0u && !r.skip(8u)) {
            outErr = "corrupted embedded .ykb equality key";
            return false;
        }
        uint64_t equalityParamMask = 0;
        if ((flags & ~YK_YKB_TYPE_FLAGS) != 0u || ((flags & YK_YKB_TYPE_EQUALITY_MASK) != 0u && (rkind != YK_TYPE_CLASS || !r.readU64(equalityParamMask) || !equalityParamMask))) {
            outErr = "corrupted embedded .ykb equality parameter mask";
            return false;
        }
        if (!r.skip(static_cast<size_t>(fCount) * 8u) || !r.skip(static_cast<size_t>(refCount) * 4u) || !r.skip(static_cast<size_t>(ifaceCount) * 8u)) {
            outErr = "corrupted embedded .ykb type fields";
            return false;
        }
        if ((flags & YK_YKB_TYPE_BASE_VTABLE) != 0u && !r.skip(12u)) {
            outErr = "corrupted embedded .ykb base vtable";
            return false;
        }
        for (uint32_t ii = 0; ii < itableCount; ++ii) {
            uint64_t ih = 0;
            uint32_t mc = 0;
            if (!r.readU64(ih) || !r.readCount(mc, 4u) || !r.skip(static_cast<size_t>(mc) * 4u)) {
                outErr = "corrupted embedded .ykb itable";
                return false;
            }
        }
        if (!r.skip(static_cast<size_t>(subCount) * 16u)) {
            outErr = "corrupted embedded .ykb subfields";
            return false;
        }
        for (uint32_t vi = 0; vi < evCount; ++vi) {
            uint32_t vRefCount = 0, vSubCount = 0;
            if (!r.readU32(vRefCount) || !r.readU32(vSubCount) || !r.skip(static_cast<size_t>(vRefCount) * 4u + static_cast<size_t>(vSubCount) * 16u)) {
                outErr = "corrupted embedded .ykb enum variant";
                return false;
            }
        }
    }

    uint32_t cpCount = 0;
    if (!r.readCount(cpCount, 5u)) {
        outErr = "corrupted embedded .ykb const pool";
        return false;
    }
    for (uint32_t i = 0; i < cpCount; ++i) {
        uint8_t ck = 0;
        if (!r.readU8(ck)) {
            outErr = "corrupted embedded .ykb const entry";
            return false;
        }
        if (ck == 0u) {
            if (!r.skip(8u)) {
                outErr = "corrupted embedded .ykb scalar const";
                return false;
            }
        } else {
            std::string tmp;
            if (!r.readStr(tmp)) {
                outErr = "corrupted embedded .ykb string const";
                return false;
            }
        }
    }

    uint32_t natCount = 0;
    if (!r.readCount(natCount, 14u)) {
        outErr = "corrupted embedded .ykb native req table";
        return false;
    }
    if (natCount != manifest.nativeRequirements.size()) {
        outErr = "tampered .yklib contract: native requirement count mismatch between contract section and embedded .ykb";
        return false;
    }
    for (uint32_t i = 0; i < natCount; ++i) {
        HostNativeReq nr;
        if (!readNativeRequirement(r, nr)) {
            outErr = "corrupted embedded .ykb native req";
            return false;
        }
        const auto& expected = manifest.nativeRequirements[i];
        if (nr.name != expected.name || nr.isVal != expected.isVal || nr.isSuspend != expected.isSuspend || nr.paramTypeSigs != expected.paramTypeSigs || nr.retTypeSig != expected.retTypeSig) {
            outErr = "tampered .yklib contract: native requirement mismatch between contract section and embedded .ykb";
            return false;
        }
    }

    uint32_t extCount = 0;
    if (!r.readCount(extCount, 8u)) {
        outErr = "corrupted embedded .ykb external table";
        return false;
    }
    for (uint32_t i = 0; i < extCount; ++i) {
        std::string d, s;
        if (!r.readStr(d) || !r.readStr(s)) {
            outErr = "corrupted embedded .ykb external import";
            return false;
        }
    }

    uint32_t globalCount = 0, funcCount = 0;
    int32_t initIdx = 0, mainIdx = 0;
    if (!r.readU32(globalCount) || !r.readU32(funcCount) || !r.readI32(initIdx) || !r.readI32(mainIdx)) {
        outErr = "corrupted embedded .ykb module counts";
        return false;
    }
    for (uint32_t i = 0; i < globalCount; ++i) {
        std::string tmp;
        if (!r.skip(8u) || !r.readStr(tmp) || !r.skip(2u) || !r.readStr(tmp) || !r.readStr(tmp)) {
            outErr = "corrupted embedded .ykb global";
            return false;
        }
    }

    uint32_t singCount = 0;
    if (!r.readCount(singCount, 8u)) {
        outErr = "corrupted embedded .ykb singleton table";
        return false;
    }
    for (uint32_t i = 0; i < singCount; ++i) {
        std::string tmp;
        if (!r.readStr(tmp) || !r.skip(4u)) {
            outErr = "corrupted embedded .ykb singleton";
            return false;
        }
    }

    for (uint32_t i = 0; i < funcCount; ++i) {
        std::string fname;
        std::string closureSig;
        uint8_t mutRef = 0, isNat = 0, isExt = 0;
        uint32_t natIdx = 0, extIdx = 0, insnCount = 0, lineCount = 0;
        uint16_t paramCount = 0, regCount = 0;
        if (!r.readStr(fname) || !r.readStr(closureSig) || !r.skip(8u) || !r.readU8(mutRef) || !r.readU8(isNat) || !r.readU32(natIdx) || !r.readU8(isExt) || !r.readU32(extIdx) || !r.readU16(paramCount) || !r.readU16(regCount) ||
            !r.readU32(insnCount) || !r.readU32(lineCount)) {
            outErr = "corrupted embedded .ykb function header";
            return false;
        }
        if (!r.skip(static_cast<size_t>(regCount) * 4u)) {
            outErr = "corrupted embedded .ykb function locals";
            return false;
        }
        if (isExt != 0u && !r.skip(paramCount)) {
            outErr = "corrupted embedded .ykb external param modes";
            return false;
        }
        if (!r.skip(static_cast<size_t>(insnCount) * 8u + static_cast<size_t>(lineCount) * 8u)) {
            outErr = "corrupted embedded .ykb function code";
            return false;
        }
    }

    uint32_t callSigCount = 0;
    if (!r.readCount(callSigCount, 6u)) {
        outErr = "corrupted embedded .ykb call sig table";
        return false;
    }
    for (uint32_t i = 0; i < callSigCount; ++i) {
        uint8_t pc = 0;
        bool isSuspend = false;
        if (!r.skip(4u) || !r.readU8(pc) || !r.readBool(isSuspend) || !r.skip(static_cast<size_t>(pc) * 4u)) {
            outErr = "corrupted embedded .ykb call sig";
            return false;
        }
    }

    uint32_t reqDepCount = 0;
    if (!r.readCount(reqDepCount, 4u)) {
        outErr = "corrupted embedded .ykb required deps";
        return false;
    }
    for (uint32_t i = 0; i < reqDepCount; ++i) {
        std::string tmp;
        if (!r.readStr(tmp)) {
            outErr = "corrupted embedded .ykb dep name";
            return false;
        }
    }

    uint32_t expFnCount = 0;
    if (!r.readCount(expFnCount, 16u)) {
        outErr = "corrupted embedded .ykb export function table";
        return false;
    }
    if (expFnCount != manifest.exportedFuncs.size()) {
        outErr = "tampered .yklib contract: exported function count mismatch between contract section and embedded .ykb";
        return false;
    }
    for (uint32_t i = 0; i < expFnCount; ++i) {
        std::string symKey;
        uint64_t sigHash = 0;
        uint32_t fnIdx = 0;
        if (!r.readStr(symKey) || !r.readU64(sigHash) || !r.readU32(fnIdx)) {
            outErr = "corrupted embedded .ykb export entry";
            return false;
        }
        if (symKey != manifest.exportedFuncs[i].symbolKey || sigHash != manifest.exportedFuncs[i].sigHash) {
            outErr = "tampered .yklib contract: exported function signature fingerprint mismatch for '" + manifest.exportedFuncs[i].symbolKey + "'";
            return false;
        }
    }

    uint32_t impFnCount = 0;
    if (!r.readCount(impFnCount, 25u)) {
        outErr = "corrupted embedded .ykb import function table";
        return false;
    }
    for (uint32_t i = 0; i < impFnCount; ++i) {
        std::string m, s;
        if (!r.readStr(m) || !r.readStr(s) || !r.skip(17u)) {
            outErr = "corrupted embedded .ykb import entry";
            return false;
        }
    }

    auto readAndCheckContractVec = [&](const std::vector<HirContractEntry>& expected, bool verifyMatch, const char* label) -> bool {
        uint32_t cCount = 0;
        if (!r.readCount(cCount, 16u)) {
            outErr = std::string("corrupted embedded .ykb ") + label + " table";
            return false;
        }
        if (verifyMatch && cCount != expected.size()) {
            outErr = std::string("tampered .yklib contract: ") + label + " count mismatch between contract section and embedded .ykb";
            return false;
        }
        for (uint32_t i = 0; i < cCount; ++i) {
            std::string cmod, ckey;
            uint64_t chash = 0;
            if (!r.readStr(cmod) || !r.readStr(ckey) || !r.readU64(chash)) {
                outErr = std::string("corrupted embedded .ykb ") + label + " entry";
                return false;
            }
            if (verifyMatch && (ckey != expected[i].key || chash != expected[i].hash)) {
                outErr = std::string("tampered .yklib contract: ") + label + " fingerprint mismatch for '" + expected[i].key + "'";
                return false;
            }
        }
        return true;
    };

    std::vector<HirContractEntry> dummy;
    if (!readAndCheckContractVec(manifest.exportedTypeContracts, true, "exported type contract")) {
        return false;
    }
    if (!readAndCheckContractVec(dummy, false, "imported type contract")) {
        return false;
    }
    if (!readAndCheckContractVec(manifest.exportedBodyContracts, true, "exported body contract")) {
        return false;
    }
    return true;
}

bool validateEmbeddedYknPe(const uint8_t* peData, size_t peSize, YkTargetArch expectedArch, const std::string& moduleName, std::string& outErr) {
    if (peData == nullptr || peSize < 0x100u || peData[0] != 'M' || peData[1] != 'Z') {
        outErr = "invalid embedded .ykn PE image: missing MZ header";
        return false;
    }
    uint32_t peOff = static_cast<uint32_t>(peData[0x3C]) | (static_cast<uint32_t>(peData[0x3D]) << 8u) | (static_cast<uint32_t>(peData[0x3E]) << 16u) | (static_cast<uint32_t>(peData[0x3F]) << 24u);
    if (peOff + 24u > peSize || std::memcmp(peData + peOff, "PE\0\0", 4u) != 0) {
        outErr = "invalid embedded .ykn PE image: missing PE signature";
        return false;
    }
    uint16_t machine = static_cast<uint16_t>(peData[peOff + 4u]) | static_cast<uint16_t>(static_cast<uint16_t>(peData[peOff + 5u]) << 8u);
    uint16_t expectedMachine = (expectedArch == YK_ARCH_ARM64) ? 0xAA64u : 0x8664u;
    if (machine != expectedMachine) {
        outErr = "embedded .ykn PE machine architecture does not match .yklib section architecture tag";
        return false;
    }
    // 外层头不能替代内嵌映像自身的 ABI 与身份：无需装载映像即可从 .ykmeta 核对
    YkrtImageMetaView meta;
    if (ykrt_read_image_meta(peData, peSize, &meta) != YKRT_IMAGE_META_OK) {
        outErr = "embedded .ykn has no valid .ykmeta image metadata (built by an older toolchain); repack the module with a matching toolchain";
        return false;
    }
    if (meta.abi_version != YK_RUNTIME_ABI_VERSION) {
        outErr = "embedded .ykn has runtime ABI version " + std::to_string(meta.abi_version) + ", expected " + std::to_string(YK_RUNTIME_ABI_VERSION) + "; repack the module with a matching toolchain";
        return false;
    }
    if (meta.module_name != moduleName) {
        outErr = "embedded .ykn belongs to module '" + std::string(meta.module_name) + "', not '" + moduleName + "'";
        return false;
    }
    return true;
}

// 内嵌 .ykb 的格式版本与模块名须与当前工具链及清单一致，旧版字节码不得借新外层头混入
bool validateEmbeddedYkbHeader(const uint8_t* ykb, size_t size, const std::string& moduleName, std::string& outErr) {
    if (ykb == nullptr || size < 12u || ykb[0] != 0x0Du || ykb[1] != 0x00u || ykb[2] != 0x07u || ykb[3] != 0x21u) {
        outErr = "invalid embedded .ykb in .yklib archive";
        return false;
    }
    uint32_t major = static_cast<uint32_t>(ykb[4]) | (static_cast<uint32_t>(ykb[5]) << 8u);
    uint32_t minor = static_cast<uint32_t>(ykb[6]) | (static_cast<uint32_t>(ykb[7]) << 8u);
    if (major != YK_YKB_FORMAT_MAJOR || minor > YK_YKB_FORMAT_MINOR) {
        outErr = "embedded .ykb format version " + std::to_string(major) + "." + std::to_string(minor) + " is not supported (expected " + std::to_string(YK_YKB_FORMAT_MAJOR) + "." + std::to_string(YK_YKB_FORMAT_MINOR) +
                 "); repack the module with a matching toolchain";
        return false;
    }
    uint32_t nameLen = static_cast<uint32_t>(ykb[8]) | (static_cast<uint32_t>(ykb[9]) << 8u) | (static_cast<uint32_t>(ykb[10]) << 16u) | (static_cast<uint32_t>(ykb[11]) << 24u);
    if (nameLen != moduleName.size() || nameLen > size - 12u || std::memcmp(ykb + 12u, moduleName.data(), nameLen) != 0) {
        outErr = "embedded .ykb does not belong to module '" + moduleName + "'";
        return false;
    }
    return true;
}

// ============================================================================
// AST 深拷贝辅助（用于构造剥离后的无源码 Typed-HIR 树）
// ============================================================================

std::unique_ptr<AstExpr> cloneExpr(const AstExpr* src);
std::unique_ptr<AstStmt> cloneStmt(const AstStmt* src);
AstFuncDecl cloneFuncDecl(const AstFuncDecl& src, bool keepBody);
AstTypeDecl cloneTypeDeclFull(const AstTypeDecl& src);

AstTypeName cloneTypeName(const AstTypeName& src) {
    AstTypeName dst;
    dst.loc = src.loc;
    dst.name = src.name;
    dst.precomputedLogicalSig = src.precomputedLogicalSig;
    dst.isNullable = src.isNullable;
    dst.isFuncType = src.isFuncType;
    dst.isSuspend = src.isSuspend;
    dst.isReceiverFuncType = src.isReceiverFuncType;
    dst.typeArgs.reserve(src.typeArgs.size());
    for (const auto& ta : src.typeArgs) {
        dst.typeArgs.push_back(cloneTypeName(ta));
    }
    if (src.arrayLenExpr) {
        dst.arrayLenExpr = std::shared_ptr<AstExpr>(cloneExpr(src.arrayLenExpr.get()));
    }
    if (src.receiverType) {
        dst.receiverType = std::make_shared<AstTypeName>(cloneTypeName(*src.receiverType));
    }
    dst.funcParamTypes.reserve(src.funcParamTypes.size());
    for (const auto& pt : src.funcParamTypes) {
        dst.funcParamTypes.push_back(cloneTypeName(pt));
    }
    if (src.funcReturnType) {
        dst.funcReturnType = std::make_shared<AstTypeName>(cloneTypeName(*src.funcReturnType));
    }
    return dst;
}

AstTypeParam cloneTypeParam(const AstTypeParam& src) {
    AstTypeParam dst;
    dst.loc = src.loc;
    dst.name = src.name;
    dst.hasUpperBound = src.hasUpperBound;
    if (src.hasUpperBound) {
        dst.upperBound = cloneTypeName(src.upperBound);
    }
    return dst;
}

AstWhereConstraint cloneWhereConstraint(const AstWhereConstraint& src) {
    return AstWhereConstraint{src.loc, src.paramName, cloneTypeName(src.bound)};
}

AstCallArg cloneCallArg(const AstCallArg& src) {
    AstCallArg dst;
    dst.loc = src.loc;
    dst.name = src.name;
    dst.isSpread = src.isSpread;
    dst.value = cloneExpr(src.value.get());
    return dst;
}

AstAnnotation cloneAnnotation(const AstAnnotation& src) {
    AstAnnotation dst;
    dst.loc = src.loc;
    dst.name = src.name;
    dst.args.reserve(src.args.size());
    for (const auto& a : src.args) {
        dst.args.push_back(cloneCallArg(a));
    }
    return dst;
}

std::vector<AstAnnotation> cloneAnnotations(const std::vector<AstAnnotation>& src) {
    std::vector<AstAnnotation> dst;
    dst.reserve(src.size());
    for (const auto& a : src) {
        dst.push_back(cloneAnnotation(a));
    }
    return dst;
}

AstDestructureItem cloneDestructureItem(const AstDestructureItem& src) {
    AstDestructureItem dst;
    dst.loc = src.loc;
    dst.name = src.name;
    dst.isWildcard = src.isWildcard;
    dst.hasTypeAnnot = src.hasTypeAnnot;
    if (src.hasTypeAnnot) {
        dst.typeAnnot = cloneTypeName(src.typeAnnot);
    }
    return dst;
}

AstLambdaParam cloneLambdaParam(const AstLambdaParam& src) {
    AstLambdaParam dst;
    dst.loc = src.loc;
    dst.name = src.name;
    dst.hasTypeAnnot = src.hasTypeAnnot;
    if (src.hasTypeAnnot) {
        dst.typeAnnot = cloneTypeName(src.typeAnnot);
    }
    dst.isDestructure = src.isDestructure;
    for (const auto& di : src.destructureItems) {
        dst.destructureItems.push_back(cloneDestructureItem(di));
    }
    return dst;
}

AstWhenCondition cloneWhenCondition(const AstWhenCondition& src) {
    AstWhenCondition dst;
    dst.kind = src.kind;
    dst.loc = src.loc;
    dst.expr = cloneExpr(src.expr.get());
    dst.typeAnnot = cloneTypeName(src.typeAnnot);
    return dst;
}

AstWhenEntry cloneWhenEntry(const AstWhenEntry& src) {
    AstWhenEntry dst;
    dst.loc = src.loc;
    dst.isElse = src.isElse;
    for (const auto& wc : src.conditions) {
        dst.conditions.push_back(cloneWhenCondition(wc));
    }
    dst.body = cloneExpr(src.body.get());
    return dst;
}

std::unique_ptr<AstExpr> cloneExpr(const AstExpr* src) {
    if (src == nullptr) {
        return nullptr;
    }
    auto dst = std::make_unique<AstExpr>();
    dst->kind = src->kind;
    dst->loc = src->loc;
    dst->intMagnitude = src->intMagnitude;
    dst->hasNegSign = src->hasNegSign;
    dst->intSuffix = src->intSuffix;
    dst->intOverflow = src->intOverflow;
    dst->floatValue = src->floatValue;
    dst->isFloat32 = src->isFloat32;
    dst->floatOverflow = src->floatOverflow;
    dst->boolValue = src->boolValue;
    dst->charValue = src->charValue;
    dst->stringValue = src->stringValue;
    dst->templateParts = src->templateParts;
    for (const auto& te : src->templateExprs) {
        dst->templateExprs.push_back(cloneExpr(te.get()));
    }
    dst->name = src->name;
    dst->object = cloneExpr(src->object.get());
    dst->indexExpr = cloneExpr(src->indexExpr.get());
    for (const auto& ia : src->indexArgs) {
        dst->indexArgs.push_back(cloneExpr(ia.get()));
    }
    dst->unaryOp = src->unaryOp;
    dst->operand = cloneExpr(src->operand.get());
    dst->binaryOp = src->binaryOp;
    dst->infixName = src->infixName;
    dst->lhs = cloneExpr(src->lhs.get());
    dst->rhs = cloneExpr(src->rhs.get());
    dst->isNegatedCheck = src->isNegatedCheck;
    dst->isSafeCast = src->isSafeCast;
    dst->targetType = cloneTypeName(src->targetType);
    dst->callee = cloneExpr(src->callee.get());
    for (const auto& cta : src->callTypeArgs) {
        dst->callTypeArgs.push_back(cloneTypeName(cta));
    }
    if (src->callArrayLenExpr) {
        dst->callArrayLenExpr = std::shared_ptr<AstExpr>(cloneExpr(src->callArrayLenExpr.get()));
    }
    for (const auto& ca : src->callArgs) {
        dst->callArgs.push_back(cloneCallArg(ca));
    }
    dst->trailingLambda = cloneExpr(src->trailingLambda.get());
    dst->label = src->label;
    dst->hasExplicitArrow = src->hasExplicitArrow;
    for (const auto& lp : src->lambdaParams) {
        dst->lambdaParams.push_back(cloneLambdaParam(lp));
    }
    dst->lambdaBody = cloneExpr(src->lambdaBody.get());
    dst->hasQualifier = src->hasQualifier;
    for (const auto& fta : src->funcRefTypeArgs) {
        dst->funcRefTypeArgs.push_back(cloneTypeName(fta));
    }
    dst->cond = cloneExpr(src->cond.get());
    dst->thenBranch = cloneExpr(src->thenBranch.get());
    dst->elseBranch = cloneExpr(src->elseBranch.get());
    dst->hasWhenSubject = src->hasWhenSubject;
    dst->hasWhenSubjectVal = src->hasWhenSubjectVal;
    dst->whenSubjectValName = src->whenSubjectValName;
    dst->whenSubject = cloneExpr(src->whenSubject.get());
    for (const auto& we : src->whenEntries) {
        dst->whenEntries.push_back(cloneWhenEntry(we));
    }
    for (const auto& st : src->stmts) {
        dst->stmts.push_back(cloneStmt(st.get()));
    }
    dst->tailExpr = cloneExpr(src->tailExpr.get());
    dst->targetLabel = src->targetLabel;
    dst->returnValue = cloneExpr(src->returnValue.get());
    if (src->objectDecl) {
        dst->objectDecl = std::make_unique<AstTypeDecl>(cloneTypeDeclFull(*src->objectDecl));
    }
    return dst;
}

std::unique_ptr<AstStmt> cloneStmt(const AstStmt* src) {
    if (src == nullptr) {
        return nullptr;
    }
    auto dst = std::make_unique<AstStmt>();
    dst->kind = src->kind;
    dst->loc = src->loc;
    dst->isVal = src->isVal;
    dst->isLateinit = src->isLateinit;
    dst->annotations = cloneAnnotations(src->annotations);
    dst->varName = src->varName;
    dst->hasTypeAnnot = src->hasTypeAnnot;
    if (src->hasTypeAnnot) {
        dst->typeAnnot = cloneTypeName(src->typeAnnot);
    }
    dst->initExpr = cloneExpr(src->initExpr.get());
    dst->delegateExpr = cloneExpr(src->delegateExpr.get());
    for (const auto& di : src->destructureItems) {
        dst->destructureItems.push_back(cloneDestructureItem(di));
    }
    dst->assignOp = src->assignOp;
    dst->isIncrement = src->isIncrement;
    dst->isPrefixIncDec = src->isPrefixIncDec;
    dst->target = cloneExpr(src->target.get());
    dst->value = cloneExpr(src->value.get());
    dst->label = src->label;
    dst->cond = cloneExpr(src->cond.get());
    dst->body = cloneExpr(src->body.get());
    dst->forIsDestructure = src->forIsDestructure;
    dst->iterable = cloneExpr(src->iterable.get());
    if (src->localFunc) {
        dst->localFunc = std::make_unique<AstFuncDecl>(cloneFuncDecl(*src->localFunc, true));
    }
    if (src->localType) {
        dst->localType = std::make_unique<AstTypeDecl>(cloneTypeDeclFull(*src->localType));
    }
    dst->expr = cloneExpr(src->expr.get());
    return dst;
}

AstParam cloneParam(const AstParam& src, bool keepDefault) {
    AstParam dst;
    dst.loc = src.loc;
    dst.name = src.name;
    dst.type = cloneTypeName(src.type);
    if (keepDefault) {
        dst.defaultValue = cloneExpr(src.defaultValue.get());
    }
    dst.hasValVar = src.hasValVar;
    dst.isVal = src.isVal;
    dst.isOverride = src.isOverride;
    dst.isNoinline = src.isNoinline;
    dst.isCrossinline = src.isCrossinline;
    dst.isVararg = src.isVararg;
    dst.visibility = src.visibility;
    dst.annotations = cloneAnnotations(src.annotations);
    return dst;
}

AstPropertyAccessor cloneAccessor(const AstPropertyAccessor& src, bool keepBody) {
    AstPropertyAccessor dst;
    dst.present = src.present;
    dst.loc = src.loc;
    dst.hasExplicitVis = src.hasExplicitVis;
    dst.visibility = src.visibility;
    dst.paramName = src.paramName;
    dst.isExprBody = src.isExprBody;
    if (keepBody) {
        dst.body = cloneExpr(src.body.get());
        dst.hasStrippedBody = src.hasStrippedBody;
    } else {
        dst.hasStrippedBody = (src.body != nullptr) || src.hasStrippedBody;
    }
    return dst;
}

AstFuncDecl cloneFuncDecl(const AstFuncDecl& src, bool keepBody) {
    AstFuncDecl dst;
    dst.loc = src.loc;
    dst.sourceFile = src.sourceFile;
    dst.visibility = src.visibility;
    dst.isMutating = src.isMutating;
    dst.isOverride = src.isOverride;
    dst.isOperator = src.isOperator;
    dst.isInfix = src.isInfix;
    dst.isInline = src.isInline;
    dst.isSuspend = src.isSuspend;
    dst.isPrelude = src.isPrelude;
    dst.annotations = cloneAnnotations(src.annotations);
    for (const auto& tp : src.typeParams) {
        dst.typeParams.push_back(cloneTypeParam(tp));
    }
    for (const auto& wc : src.whereConstraints) {
        dst.whereConstraints.push_back(cloneWhereConstraint(wc));
    }
    dst.hasReceiver = src.hasReceiver;
    if (src.hasReceiver) {
        dst.receiverType = cloneTypeName(src.receiverType);
    }
    dst.name = src.name;
    for (const auto& p : src.params) {
        dst.params.push_back(cloneParam(p, true));
    }
    dst.hasReturnType = src.hasReturnType;
    if (src.hasReturnType) {
        dst.returnType = cloneTypeName(src.returnType);
    }
    dst.isExprBody = src.isExprBody;
    if (keepBody) {
        dst.body = cloneExpr(src.body.get());
    }
    dst.strippedInferredReturnSig = src.strippedInferredReturnSig;
    dst.strippedInferredReturnTypeName = src.strippedInferredReturnTypeName;
    dst.hasStrippedDefaultBody = src.hasStrippedDefaultBody;
    dst.precomputedForceSpecialize = src.precomputedForceSpecialize;
    dst.precomputedNeedsWitness = src.precomputedNeedsWitness;
    return dst;
}

AstSecondaryCtor cloneSecondaryCtor(const AstSecondaryCtor& src, bool keepBody) {
    AstSecondaryCtor dst;
    dst.loc = src.loc;
    dst.visibility = src.visibility;
    dst.annotations = cloneAnnotations(src.annotations);
    for (const auto& p : src.params) {
        dst.params.push_back(cloneParam(p, true));
    }
    dst.hasDelegateThis = src.hasDelegateThis;
    if (keepBody) {
        for (const auto& da : src.delegateArgs) {
            dst.delegateArgs.push_back(cloneCallArg(da));
        }
        dst.body = cloneExpr(src.body.get());
    }
    return dst;
}

AstStructFieldDecl cloneStructFieldFull(const AstStructFieldDecl& src) {
    AstStructFieldDecl dst;
    dst.loc = src.loc;
    dst.visibility = src.visibility;
    dst.isVal = src.isVal;
    dst.isConst = src.isConst;
    dst.isOverride = src.isOverride;
    dst.isLateinit = src.isLateinit;
    dst.annotations = cloneAnnotations(src.annotations);
    dst.hasReceiver = src.hasReceiver;
    if (src.hasReceiver) {
        dst.receiverType = cloneTypeName(src.receiverType);
    }
    dst.name = src.name;
    dst.hasTypeAnnot = src.hasTypeAnnot;
    if (src.hasTypeAnnot) {
        dst.typeAnnot = cloneTypeName(src.typeAnnot);
    }
    dst.initExpr = cloneExpr(src.initExpr.get());
    dst.delegateExpr = cloneExpr(src.delegateExpr.get());
    dst.getter = cloneAccessor(src.getter, true);
    dst.setter = cloneAccessor(src.setter, true);
    dst.precomputedConst = src.precomputedConst;
    dst.precomputedBackingMode = src.precomputedBackingMode;
    dst.hasStrippedDefault = src.hasStrippedDefault;
    dst.strippedDelegateTypeSig = src.strippedDelegateTypeSig;
    return dst;
}

AstTypeDecl cloneTypeDeclFull(const AstTypeDecl& src) {
    AstTypeDecl dst;
    dst.kind = src.kind;
    dst.loc = src.loc;
    dst.visibility = src.visibility;
    dst.isData = src.isData;
    dst.isSealed = src.isSealed;
    dst.isFunInterface = src.isFunInterface;
    dst.isAnnotation = src.isAnnotation;
    dst.isAnonymous = src.isAnonymous;
    dst.annotations = cloneAnnotations(src.annotations);
    dst.name = src.name;
    for (const auto& tp : src.typeParams) {
        dst.typeParams.push_back(cloneTypeParam(tp));
    }
    for (const auto& wc : src.whereConstraints) {
        dst.whereConstraints.push_back(cloneWhereConstraint(wc));
    }
    dst.hasPrimaryCtor = src.hasPrimaryCtor;
    for (const auto& pp : src.primaryParams) {
        dst.primaryParams.push_back(cloneParam(pp, true));
    }
    for (const auto& si : src.superInterfaces) {
        dst.superInterfaces.push_back(cloneTypeName(si));
    }
    for (const auto& sd : src.superDelegates) {
        dst.superDelegates.push_back(cloneExpr(sd.get()));
    }
    for (const auto& bf : src.bodyFields) {
        dst.bodyFields.push_back(cloneStructFieldFull(bf));
    }
    for (const auto& ib : src.initBlocks) {
        dst.initBlocks.push_back(cloneExpr(ib.get()));
    }
    dst.initOrder = src.initOrder;
    for (const auto& sc : src.secondaryCtors) {
        dst.secondaryCtors.push_back(cloneSecondaryCtor(sc, true));
    }
    for (const auto& ev : src.enumVariants) {
        AstEnumVariantDecl dev;
        dev.loc = ev.loc;
        dev.name = ev.name;
        dev.hasParens = ev.hasParens;
        for (const auto& p : ev.params) {
            dev.params.push_back(cloneParam(p, true));
        }
        dst.enumVariants.push_back(std::move(dev));
    }
    for (const auto& m : src.methods) {
        dst.methods.push_back(cloneFuncDecl(m, true));
    }
    if (src.companion) {
        dst.companion = std::make_unique<AstTypeDecl>(cloneTypeDeclFull(*src.companion));
    }
    for (const auto& nt : src.nestedTypes) {
        dst.nestedTypes.push_back(std::make_unique<AstTypeDecl>(cloneTypeDeclFull(*nt)));
    }
    dst.hasStrippedInitBlock = src.hasStrippedInitBlock;
    dst.hasHiddenSealedSubtype = src.hasHiddenSealedSubtype;
    dst.hasStrippedSuperDelegates = src.hasStrippedSuperDelegates;
    dst.precomputedNeedsRuntimeType = src.precomputedNeedsRuntimeType;
    return dst;
}

bool hasPublishedApiAnn(const std::vector<AstAnnotation>& anns) {
    for (const auto& a : anns) {
        if (a.name == "PublishedApi") {
            return true;
        }
    }
    return false;
}

bool isApiExportedVis(AstVisibility vis, const std::vector<AstAnnotation>& anns) {
    return vis == AstVisibility::Public || (vis == AstVisibility::Internal && hasPublishedApiAnn(anns));
}

bool typeHasAnyApiExportedMember(const AstTypeDecl& td) {
    if (isApiExportedVis(td.visibility, td.annotations)) {
        return true;
    }
    for (const auto& bf : td.bodyFields) {
        if (isApiExportedVis(bf.visibility, bf.annotations)) {
            return true;
        }
    }
    for (const auto& m : td.methods) {
        if (isApiExportedVis(m.visibility, m.annotations)) {
            return true;
        }
    }
    for (const auto& nt : td.nestedTypes) {
        if (nt && typeHasAnyApiExportedMember(*nt)) {
            return true;
        }
    }
    return false;
}

void collectReferencedIdentsInExpr(const AstExpr* e, std::unordered_set<std::string>& outIdents, std::unordered_set<std::string>& outAnnotationNames);
void collectReferencedIdentsInTypeName(const AstTypeName& tn, std::unordered_set<std::string>& outIdents, std::unordered_set<std::string>& outAnnotationNames);

void collectReferencedIdentsInTypeName(const AstTypeName& tn, std::unordered_set<std::string>& outIdents, std::unordered_set<std::string>& outAnnotationNames) {
    if (!tn.name.empty()) {
        outIdents.insert(tn.name);
        size_t dot = tn.name.find('.');
        if (dot != std::string::npos) {
            outIdents.insert(tn.name.substr(0, dot));
        }
    }
    for (const auto& ta : tn.typeArgs) {
        collectReferencedIdentsInTypeName(ta, outIdents, outAnnotationNames);
    }
    collectReferencedIdentsInExpr(tn.arrayLenExpr.get(), outIdents, outAnnotationNames);
    if (tn.receiverType) {
        collectReferencedIdentsInTypeName(*tn.receiverType, outIdents, outAnnotationNames);
    }
    for (const auto& pt : tn.funcParamTypes) {
        collectReferencedIdentsInTypeName(pt, outIdents, outAnnotationNames);
    }
    if (tn.funcReturnType) {
        collectReferencedIdentsInTypeName(*tn.funcReturnType, outIdents, outAnnotationNames);
    }
}

void collectReferencedIdentsInAnns(const std::vector<AstAnnotation>& anns, std::unordered_set<std::string>& outIdents, std::unordered_set<std::string>& outAnnotationNames) {
    for (const auto& a : anns) {
        outAnnotationNames.insert(a.name);
        size_t dot = a.name.rfind('.');
        if (dot != std::string::npos) {
            outAnnotationNames.insert(a.name.substr(dot + 1u));
        }
        for (const auto& ca : a.args) {
            collectReferencedIdentsInExpr(ca.value.get(), outIdents, outAnnotationNames);
        }
    }
}

void collectReferencedIdentsInStmt(const AstStmt* s, std::unordered_set<std::string>& outIdents, std::unordered_set<std::string>& outAnnotationNames);
void collectReferencedIdentsInTypeDecl(const AstTypeDecl& td, std::unordered_set<std::string>& outIdents, std::unordered_set<std::string>& outAnnotationNames);

void collectReferencedIdentsInExpr(const AstExpr* e, std::unordered_set<std::string>& outIdents, std::unordered_set<std::string>& outAnnotationNames) {
    if (e == nullptr) {
        return;
    }
    if (!e->name.empty()) {
        outIdents.insert(e->name);
    }
    if (!e->infixName.empty()) {
        outIdents.insert(e->infixName);
    }
    collectReferencedIdentsInTypeName(e->targetType, outIdents, outAnnotationNames);
    for (const auto& cta : e->callTypeArgs) {
        collectReferencedIdentsInTypeName(cta, outIdents, outAnnotationNames);
    }
    for (const auto& fta : e->funcRefTypeArgs) {
        collectReferencedIdentsInTypeName(fta, outIdents, outAnnotationNames);
    }
    collectReferencedIdentsInExpr(e->callArrayLenExpr.get(), outIdents, outAnnotationNames);
    for (const auto& te : e->templateExprs) {
        collectReferencedIdentsInExpr(te.get(), outIdents, outAnnotationNames);
    }
    for (const auto& ia : e->indexArgs) {
        collectReferencedIdentsInExpr(ia.get(), outIdents, outAnnotationNames);
    }
    for (const auto& ca : e->callArgs) {
        collectReferencedIdentsInExpr(ca.value.get(), outIdents, outAnnotationNames);
    }
    for (const auto& lp : e->lambdaParams) {
        if (lp.hasTypeAnnot) {
            collectReferencedIdentsInTypeName(lp.typeAnnot, outIdents, outAnnotationNames);
        }
        for (const auto& di : lp.destructureItems) {
            if (di.hasTypeAnnot) {
                collectReferencedIdentsInTypeName(di.typeAnnot, outIdents, outAnnotationNames);
            }
        }
    }
    for (const auto& we : e->whenEntries) {
        for (const auto& wc : we.conditions) {
            collectReferencedIdentsInExpr(wc.expr.get(), outIdents, outAnnotationNames);
            collectReferencedIdentsInTypeName(wc.typeAnnot, outIdents, outAnnotationNames);
        }
        collectReferencedIdentsInExpr(we.body.get(), outIdents, outAnnotationNames);
    }
    for (const auto& st : e->stmts) {
        collectReferencedIdentsInStmt(st.get(), outIdents, outAnnotationNames);
    }
    if (e->objectDecl) {
        collectReferencedIdentsInTypeDecl(*e->objectDecl, outIdents, outAnnotationNames);
    }
    for (const AstExpr* child : {e->object.get(), e->indexExpr.get(), e->operand.get(), e->lhs.get(), e->rhs.get(), e->callee.get(), e->trailingLambda.get(), e->lambdaBody.get(), e->cond.get(), e->thenBranch.get(), e->elseBranch.get(),
                                 e->whenSubject.get(), e->tailExpr.get(), e->returnValue.get()}) {
        collectReferencedIdentsInExpr(child, outIdents, outAnnotationNames);
    }
}

void collectReferencedIdentsInFuncDecl(const AstFuncDecl& f, std::unordered_set<std::string>& outIdents, std::unordered_set<std::string>& outAnnotationNames) {
    collectReferencedIdentsInAnns(f.annotations, outIdents, outAnnotationNames);
    for (const auto& tp : f.typeParams) {
        if (tp.hasUpperBound) {
            collectReferencedIdentsInTypeName(tp.upperBound, outIdents, outAnnotationNames);
        }
    }
    for (const auto& wc : f.whereConstraints) {
        collectReferencedIdentsInTypeName(wc.bound, outIdents, outAnnotationNames);
    }
    if (f.hasReceiver) {
        collectReferencedIdentsInTypeName(f.receiverType, outIdents, outAnnotationNames);
    }
    for (const auto& p : f.params) {
        collectReferencedIdentsInAnns(p.annotations, outIdents, outAnnotationNames);
        collectReferencedIdentsInTypeName(p.type, outIdents, outAnnotationNames);
        collectReferencedIdentsInExpr(p.defaultValue.get(), outIdents, outAnnotationNames);
    }
    if (f.hasReturnType) {
        collectReferencedIdentsInTypeName(f.returnType, outIdents, outAnnotationNames);
    }
    collectReferencedIdentsInExpr(f.body.get(), outIdents, outAnnotationNames);
}

void collectReferencedIdentsInStmt(const AstStmt* s, std::unordered_set<std::string>& outIdents, std::unordered_set<std::string>& outAnnotationNames) {
    if (s == nullptr) {
        return;
    }
    collectReferencedIdentsInAnns(s->annotations, outIdents, outAnnotationNames);
    if (s->hasTypeAnnot) {
        collectReferencedIdentsInTypeName(s->typeAnnot, outIdents, outAnnotationNames);
    }
    for (const auto& di : s->destructureItems) {
        if (di.hasTypeAnnot) {
            collectReferencedIdentsInTypeName(di.typeAnnot, outIdents, outAnnotationNames);
        }
    }
    for (const AstExpr* child : {s->initExpr.get(), s->delegateExpr.get(), s->target.get(), s->value.get(), s->cond.get(), s->body.get(), s->iterable.get(), s->expr.get()}) {
        collectReferencedIdentsInExpr(child, outIdents, outAnnotationNames);
    }
    if (s->localFunc) {
        collectReferencedIdentsInFuncDecl(*s->localFunc, outIdents, outAnnotationNames);
    }
    if (s->localType) {
        collectReferencedIdentsInTypeDecl(*s->localType, outIdents, outAnnotationNames);
    }
}

void collectReferencedIdentsInTypeDecl(const AstTypeDecl& td, std::unordered_set<std::string>& outIdents, std::unordered_set<std::string>& outAnnotationNames) {
    collectReferencedIdentsInAnns(td.annotations, outIdents, outAnnotationNames);
    for (const auto& tp : td.typeParams) {
        if (tp.hasUpperBound) {
            collectReferencedIdentsInTypeName(tp.upperBound, outIdents, outAnnotationNames);
        }
    }
    for (const auto& wc : td.whereConstraints) {
        collectReferencedIdentsInTypeName(wc.bound, outIdents, outAnnotationNames);
    }
    for (const auto& pp : td.primaryParams) {
        collectReferencedIdentsInAnns(pp.annotations, outIdents, outAnnotationNames);
        collectReferencedIdentsInTypeName(pp.type, outIdents, outAnnotationNames);
        collectReferencedIdentsInExpr(pp.defaultValue.get(), outIdents, outAnnotationNames);
    }
    for (const auto& si : td.superInterfaces) {
        collectReferencedIdentsInTypeName(si, outIdents, outAnnotationNames);
    }
    for (const auto& sd : td.superDelegates) {
        collectReferencedIdentsInExpr(sd.get(), outIdents, outAnnotationNames);
    }
    for (const auto& bf : td.bodyFields) {
        collectReferencedIdentsInAnns(bf.annotations, outIdents, outAnnotationNames);
        if (bf.hasReceiver) {
            collectReferencedIdentsInTypeName(bf.receiverType, outIdents, outAnnotationNames);
        }
        if (bf.hasTypeAnnot) {
            collectReferencedIdentsInTypeName(bf.typeAnnot, outIdents, outAnnotationNames);
        }
        collectReferencedIdentsInExpr(bf.initExpr.get(), outIdents, outAnnotationNames);
        collectReferencedIdentsInExpr(bf.delegateExpr.get(), outIdents, outAnnotationNames);
        collectReferencedIdentsInExpr(bf.getter.body.get(), outIdents, outAnnotationNames);
        collectReferencedIdentsInExpr(bf.setter.body.get(), outIdents, outAnnotationNames);
    }
    for (const auto& ib : td.initBlocks) {
        collectReferencedIdentsInExpr(ib.get(), outIdents, outAnnotationNames);
    }
    for (const auto& sc : td.secondaryCtors) {
        collectReferencedIdentsInAnns(sc.annotations, outIdents, outAnnotationNames);
        for (const auto& p : sc.params) {
            collectReferencedIdentsInAnns(p.annotations, outIdents, outAnnotationNames);
            collectReferencedIdentsInTypeName(p.type, outIdents, outAnnotationNames);
            collectReferencedIdentsInExpr(p.defaultValue.get(), outIdents, outAnnotationNames);
        }
        for (const auto& da : sc.delegateArgs) {
            collectReferencedIdentsInExpr(da.value.get(), outIdents, outAnnotationNames);
        }
        collectReferencedIdentsInExpr(sc.body.get(), outIdents, outAnnotationNames);
    }
    for (const auto& ev : td.enumVariants) {
        for (const auto& p : ev.params) {
            collectReferencedIdentsInAnns(p.annotations, outIdents, outAnnotationNames);
            collectReferencedIdentsInTypeName(p.type, outIdents, outAnnotationNames);
        }
    }
    for (const auto& m : td.methods) {
        collectReferencedIdentsInFuncDecl(m, outIdents, outAnnotationNames);
    }
    if (td.companion) {
        collectReferencedIdentsInTypeDecl(*td.companion, outIdents, outAnnotationNames);
    }
    for (const auto& nt : td.nestedTypes) {
        if (nt) {
            collectReferencedIdentsInTypeDecl(*nt, outIdents, outAnnotationNames);
        }
    }
}

void collectTemplateExprPtrs(const AstExpr* e, std::unordered_set<const AstExpr*>& outPtrs) {
    if (e == nullptr) {
        return;
    }
    outPtrs.insert(e);
    collectTemplateExprPtrs(e->callArrayLenExpr.get(), outPtrs);
    for (const auto& te : e->templateExprs) {
        collectTemplateExprPtrs(te.get(), outPtrs);
    }
    for (const auto& ia : e->indexArgs) {
        collectTemplateExprPtrs(ia.get(), outPtrs);
    }
    for (const auto& ca : e->callArgs) {
        collectTemplateExprPtrs(ca.value.get(), outPtrs);
    }
    for (const auto& we : e->whenEntries) {
        for (const auto& wc : we.conditions) {
            collectTemplateExprPtrs(wc.expr.get(), outPtrs);
        }
        collectTemplateExprPtrs(we.body.get(), outPtrs);
    }
    for (const auto& st : e->stmts) {
        if (!st) {
            continue;
        }
        for (const AstExpr* child : {st->initExpr.get(), st->delegateExpr.get(), st->target.get(), st->value.get(), st->cond.get(), st->body.get(), st->iterable.get(), st->expr.get()}) {
            collectTemplateExprPtrs(child, outPtrs);
        }
        if (st->localFunc) {
            for (const auto& p : st->localFunc->params) {
                collectTemplateExprPtrs(p.defaultValue.get(), outPtrs);
            }
            collectTemplateExprPtrs(st->localFunc->body.get(), outPtrs);
        }
    }
    for (const AstExpr* child : {e->object.get(), e->indexExpr.get(), e->operand.get(), e->lhs.get(), e->rhs.get(), e->callee.get(), e->trailingLambda.get(), e->lambdaBody.get(), e->cond.get(), e->thenBranch.get(), e->elseBranch.get(),
                                 e->whenSubject.get(), e->tailExpr.get(), e->returnValue.get()}) {
        collectTemplateExprPtrs(child, outPtrs);
    }
}

} // namespace

// ============================================================================
// YklibInterfaceExtractor：从已检查的上游模块抽取无源码契约接口与模板
// ============================================================================

bool YklibInterfaceExtractor::extractAndSerialize(const TypeChecker& checker, const HirModule& hir, const LirModule& lir, const std::string& moduleName, const std::string& moduleVersion, const std::vector<YklibDirectDep>& directDeps,
                                                  const std::vector<ModuleFileInput>& moduleInputs, const ModulePlan& plan, std::vector<uint8_t>& outManifestSection, std::vector<uint8_t>& outTypedHirSection, std::string& outErr) {
    outErr.clear();

    // 1. 构建段 1 清单与契约表
    YklibManifestContract mc;
    mc.moduleName = moduleName;
    mc.moduleVersion = moduleVersion;
    mc.directDeps = directDeps;

    std::unordered_set<std::string> seenExt;
    for (const auto& fn : lir.functions) {
        if (!fn.isImported && fn.isExternal) {
            std::string key = fn.externalDll + "|" + fn.externalSymbol;
            if (seenExt.insert(key).second) {
                mc.externalImports.push_back(YklibExternalImport{fn.externalDll, fn.externalSymbol});
            }
        }
        if (fn.isExported && !fn.isImported) {
            mc.exportedFuncs.push_back(CompiledFuncContract{moduleName, fn.exportSymbolKey.empty() ? fn.name : fn.exportSymbolKey, fn.sigHash});
        }
    }
    mc.exportedTypeContracts = hir.exportedTypeContracts;
    mc.exportedBodyContracts = hir.exportedBodyContracts;
    mc.hostTypeContracts = hir.hostTypeContracts;
    mc.nativeRequirements = hir.nativeRequirements;
    for (const auto& t : hir.templates) {
        if (!t.dependency && t.published && !t.contractKey.empty()) {
            mc.exportedTemplates.push_back(CompiledTemplateLoc{t.contractKey, t.name, t.sourceFile, t.loc.line, t.loc.column, t.loc.offset, t.typeDeclaration});
        }
    }
    serializeManifestSection(mc, outManifestSection);

    // 2. 建立源 AST 节点到 TypeChecker 解析事实的反向索引
    auto toPrecomputedConst = [&](const TypeChecker::ConstVal& cv) -> AstPrecomputedConst {
        AstPrecomputedConst pc;
        switch (cv.kind) {
        case TypeChecker::ConstVal::Kind::None:
            pc.kind = AstPrecomputedConst::Kind::None;
            break;
        case TypeChecker::ConstVal::Kind::Int:
            if (checker.m_types.isValid(cv.type) && checker.m_types.isUnsignedInt(cv.type)) {
                pc.kind = AstPrecomputedConst::Kind::UInt;
                pc.uintVal = cv.intBits;
            } else {
                pc.kind = AstPrecomputedConst::Kind::Int;
                pc.intVal = static_cast<int64_t>(cv.intBits);
            }
            break;
        case TypeChecker::ConstVal::Kind::Float:
            pc.kind = AstPrecomputedConst::Kind::Float;
            pc.floatVal = cv.floatVal;
            break;
        case TypeChecker::ConstVal::Kind::Bool:
            pc.kind = AstPrecomputedConst::Kind::Bool;
            pc.boolVal = cv.boolVal;
            break;
        case TypeChecker::ConstVal::Kind::Char:
            pc.kind = AstPrecomputedConst::Kind::Char;
            pc.charVal = cv.charVal;
            break;
        case TypeChecker::ConstVal::Kind::String:
            pc.kind = AstPrecomputedConst::Kind::String;
            pc.strVal = cv.strVal;
            break;
        }
        return pc;
    };

    std::unordered_map<const AstFuncDecl*, const TypeChecker::FuncSig*> funcSigByAst;
    for (const auto& sig : checker.m_funcSigs) {
        if (sig.astDecl != nullptr && !sig.isDep) {
            funcSigByAst.try_emplace(sig.astDecl, &sig);
        }
    }
    std::unordered_map<const AstFuncDecl*, TypeId> ifaceMethodRetByAst;
    for (const auto& [iid, im] : checker.m_interfaces) {
        (void)iid;
        if (im.isDep) {
            continue;
        }
        for (const auto& ms : im.abstractMethods) {
            if (ms.astDecl != nullptr) {
                ifaceMethodRetByAst.try_emplace(ms.astDecl, ms.returnType);
            }
        }
    }

    std::unordered_map<const AstTypeDecl*, TypeId> nonGenericTypeIdByAst;
    for (const auto& [tid, sm] : checker.m_structs) {
        if (sm.astDecl != nullptr && sm.typeParamBindings.empty()) {
            nonGenericTypeIdByAst.try_emplace(sm.astDecl, tid);
        }
    }
    for (const auto& [iid, im] : checker.m_interfaces) {
        if (im.astDecl != nullptr && checker.m_types.get(iid).genericBaseName.empty()) {
            nonGenericTypeIdByAst.try_emplace(im.astDecl, iid);
        }
    }
    for (const auto& [aid, am] : checker.m_annotationClasses) {
        if (am.astDecl != nullptr) {
            nonGenericTypeIdByAst.try_emplace(am.astDecl, aid);
        }
    }

    std::unordered_map<const AstGlobalVarDecl*, const TypeChecker::GlobalInfo*> globalInfoByAst;
    for (const auto& [gkey, gi] : checker.m_globals) {
        (void)gkey;
        if (gi.astDecl != nullptr && !gi.isDep) {
            globalInfoByAst.emplace(gi.astDecl, &gi);
        }
    }

    auto makeLogicalFuncKey = [&](const std::string& filePath, const AstFuncDecl& f) { return moduleName + "|" + filePath + "|" + std::to_string(f.loc.offset) + "|" + f.name; };

    std::unordered_map<std::string, const AstFuncDecl*> funcAstByLogicalKey;
    for (const auto& inp : moduleInputs) {
        if (inp.isDep || inp.ast == nullptr || inp.moduleName != moduleName) {
            continue;
        }
        for (const auto& fn : inp.ast->functions) {
            funcAstByLogicalKey.emplace(makeLogicalFuncKey(inp.filePath, fn), &fn);
        }
        auto regTypeFuncs = [&](auto& self, const AstTypeDecl& td) -> void {
            for (const auto& m : td.methods) {
                funcAstByLogicalKey.emplace(makeLogicalFuncKey(inp.filePath, m), &m);
            }
            for (const auto& nt : td.nestedTypes) {
                if (nt) {
                    self(self, *nt);
                }
            }
            if (td.companion) {
                self(self, *td.companion);
            }
        };
        for (const auto& st : inp.ast->structs) {
            regTypeFuncs(regTypeFuncs, st);
        }
    }

    // 3. 计算保留集合（API 可见根 + 插件上下文 provider/hook + 模板未绑定候选签名 + 布局依赖类型）
    std::unordered_set<const AstTypeDecl*> apiKeptTypes;
    std::unordered_set<const AstTypeDecl*> opaqueLayoutTypes;
    std::unordered_set<const AstFuncDecl*> apiKeptFuncs;
    std::unordered_set<const AstFuncDecl*> signatureOnlyKeptFuncs;
    std::unordered_set<const AstGlobalVarDecl*> keptGlobals;
    std::unordered_set<const AstTypeAliasDecl*> keptTypeAliases;

    auto markApiType = [&](auto& self, const AstTypeDecl& td) -> void {
        if (!apiKeptTypes.insert(&td).second) {
            return;
        }
        if (td.companion && typeHasAnyApiExportedMember(*td.companion)) {
            self(self, *td.companion);
        }
        for (const auto& nt : td.nestedTypes) {
            if (nt && typeHasAnyApiExportedMember(*nt)) {
                self(self, *nt);
            }
        }
    };

    for (const auto& inp : moduleInputs) {
        if (inp.isDep || inp.ast == nullptr || inp.moduleName != moduleName) {
            continue;
        }
        for (const auto& g : inp.ast->globals) {
            if (isApiExportedVis(g.visibility, g.annotations)) {
                keptGlobals.insert(&g);
            }
        }
        for (const auto& f : inp.ast->functions) {
            if ((f.name != "main" || f.hasReceiver) && isApiExportedVis(f.visibility, f.annotations)) {
                apiKeptFuncs.insert(&f);
            }
        }
        for (const auto& ta : inp.ast->typeAliases) {
            if (isApiExportedVis(ta.visibility, ta.annotations)) {
                keptTypeAliases.insert(&ta);
            }
        }
        for (const auto& st : inp.ast->structs) {
            if (typeHasAnyApiExportedMember(st)) {
                markApiType(markApiType, st);
            }
        }
    }

    auto isTemplateFunc = [&](const AstFuncDecl& f, const AstTypeDecl* owner) { return f.isInline || !f.typeParams.empty() || (owner != nullptr && !owner->typeParams.empty()); };

    // 检查插件编辑中引用的 provider / BuiltExpr::target
    for (const auto& ed : plan.edits) {
        auto fit = funcAstByLogicalKey.find(ed.key);
        if (fit == funcAstByLogicalKey.end()) {
            continue;
        }
        const AstFuncDecl* targetFn = fit->second;
        bool isKept = apiKeptFuncs.contains(targetFn);
        if (!isKept) {
            for (const AstTypeDecl* td : apiKeptTypes) {
                for (const auto& m : td->methods) {
                    if (&m == targetFn && isApiExportedVis(m.visibility, m.annotations)) {
                        isKept = true;
                        break;
                    }
                }
                if (isKept) {
                    break;
                }
            }
        }
        if (!isKept) {
            continue;
        }
        if (ed.provider != INVALID_LIR_ID && ed.provider < plan.symbols.size()) {
            if (auto pit = funcAstByLogicalKey.find(plan.symbols[ed.provider]); pit != funcAstByLogicalKey.end()) {
                if (!apiKeptFuncs.contains(pit->second)) {
                    signatureOnlyKeptFuncs.insert(pit->second);
                }
            }
        }
        auto markBuiltCalls = [&](auto& self, const BuiltExpr& be) -> void {
            if (be.op == YK_BUILD_CALL && be.target < plan.symbols.size()) {
                if (auto cit = funcAstByLogicalKey.find(plan.symbols[be.target]); cit != funcAstByLogicalKey.end()) {
                    if (!apiKeptFuncs.contains(cit->second)) {
                        signatureOnlyKeptFuncs.insert(cit->second);
                    }
                }
            }
            for (const auto& op : be.operands) {
                self(self, op);
            }
        };
        for (const auto& ly : ed.layers) {
            markBuiltCalls(markBuiltCalls, ly.value);
            if (ly.condition.has_value()) {
                markBuiltCalls(markBuiltCalls, *ly.condition);
            }
        }
    }

    // 扫描所有保留模板表达式中的 m_templateFacts，仅保留未绑定同名重载的签名骨架以保持 B8-1/B8-2 绑定分歧与指纹一致
    std::unordered_set<const AstExpr*> keptTemplateExprs;
    auto gatherFuncTemplateExprs = [&](const AstFuncDecl& f, bool bodyIsTemplate) {
        for (const auto& p : f.params) {
            collectTemplateExprPtrs(p.defaultValue.get(), keptTemplateExprs);
        }
        if (bodyIsTemplate) {
            collectTemplateExprPtrs(f.body.get(), keptTemplateExprs);
        }
    };
    for (const AstFuncDecl* f : apiKeptFuncs) {
        gatherFuncTemplateExprs(*f, isTemplateFunc(*f, nullptr));
    }
    for (const AstTypeDecl* td : apiKeptTypes) {
        bool genOwner = !td->typeParams.empty();
        for (const auto& pp : td->primaryParams) {
            collectTemplateExprPtrs(pp.defaultValue.get(), keptTemplateExprs);
        }
        if (genOwner) {
            for (const auto& sd : td->superDelegates) {
                collectTemplateExprPtrs(sd.get(), keptTemplateExprs);
            }
            for (const auto& bf : td->bodyFields) {
                collectTemplateExprPtrs(bf.initExpr.get(), keptTemplateExprs);
                collectTemplateExprPtrs(bf.delegateExpr.get(), keptTemplateExprs);
                collectTemplateExprPtrs(bf.getter.body.get(), keptTemplateExprs);
                collectTemplateExprPtrs(bf.setter.body.get(), keptTemplateExprs);
            }
            for (const auto& ib : td->initBlocks) {
                collectTemplateExprPtrs(ib.get(), keptTemplateExprs);
            }
        }
        for (const auto& sc : td->secondaryCtors) {
            if (genOwner || isApiExportedVis(sc.visibility, sc.annotations)) {
                for (const auto& p : sc.params) {
                    collectTemplateExprPtrs(p.defaultValue.get(), keptTemplateExprs);
                }
                if (genOwner) {
                    for (const auto& da : sc.delegateArgs) {
                        collectTemplateExprPtrs(da.value.get(), keptTemplateExprs);
                    }
                    collectTemplateExprPtrs(sc.body.get(), keptTemplateExprs);
                }
            }
        }
        for (const auto& m : td->methods) {
            if (genOwner || isApiExportedVis(m.visibility, m.annotations)) {
                gatherFuncTemplateExprs(m, isTemplateFunc(m, td));
            }
        }
    }
    for (const auto& [exprPtr, fact] : checker.m_templateFacts) {
        if (!keptTemplateExprs.contains(exprPtr)) {
            continue;
        }
        auto considerCand = [&](const AstFuncDecl* cand) {
            if (cand == nullptr || apiKeptFuncs.contains(cand)) {
                return;
            }
            signatureOnlyKeptFuncs.insert(cand);
        };
        if (fact.target != nullptr) {
            considerCand(fact.target);
        } else {
            for (const AstFuncDecl* cand : fact.candidates) {
                considerCand(cand);
            }
        }
    }

    // 收集所有保留类型存储字段与保留函数签名引用的非公开名义类型（作为不透明布局骨架保留）
    std::unordered_set<TypeId> privateDepStubTypeIds;
    std::vector<TypeId> typeWorklist;
    std::unordered_set<TypeId> visitedTypeIds;
    auto enqueueTypeId = [&](TypeId tid) {
        if (!checker.m_types.isValid(tid)) {
            return;
        }
        TypeId canon = checker.m_types.canonicalOf(tid);
        if (visitedTypeIds.insert(canon).second) {
            typeWorklist.push_back(canon);
        }
    };

    for (const AstTypeDecl* td : apiKeptTypes) {
        if (auto it = nonGenericTypeIdByAst.find(td); it != nonGenericTypeIdByAst.end()) {
            const TypeInfo& ti = checker.m_types.get(checker.m_types.canonicalOf(it->second));
            for (const auto& f : ti.fields) {
                enqueueTypeId(f.type);
            }
            for (const auto& ev : ti.enumVariants) {
                for (const auto& vf : ev.fields) {
                    enqueueTypeId(vf.type);
                }
            }
        }
    }
    for (const AstFuncDecl* sf : signatureOnlyKeptFuncs) {
        if (auto sit = funcSigByAst.find(sf); sit != funcSigByAst.end()) {
            for (TypeId pt : sit->second->paramTypes) {
                enqueueTypeId(pt);
            }
            enqueueTypeId(sit->second->returnType);
        }
    }

    while (!typeWorklist.empty()) {
        TypeId cur = typeWorklist.back();
        typeWorklist.pop_back();
        const TypeInfo& ti = checker.m_types.get(cur);
        if (ti.kind == TypeKind::Nullable || ti.kind == TypeKind::InlineArray || ti.kind == TypeKind::Range || ti.kind == TypeKind::RawArray) {
            enqueueTypeId(ti.elemType);
            continue;
        }
        if (ti.kind == TypeKind::Function) {
            for (TypeId pt : ti.funcParamTypes) {
                enqueueTypeId(pt);
            }
            enqueueTypeId(ti.funcReturnType);
            continue;
        }
        for (TypeId ga : ti.genericDisplayArgs) {
            enqueueTypeId(ga);
        }

        const AstTypeDecl* astDecl = nullptr;
        std::string ownerMod;
        if (auto sit = checker.m_structs.find(cur); sit != checker.m_structs.end()) {
            astDecl = sit->second.astDecl;
            ownerMod = sit->second.ownerModule;
        } else if (auto iit = checker.m_interfaces.find(cur); iit != checker.m_interfaces.end()) {
            astDecl = iit->second.astDecl;
            ownerMod = iit->second.ownerModule;
        }
        if (astDecl == nullptr) {
            continue;
        }
        if (ownerMod.empty() || ownerMod == moduleName) {
            if (!apiKeptTypes.contains(astDecl) && opaqueLayoutTypes.insert(astDecl).second) {
                for (const auto& f : ti.fields) {
                    enqueueTypeId(f.type);
                }
                for (const auto& ev : ti.enumVariants) {
                    for (const auto& vf : ev.fields) {
                        enqueueTypeId(vf.type);
                    }
                }
            }
        } else if (ownerMod != "std" && !checker.isModuleApiDep(ownerMod)) {
            if (privateDepStubTypeIds.insert(cur).second) {
                for (const auto& f : ti.fields) {
                    enqueueTypeId(f.type);
                }
                for (const auto& ev : ti.enumVariants) {
                    for (const auto& vf : ev.fields) {
                        enqueueTypeId(vf.type);
                    }
                }
            }
        }
    }

    // 4. 构造剥离后的类型与函数辅助闭包
    auto attachFuncDemandFlags = [&](const AstFuncDecl& orig, AstFuncDecl& dst) {
        if (orig.typeParams.empty()) {
            return;
        }
        if (auto it = checker.m_declParamForceSpecialize.find(&orig); it != checker.m_declParamForceSpecialize.end()) {
            dst.precomputedForceSpecialize.resize(it->second.size());
            for (size_t i = 0; i < it->second.size(); ++i) {
                dst.precomputedForceSpecialize[i] = it->second[i] ? 1u : 0u;
            }
        }
        if (auto it = checker.m_declParamNeedsWitness.find(&orig); it != checker.m_declParamNeedsWitness.end()) {
            dst.precomputedNeedsWitness.resize(it->second.size());
            for (size_t i = 0; i < it->second.size(); ++i) {
                dst.precomputedNeedsWitness[i] = it->second[i] ? 1u : 0u;
            }
        }
    };

    auto buildStrippedFunc = [&](const AstFuncDecl& orig, const AstTypeDecl* owner, bool forceSignatureOnly) -> AstFuncDecl {
        bool keepBody = !forceSignatureOnly && isTemplateFunc(orig, owner);
        AstFuncDecl dst = cloneFuncDecl(orig, keepBody);
        attachFuncDemandFlags(orig, dst);
        if (!keepBody) {
            if (owner != nullptr && owner->kind == AstTypeDeclKind::Interface && orig.body != nullptr) {
                dst.hasStrippedDefaultBody = true;
            }
            if (!orig.hasReturnType) {
                TypeId retTid = INVALID_TYPE_ID;
                if (auto sit = funcSigByAst.find(&orig); sit != funcSigByAst.end()) {
                    retTid = sit->second->returnType;
                } else if (auto iit = ifaceMethodRetByAst.find(&orig); iit != ifaceMethodRetByAst.end()) {
                    retTid = iit->second;
                }
                if (checker.m_types.isValid(retTid)) {
                    dst.strippedInferredReturnSig = checker.logicalSignature(retTid);
                    dst.strippedInferredReturnTypeName = checker.m_types.nameOf(retTid);
                }
            }
        }
        return dst;
    };

    auto buildOpaqueLayoutField = [&](const AstStructFieldDecl& orig, TypeId resolvedFieldType, bool isDelegated, TypeId delegateType) -> AstStructFieldDecl {
        AstStructFieldDecl dst;
        dst.loc = orig.loc;
        dst.visibility = orig.visibility;
        dst.isVal = orig.isVal;
        dst.isConst = false;
        dst.isOverride = orig.isOverride;
        dst.isLateinit = orig.isLateinit;
        dst.annotations = cloneAnnotations(orig.annotations);
        dst.name = orig.name;
        dst.hasTypeAnnot = true;
        if (orig.hasTypeAnnot) {
            dst.typeAnnot = cloneTypeName(orig.typeAnnot);
        }
        if (checker.m_types.isValid(resolvedFieldType) && (!orig.hasTypeAnnot || dst.typeAnnot.precomputedLogicalSig.empty())) {
            dst.typeAnnot.loc = orig.loc;
            dst.typeAnnot.precomputedLogicalSig = checker.logicalSignature(resolvedFieldType);
        }
        dst.hasStrippedDefault = (orig.initExpr != nullptr || orig.delegateExpr != nullptr || orig.hasStrippedDefault);
        if (isDelegated && checker.m_types.isValid(delegateType)) {
            dst.precomputedBackingMode = 1u;
            dst.strippedDelegateTypeSig = checker.logicalSignature(delegateType);
        } else {
            dst.precomputedBackingMode = 2u;
        }
        return dst;
    };

    auto buildStrippedType = [&](auto& self, const AstTypeDecl& orig, bool isOpaqueOnly) -> AstTypeDecl {
        if (!orig.typeParams.empty()) {
            AstTypeDecl dst = cloneTypeDeclFull(orig);
            if (auto it = checker.m_typeDeclParamNeedsRuntime.find(&orig); it != checker.m_typeDeclParamNeedsRuntime.end()) {
                dst.precomputedNeedsRuntimeType.resize(it->second.size());
                for (size_t i = 0; i < it->second.size(); ++i) {
                    dst.precomputedNeedsRuntimeType[i] = it->second[i] ? 1u : 0u;
                }
            }
            for (size_t mi = 0; mi < orig.methods.size() && mi < dst.methods.size(); ++mi) {
                attachFuncDemandFlags(orig.methods[mi], dst.methods[mi]);
            }
            if (isOpaqueOnly) {
                // 仅用于布局/签名的私有泛型类或接口清空方法与构造体
                if (dst.kind == AstTypeDeclKind::Class || dst.kind == AstTypeDeclKind::Interface) {
                    dst.bodyFields.clear();
                    dst.initBlocks.clear();
                    dst.initOrder.clear();
                    dst.secondaryCtors.clear();
                    dst.methods.clear();
                    dst.superInterfaces.clear();
                    dst.superDelegates.clear();
                }
            }
            return dst;
        }

        if (orig.isAnnotation) {
            return cloneTypeDeclFull(orig);
        }

        TypeId tid = INVALID_TYPE_ID;
        if (auto it = nonGenericTypeIdByAst.find(&orig); it != nonGenericTypeIdByAst.end()) {
            tid = it->second;
        }

        // 不透明私有 class / interface 仅需保留类型头即可维持 8 字节引用指针布局与修饰名一致
        if (isOpaqueOnly && (orig.kind == AstTypeDeclKind::Class || orig.kind == AstTypeDeclKind::Interface || orig.kind == AstTypeDeclKind::Object)) {
            AstTypeDecl stub;
            stub.kind = orig.kind;
            stub.loc = orig.loc;
            stub.visibility = orig.visibility;
            stub.isSealed = orig.isSealed;
            stub.isFunInterface = orig.isFunInterface;
            stub.name = orig.name;
            return stub;
        }

        AstTypeDecl dst;
        dst.kind = orig.kind;
        dst.loc = orig.loc;
        dst.visibility = orig.visibility;
        dst.isData = orig.isData;
        dst.isSealed = orig.isSealed;
        dst.isFunInterface = orig.isFunInterface;
        dst.isAnnotation = orig.isAnnotation;
        dst.isAnonymous = orig.isAnonymous;
        dst.annotations = cloneAnnotations(orig.annotations);
        dst.name = orig.name;
        dst.hasPrimaryCtor = orig.hasPrimaryCtor;
        dst.hasStrippedInitBlock = !orig.initBlocks.empty() || orig.hasStrippedInitBlock;

        bool keepPrimaryDefaults = !isOpaqueOnly && isApiExportedVis(orig.visibility, orig.annotations);
        for (size_t pi = 0; pi < orig.primaryParams.size(); ++pi) {
            AstParam p = cloneParam(orig.primaryParams[pi], keepPrimaryDefaults);
            dst.primaryParams.push_back(std::move(p));
        }

        if (!isOpaqueOnly) {
            for (const auto& si : orig.superInterfaces) {
                dst.superInterfaces.push_back(cloneTypeName(si));
            }
            if (!orig.superDelegates.empty()) {
                dst.hasStrippedSuperDelegates.resize(orig.superInterfaces.size(), 0u);
                for (size_t si = 0; si < orig.superInterfaces.size() && si < orig.superDelegates.size(); ++si) {
                    if (orig.superDelegates[si] != nullptr) {
                        dst.hasStrippedSuperDelegates[si] = 1u;
                    }
                }
            }
        }

        if (orig.kind == AstTypeDeclKind::Interface) {
            if (checker.m_types.isValid(tid)) {
                auto iit = checker.m_interfaces.find(tid);
                if (iit != checker.m_interfaces.end() && iit->second.isSealed) {
                    bool hidden = iit->second.hasHiddenSealedSubtype;
                    auto checkSubtreeVisible = [&](auto& walk, TypeId curIface) -> void {
                        auto cit = checker.m_interfaces.find(curIface);
                        if (cit == checker.m_interfaces.end()) {
                            return;
                        }
                        for (TypeId subI : cit->second.directSubInterfaces) {
                            auto subIt = checker.m_interfaces.find(subI);
                            if (subIt == checker.m_interfaces.end() || subIt->second.astDecl == nullptr || !apiKeptTypes.contains(subIt->second.astDecl)) {
                                hidden = true;
                                return;
                            }
                            walk(walk, subI);
                        }
                        for (TypeId implT : cit->second.directImplementors) {
                            auto smIt = checker.m_structs.find(checker.m_types.canonicalOf(implT));
                            if (smIt != checker.m_structs.end() && (smIt->second.ownerModule.empty() || smIt->second.ownerModule == moduleName)) {
                                if (smIt->second.astDecl == nullptr || !apiKeptTypes.contains(smIt->second.astDecl)) {
                                    hidden = true;
                                    return;
                                }
                            }
                        }
                    };
                    checkSubtreeVisible(checkSubtreeVisible, tid);
                    dst.hasHiddenSealedSubtype = hidden;
                }
            }
            for (const auto& bf : orig.bodyFields) {
                AstStructFieldDecl f;
                f.loc = bf.loc;
                f.visibility = bf.visibility;
                f.isVal = bf.isVal;
                f.isOverride = bf.isOverride;
                f.annotations = cloneAnnotations(bf.annotations);
                f.name = bf.name;
                f.hasTypeAnnot = bf.hasTypeAnnot;
                if (bf.hasTypeAnnot) {
                    f.typeAnnot = cloneTypeName(bf.typeAnnot);
                }
                f.getter = cloneAccessor(bf.getter, false);
                f.setter = cloneAccessor(bf.setter, false);
                dst.bodyFields.push_back(std::move(f));
            }
            for (const auto& m : orig.methods) {
                dst.methods.push_back(buildStrippedFunc(m, &orig, false));
            }
        } else {
            const TypeChecker::StructMeta* smeta = nullptr;
            if (checker.m_types.isValid(tid)) {
                auto sit = checker.m_structs.find(tid);
                if (sit != checker.m_structs.end()) {
                    smeta = &sit->second;
                }
            }
            for (const auto& ev : orig.enumVariants) {
                AstEnumVariantDecl dev;
                dev.loc = ev.loc;
                dev.name = ev.name;
                dev.hasParens = ev.hasParens;
                for (const auto& p : ev.params) {
                    dev.params.push_back(cloneParam(p, false));
                }
                dst.enumVariants.push_back(std::move(dev));
            }
            for (const auto& bf : orig.bodyFields) {
                if (bf.hasReceiver) {
                    if (isOpaqueOnly || !isApiExportedVis(bf.visibility, bf.annotations)) {
                        continue;
                    }
                    AstStructFieldDecl extf;
                    extf.loc = bf.loc;
                    extf.visibility = bf.visibility;
                    extf.isVal = bf.isVal;
                    extf.annotations = cloneAnnotations(bf.annotations);
                    extf.hasReceiver = true;
                    extf.receiverType = cloneTypeName(bf.receiverType);
                    extf.name = bf.name;
                    extf.hasTypeAnnot = bf.hasTypeAnnot;
                    if (bf.hasTypeAnnot) {
                        extf.typeAnnot = cloneTypeName(bf.typeAnnot);
                    }
                    extf.getter = cloneAccessor(bf.getter, false);
                    extf.setter = cloneAccessor(bf.setter, false);
                    dst.bodyFields.push_back(std::move(extf));
                    continue;
                }

                const TypeChecker::PropMeta* pm = nullptr;
                if (smeta != nullptr) {
                    auto pit = smeta->props.find(bf.name);
                    if (pit != smeta->props.end()) {
                        pm = &pit->second;
                    }
                }
                bool isApiProp = !isOpaqueOnly && isApiExportedVis(bf.visibility, bf.annotations);
                bool hasStorage = (pm != nullptr) && (pm->hasBackingField || pm->isDelegated);

                if (bf.isConst) {
                    if (!isApiProp || pm == nullptr || !pm->hasConstVal) {
                        continue;
                    }
                    AstStructFieldDecl cf;
                    cf.loc = bf.loc;
                    cf.visibility = bf.visibility;
                    cf.isVal = true;
                    cf.isConst = true;
                    cf.annotations = cloneAnnotations(bf.annotations);
                    cf.name = bf.name;
                    cf.hasTypeAnnot = true;
                    if (bf.hasTypeAnnot) {
                        cf.typeAnnot = cloneTypeName(bf.typeAnnot);
                    } else {
                        cf.typeAnnot.loc = bf.loc;
                        cf.typeAnnot.precomputedLogicalSig = checker.logicalSignature(pm->constVal.type);
                    }
                    cf.precomputedConst = toPrecomputedConst(pm->constVal);
                    dst.bodyFields.push_back(std::move(cf));
                    continue;
                }

                if (!hasStorage && !isApiProp) {
                    continue;
                }

                if (isOpaqueOnly || !isApiProp) {
                    // 非公开存储字段：保留不透明布局元数据（偏移、大小、对齐、hasStrippedDefault），彻底剥离表达式与访问器
                    TypeId fType = (pm != nullptr) ? pm->type : INVALID_TYPE_ID;
                    TypeId dType = (pm != nullptr) ? pm->delegateType : INVALID_TYPE_ID;
                    bool isDel = (pm != nullptr) && pm->isDelegated;
                    dst.bodyFields.push_back(buildOpaqueLayoutField(bf, fType, isDel, dType));
                } else {
                    AstStructFieldDecl pf;
                    pf.loc = bf.loc;
                    pf.visibility = bf.visibility;
                    pf.isVal = bf.isVal;
                    pf.isOverride = bf.isOverride;
                    pf.isLateinit = bf.isLateinit;
                    pf.annotations = cloneAnnotations(bf.annotations);
                    pf.name = bf.name;
                    pf.hasTypeAnnot = true;
                    if (bf.hasTypeAnnot) {
                        pf.typeAnnot = cloneTypeName(bf.typeAnnot);
                    } else if (pm != nullptr && checker.m_types.isValid(pm->type)) {
                        pf.typeAnnot.loc = bf.loc;
                        pf.typeAnnot.precomputedLogicalSig = checker.logicalSignature(pm->type);
                    }
                    pf.hasStrippedDefault = (bf.initExpr != nullptr || bf.delegateExpr != nullptr || bf.hasStrippedDefault);
                    if (pm != nullptr && pm->isDelegated && checker.m_types.isValid(pm->delegateType)) {
                        pf.precomputedBackingMode = 1u;
                        pf.strippedDelegateTypeSig = checker.logicalSignature(pm->delegateType);
                    } else {
                        pf.precomputedBackingMode = (pm != nullptr && pm->hasBackingField) ? 2u : 1u;
                        pf.getter = cloneAccessor(bf.getter, false);
                        pf.setter = cloneAccessor(bf.setter, false);
                    }
                    dst.bodyFields.push_back(std::move(pf));
                }
            }

            if (!isOpaqueOnly) {
                for (const auto& sc : orig.secondaryCtors) {
                    if (isApiExportedVis(sc.visibility, sc.annotations)) {
                        dst.secondaryCtors.push_back(cloneSecondaryCtor(sc, false));
                    }
                }
                for (const auto& m : orig.methods) {
                    if (isApiExportedVis(m.visibility, m.annotations)) {
                        dst.methods.push_back(buildStrippedFunc(m, &orig, false));
                    } else if (signatureOnlyKeptFuncs.contains(&m)) {
                        dst.methods.push_back(buildStrippedFunc(m, &orig, true));
                    }
                }
            }
        }

        if (!isOpaqueOnly) {
            if (orig.companion && (apiKeptTypes.contains(orig.companion.get()) || opaqueLayoutTypes.contains(orig.companion.get()))) {
                dst.companion = std::make_unique<AstTypeDecl>(self(self, *orig.companion, !apiKeptTypes.contains(orig.companion.get())));
            }
            for (const auto& nt : orig.nestedTypes) {
                if (nt && (apiKeptTypes.contains(nt.get()) || opaqueLayoutTypes.contains(nt.get()))) {
                    dst.nestedTypes.push_back(std::make_unique<AstTypeDecl>(self(self, *nt, !apiKeptTypes.contains(nt.get()))));
                }
            }
        }
        return dst;
    };

    // 5. 第一遍生成各文件保留声明，再扫描保留树中引用的编译期常量或私有注解类进行按需补全
    struct PendingFile {
        const ModuleFileInput* inp = nullptr;
        YklibDeserializedFile out;
    };
    std::vector<PendingFile> pendingFiles;
    for (const auto& inp : moduleInputs) {
        if (inp.isDep || inp.ast == nullptr || inp.moduleName != moduleName) {
            continue;
        }
        PendingFile pf;
        pf.inp = &inp;
        pf.out.ownerModule = moduleName;
        pf.out.filePath = inp.filePath;
        pf.out.isOpaquePrivateDepStub = false;
        pf.out.ast.hasNamespace = inp.ast->hasNamespace;
        pf.out.ast.namespaceLoc = inp.ast->namespaceLoc;
        pf.out.ast.namespaceName = inp.ast->namespaceName;
        pf.out.ast.imports = inp.ast->imports;
        pendingFiles.push_back(std::move(pf));
    }

    auto buildGlobalDecl = [&](const AstGlobalVarDecl& orig) -> AstGlobalVarDecl {
        AstGlobalVarDecl dst;
        dst.loc = orig.loc;
        dst.visibility = orig.visibility;
        dst.isVal = orig.isVal;
        dst.isConst = orig.isConst;
        dst.isLateinit = orig.isLateinit;
        dst.annotations = cloneAnnotations(orig.annotations);
        for (const auto& tp : orig.typeParams) {
            dst.typeParams.push_back(cloneTypeParam(tp));
        }
        for (const auto& wc : orig.whereConstraints) {
            dst.whereConstraints.push_back(cloneWhereConstraint(wc));
        }
        dst.hasReceiver = orig.hasReceiver;
        if (orig.hasReceiver) {
            dst.receiverType = cloneTypeName(orig.receiverType);
        }
        dst.name = orig.name;
        const TypeChecker::GlobalInfo* gi = nullptr;
        if (auto it = globalInfoByAst.find(&orig); it != globalInfoByAst.end()) {
            gi = it->second;
        }
        dst.hasTypeAnnot = orig.hasTypeAnnot;
        if (orig.hasTypeAnnot) {
            dst.typeAnnot = cloneTypeName(orig.typeAnnot);
        } else if (gi != nullptr && checker.m_types.isValid(gi->type)) {
            dst.hasTypeAnnot = true;
            dst.typeAnnot.loc = orig.loc;
            dst.typeAnnot.precomputedLogicalSig = checker.logicalSignature(gi->type);
        }
        if (orig.isConst && gi != nullptr && gi->hasConstVal) {
            dst.precomputedConst = toPrecomputedConst(gi->constVal);
        } else if (orig.hasReceiver) {
            dst.getter = cloneAccessor(orig.getter, false);
            dst.setter = cloneAccessor(orig.setter, false);
        }
        return dst;
    };

    auto populatePendingFiles = [&]() {
        for (auto& pf : pendingFiles) {
            const AstModule& srcAst = *pf.inp->ast;
            AstModule& dstAst = pf.out.ast;
            dstAst.globals.clear();
            dstAst.functions.clear();
            dstAst.structs.clear();
            dstAst.typeAliases.clear();
            dstAst.declOrder.clear();

            for (const auto& g : srcAst.globals) {
                if (keptGlobals.contains(&g)) {
                    size_t idx = dstAst.globals.size();
                    dstAst.globals.push_back(buildGlobalDecl(g));
                    dstAst.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Global, idx});
                }
            }
            for (const auto& st : srcAst.structs) {
                if (apiKeptTypes.contains(&st) || opaqueLayoutTypes.contains(&st)) {
                    size_t idx = dstAst.structs.size();
                    dstAst.structs.push_back(buildStrippedType(buildStrippedType, st, !apiKeptTypes.contains(&st)));
                    dstAst.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Type, idx});
                }
            }
            for (const auto& f : srcAst.functions) {
                if (apiKeptFuncs.contains(&f)) {
                    size_t idx = dstAst.functions.size();
                    dstAst.functions.push_back(buildStrippedFunc(f, nullptr, false));
                    dstAst.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Func, idx});
                } else if (signatureOnlyKeptFuncs.contains(&f)) {
                    size_t idx = dstAst.functions.size();
                    dstAst.functions.push_back(buildStrippedFunc(f, nullptr, true));
                    dstAst.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Func, idx});
                }
            }
            for (const auto& ta : srcAst.typeAliases) {
                if (keptTypeAliases.contains(&ta)) {
                    size_t idx = dstAst.typeAliases.size();
                    AstTypeAliasDecl dta;
                    dta.loc = ta.loc;
                    dta.visibility = ta.visibility;
                    dta.annotations = cloneAnnotations(ta.annotations);
                    dta.name = ta.name;
                    for (const auto& tp : ta.typeParams) {
                        dta.typeParams.push_back(cloneTypeParam(tp));
                    }
                    dta.targetType = cloneTypeName(ta.targetType);
                    dstAst.typeAliases.push_back(std::move(dta));
                    dstAst.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::TypeAlias, idx});
                }
            }
        }
    };

    populatePendingFiles();

    // 检查保留树中引用的本模块非公开 const val（如 InlineArray<T, PRIV_LEN> 或 @Align(PRIV_ALIGN)）与非公开注解类，必要时补全（仅存求值后常量值）
    bool addedExtra = false;
    std::unordered_set<std::string> refIdents;
    std::unordered_set<std::string> refAnns;
    for (const auto& pf : pendingFiles) {
        for (const auto& g : pf.out.ast.globals) {
            collectReferencedIdentsInAnns(g.annotations, refIdents, refAnns);
            if (g.hasTypeAnnot) {
                collectReferencedIdentsInTypeName(g.typeAnnot, refIdents, refAnns);
            }
        }
        for (const auto& s : pf.out.ast.structs) {
            collectReferencedIdentsInTypeDecl(s, refIdents, refAnns);
        }
        for (const auto& f : pf.out.ast.functions) {
            collectReferencedIdentsInFuncDecl(f, refIdents, refAnns);
        }
        for (const auto& ta : pf.out.ast.typeAliases) {
            collectReferencedIdentsInAnns(ta.annotations, refIdents, refAnns);
            collectReferencedIdentsInTypeName(ta.targetType, refIdents, refAnns);
        }
    }
    for (const auto& pf : pendingFiles) {
        for (const auto& g : pf.inp->ast->globals) {
            if (g.isConst && !keptGlobals.contains(&g) && refIdents.contains(g.name)) {
                keptGlobals.insert(&g);
                addedExtra = true;
            }
        }
        for (const auto& st : pf.inp->ast->structs) {
            if (st.isAnnotation && !apiKeptTypes.contains(&st) && refAnns.contains(st.name)) {
                apiKeptTypes.insert(&st);
                addedExtra = true;
            }
        }
    }
    if (addedExtra) {
        populatePendingFiles();
    }

    // 6. 为来自私有依赖（api: false）且被保留类型私有字段引用的名义类型合成自包含不透明布局桩
    std::vector<YklibDeserializedFile> finalFiles;
    if (!privateDepStubTypeIds.empty()) {
        std::map<std::pair<std::string, std::string>, std::vector<TypeId>> stubsByModAndNs;
        for (TypeId stubTid : privateDepStubTypeIds) {
            std::string smod, sns;
            if (auto sit = checker.m_structs.find(stubTid); sit != checker.m_structs.end()) {
                smod = sit->second.ownerModule;
                sns = sit->second.ownerNamespace.empty() ? smod : sit->second.ownerNamespace;
            } else if (auto iit = checker.m_interfaces.find(stubTid); iit != checker.m_interfaces.end()) {
                smod = iit->second.ownerModule;
                sns = iit->second.ownerNamespace.empty() ? smod : iit->second.ownerNamespace;
            }
            if (!smod.empty()) {
                stubsByModAndNs[{smod, sns}].push_back(stubTid);
            }
        }
        size_t stubIdx = 0;
        for (const auto& [modNs, tids] : stubsByModAndNs) {
            YklibDeserializedFile sf;
            sf.ownerModule = modNs.first;
            sf.filePath = "yklib_privstub:" + moduleName + "/" + modNs.first + "/" + std::to_string(stubIdx++) + ".yk";
            sf.isOpaquePrivateDepStub = true;
            sf.ast.hasNamespace = true;
            sf.ast.namespaceName = modNs.second;
            for (TypeId stid : tids) {
                const AstTypeDecl* origDecl = nullptr;
                if (auto sit = checker.m_structs.find(stid); sit != checker.m_structs.end()) {
                    origDecl = sit->second.astDecl;
                } else if (auto iit = checker.m_interfaces.find(stid); iit != checker.m_interfaces.end()) {
                    origDecl = iit->second.astDecl;
                }
                if (origDecl != nullptr) {
                    size_t idx = sf.ast.structs.size();
                    AstTypeDecl stubDecl = buildStrippedType(buildStrippedType, *origDecl, true);
                    if (stubDecl.visibility == AstVisibility::Private) {
                        stubDecl.visibility = AstVisibility::Internal;
                    }
                    sf.ast.structs.push_back(std::move(stubDecl));
                    sf.ast.declOrder.push_back(AstModule::DeclRef{AstModule::DeclKind::Type, idx});
                }
            }
            finalFiles.push_back(std::move(sf));
        }
    }

    for (auto& pf : pendingFiles) {
        finalFiles.push_back(std::move(pf.out));
    }

    // 7. 压缩并裁剪 ModulePlan（仅保留最终存在于 finalFiles 中的函数编辑及被引用的符号键）
    std::unordered_set<std::string> emittedFuncKeys;
    std::unordered_set<std::string> emittedTemplateKeys;
    for (const auto& ff : finalFiles) {
        if (ff.isOpaquePrivateDepStub) {
            continue;
        }
        for (const auto& fn : ff.ast.functions) {
            std::string k = makeLogicalFuncKey(ff.filePath, fn);
            emittedFuncKeys.insert(k);
            if (isTemplateFunc(fn, nullptr)) {
                emittedTemplateKeys.insert(k);
            }
        }
        auto scanEmittedType = [&](auto& self, const AstTypeDecl& td) -> void {
            for (const auto& m : td.methods) {
                std::string k = makeLogicalFuncKey(ff.filePath, m);
                emittedFuncKeys.insert(k);
                if (isTemplateFunc(m, &td)) {
                    emittedTemplateKeys.insert(k);
                }
            }
            for (const auto& nt : td.nestedTypes) {
                if (nt) {
                    self(self, *nt);
                }
            }
            if (td.companion) {
                self(self, *td.companion);
            }
        };
        for (const auto& st : ff.ast.structs) {
            scanEmittedType(scanEmittedType, st);
        }
    }

    ModulePlan compactedPlan;
    compactedPlan.module = moduleName;
    std::unordered_map<std::string, uint32_t> newSymIndex;
    auto internPlanSymbol = [&](uint32_t oldIdx, uint32_t& outNewIdx) -> bool {
        if (oldIdx >= plan.symbols.size()) {
            return false;
        }
        const std::string& symKey = plan.symbols[oldIdx];
        if (!emittedFuncKeys.contains(symKey)) {
            return false;
        }
        auto it = newSymIndex.find(symKey);
        if (it != newSymIndex.end()) {
            outNewIdx = it->second;
            return true;
        }
        uint32_t nid = static_cast<uint32_t>(compactedPlan.symbols.size());
        compactedPlan.symbols.push_back(symKey);
        newSymIndex.emplace(symKey, nid);
        outNewIdx = nid;
        return true;
    };

    auto remapBuiltExpr = [&](auto& self, BuiltExpr& be) -> bool {
        if (be.op == YK_BUILD_CALL) {
            uint32_t newTarget = 0;
            if (!internPlanSymbol(be.target, newTarget)) {
                return false;
            }
            be.target = newTarget;
        }
        for (auto& op : be.operands) {
            if (!self(self, op)) {
                return false;
            }
        }
        return true;
    };

    for (const auto& ed : plan.edits) {
        if (!emittedFuncKeys.contains(ed.key)) {
            continue;
        }
        bool isTmpl = emittedTemplateKeys.contains(ed.key);
        ModulePlan::Edit ned;
        ned.key = ed.key;
        ned.provider = INVALID_LIR_ID;
        ned.propagate = ed.propagate;
        if (ed.provider != INVALID_LIR_ID) {
            uint32_t newProv = 0;
            if (!internPlanSymbol(ed.provider, newProv)) {
                outErr = "failed to pack .yklib: context provider for '" + ed.key + "' is not preserved in package interface";
                return false;
            }
            ned.provider = newProv;
        }
        if (isTmpl) {
            ned.replacement = ed.replacement;
            ned.layers = ed.layers;
            for (auto& ly : ned.layers) {
                if (!remapBuiltExpr(remapBuiltExpr, ly.value) || (ly.condition.has_value() && !remapBuiltExpr(remapBuiltExpr, *ly.condition))) {
                    outErr = "failed to pack .yklib: plugin body layer target for template '" + ed.key + "' is not preserved in package interface";
                    return false;
                }
            }
        }
        if (ned.provider != INVALID_LIR_ID || ned.replacement.has_value() || !ned.layers.empty()) {
            compactedPlan.edits.push_back(std::move(ned));
        }
    }

    TypedHirSerializer ser;
    outTypedHirSection = ser.finish(finalFiles, compactedPlan);
    return true;
}

bool YklibInterfaceExtractor::verifyLoadedPackageAgainstChecker(TypeChecker& checker, HirModule& hir, const LirModule& lir, const YklibLoadedPackage& pkg, std::string& outErr) {
    const std::string& depMod = pkg.manifest.moduleName;

    std::unordered_map<std::string, uint64_t> expectedFuncs;
    for (const auto& ef : pkg.manifest.exportedFuncs) {
        expectedFuncs.emplace(ef.symbolKey, ef.sigHash);
    }

    std::unordered_map<std::string, uint64_t> expectedTypes;
    for (const auto& et : pkg.manifest.exportedTypeContracts) {
        expectedTypes.emplace(et.key, et.hash);
    }

    std::unordered_map<std::string, uint64_t> expectedBodies;
    for (const auto& eb : pkg.manifest.exportedBodyContracts) {
        expectedBodies.emplace(eb.key, eb.hash);
    }

    // 1. 校验从反序列化 Typed-HIR 推导的依赖函数签名哈希与实际导入函数契约
    for (const auto& hf : hir.functions) {
        if (hf.id >= checker.m_funcSigs.size()) {
            continue;
        }
        const auto& sig = checker.m_funcSigs[hf.id];
        if (!sig.isDep || sig.ownerModule != depMod || sig.isInline || hf.exportSymbolKey.empty()) {
            continue;
        }
        if (!sig.typeParamBindings.empty()) {
            continue;
        }
        if (checker.m_types.isValid(sig.ownerStructType) && !checker.m_types.get(sig.ownerStructType).genericBaseName.empty()) {
            continue;
        }
        bool isExp = (sig.visibility == AstVisibility::Public || sig.isPublishedApi);
        if (!isExp && checker.m_types.isValid(sig.ownerStructType)) {
            auto endsWith = [&](const std::string& suf) { return sig.name.size() >= suf.size() && sig.name.compare(sig.name.size() - suf.size(), suf.size(), suf) == 0; };
            if (auto sit = checker.m_structs.find(sig.ownerStructType); sit != checker.m_structs.end() && (sit->second.visibility == AstVisibility::Public || sit->second.isPublishedApi)) {
                if ((sig.isCtor && !sig.isSingletonInit) || endsWith(".toString") || endsWith(".hashCode") || endsWith(".equals") || endsWith(".copy") || sig.name.find(".component") != std::string::npos) {
                    isExp = true;
                }
            } else if (auto iit = checker.m_interfaces.find(sig.ownerStructType); iit != checker.m_interfaces.end() && (iit->second.visibility == AstVisibility::Public || iit->second.isPublishedApi)) {
                if (endsWith("$default")) {
                    isExp = true;
                }
            }
        }
        if (!isExp) {
            continue;
        }
        auto it = expectedFuncs.find(hf.exportSymbolKey);
        if (it == expectedFuncs.end() || it->second != hf.sigHash) {
            outErr = "tampered .yklib contract in '" + depMod + "': function signature hash mismatch for '" + hf.exportSymbolKey + "'";
            return false;
        }
    }
    for (const auto& imp : lir.imports) {
        if (imp.moduleName != depMod) {
            continue;
        }
        auto it = expectedFuncs.find(imp.symbolKey);
        if (it == expectedFuncs.end() || it->second != imp.sigHash) {
            outErr = "tampered .yklib contract in '" + depMod + "': imported function '" + imp.symbolKey + "' missing or signature hash mismatch";
            return false;
        }
    }

    // 2. 校验从反序列化 Typed-HIR 重算的类型布局哈希与段 1 导出类型契约一致
    std::unordered_set<std::string> matchedNonGenericTypes;
    for (TypeId tid : checker.m_typeOrder) {
        TypeId canon = checker.m_types.canonicalOf(tid);
        const TypeInfo& ti = checker.m_types.get(canon);
        if (ti.isLocal || !ti.genericBaseName.empty()) {
            continue;
        }
        auto sit = checker.m_structs.find(canon);
        if (sit == checker.m_structs.end() || !sit->second.isDep || sit->second.ownerModule != depMod) {
            continue;
        }
        if (sit->second.visibility == AstVisibility::Public || sit->second.isPublishedApi) {
            auto it = expectedTypes.find(ti.mangleName);
            uint64_t actualHash = checker.computeTypeLayoutHash(hir, canon);
            if (it == expectedTypes.end() || it->second != actualHash) {
                outErr = "tampered .yklib contract in '" + depMod + "': type layout hash mismatch for '" + ti.mangleName + "'";
                return false;
            }
            matchedNonGenericTypes.insert(ti.mangleName);
        }
    }
    for (TypeId iid : checker.m_ifaceOrder) {
        TypeId canon = checker.m_types.canonicalOf(iid);
        const TypeInfo& ti = checker.m_types.get(canon);
        if (ti.isLocal || !ti.genericBaseName.empty()) {
            continue;
        }
        auto iit = checker.m_interfaces.find(canon);
        if (iit == checker.m_interfaces.end() || !iit->second.isDep || iit->second.ownerModule != depMod) {
            continue;
        }
        if (iit->second.visibility == AstVisibility::Public || iit->second.isPublishedApi) {
            auto it = expectedTypes.find(ti.mangleName);
            uint64_t actualHash = checker.computeTypeLayoutHash(hir, canon);
            if (it == expectedTypes.end() || it->second != actualHash) {
                outErr = "tampered .yklib contract in '" + depMod + "': interface contract hash mismatch for '" + ti.mangleName + "'";
                return false;
            }
            matchedNonGenericTypes.insert(ti.mangleName);
        }
    }
    for (const auto& [tkey, thash] : expectedTypes) {
        (void)thash;
        if (tkey.find('$') == std::string::npos && !matchedNonGenericTypes.contains(tkey)) {
            outErr = "tampered .yklib contract in '" + depMod + "': unexpected exported type contract '" + tkey + "' missing from Typed-HIR";
            return false;
        }
    }
    for (const auto& impTc : hir.importedTypeContracts) {
        if (impTc.moduleName != depMod) {
            continue;
        }
        auto it = expectedTypes.find(impTc.key);
        if (it == expectedTypes.end() || it->second != impTc.hash) {
            outErr = "tampered .yklib contract in '" + depMod + "': imported type layout hash mismatch for '" + impTc.key + "'";
            return false;
        }
    }

    // 3. 校验所有导出体契约（inline / generic / default / const val）与反序列化 Typed-HIR 重算值 1:1 严格相等
    for (const auto& impBc : hir.importedBodyContracts) {
        if (impBc.moduleName != depMod) {
            continue;
        }
        auto it = expectedBodies.find(impBc.key);
        if (it == expectedBodies.end() || it->second != impBc.hash) {
            outErr = "tampered .yklib contract in '" + depMod + "': imported body contract '" + impBc.key + "' missing or fingerprint mismatch";
            return false;
        }
    }

    // 为消费方本次未直接调用的依赖 inline 函数、泛型模板及默认参数补齐绑定事实（Lowering 已完成，不影响下游产物生成）
    checker.m_hirMod = &hir;
    const uint32_t initialSigCount = static_cast<uint32_t>(checker.m_funcSigs.size());
    for (uint32_t fid = 0; fid < initialSigCount; ++fid) {
        const auto& sig = checker.m_funcSigs[fid];
        if (!sig.isDep || sig.ownerModule != depMod || (sig.visibility != AstVisibility::Public && !sig.isPublishedApi)) {
            continue;
        }
        for (const auto* defExpr : sig.paramDefaults) {
            if (defExpr != nullptr) {
                checker.m_defaultUses.insert(defExpr);
            }
        }
        if (sig.isInline && sig.astDecl != nullptr && sig.astDecl->body != nullptr && sig.astDecl->typeParams.empty() && (!checker.m_types.isValid(sig.ownerStructType) || checker.m_types.get(sig.ownerStructType).genericBaseName.empty())) {
            checker.prepareCallee(fid);
        }
    }
    auto registerGenericGroupForVerify = [&](const auto& groups) {
        for (const auto& [gname, list] : groups) {
            (void)gname;
            for (const auto& gf : list) {
                if (!gf.isDep || gf.ownerModule != depMod || gf.astDecl == nullptr) {
                    continue;
                }
                if (gf.astDecl->visibility == AstVisibility::Public || isApiExportedVis(gf.astDecl->visibility, gf.astDecl->annotations)) {
                    checker.m_importGenericFunctions.insert(gf.astDecl);
                    for (const auto& p : gf.astDecl->params) {
                        if (p.defaultValue != nullptr) {
                            checker.m_defaultUses.insert(p.defaultValue.get());
                        }
                    }
                }
            }
        }
    };
    registerGenericGroupForVerify(checker.m_genericFuncs);
    registerGenericGroupForVerify(checker.m_genericExtFuncs);
    for (const auto& [tid, smeta] : checker.m_structs) {
        if (smeta.isDep && smeta.ownerModule == depMod && (smeta.visibility == AstVisibility::Public || smeta.isPublishedApi) && checker.m_types.get(tid).genericBaseName.empty()) {
            registerGenericGroupForVerify(smeta.genericMethods);
        }
    }
    for (const auto& [id, iface] : checker.m_interfaces) {
        if (iface.isDep && iface.ownerModule == depMod && (iface.visibility == AstVisibility::Public || iface.isPublishedApi) && checker.m_types.get(id).genericBaseName.empty()) {
            for (const auto& method : iface.abstractMethods) {
                for (size_t i = 0; method.declaringInterface == id && i < method.paramDefaults.size(); ++i) {
                    if (const auto* value = method.paramDefaults[i]) {
                        checker.m_defaultUses.insert(value);
                    }
                }
            }
        }
    }
    for (const auto& [tname, list] : checker.m_genericTypes) {
        (void)tname;
        for (const auto& gt : list) {
            if (!gt.isDep || gt.ownerModule != depMod || gt.astDecl == nullptr || (gt.astDecl->visibility != AstVisibility::Public && !gt.isPublishedApi)) {
                continue;
            }
            std::string bkey = "gtype:" + (gt.ownerNamespace.empty() ? depMod : gt.ownerNamespace) + "::" + gt.name;
            checker.m_importTypes[bkey] = gt.astDecl;
            for (const auto& p : gt.astDecl->primaryParams) {
                if (p.defaultValue != nullptr) {
                    checker.m_defaultUses.insert(p.defaultValue.get());
                }
            }
            for (const auto& sc : gt.astDecl->secondaryCtors) {
                for (const auto& p : sc.params) {
                    if (p.defaultValue != nullptr) {
                        checker.m_defaultUses.insert(p.defaultValue.get());
                    }
                }
            }
            for (const auto& m : gt.astDecl->methods) {
                for (const auto& p : m.params) {
                    if (p.defaultValue != nullptr) {
                        checker.m_defaultUses.insert(p.defaultValue.get());
                    }
                }
            }
        }
    }
    checker.m_bodyHashes.clear();
    checker.m_typeBodyHashes.clear();
    checker.m_semantics.reset();
    checker.planSharing(checker.m_contractInputs, false);

    std::unordered_map<std::string, uint64_t> recomputedBodies;
    auto recordRecomputedDefaults = [&](const std::string& owner, const std::vector<AstParam>& params, size_t offset) {
        for (size_t i = 0; i < params.size(); ++i) {
            if (const auto* value = params[i].defaultValue.get()) {
                recomputedBodies.try_emplace("default:" + owner + ":" + std::to_string(offset + i), checker.defaultFingerprint(*value));
            }
        }
    };
    for (const auto& sig : checker.m_funcSigs) {
        if (!sig.isDep || sig.ownerModule != depMod || (sig.visibility != AstVisibility::Public && !sig.isPublishedApi)) {
            continue;
        }
        if ((!checker.m_types.isValid(sig.ownerStructType) || checker.m_types.get(sig.ownerStructType).genericBaseName.empty()) && (!sig.astDecl || sig.astDecl->typeParams.empty())) {
            for (size_t i = 0; i < sig.paramDefaults.size(); ++i) {
                if (const auto* expr = sig.paramDefaults[i]; expr && !checker.interfaceDefaultMethod(sig)) {
                    recomputedBodies.try_emplace(checker.defaultContractKey(sig, i), checker.defaultFingerprint(*expr));
                }
            }
        }
        if (sig.isInline && sig.astDecl != nullptr && (!checker.m_types.isValid(sig.ownerStructType) || checker.m_types.get(sig.ownerStructType).genericBaseName.empty()) && sig.astDecl->typeParams.empty()) {
            recomputedBodies.try_emplace("inline:" + checker.computeFuncExportSymbolKey(sig), checker.bodyFingerprint(*sig.astDecl));
        }
    }
    auto checkGenericFuncGroups = [&](const auto& groups, const std::string& owner, bool defaults) {
        for (const auto& [name, list] : groups) {
            for (const auto& gf : list) {
                if (!gf.isDep || gf.ownerModule != depMod || gf.astDecl == nullptr) {
                    continue;
                }
                if (gf.astDecl->visibility != AstVisibility::Public && !isApiExportedVis(gf.astDecl->visibility, gf.astDecl->annotations)) {
                    continue;
                }
                std::string ns = gf.ownerNamespace.empty() ? depMod : gf.ownerNamespace;
                std::string bkey = checker.genericFunctionKey("gfunc:" + ns + "::" + owner + name, *gf.astDecl);
                recomputedBodies.try_emplace(bkey, checker.bodyFingerprint(*gf.astDecl));
                if (defaults) {
                    recordRecomputedDefaults(bkey, gf.astDecl->params, receiverSlotCount(*gf.astDecl, !owner.empty()));
                }
            }
        }
    };
    checkGenericFuncGroups(checker.m_genericFuncs, {}, true);
    checkGenericFuncGroups(checker.m_genericExtFuncs, {}, true);
    for (const auto& [tid, smeta] : checker.m_structs) {
        if (smeta.isDep && smeta.ownerModule == depMod && (smeta.visibility == AstVisibility::Public || smeta.isPublishedApi) && checker.m_types.get(tid).genericBaseName.empty()) {
            checkGenericFuncGroups(smeta.genericMethods, checker.m_types.get(tid).mangleName + ".", true);
        }
    }
    for (const auto& [id, iface] : checker.m_interfaces) {
        if (iface.isDep && iface.ownerModule == depMod && (iface.visibility == AstVisibility::Public || iface.isPublishedApi) && checker.m_types.get(id).genericBaseName.empty()) {
            for (const auto& method : iface.abstractMethods) {
                for (size_t i = 0; method.declaringInterface == id && i < method.paramDefaults.size(); ++i) {
                    if (const auto* value = method.paramDefaults[i]) {
                        if (auto key = checker.interfaceDefaultKey(id, method, i + 1u); !key.empty()) {
                            recomputedBodies.try_emplace(key, checker.defaultFingerprint(*value));
                        }
                    }
                }
            }
        }
    }
    for (const auto& [name, list] : checker.m_genericTypes) {
        (void)name;
        for (const auto& gt : list) {
            if (!gt.isDep || gt.ownerModule != depMod || gt.astDecl == nullptr || (gt.astDecl->visibility != AstVisibility::Public && !gt.isPublishedApi)) {
                continue;
            }
            const auto& decl = *gt.astDecl;
            std::string bkey = "gtype:" + (gt.ownerNamespace.empty() ? depMod : gt.ownerNamespace) + "::" + gt.name;
            recomputedBodies.try_emplace(bkey, checker.bodyFingerprint(decl));
            recordRecomputedDefaults(bkey + ".<init>", decl.primaryParams, 0u);
            for (size_t i = 0; i < decl.secondaryCtors.size(); ++i) {
                recordRecomputedDefaults(bkey + ".<ctor" + std::to_string(i) + ">", decl.secondaryCtors[i].params, 0u);
            }
            for (size_t i = 0; i < decl.methods.size(); ++i) {
                if (auto key = checker.genericMethodKey(gt, decl.methods[i]); !key.empty())
                    recomputedBodies.try_emplace(key, checker.bodyFingerprint(decl.methods[i]));
                recordRecomputedDefaults(bkey + "." + decl.methods[i].name + "#" + std::to_string(i), decl.methods[i].params, receiverSlotCount(decl.methods[i], true));
            }
        }
    }
    for (const auto& [gkey, gi] : checker.m_globals) {
        (void)gkey;
        if (!gi.isDep || gi.ownerModule != depMod || !gi.isConst || !gi.hasConstVal || gi.constContractKey.empty()) {
            continue;
        }
        if (gi.visibility == AstVisibility::Public || gi.isPublishedApi) {
            recomputedBodies.try_emplace(gi.constContractKey, checker.computeConstValHash(gi.constVal));
        }
    }
    for (TypeId tid : checker.m_typeOrder) {
        auto sit = checker.m_structs.find(tid);
        if (sit == checker.m_structs.end() || !sit->second.isDep || sit->second.ownerModule != depMod) {
            continue;
        }
        const auto& meta = sit->second;
        if (meta.declKind != AstTypeDeclKind::Object && meta.declKind != AstTypeDeclKind::Companion) {
            continue;
        }
        for (const auto& pname : meta.propOrder) {
            auto pit = meta.props.find(pname);
            if (pit == meta.props.end() || !pit->second.isConst || !pit->second.hasConstVal || pit->second.constContractKey.empty()) {
                continue;
            }
            if (pit->second.visibility == AstVisibility::Public || pit->second.isPublishedApi) {
                recomputedBodies.try_emplace(pit->second.constContractKey, checker.computeConstValHash(pit->second.constVal));
            }
        }
    }

    for (const auto& [bkey, expectedHash] : expectedBodies) {
        auto it = recomputedBodies.find(bkey);
        if (it == recomputedBodies.end()) {
            outErr = "tampered .yklib contract in '" + depMod + "': exported body contract '" + bkey + "' missing from Typed-HIR";
            return false;
        }
        if (it->second != expectedHash) {
            outErr = "tampered .yklib contract in '" + depMod + "': body contract fingerprint mismatch for '" + bkey + "'";
            return false;
        }
    }
    return true;
}

// ============================================================================
// 公共 C++ 归档读写与组装接口
// ============================================================================

namespace {

struct RawSectionSlice {
    uint32_t kind = 0;
    uint32_t arch = 0;
    const uint8_t* ptr = nullptr;
    size_t size = 0;
};

uint32_t readLeU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) | (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
}

uint64_t readLeU64(const uint8_t* p) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8u; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8u);
    }
    return v;
}

bool parseOuterSections(const uint8_t* data, size_t size, std::vector<RawSectionSlice>& outSlices, std::string& outErr) {
    char errBuf[512];
    errBuf[0] = '\0';
    if (yk_yklib_validate(data, size, nullptr, 0u, errBuf, sizeof(errBuf)) != YK_OK) {
        outErr = errBuf[0] != '\0' ? std::string(errBuf) : "invalid .yklib archive";
        return false;
    }
    uint32_t secCount = readLeU32(data + 32u);
    outSlices.clear();
    outSlices.reserve(secCount);
    for (uint32_t i = 0; i < secCount; ++i) {
        const uint8_t* ent = data + YK_YKLIB_HEADER_SIZE + static_cast<size_t>(i) * YK_YKLIB_SECTION_ENTRY_SIZE;
        RawSectionSlice sl;
        sl.kind = readLeU32(ent + 0u);
        sl.arch = readLeU32(ent + 4u);
        uint64_t off = readLeU64(ent + 8u);
        uint64_t sz = readLeU64(ent + 16u);
        sl.ptr = data + static_cast<size_t>(off);
        sl.size = static_cast<size_t>(sz);
        outSlices.push_back(sl);
    }
    return true;
}

void virtualizeYklibPaths(const std::string& modName, std::vector<std::string>& paths) {
    // 顶层初始化按路径字典序执行，虚拟路径须保留原路径次序，不能让第 10 号文件排到第 2 号之前
    std::vector<size_t> order(paths.size());
    for (size_t i = 0; i < paths.size(); ++i) {
        std::replace(paths[i].begin(), paths[i].end(), '\\', '/');
        order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return paths[a] < paths[b]; });
    const size_t width = std::to_string(paths.size() - 1u).size();
    for (size_t rank = 0; rank < order.size(); ++rank) {
        auto& path = paths[order[rank]];
        std::string base = path.substr(path.find_last_of('/') + 1u);
        std::string index = std::to_string(rank);
        path = "yklib:" + modName + "/" + std::string(width - index.size(), '0') + index + "/" + (base.empty() ? "module.yk" : base);
    }
}

} // namespace

bool inspectYklibManifest(const uint8_t* data, size_t size, YklibManifestContract& outManifest, std::string& outErr) {
    outErr.clear();
    std::vector<RawSectionSlice> slices;
    if (!parseOuterSections(data, size, slices, outErr)) {
        return false;
    }
    for (const auto& sl : slices) {
        if (sl.kind == YK_YKLIB_SEC_MANIFEST_CONTRACT) {
            return deserializeManifestSection(sl.ptr, sl.size, outManifest, outErr);
        }
    }
    outErr = "invalid .yklib archive: missing manifest contract section";
    return false;
}

bool validateAndLoadYklib(const uint8_t* data, size_t size, const std::string& expectedModuleName, YklibLoadedPackage& outPkg, std::string& outErr) {
    outErr.clear();
    outPkg = YklibLoadedPackage{};

    std::vector<RawSectionSlice> slices;
    if (!parseOuterSections(data, size, slices, outErr)) {
        return false;
    }

    const RawSectionSlice* manifestSlice = nullptr;
    const RawSectionSlice* hirSlice = nullptr;
    const RawSectionSlice* ykbSlice = nullptr;

    for (const auto& sl : slices) {
        if (sl.kind == YK_YKLIB_SEC_MANIFEST_CONTRACT) {
            manifestSlice = &sl;
        } else if (sl.kind == YK_YKLIB_SEC_TYPED_HIR) {
            hirSlice = &sl;
        } else if (sl.kind == YK_YKLIB_SEC_BYTECODE) {
            ykbSlice = &sl;
        } else if (sl.kind == YK_YKLIB_SEC_AOT_IMAGE) {
            YkTargetArch tarch = (sl.arch == YK_YKLIB_ARCH_ARM64) ? YK_ARCH_ARM64 : YK_ARCH_X64;
            outPkg.aotImages.push_back(YklibAotSlice{tarch, sl.ptr, sl.size});
        }
    }

    if (manifestSlice == nullptr || hirSlice == nullptr) {
        outErr = "invalid .yklib archive: missing required manifest or Typed-HIR section";
        return false;
    }

    if (!deserializeManifestSection(manifestSlice->ptr, manifestSlice->size, outPkg.manifest, outErr)) {
        return false;
    }
    if (!expectedModuleName.empty() && outPkg.manifest.moduleName != expectedModuleName) {
        outErr = "precompiled .yklib module name mismatch: dependency declared as '" + expectedModuleName + "', but archive contains module '" + outPkg.manifest.moduleName + "'";
        return false;
    }
    for (const auto& img : outPkg.aotImages) {
        if (!validateEmbeddedYknPe(img.data, img.size, img.arch, outPkg.manifest.moduleName, outErr)) {
            return false;
        }
    }
    if (ykbSlice != nullptr && !validateEmbeddedYkbHeader(ykbSlice->ptr, ykbSlice->size, outPkg.manifest.moduleName, outErr)) {
        return false;
    }

    TypedHirDeserializer des(hirSlice->ptr, hirSlice->size);
    if (!des.deserialize(outPkg.files, outPkg.plan)) {
        outErr = des.m_r.m_err.empty() ? "corrupted .yklib Typed-HIR section" : des.m_r.m_err;
        return false;
    }
    if (outPkg.plan.module != outPkg.manifest.moduleName) {
        outErr = "corrupted .yklib archive: ModulePlan module name does not match manifest";
        return false;
    }

    if (ykbSlice != nullptr) {
        outPkg.hasBytecode = true;
        outPkg.bytecodeData = ykbSlice->ptr;
        outPkg.bytecodeSize = ykbSlice->size;
        if (!crossCheckEmbeddedYkb(ykbSlice->ptr, ykbSlice->size, outPkg.manifest, outErr)) {
            return false;
        }
    }
    return true;
}

namespace {

void compileModuleExCore(const YkCompileModuleExOptions& options, YkCompileResult* res, DiagnosticEngine& diag, std::span<const YkPluginPass> passes, const YkCompileResult* const* dependencies, bool normalizeSelfPathsForPack,
                         const std::string& packVersion, const std::vector<YklibDirectDep>& packDirectDeps, YklibPackCompileArtifacts* outPackArtifacts) {
    std::string modName = options.module_name;
    std::vector<std::string> selfPaths;
    selfPaths.reserve(options.file_count);
    for (size_t i = 0; i < options.file_count; ++i) {
        const char* path = options.files[i].file_path;
        selfPaths.emplace_back(path != nullptr ? path : (normalizeSelfPathsForPack ? "module.yk" : "<memory>"));
    }
    if (normalizeSelfPathsForPack) {
        virtualizeYklibPaths(modName, selfPaths);
    }
    const std::string& primaryFile = selfPaths.front();

    struct OwnedParsedFile {
        std::string moduleName;
        std::string filePath;
        bool isDep = false;
        bool isApiDep = true;
        AstModule ast;
    };
    std::vector<OwnedParsedFile> parsed;
    std::vector<YklibLoadedPackage> loadedYklibs;
    std::unordered_set<std::string> providedDepNames;

    bool hasExplicitStdDep = false;
    if (options.deps != nullptr) {
        for (size_t di = 0; di < options.dep_count; ++di) {
            const auto& dep = options.deps[di];
            if (dep.module_name == nullptr || dep.module_name[0] == '\0') {
                diag.error("<compiler>", {}, "invalid empty source dependency module name");
                return;
            }
            std::string dname = dep.module_name;
            if (!providedDepNames.insert(dname).second) {
                diag.error("<compiler>", {}, "duplicate dependency module '" + dname + "'");
                return;
            }
            if (dname == "std") {
                hasExplicitStdDep = true;
            }
        }
    }

    if (options.precompiled_deps != nullptr) {
        loadedYklibs.resize(options.precompiled_dep_count);
        for (size_t pi = 0; pi < options.precompiled_dep_count; ++pi) {
            const auto& pdep = options.precompiled_deps[pi];
            std::string expectedName = (pdep.module_name != nullptr) ? pdep.module_name : "";
            std::string loadErr;
            if (!validateAndLoadYklib(pdep.yklib_data, pdep.yklib_size, expectedName, loadedYklibs[pi], loadErr)) {
                diag.error("<yklib>", {}, loadErr);
                return;
            }
            const std::string& actualName = loadedYklibs[pi].manifest.moduleName;
            if (!providedDepNames.insert(actualName).second) {
                diag.error("<yklib>", {}, "duplicate dependency module '" + actualName + "'");
                return;
            }
            if (actualName == "std") {
                hasExplicitStdDep = true;
            }
        }
    }

    const bool injectBuiltinStd = (modName != "std" && !hasExplicitStdDep);
    if (injectBuiltinStd) {
        providedDepNames.insert("std");
    }

    // 校验所有 .yklib 要求的传递性 api: true 依赖是否均已提供
    for (const auto& pkg : loadedYklibs) {
        for (const auto& rdep : pkg.manifest.directDeps) {
            if (rdep.isApi && !providedDepNames.contains(rdep.name)) {
                diag.error("<yklib>", {}, "precompiled package '" + pkg.manifest.moduleName + "' requires transitive 'api: true' dependency '" + rdep.name + "', which was not provided");
                return;
            }
        }
    }

    auto parseOne = [&](const char* fmod, const std::string& fpath, const char* srcUtf8, size_t srcLen, bool isDep, bool isApiDep) {
        std::string src(srcUtf8 != nullptr ? srcUtf8 : "", srcLen);
        DiagnosticEngine fdiag(fpath);
        Lexer lexer(std::move(src), fdiag);
        auto tokens = lexer.tokenize();
        Parser parser(std::move(tokens), fdiag, std::string(fmod) == "std");
        auto ast = parser.parseModule();
        for (const auto& d : fdiag.items()) {
            diag.error(d.file, SourceLoc{d.line, d.column, 0, 0}, d.message);
        }
        parsed.push_back(OwnedParsedFile{fmod, fpath, isDep, isApiDep, std::move(ast)});
    };

    if (injectBuiltinStd) {
        for (const auto& ef : builtinStdSourceFiles()) {
            parseOne("std", ef.filePath, ef.sourceUtf8, ef.sourceLen, true, true);
        }
    }
    if (options.deps != nullptr) {
        for (size_t di = 0; di < options.dep_count; ++di) {
            const auto& dep = options.deps[di];
            if (dep.module_name == nullptr || dep.files == nullptr) {
                continue;
            }
            for (size_t fi = 0; fi < dep.file_count; ++fi) {
                const auto& sf = dep.files[fi];
                std::string fp = (sf.file_path != nullptr) ? sf.file_path : "<memory>";
                parseOne(dep.module_name, fp, sf.source_utf8, sf.source_len, true, dep.is_api != 0);
            }
        }
    }
    for (size_t fi = 0; fi < options.file_count; ++fi) {
        const auto& sf = options.files[fi];
        parseOne(modName.c_str(), selfPaths[fi], sf.source_utf8, sf.source_len, false, true);
    }

    if (diag.hasErrors()) {
        res->succeeded = 0;
        return;
    }

    // 组装所有 ModuleFileInput（标准库 + 源码依赖 + 预编译 .yklib 反序列化 AST + 当前模块）
    std::vector<ModuleFileInput> inputs;
    std::unordered_set<std::string> providedModulesForStubCheck = providedDepNames;
    for (const auto& p : parsed) {
        if (p.isDep) {
            inputs.push_back(ModuleFileInput{p.moduleName, p.filePath, true, p.isApiDep, &p.ast});
        }
    }
    for (size_t pi = 0; pi < loadedYklibs.size(); ++pi) {
        const bool depIsApi = (options.precompiled_deps[pi].is_api != 0);
        for (const auto& df : loadedYklibs[pi].files) {
            if (df.isOpaquePrivateDepStub && providedModulesForStubCheck.contains(df.ownerModule)) {
                // 若消费方本身显式加载了该依赖模块，则直接使用真实模块定义，跳过不透明桩以避免重复定义
                continue;
            }
            inputs.push_back(ModuleFileInput{df.ownerModule, df.filePath, true, df.isOpaquePrivateDepStub ? false : depIsApi, &df.ast});
        }
    }
    for (const auto& p : parsed) {
        if (!p.isDep) {
            inputs.push_back(ModuleFileInput{p.moduleName, p.filePath, false, true, &p.ast});
        }
    }

    std::unique_ptr<LogicalProgram> activeLogical;
    std::unique_ptr<TypeChecker> activeChecker;
    std::vector<const ModulePlan*> plans;
    res->plan.module = modName;
    if (dependencies != nullptr && options.deps != nullptr) {
        for (size_t i = 0; i < options.dep_count; ++i) {
            const YkCompileResult* depRes = dependencies[i];
            if (depRes == nullptr) {
                continue;
            }
            const auto& dep = options.deps[i];
            if (!depRes->succeeded || !dep.module_name || depRes->plan.module != dep.module_name || dep.file_count != depRes->sources.size()) {
                diag.error({}, "invalid dependency compile result");
                return;
            }
            for (size_t j = 0; j < dep.file_count; ++j) {
                const auto& file = dep.files[j];
                const auto& [path, text] = depRes->sources[j];
                if (path != (file.file_path ? file.file_path : "<memory>") || !file.source_utf8 || text != std::string_view(file.source_utf8, file.source_len)) {
                    diag.error({}, "dependency source mismatch for '" + depRes->plan.module + "'");
                    return;
                }
            }
            if (!depRes->plan.edits.empty()) {
                plans.push_back(&depRes->plan);
            }
        }
    }
    for (const auto& pkg : loadedYklibs) {
        if (!pkg.plan.edits.empty()) {
            plans.push_back(&pkg.plan);
        }
    }

    HirModule hir;
    if (passes.empty() && plans.empty()) {
        activeChecker = std::make_unique<TypeChecker>(modName, primaryFile, diag);
        hir = activeChecker->checkFiles(inputs);
    } else {
        TypeChecker driver(modName, primaryFile, diag);
        hir = runPlugins(driver, inputs, passes, diag, res->plan, plans, &activeChecker, &activeLogical);
    }
    for (size_t i = 0; i < options.file_count; ++i) {
        const auto& file = options.files[i];
        res->sources.emplace_back(std::move(selfPaths[i]), std::string(file.source_utf8 ? file.source_utf8 : "", file.source_len));
    }

    if (diag.hasErrors() || !activeChecker) {
        res->succeeded = 0;
        return;
    }
    TypeChecker& checker = *activeChecker;

    res->plan.sharedGenericCallDeps = hir.sharedGenericCallDeps;
    res->plan.specializedGenericDeps = hir.specializedGenericDeps;
    res->plan.embeddedBodyDeps = hir.embeddedBodyDeps;

    Lowering lowering;
    auto lir = lowering.lower(hir);

    // 对所有加载的 .yklib 执行段 1 契约与段 2 反序列化 Typed-HIR 的逐项防篡改交叉校验
    for (const auto& pkg : loadedYklibs) {
        std::string verifyErr;
        if (!YklibInterfaceExtractor::verifyLoadedPackageAgainstChecker(checker, hir, lir, pkg, verifyErr)) {
            diag.error("<yklib>", {}, verifyErr);
            res->succeeded = 0;
            return;
        }
    }

    res->contracts.moduleName = modName;
    res->contracts.requiredDepModules = hir.requiredDepModules;
    res->contracts.exportedTypeContracts = hir.exportedTypeContracts;
    res->contracts.importedTypeContracts = hir.importedTypeContracts;
    res->contracts.exportedBodyContracts = hir.exportedBodyContracts;
    res->contracts.importedBodyContracts = hir.importedBodyContracts;
    res->contracts.hostTypeContracts = hir.hostTypeContracts;
    res->contracts.nativeRequirements = hir.nativeRequirements;
    for (const auto& fn : lir.functions) {
        if (fn.isExported && !fn.isImported) {
            res->contracts.exportedFuncs.push_back(CompiledFuncContract{modName, fn.exportSymbolKey.empty() ? fn.name : fn.exportSymbolKey, fn.sigHash});
        }
    }
    for (const auto& imp : lir.imports) {
        res->contracts.importedFuncs.push_back(CompiledFuncContract{imp.moduleName, imp.symbolKey, imp.sigHash});
    }
    for (const auto& t : hir.templates) {
        if (!t.dependency && t.published && !t.contractKey.empty()) {
            res->contracts.exportedTemplates.push_back(CompiledTemplateLoc{t.contractKey, t.name, t.sourceFile, t.loc.line, t.loc.column, t.loc.offset, t.typeDeclaration});
        }
    }

    if (outPackArtifacts != nullptr) {
        std::string extErr;
        if (!YklibInterfaceExtractor::extractAndSerialize(checker, hir, lir, modName, packVersion, packDirectDeps, inputs, res->plan, outPackArtifacts->manifestContractSection, outPackArtifacts->typedHirSection, extErr)) {
            diag.error("<yklib>", {}, extErr);
            res->succeeded = 0;
            return;
        }
        if (options.mode == YK_COMPILE_BYTECODE || outPackArtifacts != nullptr) {
            outPackArtifacts->bytecodeSection = emitBytecode(lir, diag);
            if (diag.hasErrors()) {
                res->succeeded = 0;
                return;
            }
            res->outputBytes = outPackArtifacts->bytecodeSection;
        }
        if (options.mode == YK_COMPILE_C11) {
            auto c11 = emitC11(lir);
            outPackArtifacts->c11Source = std::move(c11.cSource);
            outPackArtifacts->moduleSymbol = c11.moduleSymbol;
            res->moduleSymbol = std::move(c11.moduleSymbol);
        }
        res->succeeded = 1;
        return;
    }

    if (options.mode == YK_COMPILE_BYTECODE) {
        res->outputBytes = emitBytecode(lir, diag);
        res->succeeded = diag.hasErrors() ? 0 : 1;
    } else {
        auto c11 = emitC11(lir);
        res->outputBytes.assign(c11.cSource.begin(), c11.cSource.end());
        res->moduleSymbol = std::move(c11.moduleSymbol);
        res->succeeded = 1;
    }
}

} // namespace

YklibPackCompileArtifacts compileModuleForYklib(const YklibPackCompileInput& input) {
    YklibPackCompileArtifacts out;
    auto res = std::make_unique<YkCompileResult>();
    const bool valid = !input.moduleName.empty() && !input.files.empty();
    DiagnosticEngine diag(valid && input.files[0].file_path ? input.files[0].file_path : "<memory>");
    if (!valid) {
        diag.error("<compiler>", {}, "invalid module pack input");
        finalizeCompileResultDiags(*res, std::move(diag));
        out.diags = res->diags;
        out.compileResult = res.release();
        return out;
    }

    YkCompileModuleExOptions opts{};
    opts.module_name = input.moduleName.c_str();
    opts.files = input.files.data();
    opts.file_count = input.files.size();
    opts.deps = input.sourceDeps.empty() ? nullptr : input.sourceDeps.data();
    opts.dep_count = input.sourceDeps.size();
    opts.precompiled_deps = input.precompiledDeps.empty() ? nullptr : input.precompiledDeps.data();
    opts.precompiled_dep_count = input.precompiledDeps.size();
    opts.mode = input.emitC11ForAot ? YK_COMPILE_C11 : YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    const YkCompileResult* const* depResultsPtr = input.sourceDepResults.empty() ? nullptr : input.sourceDepResults.data();

    try {
        compileModuleExCore(opts, res.get(), diag, input.pluginPasses, depResultsPtr, true, input.moduleVersion, input.directDeps, &out);
    } catch (const std::exception& ex) {
        diag.error("<compiler>", {}, std::string("internal compiler error: ") + ex.what());
    } catch (...) {
        diag.error("<compiler>", {}, "unknown internal compiler error");
    }

    if (!input.includeBytecode) {
        out.bytecodeSection.clear();
    }
    finalizeCompileResultDiags(*res, std::move(diag));
    out.succeeded = (res->succeeded != 0);
    out.diags = res->diags;
    out.compileResult = res.release();
    return out;
}

bool assembleYklibArchive(const std::vector<uint8_t>& manifestContractSection, const std::vector<uint8_t>& typedHirSection, const std::vector<uint8_t>* bytecodeSection, std::span<const YklibAotImageInput> aotImages,
                          std::vector<uint8_t>& outYklibBytes, std::string& outErr) {
    outErr.clear();
    if (manifestContractSection.empty() || typedHirSection.empty()) {
        outErr = "cannot assemble .yklib: manifest contract and Typed-HIR sections must be non-empty";
        return false;
    }

    struct PendingSec {
        uint32_t kind = 0;
        uint32_t arch = YK_YKLIB_ARCH_ANY;
        const std::vector<uint8_t>* payload = nullptr;
    };
    // 打包端拒绝混装：内嵌字节码与各架构映像必须与清单模块及当前工具链版本一致
    std::string moduleName;
    std::string moduleVersion;
    BinReader manifest(manifestContractSection.data(), manifestContractSection.size());
    BinReader hir(typedHirSection.data(), typedHirSection.size());
    if (!manifest.readStr(moduleName) || !manifest.readStr(moduleVersion) || !readSectionVersion(manifest, "manifest contract", YK_YKLIB_MANIFEST_SEC_VERSION) || !readSectionVersion(hir, "Typed-HIR", YK_YKLIB_TYPED_HIR_SEC_VERSION)) {
        outErr = "cannot assemble .yklib: " + (manifest.m_err.empty() ? hir.m_err : manifest.m_err);
        return false;
    }
    if (moduleName.empty()) {
        outErr = "cannot assemble .yklib: manifest contract section has no module name";
        return false;
    }
    if (bytecodeSection != nullptr && !bytecodeSection->empty() && !validateEmbeddedYkbHeader(bytecodeSection->data(), bytecodeSection->size(), moduleName, outErr)) {
        outErr = "cannot assemble .yklib: " + outErr;
        return false;
    }
    for (const auto& img : aotImages) {
        if (!img.yknBytes.empty() && !validateEmbeddedYknPe(img.yknBytes.data(), img.yknBytes.size(), img.arch, moduleName, outErr)) {
            outErr = "cannot assemble .yklib: " + outErr;
            return false;
        }
    }

    std::vector<PendingSec> secs;
    secs.push_back(PendingSec{YK_YKLIB_SEC_MANIFEST_CONTRACT, YK_YKLIB_ARCH_ANY, &manifestContractSection});
    secs.push_back(PendingSec{YK_YKLIB_SEC_TYPED_HIR, YK_YKLIB_ARCH_ANY, &typedHirSection});
    if (bytecodeSection != nullptr && !bytecodeSection->empty()) {
        secs.push_back(PendingSec{YK_YKLIB_SEC_BYTECODE, YK_YKLIB_ARCH_ANY, bytecodeSection});
    }
    for (const auto& img : aotImages) {
        if (img.yknBytes.empty()) {
            outErr = "cannot assemble .yklib: empty .ykn AOT image payload";
            return false;
        }
        uint32_t archTag = (img.arch == YK_ARCH_ARM64) ? YK_YKLIB_ARCH_ARM64 : YK_YKLIB_ARCH_X64;
        secs.push_back(PendingSec{YK_YKLIB_SEC_AOT_IMAGE, archTag, &img.yknBytes});
    }

    auto align8 = [](size_t v) -> size_t { return (v + 7u) & ~static_cast<size_t>(7u); };

    const size_t tableEnd = YK_YKLIB_HEADER_SIZE + secs.size() * YK_YKLIB_SECTION_ENTRY_SIZE;
    size_t curOffset = align8(tableEnd);
    std::vector<uint64_t> offsets(secs.size(), 0u);
    for (size_t i = 0; i < secs.size(); ++i) {
        curOffset = align8(curOffset);
        offsets[i] = static_cast<uint64_t>(curOffset);
        curOffset += secs[i].payload->size();
    }
    const size_t totalSize = curOffset;

    std::vector<uint8_t> out(totalSize, 0u);
    // 写入 64 字节头部
    out[0] = YK_YKLIB_MAGIC_0;
    out[1] = YK_YKLIB_MAGIC_1;
    out[2] = YK_YKLIB_MAGIC_2;
    out[3] = YK_YKLIB_MAGIC_3;
    out[4] = YK_YKLIB_MAGIC_4;
    out[5] = YK_YKLIB_MAGIC_5;
    out[6] = YK_YKLIB_MAGIC_6;
    out[7] = YK_YKLIB_MAGIC_7;

    auto putU32 = [&](size_t pos, uint32_t v) {
        for (unsigned i = 0; i < 4u; ++i) {
            out[pos + i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
        }
    };
    auto putU64 = [&](size_t pos, uint64_t v) {
        for (unsigned i = 0; i < 8u; ++i) {
            out[pos + i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
        }
    };

    putU32(8u, YK_YKLIB_FORMAT_VERSION);
    putU32(12u, YK_COMPILER_ABI_VERSION);
    putU32(16u, YK_RUNTIME_ABI_VERSION);
    putU32(20u, YK_BYTECODE_MAJOR_VERSION);
    putU32(24u, YK_YKB_FORMAT_MINOR);
    putU32(28u, YK_PLUGIN_ABI_VERSION);
    putU32(32u, static_cast<uint32_t>(secs.size()));
    putU32(36u, 0u);
    putU64(40u, static_cast<uint64_t>(totalSize));
    putU64(56u, 0ULL);

    for (size_t i = 0; i < secs.size(); ++i) {
        size_t entPos = YK_YKLIB_HEADER_SIZE + i * YK_YKLIB_SECTION_ENTRY_SIZE;
        putU32(entPos + 0u, secs[i].kind);
        putU32(entPos + 4u, secs[i].arch);
        putU64(entPos + 8u, offsets[i]);
        putU64(entPos + 16u, static_cast<uint64_t>(secs[i].payload->size()));
        std::memcpy(out.data() + static_cast<size_t>(offsets[i]), secs[i].payload->data(), secs[i].payload->size());
    }

    uint64_t checksum = ykrt_yklib_fnv1a64(out.data() + YK_YKLIB_HEADER_SIZE, totalSize - YK_YKLIB_HEADER_SIZE);
    putU64(48u, checksum);

    // 写出前执行完整自检，确保生成的 .yklib 100% 合法可反序列化
    YklibLoadedPackage selfCheck;
    if (!validateAndLoadYklib(out.data(), out.size(), "", selfCheck, outErr)) {
        outErr = "internal .yklib self-validation failed: " + outErr;
        return false;
    }

    outYklibBytes = std::move(out);
    return true;
}

YkCompileResult* createCompileResultSnapshotFromYklib(const uint8_t* data, size_t size, std::string& outErr) {
    YklibLoadedPackage pkg;
    if (!validateAndLoadYklib(data, size, "", pkg, outErr)) {
        return nullptr;
    }
    auto res = std::make_unique<YkCompileResult>();
    res->succeeded = 1;
    res->plan = std::move(pkg.plan);
    if (pkg.hasBytecode && pkg.bytecodeData != nullptr && pkg.bytecodeSize > 0u) {
        res->outputBytes.assign(pkg.bytecodeData, pkg.bytecodeData + pkg.bytecodeSize);
    }
    res->contracts.moduleName = pkg.manifest.moduleName;
    for (const auto& d : pkg.manifest.directDeps) {
        res->contracts.requiredDepModules.push_back(d.name);
    }
    res->contracts.exportedFuncs = std::move(pkg.manifest.exportedFuncs);
    res->contracts.exportedTypeContracts = std::move(pkg.manifest.exportedTypeContracts);
    res->contracts.exportedBodyContracts = std::move(pkg.manifest.exportedBodyContracts);
    res->contracts.hostTypeContracts = std::move(pkg.manifest.hostTypeContracts);
    res->contracts.nativeRequirements = std::move(pkg.manifest.nativeRequirements);
    res->contracts.exportedTemplates = std::move(pkg.manifest.exportedTemplates);
    return res.release();
}

} // namespace yk

// ============================================================================
// 对外 C11 编译接口：支持消费无源码预编译 .yklib 依赖包
// ============================================================================

extern "C" {

YkCompileResult* yk_compile_module_with_yklibs(const YkCompileModuleExOptions* options) {
    return yk_compile_linked_with_yklibs(options, nullptr, 0u, nullptr);
}

YkCompileResult* yk_compile_linked_with_yklibs(const YkCompileModuleExOptions* options, const YkPluginPass* passes, size_t count, const YkCompileResult* const* dependencies) {
    try {
        auto res = std::make_unique<YkCompileResult>();
        const bool valid = options != nullptr && options->module_name != nullptr && options->module_name[0] != '\0' && options->files != nullptr && options->file_count > 0u && (options->dep_count == 0u || options->deps != nullptr) &&
                           (options->precompiled_dep_count == 0u || options->precompiled_deps != nullptr);
        yk::DiagnosticEngine diag(valid && options->files[0].file_path ? options->files[0].file_path : "<memory>");
        try {
            if (valid && (count == 0u || passes != nullptr)) {
                std::vector<yk::YklibDirectDep> emptyPackDeps;
                yk::compileModuleExCore(*options, res.get(), diag, {passes, count}, dependencies, false, "", emptyPackDeps, nullptr);
            } else {
                diag.error("<compiler>", {}, "invalid compile options");
            }
        } catch (const std::exception& ex) {
            diag.error("<compiler>", {}, std::string("internal compiler error: ") + ex.what());
        } catch (...) {
            diag.error("<compiler>", {}, "unknown internal compiler error");
        }
        yk::finalizeCompileResultDiags(*res, std::move(diag));
        return res.release();
    } catch (...) {
        return nullptr;
    }
}

} // extern "C"
