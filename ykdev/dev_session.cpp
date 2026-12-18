#include "yaniko/dev.h"

#include "core/dev_bridge.h"
#include "frontend/plugin_host.hpp"
#include "vm/ykb_internal.h"
#include "yklib_archive.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace yk::dev {

namespace fs = std::filesystem;

namespace {

YkTargetArch hostTargetArch() {
#if defined(_M_ARM64) || defined(__aarch64__)
    return YK_ARCH_ARM64;
#else
    return YK_ARCH_X64;
#endif
}

std::string normalizePathStr(const fs::path& p) {
    std::error_code ec;
    fs::path abs = fs::weakly_canonical(p, ec);
    if (ec) {
        abs = fs::absolute(p, ec);
    }
    std::string s = (ec ? p : abs).generic_string();
    return s;
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

uint64_t hashSources(const std::vector<std::pair<std::string, std::string>>& sources) {
    uint64_t h = 14695981039346656037ULL;
    auto mixByte = [&](uint8_t b) { h = (h ^ b) * 1099511628211ULL; };
    auto mixU64 = [&](uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            mixByte(static_cast<uint8_t>(v & 0xFFu));
            v >>= 8u;
        }
    };
    auto mixStr = [&](const std::string& s) {
        mixU64(static_cast<uint64_t>(s.size()));
        for (unsigned char c : s) {
            mixByte(c);
        }
    };
    mixU64(static_cast<uint64_t>(sources.size()));
    for (const auto& [path, text] : sources) {
        mixStr(path);
        mixStr(text);
    }
    return (h == 0ULL) ? 1ULL : h;
}

bool readUtf8FileWithRetry(const fs::path& p, std::string& outContent, std::string& outErr) {
    outContent.clear();
    std::wstring wp = p.wstring();
    HANDLE hFile = INVALID_HANDLE_VALUE;
    DWORD lastErr = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        hFile = CreateFileW(wp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            break;
        }
        lastErr = GetLastError();
        if (lastErr != ERROR_SHARING_VIOLATION && lastErr != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(15);
    }
    if (hFile == INVALID_HANDLE_VALUE) {
        outErr = "failed to open source file '" + p.generic_string() + "' (Win32 error " + std::to_string(lastErr) + ")";
        return false;
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(hFile, &sz) || sz.QuadPart < 0) {
        CloseHandle(hFile);
        outErr = "failed to query file size for '" + p.generic_string() + "'";
        return false;
    }
    size_t len = static_cast<size_t>(sz.QuadPart);
    outContent.resize(len);
    size_t offset = 0;
    while (offset < len) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - offset, 1u << 20u));
        DWORD readBytes = 0;
        if (!ReadFile(hFile, outContent.data() + offset, chunk, &readBytes, nullptr)) {
            CloseHandle(hFile);
            outErr = "failed to read source file '" + p.generic_string() + "'";
            return false;
        }
        if (readBytes == 0) {
            outContent.resize(offset);
            break;
        }
        offset += readBytes;
    }
    CloseHandle(hFile);
    return true;
}

bool collectDirectoryYkFiles(const fs::path& rootDir, std::vector<fs::path>& outFiles, std::string& outErr) {
    outFiles.clear();
    std::error_code ec;
    if (!fs::exists(rootDir, ec) || !fs::is_directory(rootDir, ec)) {
        outErr = "module root directory does not exist: '" + rootDir.generic_string() + "'";
        return false;
    }
    fs::path canonRoot = fs::weakly_canonical(rootDir, ec);
    if (ec) {
        canonRoot = rootDir;
    }
    for (fs::recursive_directory_iterator it(canonRoot, fs::directory_options::skip_permission_denied, ec), end; it != end; it.increment(ec)) {
        if (ec) {
            break;
        }
        const fs::path cur = it->path();
        if (it->is_directory(ec)) {
            if (cur != canonRoot && fs::exists(cur / "yaniko.module.yaml", ec)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (it->is_regular_file(ec) && toLowerAscii(cur.extension().generic_string()) == ".yk") {
            outFiles.push_back(cur);
        }
    }
    std::sort(outFiles.begin(), outFiles.end(), [](const fs::path& a, const fs::path& b) { return normalizePathStr(a) < normalizePathStr(b); });
    if (outFiles.empty()) {
        outErr = "no .yk source files found in module directory '" + rootDir.generic_string() + "'";
        return false;
    }
    return true;
}

bool isAggKind(YkTypeKind k) {
    return k == YK_TYPE_STRUCT || k == YK_TYPE_ARRAY || k == YK_TYPE_RANGE || k == YK_TYPE_ENUM || k == YK_TYPE_NULLABLE_VALUE;
}

const char* effFallbackKey(const char* pk, const char* fk) {
    return (fk != nullptr && fk[0] != '\0') ? fk : pk;
}

uint32_t matchTypeEntry(const YkVmModule* oldMod, uint32_t oldTi, const std::vector<uint8_t>& oldMatched, const YkVmModule* newMod, const std::vector<uint8_t>& newMatched, bool& outViaFallback) {
    outViaFallback = false;
    const YkVmTypeEntry* ote = &oldMod->types[oldTi];
    if (ote->mig_primary_key == nullptr || ote->mig_primary_key[0] == '\0') {
        return UINT32_MAX;
    }
    for (uint32_t nti = 0u; nti < newMod->type_count; ++nti) {
        if (newMatched[nti] != 0u) {
            continue;
        }
        const YkVmTypeEntry* nte = &newMod->types[nti];
        if (nte->mig_kind == ote->mig_kind && nte->mig_primary_key != nullptr && std::strcmp(ote->mig_primary_key, nte->mig_primary_key) == 0) {
            return nti;
        }
    }
    if (ote->mig_fallback_key == nullptr || ote->mig_fallback_key[0] == '\0') {
        return UINT32_MAX;
    }
    uint32_t oldFbCnt = 0u;
    for (uint32_t i = 0u; i < oldMod->type_count; ++i) {
        if ((i == oldTi || oldMatched[i] == 0u) && oldMod->types[i].mig_kind == ote->mig_kind) {
            const char* k = effFallbackKey(oldMod->types[i].mig_primary_key, oldMod->types[i].mig_fallback_key);
            if (k != nullptr && std::strcmp(k, ote->mig_fallback_key) == 0) {
                ++oldFbCnt;
            }
        }
    }
    if (oldFbCnt != 1u) {
        return UINT32_MAX;
    }
    uint32_t found = UINT32_MAX;
    uint32_t newFbCnt = 0u;
    for (uint32_t nti = 0u; nti < newMod->type_count; ++nti) {
        if (newMatched[nti] != 0u || newMod->types[nti].mig_kind != ote->mig_kind) {
            continue;
        }
        const char* k = effFallbackKey(newMod->types[nti].mig_primary_key, newMod->types[nti].mig_fallback_key);
        if (k != nullptr && std::strcmp(k, ote->mig_fallback_key) == 0) {
            found = nti;
            ++newFbCnt;
        }
    }
    if (newFbCnt == 1u) {
        outViaFallback = true;
        return found;
    }
    return UINT32_MAX;
}

uint32_t matchGlobalEntry(const YkVmModule* oldMod, uint32_t oldGi, const std::vector<uint8_t>& oldMatched, const YkVmModule* newMod, const std::vector<uint8_t>& newMatched) {
    const YkVmGlobalDesc* og = &oldMod->global_descs[oldGi];
    if (og->mig_primary_key == nullptr || og->mig_primary_key[0] == '\0') {
        return UINT32_MAX;
    }
    for (uint32_t ngi = 0u; ngi < newMod->global_count; ++ngi) {
        if (newMatched[ngi] != 0u) {
            continue;
        }
        const YkVmGlobalDesc* ng = &newMod->global_descs[ngi];
        if (ng->mig_primary_key != nullptr && std::strcmp(og->mig_primary_key, ng->mig_primary_key) == 0) {
            return ngi;
        }
    }
    if (og->mig_fallback_key == nullptr || og->mig_fallback_key[0] == '\0') {
        return UINT32_MAX;
    }
    uint32_t oldCnt = 0u;
    for (uint32_t i = 0u; i < oldMod->global_count; ++i) {
        if (i == oldGi || oldMatched[i] == 0u) {
            const char* k = effFallbackKey(oldMod->global_descs[i].mig_primary_key, oldMod->global_descs[i].mig_fallback_key);
            if (k != nullptr && std::strcmp(k, og->mig_fallback_key) == 0) {
                ++oldCnt;
            }
        }
    }
    if (oldCnt != 1u) {
        return UINT32_MAX;
    }
    uint32_t found = UINT32_MAX;
    uint32_t newCnt = 0u;
    for (uint32_t ngi = 0u; ngi < newMod->global_count; ++ngi) {
        if (newMatched[ngi] != 0u) {
            continue;
        }
        const char* k = effFallbackKey(newMod->global_descs[ngi].mig_primary_key, newMod->global_descs[ngi].mig_fallback_key);
        if (k != nullptr && std::strcmp(k, og->mig_fallback_key) == 0) {
            found = ngi;
            ++newCnt;
        }
    }
    return (newCnt == 1u) ? found : UINT32_MAX;
}

bool typeDescsLayoutCompatible(const YkVmTypeEntry* oldTe, const YkVmTypeEntry* newTe) {
    const YkTypeDesc* o = &oldTe->desc;
    const YkTypeDesc* n = &newTe->desc;
    if (oldTe->mig_layout_hash != newTe->mig_layout_hash) {
        return false;
    }
    if (o->kind != n->kind || o->size != n->size || o->align != n->align || o->heap_size != n->heap_size || o->heap_align != n->heap_align || o->nullable_has_offset != n->nullable_has_offset) {
        return false;
    }
    if (o->ref_offset_count != n->ref_offset_count) {
        return false;
    }
    for (uint32_t i = 0u; i < o->ref_offset_count; ++i) {
        if (o->ref_offsets[i] != n->ref_offsets[i]) {
            return false;
        }
    }
    if (o->sub_field_count != n->sub_field_count) {
        return false;
    }
    for (uint32_t i = 0u; i < o->sub_field_count; ++i) {
        if (o->sub_fields[i].offset != n->sub_fields[i].offset || o->sub_fields[i].count != n->sub_fields[i].count || o->sub_fields[i].stride != n->sub_fields[i].stride) {
            return false;
        }
    }
    if (o->enum_variant_count != n->enum_variant_count) {
        return false;
    }
    for (uint32_t vi = 0u; vi < o->enum_variant_count; ++vi) {
        const YkEnumVariantGcDesc* ov = &o->enum_variants[vi];
        const YkEnumVariantGcDesc* nv = &n->enum_variants[vi];
        if (ov->ref_offset_count != nv->ref_offset_count || ov->sub_field_count != nv->sub_field_count) {
            return false;
        }
        for (uint32_t ri = 0u; ri < ov->ref_offset_count; ++ri) {
            if (ov->ref_offsets[ri] != nv->ref_offsets[ri]) {
                return false;
            }
        }
        for (uint32_t si = 0u; si < ov->sub_field_count; ++si) {
            if (ov->sub_fields[si].offset != nv->sub_fields[si].offset || ov->sub_fields[si].count != nv->sub_fields[si].count || ov->sub_fields[si].stride != nv->sub_fields[si].stride) {
                return false;
            }
        }
    }
    return true;
}

bool classDispatchCompatible(const YkVmModule* oldMod, const YkVmTypeEntry* oldTe, const YkVmModule* newMod, const YkVmTypeEntry* newTe, bool allowSyntheticTidShift, std::string& outReason) {
    const char* tname = (oldTe->desc.name != nullptr) ? oldTe->desc.name : "<class>";
    if (!typeDescsLayoutCompatible(oldTe, newTe)) {
        outReason = std::string("incompatible class field layout change on '") + tname + "' in module '" + newMod->name + "'";
        return false;
    }
    if (!allowSyntheticTidShift) {
        if (oldTe->desc.type_id != newTe->desc.type_id) {
            outReason = std::string("incompatible class runtime type identity change on '") + tname + "' in module '" + newMod->name + "'";
            return false;
        }
        if (oldTe->desc.equality_key != newTe->desc.equality_key) {
            outReason = std::string("incompatible equality_key change on '") + tname + "' in module '" + newMod->name + "'";
            return false;
        }
    } else if ((oldTe->desc.equality_key == 0ULL) != (newTe->desc.equality_key == 0ULL)) {
        outReason = std::string("incompatible equality_key change on '") + tname + "' in module '" + newMod->name + "'";
        return false;
    }
    if (oldTe->desc.interface_count != newTe->desc.interface_count) {
        outReason = std::string("incompatible implemented interface set change on '") + tname + "' in module '" + newMod->name + "'";
        return false;
    }
    for (uint32_t i = 0u; i < oldTe->desc.interface_count; ++i) {
        if (oldTe->desc.interface_ids[i] != newTe->desc.interface_ids[i]) {
            outReason = std::string("incompatible implemented interface set change on '") + tname + "' in module '" + newMod->name + "'";
            return false;
        }
    }
    if (oldTe->itable_count != newTe->itable_count) {
        outReason = std::string("incompatible interface dispatch table change on '") + tname + "' in module '" + newMod->name + "'";
        return false;
    }
    for (uint32_t k = 0u; k < oldTe->itable_count; ++k) {
        const YkITableEntry* oi = &oldTe->itable[k];
        const YkITableEntry* ni = &newTe->itable[k];
        if (oi->iface_id != ni->iface_id || oi->method_count != ni->method_count) {
            outReason = std::string("incompatible interface slot count or order change on '") + tname + "' in module '" + newMod->name + "'";
            return false;
        }
        for (uint32_t m = 0u; m < oi->method_count; ++m) {
            uint32_t ofi = oi->methods[m].vm_func_idx;
            uint32_t nfi = ni->methods[m].vm_func_idx;
            if ((ofi == UINT32_MAX) != (nfi == UINT32_MAX)) {
                outReason = std::string("incompatible interface slot implementation change on '") + tname + "' in module '" + newMod->name + "'";
                return false;
            }
            if (ofi != UINT32_MAX) {
                if (ofi >= oldMod->func_count || nfi >= newMod->func_count) {
                    outReason = std::string("invalid interface dispatch function index on '") + tname + "' in module '" + newMod->name + "'";
                    return false;
                }
                const YkVmFunction* ofn = &oldMod->funcs[ofi];
                const YkVmFunction* nfn = &newMod->funcs[nfi];
                if (ofn->param_count != nfn->param_count || ofn->mig_vslot_sig_hash != nfn->mig_vslot_sig_hash) {
                    outReason = std::string("incompatible interface method signature change on '") + tname + "' in module '" + newMod->name + "'";
                    return false;
                }
            }
        }
    }
    return true;
}

bool checkIntraModuleCompatibility(const YkVmModule* oldMod, const YkVmModule* newMod, std::string& outReason) {
    std::vector<uint8_t> oldTMatched(oldMod->type_count > 0u ? oldMod->type_count : 1u, 0u);
    std::vector<uint8_t> newTMatched(newMod->type_count > 0u ? newMod->type_count : 1u, 0u);
    std::vector<uint32_t> typePartner(oldMod->type_count > 0u ? oldMod->type_count : 1u, UINT32_MAX);
    std::vector<uint8_t> typeViaFb(oldMod->type_count > 0u ? oldMod->type_count : 1u, 0u);

    for (uint32_t oti = 0u; oti < oldMod->type_count; ++oti) {
        const YkVmTypeEntry* ote = &oldMod->types[oti];
        if (ote->mig_kind == static_cast<uint8_t>(YK_YKB_TMIG_CLOSURE_ENV) || ote->mig_primary_key == nullptr || ote->mig_primary_key[0] == '\0') {
            continue;
        }
        for (uint32_t nti = 0u; nti < newMod->type_count; ++nti) {
            if (newTMatched[nti] != 0u) {
                continue;
            }
            const YkVmTypeEntry* nte = &newMod->types[nti];
            if (nte->mig_kind == ote->mig_kind && nte->mig_primary_key != nullptr && std::strcmp(ote->mig_primary_key, nte->mig_primary_key) == 0) {
                typePartner[oti] = nti;
                oldTMatched[oti] = 1u;
                newTMatched[nti] = 1u;
                break;
            }
        }
    }
    for (uint32_t oti = 0u; oti < oldMod->type_count; ++oti) {
        if (oldTMatched[oti] != 0u || oldMod->types[oti].mig_kind == static_cast<uint8_t>(YK_YKB_TMIG_CLOSURE_ENV)) {
            continue;
        }
        bool viaFb = false;
        uint32_t nti = matchTypeEntry(oldMod, oti, oldTMatched, newMod, newTMatched, viaFb);
        if (nti != UINT32_MAX) {
            typePartner[oti] = nti;
            typeViaFb[oti] = viaFb ? 1u : 0u;
            oldTMatched[oti] = 1u;
            newTMatched[nti] = 1u;
        }
    }

    for (uint32_t oti = 0u; oti < oldMod->type_count; ++oti) {
        const YkVmTypeEntry* ote = &oldMod->types[oti];
        uint32_t nti = typePartner[oti];
        uint8_t mk = ote->mig_kind;
        if (mk == static_cast<uint8_t>(YK_YKB_TMIG_NOMINAL) || mk == static_cast<uint8_t>(YK_YKB_TMIG_LOCAL_NOMINAL)) {
            if (nti != UINT32_MAX) {
                const YkVmTypeEntry* nte = &newMod->types[nti];
                bool allowTidShift = (mk == static_cast<uint8_t>(YK_YKB_TMIG_LOCAL_NOMINAL) || typeViaFb[oti] != 0u);
                if (ote->desc.kind == YK_TYPE_INTERFACE) {
                    if (ote->mig_layout_hash != nte->mig_layout_hash || (!allowTidShift && ote->desc.type_id != nte->desc.type_id)) {
                        const char* iname = (ote->desc.name != nullptr) ? ote->desc.name : "<interface>";
                        outReason = std::string("incompatible interface contract change on '") + iname + "' in module '" + newMod->name + "'";
                        return false;
                    }
                } else if (ote->desc.kind == YK_TYPE_CLASS) {
                    if (!classDispatchCompatible(oldMod, ote, newMod, nte, allowTidShift, outReason)) {
                        return false;
                    }
                } else {
                    if (!typeDescsLayoutCompatible(ote, nte)) {
                        const char* vname = (ote->desc.name != nullptr) ? ote->desc.name : "<type>";
                        outReason = std::string("incompatible value type layout change on '") + vname + "' in module '" + newMod->name + "'";
                        return false;
                    }
                }
            } else if (ote->desc.kind == YK_TYPE_CLASS && ote->desc.heap_size > 0u && ote->desc.type_id != 0ULL) {
                for (uint32_t cand = 0u; cand < newMod->type_count; ++cand) {
                    const YkVmTypeEntry* cnte = &newMod->types[cand];
                    if ((cnte->mig_kind == static_cast<uint8_t>(YK_YKB_TMIG_NOMINAL) || cnte->mig_kind == static_cast<uint8_t>(YK_YKB_TMIG_LOCAL_NOMINAL)) && cnte->desc.kind == YK_TYPE_CLASS && cnte->desc.heap_size > 0u &&
                        cnte->desc.type_id == ote->desc.type_id) {
                        const char* cname = (ote->desc.name != nullptr) ? ote->desc.name : "<class>";
                        outReason = std::string("incompatible generic dispatch descriptor mapping change on '") + cname + "' in module '" + newMod->name + "'";
                        return false;
                    }
                }
            }
        }
    }

    std::vector<uint8_t> oldGMatched(oldMod->global_count > 0u ? oldMod->global_count : 1u, 0u);
    std::vector<uint8_t> newGMatched(newMod->global_count > 0u ? newMod->global_count : 1u, 0u);
    std::vector<uint32_t> globalForward(oldMod->global_count > 0u ? oldMod->global_count : 1u, UINT32_MAX);
    for (uint32_t ogi = 0u; ogi < oldMod->global_count; ++ogi) {
        const YkVmGlobalDesc* og = &oldMod->global_descs[ogi];
        if (og->mig_primary_key == nullptr) {
            continue;
        }
        for (uint32_t ngi = 0u; ngi < newMod->global_count; ++ngi) {
            if (newGMatched[ngi] == 0u && newMod->global_descs[ngi].mig_primary_key != nullptr && std::strcmp(og->mig_primary_key, newMod->global_descs[ngi].mig_primary_key) == 0) {
                globalForward[ogi] = ngi;
                oldGMatched[ogi] = 1u;
                newGMatched[ngi] = 1u;
                break;
            }
        }
    }
    for (uint32_t ogi = 0u; ogi < oldMod->global_count; ++ogi) {
        if (oldGMatched[ogi] != 0u) {
            continue;
        }
        uint32_t ngi = matchGlobalEntry(oldMod, ogi, oldGMatched, newMod, newGMatched);
        if (ngi != UINT32_MAX) {
            globalForward[ogi] = ngi;
            oldGMatched[ogi] = 1u;
            newGMatched[ngi] = 1u;
        }
    }
    for (uint32_t ogi = 0u; ogi < oldMod->global_count; ++ogi) {
        uint32_t ngi = globalForward[ogi];
        if (ngi == UINT32_MAX) {
            continue;
        }
        const YkVmGlobalDesc* og = &oldMod->global_descs[ogi];
        const YkVmGlobalDesc* ng = &newMod->global_descs[ngi];
        const YkTypeDesc* otd = &oldMod->types[oldMod->global_type_indices[ogi]].desc;
        const YkTypeDesc* ntd = &newMod->types[newMod->global_type_indices[ngi]].desc;
        bool kindOk = (og->is_native_val == ng->is_native_val) && ((og->mig_flags & YK_YKB_GFLAG_IS_LATEINIT) == (ng->mig_flags & YK_YKB_GFLAG_IS_LATEINIT));
        if (kindOk && og->is_native_val != 0u) {
            kindOk = (og->native_name != nullptr && ng->native_name != nullptr && std::strcmp(og->native_name, ng->native_name) == 0);
        }
        bool typeOk = (og->mig_type_key != nullptr && ng->mig_type_key != nullptr && std::strcmp(og->mig_type_key, ng->mig_type_key) == 0) && (og->mig_layout_hash == ng->mig_layout_hash) && (otd->kind == ntd->kind) &&
                      (isAggKind(otd->kind) == isAggKind(ntd->kind)) && (otd->size == ntd->size);
        if (!kindOk || !typeOk) {
            const char* gname = (ng->name != nullptr) ? ng->name : "<global>";
            outReason = std::string("incompatible type or kind change on existing top-level variable '") + gname + "' in module '" + newMod->name + "'";
            return false;
        }
    }
    return true;
}

std::optional<uint64_t> findContractHash(const std::vector<HirContractEntry>& entries, const std::string& key) {
    for (const auto& e : entries) {
        if (e.key == key) {
            return e.hash;
        }
    }
    return std::nullopt;
}

std::optional<uint64_t> findExportedFuncHash(const std::vector<CompiledFuncContract>& entries, const std::string& symbolKey) {
    for (const auto& e : entries) {
        if (e.symbolKey == symbolKey) {
            return e.sigHash;
        }
    }
    return std::nullopt;
}

const char* embeddedKindLabel(HirEmbeddedBodyDep::Kind kind) {
    switch (kind) {
    case HirEmbeddedBodyDep::Kind::InlineFunc:
        return "inline function";
    case HirEmbeddedBodyDep::Kind::DefaultArg:
        return "default argument";
    case HirEmbeddedBodyDep::Kind::ConstVal:
        return "const val";
    }
    return "embedded contract";
}

} // namespace

enum class ModuleKind : uint8_t {
    Bytecode,
    Aot,
    PrecompiledYklib
};

enum class SourceOrigin : uint8_t {
    Memory,
    DiskFiles,
    DiskDir
};

struct ModuleRecord {
    std::string name;
    ModuleKind kind = ModuleKind::Bytecode;
    SourceOrigin origin = SourceOrigin::Memory;
    fs::path rootDir;
    std::vector<fs::path> diskFiles;
    std::unordered_set<std::string> diskFileSetLower;
    std::vector<std::pair<std::string, bool>> directDeps;

    std::vector<std::pair<std::string, std::string>> pendingSources;
    uint64_t pendingHash = 0;
    uint64_t lastAttemptedHash = 0;
    bool loadedInSpace = false;

    std::shared_ptr<YkCompileResult> activeCompileResult;
    std::shared_ptr<YkVmModule> activeVmMod;
    std::vector<std::pair<std::string, std::string>> activeSources;
    uint64_t activeHash = 0;
    ModulePlan activePlan;
    CompiledContractSnapshot activeContracts;
    std::vector<uint8_t> yklibBytes;
    bool loadIntoSpaceOnInit = false;
};

struct OwnedDiagnostic {
    std::string file;
    uint32_t line = 0;
    uint32_t column = 0;
    int isError = 1;
    std::string message;
};

struct CompiledPatchUnit {
    std::string moduleName;
    std::shared_ptr<YkCompileResult> compileResult;
    std::shared_ptr<YkVmModule> vmMod;
    std::vector<uint8_t> bytecodeBytes;
    std::vector<std::pair<std::string, std::string>> sources;
    uint64_t sourcesHash = 0;
    ModulePlan plan;
    CompiledContractSnapshot contracts;
};

struct OwnedTransition {
    std::string importerModule;
    std::string providerModule;
    std::string bodyKey;
    uint64_t expectedOldHash = 0;
    uint64_t provenNewHash = 0;
};

struct PreparedCandidate {
    YkDevStatus status = YK_DEV_STATUS_IDLE;
    bool readyToApply = false;
    std::string message;
    std::string failedModule;
    std::vector<OwnedDiagnostic> diagnostics;
    std::vector<CompiledPatchUnit> patches;
    std::vector<OwnedTransition> transitions;
};

struct PublishedEventStorage {
    YkDevEvent event{};
    std::string message;
    std::string failedModule;
    std::vector<std::string> updatedModules;
    std::vector<const char*> updatedModulePtrs;
    std::vector<OwnedDiagnostic> ownedDiags;
    std::vector<YkDiagnostic> cDiags;

    void populate(YkDevStatus st, uint64_t gen, std::string msg, std::string failedMod, std::vector<std::string> updated, std::vector<OwnedDiagnostic> diags) {
        message = std::move(msg);
        failedModule = std::move(failedMod);
        updatedModules = std::move(updated);
        ownedDiags = std::move(diags);

        updatedModulePtrs.clear();
        updatedModulePtrs.reserve(updatedModules.size());
        for (const auto& m : updatedModules) {
            updatedModulePtrs.push_back(m.c_str());
        }

        cDiags.clear();
        cDiags.reserve(ownedDiags.size());
        for (const auto& d : ownedDiags) {
            cDiags.push_back(YkDiagnostic{d.file.c_str(), d.line, d.column, d.isError, d.message.c_str()});
        }

        event.status = st;
        event.generation = gen;
        event.message = message.c_str();
        event.failed_module = failedModule.empty() ? nullptr : failedModule.c_str();
        event.updated_modules = updatedModulePtrs.empty() ? nullptr : updatedModulePtrs.data();
        event.updated_module_count = updatedModulePtrs.size();
        event.diagnostics = cDiags.empty() ? nullptr : cDiags.data();
        event.diagnostic_count = cDiags.size();
    }
};

class DevSessionImpl {
public:
    DevSessionImpl(YkSpace* space, const YkDevSessionOptions* options) : m_space(space) {
        if (options != nullptr) {
            m_enableWatcher = (options->enable_file_watcher != 0);
            m_debounceMs = (options->debounce_ms > 0u) ? options->debounce_ms : 45u;
            if (options->passes != nullptr && options->pass_count > 0u) {
                m_ownedPassNames.reserve(options->pass_count * 2u);
                m_passes.reserve(options->pass_count);
                for (size_t i = 0; i < options->pass_count; ++i) {
                    const auto& src = options->passes[i];
                    m_ownedPassNames.emplace_back(src.plugin_name != nullptr ? src.plugin_name : "");
                    const char* pName = m_ownedPassNames.back().c_str();
                    m_ownedPassNames.emplace_back(src.pass_name != nullptr ? src.pass_name : "");
                    const char* sName = m_ownedPassNames.back().c_str();
                    m_passes.push_back(YkPluginPass{src.abi_version, pName, sName, src.run, src.user_data});
                }
            }
        }
        m_published.populate(YK_DEV_STATUS_IDLE, 0u, "", "", {}, {});
    }

    ~DevSessionImpl() {
        stopWorkers();
    }

    const char* lastError() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_lastError.c_str();
    }

    const YkDevEvent* lastEvent() const {
        return &m_published.event;
    }

    uint64_t generation() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_generation;
    }

    void setEventCallback(YkDevEventFn cb, void* userData) {
        m_eventCallback = cb;
        m_eventUserData = userData;
    }

    YkStatus addBytecodeModule(const YkDevModuleSpec* spec) {
        if (spec == nullptr || spec->module_name == nullptr || spec->module_name[0] == '\0') {
            return setError(YK_ERR_INVALID_ARG, "invalid bytecode module specification");
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_loaded) {
            return setErrorUnlocked(YK_ERR_DENIED, "cannot add bytecode modules after yk_dev_load_modules");
        }
        std::string modName = spec->module_name;
        if (modName == "std" || m_modules.contains(modName)) {
            return setErrorUnlocked(YK_ERR_INVALID_ARG, "duplicate or reserved module name '" + modName + "'");
        }

        const bool hasMem = (spec->memory_files != nullptr && spec->memory_file_count > 0u);
        const bool hasDiskFiles = (spec->disk_files != nullptr && spec->disk_file_count > 0u);
        const bool hasRootDir = (spec->root_dir != nullptr && spec->root_dir[0] != '\0');
        int modes = (hasMem ? 1 : 0) + (hasDiskFiles ? 1 : 0) + ((!hasDiskFiles && !hasMem && hasRootDir) ? 1 : 0);
        if (modes != 1 || (hasMem && (hasDiskFiles || hasRootDir))) {
            return setErrorUnlocked(YK_ERR_INVALID_ARG, "module '" + modName + "' must specify exactly one of memory_files, disk_files, or root_dir");
        }

        ModuleRecord rec;
        rec.name = modName;
        rec.kind = ModuleKind::Bytecode;
        if (spec->deps != nullptr) {
            for (size_t i = 0; i < spec->dep_count; ++i) {
                if (spec->deps[i].module_name == nullptr || spec->deps[i].module_name[0] == '\0') {
                    return setErrorUnlocked(YK_ERR_INVALID_ARG, "empty dependency name in module '" + modName + "'");
                }
                rec.directDeps.emplace_back(spec->deps[i].module_name, spec->deps[i].is_api != 0);
            }
        }

        if (hasMem) {
            rec.origin = SourceOrigin::Memory;
            for (size_t i = 0; i < spec->memory_file_count; ++i) {
                const auto& sf = spec->memory_files[i];
                if (sf.source_utf8 == nullptr && sf.source_len > 0u) {
                    return setErrorUnlocked(YK_ERR_INVALID_ARG, "null memory source buffer in module '" + modName + "'");
                }
                std::string fpath = (sf.file_path != nullptr && sf.file_path[0] != '\0') ? sf.file_path : (modName + "_" + std::to_string(i) + ".yk");
                if (fpath == "<memory>") {
                    fpath = modName + "_" + std::to_string(i) + ".yk";
                }
                rec.pendingSources.emplace_back(std::move(fpath), std::string(sf.source_utf8 != nullptr ? sf.source_utf8 : "", sf.source_len));
            }
        } else if (hasDiskFiles) {
            rec.origin = SourceOrigin::DiskFiles;
            if (hasRootDir) {
                rec.rootDir = fs::path(spec->root_dir);
            }
            for (size_t i = 0; i < spec->disk_file_count; ++i) {
                if (spec->disk_files[i] == nullptr || spec->disk_files[i][0] == '\0') {
                    return setErrorUnlocked(YK_ERR_INVALID_ARG, "empty disk file path in module '" + modName + "'");
                }
                fs::path p(spec->disk_files[i]);
                rec.diskFiles.push_back(p);
                rec.diskFileSetLower.insert(toLowerAscii(normalizePathStr(p)));
            }
            std::string err;
            if (!loadDiskModuleSources(rec, rec.pendingSources, err)) {
                return setErrorUnlocked(YK_ERR_NOT_FOUND, err);
            }
        } else {
            rec.origin = SourceOrigin::DiskDir;
            rec.rootDir = fs::path(spec->root_dir);
            std::string err;
            if (!loadDiskModuleSources(rec, rec.pendingSources, err)) {
                return setErrorUnlocked(YK_ERR_NOT_FOUND, err);
            }
        }

        rec.pendingHash = hashSources(rec.pendingSources);
        m_registrationOrder.push_back(modName);
        m_modules.emplace(modName, std::move(rec));
        return YK_OK;
    }

    YkStatus registerAotModule(const YkDevAotModuleSpec* spec) {
        if (spec == nullptr || spec->module_name == nullptr || spec->module_name[0] == '\0' || spec->compile_result == nullptr) {
            return setError(YK_ERR_INVALID_ARG, "invalid AOT module specification");
        }
        if (!yk_compile_succeeded(spec->compile_result)) {
            return setError(YK_ERR_INVALID_ARG, std::string("AOT module '") + spec->module_name + "' compile_result did not succeed");
        }

        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_compiling) {
            m_doneCv.wait(lock, [&] { return !m_compiling; });
        }
        std::string modName = spec->module_name;
        if (modName == "std" || m_modules.contains(modName)) {
            return setErrorUnlocked(YK_ERR_INVALID_ARG, "duplicate or reserved module name '" + modName + "'");
        }

        ModuleRecord rec;
        rec.name = modName;
        rec.kind = ModuleKind::Aot;
        rec.loadedInSpace = true;
        rec.activePlan = compileResultPlan(*spec->compile_result);
        rec.activeContracts = compileResultContracts(*spec->compile_result);
        rec.activeSources = compileResultSources(*spec->compile_result);
        rec.activeHash = hashSources(rec.activeSources);
        rec.pendingSources = rec.activeSources;
        rec.pendingHash = rec.activeHash;
        rec.lastAttemptedHash = rec.activeHash;

        if (spec->deps != nullptr && spec->dep_count > 0u) {
            for (size_t i = 0; i < spec->dep_count; ++i) {
                if (spec->deps[i].module_name == nullptr || spec->deps[i].module_name[0] == '\0') {
                    return setErrorUnlocked(YK_ERR_INVALID_ARG, "empty dependency name in AOT module '" + modName + "'");
                }
                rec.directDeps.emplace_back(spec->deps[i].module_name, spec->deps[i].is_api != 0);
            }
        } else {
            for (const auto& req : rec.activeContracts.requiredDepModules) {
                if (req != "std") {
                    rec.directDeps.emplace_back(req, false);
                }
            }
        }

        m_registrationOrder.push_back(modName);
        m_modules.emplace(modName, std::move(rec));
        if (m_loaded) {
            std::string topoErr;
            YkStatus tst = recomputeTopologyUnlocked(topoErr);
            if (tst != YK_OK) {
                m_modules.erase(modName);
                m_registrationOrder.pop_back();
                return setErrorUnlocked(tst, topoErr);
            }
        }
        return YK_OK;
    }

    YkStatus addYklibModule(const YkDevYklibModuleSpec* spec) {
        if (spec == nullptr || spec->module_name == nullptr || spec->module_name[0] == '\0' || spec->yklib_data == nullptr || spec->yklib_size == 0u) {
            return setError(YK_ERR_INVALID_ARG, "invalid .yklib module specification");
        }
        std::string snapErr;
        std::shared_ptr<YkCompileResult> snapRes(createCompileResultSnapshotFromYklib(spec->yklib_data, spec->yklib_size, snapErr), yk_compile_result_destroy);
        if (!snapRes) {
            return setError(YK_ERR_BAD_BYTECODE, snapErr.empty() ? "invalid .yklib archive" : snapErr);
        }
        const auto& snapContracts = compileResultContracts(*snapRes);
        if (snapContracts.moduleName != spec->module_name) {
            return setError(YK_ERR_INVALID_ARG, std::string(".yklib module name mismatch: registered as '") + spec->module_name + "', but archive contains '" + snapContracts.moduleName + "'");
        }

        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_loaded && spec->load_into_space != 0) {
            return setErrorUnlocked(YK_ERR_DENIED, "cannot add load_into_space .yklib module after yk_dev_load_modules");
        }
        if (m_compiling) {
            m_doneCv.wait(lock, [&] { return !m_compiling; });
        }
        std::string modName = spec->module_name;
        if (modName == "std" || m_modules.contains(modName)) {
            return setErrorUnlocked(YK_ERR_INVALID_ARG, "duplicate or reserved module name '" + modName + "'");
        }

        ModuleRecord rec;
        rec.name = modName;
        rec.kind = ModuleKind::PrecompiledYklib;
        rec.loadedInSpace = (spec->load_into_space == 0);
        rec.loadIntoSpaceOnInit = (spec->load_into_space != 0);
        rec.yklibBytes.assign(spec->yklib_data, spec->yklib_data + spec->yklib_size);
        rec.activeCompileResult = snapRes;
        rec.activePlan = compileResultPlan(*snapRes);
        rec.activeContracts = snapContracts;

        if (spec->deps != nullptr && spec->dep_count > 0u) {
            for (size_t i = 0; i < spec->dep_count; ++i) {
                if (spec->deps[i].module_name == nullptr || spec->deps[i].module_name[0] == '\0') {
                    return setErrorUnlocked(YK_ERR_INVALID_ARG, "empty dependency name in .yklib module '" + modName + "'");
                }
                rec.directDeps.emplace_back(spec->deps[i].module_name, spec->deps[i].is_api != 0);
            }
        } else {
            YklibManifestContract mc;
            std::string mcErr;
            if (inspectYklibManifest(rec.yklibBytes.data(), rec.yklibBytes.size(), mc, mcErr)) {
                for (const auto& d : mc.directDeps) {
                    if (d.name != "std") {
                        rec.directDeps.emplace_back(d.name, d.isApi);
                    }
                }
            }
        }

        m_registrationOrder.push_back(modName);
        m_modules.emplace(modName, std::move(rec));
        if (m_loaded) {
            std::string topoErr;
            YkStatus tst = recomputeTopologyUnlocked(topoErr);
            if (tst != YK_OK) {
                m_modules.erase(modName);
                m_registrationOrder.pop_back();
                return setErrorUnlocked(tst, topoErr);
            }
        }
        return YK_OK;
    }

    YkStatus loadModules() {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_loaded) {
            return setErrorUnlocked(YK_ERR_DENIED, "yk_dev_load_modules was already called on this session");
        }
        bool hasBytecode = false;
        for (const auto& name : m_registrationOrder) {
            if (m_modules.at(name).kind == ModuleKind::Bytecode) {
                hasBytecode = true;
                break;
            }
        }
        if (!hasBytecode) {
            return setErrorUnlocked(YK_ERR_INVALID_ARG, "no bytecode modules registered in YkDevSession");
        }
        std::string topoErr;
        YkStatus tst = recomputeTopologyUnlocked(topoErr);
        if (tst != YK_OK) {
            return setErrorUnlocked(tst, topoErr);
        }

        ActiveGraphSnapshot graphSnap = captureGraphSnapshotUnlocked();
        for (const auto& modName : m_topoOrder) {
            auto& rec = m_modules.at(modName);
            if (rec.kind == ModuleKind::Aot) {
                continue;
            }
            if (rec.kind == ModuleKind::PrecompiledYklib) {
                if (rec.loadIntoSpaceOnInit && !rec.loadedInSpace) {
                    std::vector<uint8_t> pkgCopy = rec.yklibBytes;
                    lock.unlock();
                    YkStatus lst = yk_space_load_yklib(m_space, pkgCopy.data(), pkgCopy.size(), 0, nullptr, 0u);
                    lock.lock();
                    if (lst != YK_OK) {
                        const char* spErr = yk_space_last_error(m_space);
                        std::string fullErr = (spErr != nullptr && spErr[0] != '\0') ? spErr : ("failed to load .yklib module '" + rec.name + "' into YkSpace");
                        m_published.populate(lst == YK_ERR_PANIC ? YK_DEV_STATUS_RUNTIME_ERROR : YK_DEV_STATUS_RESTART_REQUIRED, m_generation, fullErr, rec.name, {}, {});
                        return setErrorUnlocked(lst, fullErr);
                    }
                    rec.loadedInSpace = true;
                }
                continue;
            }
            std::vector<OwnedDiagnostic> diags;
            CompiledPatchUnit unit;
            std::string errMsg;
            if (!compileSingleBytecodeModule(graphSnap, rec.name, rec.pendingSources, rec.pendingHash, {}, unit, diags, errMsg)) {
                m_published.populate(YK_DEV_STATUS_COMPILE_ERROR, m_generation, errMsg, rec.name, {}, std::move(diags));
                return setErrorUnlocked(YK_ERR_BAD_BYTECODE, errMsg);
            }

            lock.unlock();
            YkStatus lst = yk_space_load_module(m_space, unit.bytecodeBytes.data(), unit.bytecodeBytes.size(), nullptr, 0u);
            lock.lock();
            if (lst != YK_OK) {
                const char* spErr = yk_space_last_error(m_space);
                std::string fullErr = (spErr != nullptr && spErr[0] != '\0') ? spErr : ("failed to load module '" + rec.name + "' into YkSpace");
                m_published.populate(lst == YK_ERR_PANIC ? YK_DEV_STATUS_RUNTIME_ERROR : YK_DEV_STATUS_RESTART_REQUIRED, m_generation, fullErr, rec.name, {}, {});
                return setErrorUnlocked(lst, fullErr);
            }

            rec.loadedInSpace = true;
            rec.activeCompileResult = std::move(unit.compileResult);
            rec.activeVmMod = std::move(unit.vmMod);
            rec.activeSources = unit.sources;
            rec.activeHash = unit.sourcesHash;
            rec.lastAttemptedHash = unit.sourcesHash;
            rec.activePlan = std::move(unit.plan);
            rec.activeContracts = std::move(unit.contracts);

            auto& snapView = graphSnap.modules.at(rec.name);
            snapView.activeCompileResult = rec.activeCompileResult;
            snapView.activeVmMod = rec.activeVmMod;
            snapView.activeSources = rec.activeSources;
            snapView.activePlan = rec.activePlan;
            snapView.activeContracts = rec.activeContracts;
        }

        m_loaded = true;
        m_generation = 1u;
        startWorkersUnlocked();
        return YK_OK;
    }

    YkStatus setModuleSources(const char* moduleName, const YkSourceFile* files, size_t fileCount) {
        if (moduleName == nullptr || moduleName[0] == '\0' || files == nullptr || fileCount == 0u) {
            return setError(YK_ERR_INVALID_ARG, "invalid arguments to yk_dev_set_module_sources");
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_modules.find(moduleName);
        if (it == m_modules.end()) {
            return setErrorUnlocked(YK_ERR_NOT_FOUND, std::string("unknown module '") + moduleName + "'");
        }
        if (it->second.kind != ModuleKind::Bytecode) {
            return setErrorUnlocked(YK_ERR_DENIED, std::string("cannot update sources of AOT module '") + moduleName + "'");
        }
        std::vector<std::pair<std::string, std::string>> newSources;
        newSources.reserve(fileCount);
        for (size_t i = 0; i < fileCount; ++i) {
            if (files[i].source_utf8 == nullptr && files[i].source_len > 0u) {
                return setErrorUnlocked(YK_ERR_INVALID_ARG, std::string("null source buffer in module '") + moduleName + "'");
            }
            std::string fpath = (files[i].file_path != nullptr && files[i].file_path[0] != '\0') ? files[i].file_path : (std::string(moduleName) + "_" + std::to_string(i) + ".yk");
            if (fpath == "<memory>") {
                fpath = std::string(moduleName) + "_" + std::to_string(i) + ".yk";
            }
            newSources.emplace_back(std::move(fpath), std::string(files[i].source_utf8 != nullptr ? files[i].source_utf8 : "", files[i].source_len));
        }

        it->second.origin = SourceOrigin::Memory;
        it->second.pendingSources = std::move(newSources);
        it->second.pendingHash = hashSources(it->second.pendingSources);

        if (m_loaded) {
            m_workRequested = true;
            m_immediateWork = true;
            ++m_requestSeq;
            m_cv.notify_all();
        }
        return YK_OK;
    }

    YkStatus notifyFileChanged(const char* filePath) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_loaded) {
            return setErrorUnlocked(YK_ERR_DENIED, "yk_dev_load_modules must be called before yk_dev_notify_file_changed");
        }
        if (filePath != nullptr && filePath[0] != '\0') {
            std::string normLower = toLowerAscii(normalizePathStr(fs::path(filePath)));
            bool matchedAny = false;
            for (auto& [name, rec] : m_modules) {
                (void)name;
                if (rec.kind != ModuleKind::Bytecode || rec.origin == SourceOrigin::Memory) {
                    continue;
                }
                if (rec.origin == SourceOrigin::DiskFiles) {
                    if (rec.diskFileSetLower.contains(normLower)) {
                        matchedAny = true;
                    }
                } else if (rec.origin == SourceOrigin::DiskDir) {
                    std::string rootLower = toLowerAscii(normalizePathStr(rec.rootDir));
                    if (!rootLower.empty() && normLower.starts_with(rootLower)) {
                        matchedAny = true;
                    }
                }
            }
            if (!matchedAny) {
                return setErrorUnlocked(YK_ERR_NOT_FOUND, std::string("file '") + filePath + "' does not belong to any watched bytecode module");
            }
        }
        m_diskRescanNeeded = true;
        m_workRequested = true;
        m_immediateWork = true;
        ++m_requestSeq;
        m_cv.notify_all();
        return YK_OK;
    }

    YkDevStatus poll(const YkDevEvent** outEvent) {
        if (outEvent != nullptr) {
            *outEvent = nullptr;
        }
        std::optional<PreparedCandidate> cand;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_readyCandidate.has_value()) {
                return YK_DEV_STATUS_IDLE;
            }
            cand = std::move(m_readyCandidate);
            m_readyCandidate.reset();
        }

        if (!cand->readyToApply) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_lastError = cand->message;
                m_published.populate(cand->status, m_generation, cand->message, cand->failedModule, {}, std::move(cand->diagnostics));
            }
            if (outEvent != nullptr) {
                *outEvent = &m_published.event;
            }
            if (m_eventCallback != nullptr) {
                m_eventCallback(&m_published.event, m_eventUserData);
            }
            return m_published.event.status;
        }

        std::vector<YkBytecodePatch> cPatches;
        cPatches.reserve(cand->patches.size());
        for (const auto& p : cand->patches) {
            cPatches.push_back(YkBytecodePatch{p.bytecodeBytes.data(), p.bytecodeBytes.size()});
        }
        std::vector<YkProvenBodyTransition> cTransitions;
        cTransitions.reserve(cand->transitions.size());
        for (const auto& tr : cand->transitions) {
            cTransitions.push_back(YkProvenBodyTransition{tr.importerModule.c_str(), tr.providerModule.c_str(), tr.bodyKey.c_str(), tr.expectedOldHash, tr.provenNewHash});
        }

        YkStatus hst = ykrt_space_hot_replace_modules_proven(m_space, cPatches.data(), cPatches.size(), cTransitions.empty() ? nullptr : cTransitions.data(), cTransitions.size());
        if (hst == YK_OK) {
            std::vector<std::string> updatedNames;
            uint64_t newGen = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                ++m_generation;
                newGen = m_generation;
                m_lastError.clear();
                updatedNames.reserve(cand->patches.size());
                for (auto& p : cand->patches) {
                    auto& rec = m_modules.at(p.moduleName);
                    rec.activeCompileResult = std::move(p.compileResult);
                    rec.activeVmMod = std::move(p.vmMod);
                    rec.activeSources = std::move(p.sources);
                    rec.activeHash = p.sourcesHash;
                    rec.lastAttemptedHash = p.sourcesHash;
                    rec.activePlan = std::move(p.plan);
                    rec.activeContracts = std::move(p.contracts);
                    updatedNames.push_back(p.moduleName);
                }
                std::string summary = "hot-replaced ";
                for (size_t i = 0; i < updatedNames.size(); ++i) {
                    if (i > 0u) {
                        summary += ", ";
                    }
                    summary += updatedNames[i];
                }
                m_published.populate(YK_DEV_STATUS_APPLIED, newGen, std::move(summary), "", std::move(updatedNames), {});
            }
            if (outEvent != nullptr) {
                *outEvent = &m_published.event;
            }
            if (m_eventCallback != nullptr) {
                m_eventCallback(&m_published.event, m_eventUserData);
            }
            return YK_DEV_STATUS_APPLIED;
        }

        const char* spErr = yk_space_last_error(m_space);
        std::string errMsg = (spErr != nullptr && spErr[0] != '\0') ? spErr : "hot-replace rejected by runtime space";
        YkDevStatus devSt = (hst == YK_ERR_PANIC) ? YK_DEV_STATUS_RUNTIME_ERROR : YK_DEV_STATUS_RESTART_REQUIRED;
        std::string failedMod = cand->patches.empty() ? std::string{} : cand->patches.front().moduleName;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_lastError = errMsg;
            m_published.populate(devSt, m_generation, errMsg, failedMod, {}, {});
        }
        if (outEvent != nullptr) {
            *outEvent = &m_published.event;
        }
        if (m_eventCallback != nullptr) {
            m_eventCallback(&m_published.event, m_eventUserData);
        }
        return devSt;
    }

    YkDevStatus waitAndPoll(uint32_t timeoutMs, const YkDevEvent** outEvent) {
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (!m_loaded) {
                if (outEvent != nullptr) {
                    *outEvent = nullptr;
                }
                return YK_DEV_STATUS_IDLE;
            }
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
            if (m_readyCandidate.has_value() && !m_workRequested && !m_compiling) {
                // 已有编译完成的最新候选事件，立即在当前宿主线程安全点应用
            } else if (m_workRequested || m_compiling) {
                uint64_t targetSeq = m_requestSeq;
                m_doneCv.wait_until(lock, deadline, [&] { return m_stop || (!m_workRequested && !m_compiling && m_completedSeq >= targetSeq); });
            } else {
                uint64_t startCompleted = m_completedSeq;
                m_doneCv.wait_until(lock, deadline, [&] { return m_stop || ((m_readyCandidate.has_value() || m_completedSeq > startCompleted) && !m_workRequested && !m_compiling); });
            }
        }
        return poll(outEvent);
    }

private:
    YkStatus setError(YkStatus st, std::string msg) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_lastError = std::move(msg);
        return st;
    }

    YkStatus setErrorUnlocked(YkStatus st, std::string msg) {
        m_lastError = std::move(msg);
        return st;
    }

    static bool loadDiskModuleSources(const ModuleRecord& rec, std::vector<std::pair<std::string, std::string>>& outSources, std::string& outErr) {
        outSources.clear();
        std::vector<fs::path> files;
        if (rec.origin == SourceOrigin::DiskFiles) {
            files = rec.diskFiles;
        } else {
            if (!collectDirectoryYkFiles(rec.rootDir, files, outErr)) {
                return false;
            }
        }
        outSources.reserve(files.size());
        for (const auto& f : files) {
            std::string content;
            if (!readUtf8FileWithRetry(f, content, outErr)) {
                return false;
            }
            outSources.emplace_back(normalizePathStr(f), std::move(content));
        }
        return true;
    }

    YkStatus recomputeTopologyUnlocked(std::string& outErr) {
        for (const auto& [mname, rec] : m_modules) {
            for (const auto& [depName, isApi] : rec.directDeps) {
                (void)isApi;
                if (depName == "std") {
                    continue;
                }
                if (!m_modules.contains(depName)) {
                    outErr = "module '" + mname + "' depends on unregistered module '" + depName + "'";
                    return YK_ERR_NOT_FOUND;
                }
            }
        }

        std::unordered_map<std::string, int> color;
        std::vector<std::string> order;
        order.reserve(m_modules.size());
        auto dfs = [&](auto&& self, const std::string& cur) -> bool {
            color[cur] = 1;
            const auto& rec = m_modules.at(cur);
            for (const auto& [depName, isApi] : rec.directDeps) {
                (void)isApi;
                if (depName == "std") {
                    continue;
                }
                int c = color[depName];
                if (c == 1) {
                    outErr = "cyclic module dependency involving '" + cur + "' and '" + depName + "'";
                    return false;
                }
                if (c == 0 && !self(self, depName)) {
                    return false;
                }
            }
            color[cur] = 2;
            order.push_back(cur);
            return true;
        };
        for (const auto& name : m_registrationOrder) {
            if (color[name] == 0 && !dfs(dfs, name)) {
                return YK_ERR_INVALID_ARG;
            }
        }
        m_topoOrder = std::move(order);

        m_visibleDeps.clear();
        for (const auto& modName : m_topoOrder) {
            std::unordered_map<std::string, bool> vis;
            auto walkApi = [&](auto&& self, const std::string& curName, bool curIsApi) -> void {
                const auto& curRec = m_modules.at(curName);
                for (const auto& [dname, depIsApi] : curRec.directDeps) {
                    if (dname == "std" || !depIsApi) {
                        continue;
                    }
                    bool effApi = curIsApi && depIsApi;
                    auto vit = vis.find(dname);
                    if (vit == vis.end()) {
                        vis[dname] = effApi;
                        self(self, dname, effApi);
                    } else if (effApi && !vit->second) {
                        vit->second = true;
                        self(self, dname, true);
                    }
                }
            };
            for (const auto& [dname, isApi] : m_modules.at(modName).directDeps) {
                if (dname == "std") {
                    continue;
                }
                auto vit = vis.find(dname);
                if (vit == vis.end()) {
                    vis[dname] = isApi;
                } else if (isApi) {
                    vit->second = true;
                }
                walkApi(walkApi, dname, isApi);
            }
            std::vector<std::pair<std::string, bool>> orderedVis;
            for (const auto& depCand : m_topoOrder) {
                if (depCand != modName) {
                    if (auto vit = vis.find(depCand); vit != vis.end()) {
                        orderedVis.emplace_back(depCand, vit->second);
                    }
                }
            }
            m_visibleDeps[modName] = std::move(orderedVis);
        }
        return YK_OK;
    }

    struct ActiveModuleView {
        std::string name;
        ModuleKind kind = ModuleKind::Bytecode;
        std::shared_ptr<YkCompileResult> activeCompileResult;
        std::shared_ptr<YkVmModule> activeVmMod;
        std::vector<std::pair<std::string, std::string>> activeSources;
        ModulePlan activePlan;
        CompiledContractSnapshot activeContracts;
        std::vector<uint8_t> yklibBytes;
    };

    struct ActiveGraphSnapshot {
        std::vector<std::string> topoOrder;
        std::unordered_map<std::string, std::vector<std::pair<std::string, bool>>> visibleDeps;
        std::unordered_map<std::string, ActiveModuleView> modules;
    };

    ActiveGraphSnapshot captureGraphSnapshotUnlocked() const {
        ActiveGraphSnapshot snap;
        snap.topoOrder = m_topoOrder;
        snap.visibleDeps = m_visibleDeps;
        snap.modules.reserve(m_modules.size());
        for (const auto& [name, rec] : m_modules) {
            snap.modules.emplace(name, ActiveModuleView{rec.name, rec.kind, rec.activeCompileResult, rec.activeVmMod, rec.activeSources, rec.activePlan, rec.activeContracts, rec.yklibBytes});
        }
        return snap;
    }

    bool compileSingleBytecodeModule(const ActiveGraphSnapshot& graph, const std::string& modName, const std::vector<std::pair<std::string, std::string>>& targetSources, uint64_t targetHash,
                                     const std::unordered_map<std::string, CompiledPatchUnit>& batchOverrides, CompiledPatchUnit& outUnit, std::vector<OwnedDiagnostic>& outDiags, std::string& outErr) const {
        outDiags.clear();
        outErr.clear();

        std::vector<YkSourceFile> targetFiles;
        targetFiles.reserve(targetSources.size());
        for (const auto& [path, text] : targetSources) {
            targetFiles.push_back(YkSourceFile{path.c_str(), text.data(), text.size()});
        }

        const auto& visDeps = graph.visibleDeps.at(modName);
        std::vector<std::vector<YkSourceFile>> depFileBuffers;
        depFileBuffers.reserve(visDeps.size());
        std::vector<YkDepModule> depMods;
        depMods.reserve(visDeps.size());
        std::vector<const YkCompileResult*> depResults;
        depResults.reserve(visDeps.size());
        std::vector<YkPrecompiledDep> precompiledDeps;
        precompiledDeps.reserve(visDeps.size());

        for (const auto& [depName, isApi] : visDeps) {
            if (auto oit = batchOverrides.find(depName); oit != batchOverrides.end()) {
                std::vector<YkSourceFile> dfs;
                dfs.reserve(oit->second.sources.size());
                for (const auto& [dpath, dtext] : oit->second.sources) {
                    dfs.push_back(YkSourceFile{dpath.c_str(), dtext.data(), dtext.size()});
                }
                depFileBuffers.push_back(std::move(dfs));
                depMods.push_back(YkDepModule{depName.c_str(), isApi ? 1 : 0, depFileBuffers.back().data(), depFileBuffers.back().size()});
                depResults.push_back(oit->second.compileResult.get());
                continue;
            }
            const auto& drec = graph.modules.at(depName);
            if (drec.kind == ModuleKind::PrecompiledYklib) {
                precompiledDeps.push_back(YkPrecompiledDep{depName.c_str(), isApi ? 1 : 0, drec.yklibBytes.data(), drec.yklibBytes.size()});
                continue;
            }
            std::vector<YkSourceFile> dfs;
            dfs.reserve(drec.activeSources.size());
            for (const auto& [dpath, dtext] : drec.activeSources) {
                dfs.push_back(YkSourceFile{dpath.c_str(), dtext.data(), dtext.size()});
            }
            depFileBuffers.push_back(std::move(dfs));
            depMods.push_back(YkDepModule{depName.c_str(), isApi ? 1 : 0, depFileBuffers.back().data(), depFileBuffers.back().size()});
            depResults.push_back(drec.activeCompileResult.get());
        }

        YkCompileModuleExOptions mopts{};
        mopts.module_name = modName.c_str();
        mopts.files = targetFiles.data();
        mopts.file_count = targetFiles.size();
        mopts.deps = depMods.empty() ? nullptr : depMods.data();
        mopts.dep_count = depMods.size();
        mopts.precompiled_deps = precompiledDeps.empty() ? nullptr : precompiledDeps.data();
        mopts.precompiled_dep_count = precompiledDeps.size();
        mopts.mode = YK_COMPILE_BYTECODE;
        mopts.arch = hostTargetArch();

        std::shared_ptr<YkCompileResult> res(yk_compile_linked_with_yklibs(&mopts, m_passes.empty() ? nullptr : m_passes.data(), m_passes.size(), depResults.empty() ? nullptr : depResults.data()), yk_compile_result_destroy);
        if (!res) {
            outErr = "out of memory compiling module '" + modName + "'";
            return false;
        }
        size_t diagCnt = yk_compile_diag_count(res.get());
        outDiags.reserve(diagCnt);
        for (size_t i = 0; i < diagCnt; ++i) {
            const YkDiagnostic* d = yk_compile_diag_at(res.get(), i);
            if (d != nullptr) {
                outDiags.push_back(OwnedDiagnostic{d->file != nullptr ? d->file : "", d->line, d->column, d->is_error, d->message != nullptr ? d->message : ""});
            }
        }
        if (!yk_compile_succeeded(res.get())) {
            outErr = !outDiags.empty() ? ("compilation failed in module '" + modName + "': " + outDiags.front().message) : ("compilation failed in module '" + modName + "'");
            return false;
        }

        size_t bcSize = 0;
        const uint8_t* bcPtr = yk_compile_output_bytes(res.get(), &bcSize);
        if (bcPtr == nullptr || bcSize == 0u) {
            outErr = "compiler produced empty bytecode for module '" + modName + "'";
            return false;
        }
        char vmErr[256] = {0};
        std::shared_ptr<YkVmModule> vmMod(ykvm_load_module(bcPtr, bcSize, vmErr, sizeof(vmErr)), ykvm_free_module);
        if (!vmMod) {
            outErr = "failed to decode compiled bytecode for module '" + modName + "': " + (vmErr[0] != '\0' ? std::string(vmErr) : std::string("invalid .ykb"));
            return false;
        }

        outUnit.moduleName = modName;
        outUnit.compileResult = res;
        outUnit.vmMod = std::move(vmMod);
        outUnit.bytecodeBytes.assign(bcPtr, bcPtr + bcSize);
        outUnit.sources = targetSources;
        outUnit.sourcesHash = targetHash;
        outUnit.plan = compileResultPlan(*res);
        outUnit.contracts = compileResultContracts(*res);
        return true;
    }

    PreparedCandidate runBackgroundCompileTransaction(const ActiveGraphSnapshot& graph, const std::unordered_map<std::string, std::pair<std::vector<std::pair<std::string, std::string>>, uint64_t>>& latestSources,
                                                      const std::unordered_set<std::string>& initialDirty) const {
        PreparedCandidate cand;
        std::unordered_set<std::string> dirtySet = initialDirty;
        std::unordered_map<std::string, CompiledPatchUnit> batch;
        std::vector<std::string> patchOrder;
        std::vector<OwnedTransition> transitions;

        auto getLatestContracts = [&](const std::string& providerName) -> const CompiledContractSnapshot& {
            if (auto bit = batch.find(providerName); bit != batch.end()) {
                return bit->second.contracts;
            }
            return graph.modules.at(providerName).activeContracts;
        };

        auto compileDirtyBytecode = [&](const std::string& modName) -> bool {
            const auto& rec = graph.modules.at(modName);
            const auto& [srcs, shash] = latestSources.at(modName);
            CompiledPatchUnit unit;
            std::vector<OwnedDiagnostic> diags;
            std::string errMsg;
            if (!compileSingleBytecodeModule(graph, modName, srcs, shash, batch, unit, diags, errMsg)) {
                cand.status = YK_DEV_STATUS_COMPILE_ERROR;
                cand.readyToApply = false;
                cand.failedModule = modName;
                cand.message = std::move(errMsg);
                cand.diagnostics = std::move(diags);
                return false;
            }
            std::string compatReason;
            if (rec.activeVmMod && !checkIntraModuleCompatibility(rec.activeVmMod.get(), unit.vmMod.get(), compatReason)) {
                cand.status = YK_DEV_STATUS_RESTART_REQUIRED;
                cand.readyToApply = false;
                cand.failedModule = modName;
                cand.message = std::move(compatReason);
                return false;
            }
            patchOrder.push_back(modName);
            batch.emplace(modName, std::move(unit));
            return true;
        };

        for (const auto& modName : graph.topoOrder) {
            const auto& rec = graph.modules.at(modName);
            if (rec.kind == ModuleKind::Bytecode && dirtySet.contains(modName)) {
                if (!compileDirtyBytecode(modName)) {
                    return cand;
                }
                continue;
            }

            // 未直接改动且尚未列入重编的模块 D（包括 AOT 下游与字节码下游）：对照已重编上游集合做精确依赖传播判定
            bool touchesChangedProvider = false;
            for (const auto& [vdep, isApi] : graph.visibleDeps.at(modName)) {
                (void)isApi;
                if (batch.contains(vdep)) {
                    touchesChangedProvider = true;
                    break;
                }
            }
            if (!touchesChangedProvider) {
                for (const auto& req : rec.activeContracts.requiredDepModules) {
                    if (batch.contains(req)) {
                        touchesChangedProvider = true;
                        break;
                    }
                }
            }
            if (!touchesChangedProvider) {
                continue;
            }

            bool needsEscalation = false;
            std::string escalationReason;

            // 1. 核查导入类型布局契约
            for (const auto& tc : rec.activeContracts.importedTypeContracts) {
                if (!batch.contains(tc.moduleName)) {
                    continue;
                }
                const auto& pSnap = getLatestContracts(tc.moduleName);
                auto newHash = findContractHash(pSnap.exportedTypeContracts, tc.key);
                if (!newHash.has_value() || *newHash != tc.hash) {
                    needsEscalation = true;
                    escalationReason = "module '" + modName + "' imports type '" + tc.key + "' from '" + tc.moduleName + "', which was removed or changed layout";
                    break;
                }
            }

            // 2. 核查已内嵌体契约（inline 函数、已使用默认参数、实际消费的顶层/object/companion const val）
            if (!needsEscalation) {
                for (const auto& eb : rec.activePlan.embeddedBodyDeps) {
                    if (!batch.contains(eb.moduleName)) {
                        continue;
                    }
                    const auto& pSnap = getLatestContracts(eb.moduleName);
                    auto newHash = findContractHash(pSnap.exportedBodyContracts, eb.contractKey);
                    if (!newHash.has_value() || *newHash != eb.hash) {
                        needsEscalation = true;
                        escalationReason = "module '" + modName + "' embedded " + embeddedKindLabel(eb.kind) + " '" + eb.contractKey + "' from '" + eb.moduleName + "', whose definition changed";
                        break;
                    }
                }
            }

            // 3. 核查本地特化泛型依赖（值类型特化、M5 绑定分歧特化、复合见证回退特化）
            if (!needsEscalation) {
                for (const auto& sp : rec.activePlan.specializedGenericDeps) {
                    if (!batch.contains(sp.moduleName)) {
                        continue;
                    }
                    const auto& pSnap = getLatestContracts(sp.moduleName);
                    auto newHash = findContractHash(pSnap.exportedBodyContracts, sp.templateKey);
                    if (!newHash.has_value() || *newHash != sp.bodyHash) {
                        needsEscalation = true;
                        escalationReason = "module '" + modName + "' locally specialized generic '" + sp.templateKey + "' from '" + sp.moduleName + "', whose template body changed";
                        break;
                    }
                }
            }

            // 4. 核查常规及共享泛型导入符号与物理签名摘要
            if (!needsEscalation) {
                for (const auto& imp : rec.activeContracts.importedFuncs) {
                    if (!batch.contains(imp.moduleName)) {
                        continue;
                    }
                    const auto& pSnap = getLatestContracts(imp.moduleName);
                    auto newSig = findExportedFuncHash(pSnap.exportedFuncs, imp.symbolKey);
                    if (!newSig.has_value() || *newSig != imp.sigHash) {
                        needsEscalation = true;
                        escalationReason = "module '" + modName + "' imports symbol '" + imp.symbolKey + "' from '" + imp.moduleName + "', which was removed or changed signature";
                        break;
                    }
                }
            }

            // 5. 核查共享泛型调用（B8-2 对每个逻辑实参重跑静态类型检查、B7-8 共享许可证明与 TypeWitness 签名核查）
            std::vector<HirSharedGenericCallDep> sharedProbes;
            if (!needsEscalation) {
                for (const auto& sh : rec.activePlan.sharedGenericCallDeps) {
                    if (batch.contains(sh.moduleName)) {
                        sharedProbes.push_back(sh);
                    }
                }
                if (!sharedProbes.empty()) {
                    std::vector<SharedVerifyDepInput> vInputs;
                    const auto& vdeps = graph.visibleDeps.at(modName);
                    vInputs.reserve(vdeps.size());
                    for (const auto& [vdName, vdIsApi] : vdeps) {
                        if (auto bit = batch.find(vdName); bit != batch.end()) {
                            vInputs.push_back(SharedVerifyDepInput{vdName, vdIsApi, bit->second.sources, bit->second.compileResult.get(), nullptr, 0u});
                        } else {
                            const auto& vdRec = graph.modules.at(vdName);
                            if (vdRec.kind == ModuleKind::PrecompiledYklib) {
                                vInputs.push_back(SharedVerifyDepInput{vdName, vdIsApi, {}, vdRec.activeCompileResult.get(), vdRec.yklibBytes.data(), vdRec.yklibBytes.size()});
                            } else {
                                vInputs.push_back(SharedVerifyDepInput{vdName, vdIsApi, vdRec.activeSources, vdRec.activeCompileResult.get(), nullptr, 0u});
                            }
                        }
                    }
                    std::string verifyErr;
                    if (!verifySharedGenericDeps(modName, rec.activeSources, vInputs, sharedProbes, verifyErr)) {
                        needsEscalation = true;
                        escalationReason = std::move(verifyErr);
                    }
                }
            }

            if (needsEscalation) {
                if (rec.kind != ModuleKind::Bytecode) {
                    cand.status = YK_DEV_STATUS_RESTART_REQUIRED;
                    cand.readyToApply = false;
                    cand.failedModule = modName;
                    cand.message = "AOT downstream incompatibility: " + escalationReason;
                    return cand;
                }
                dirtySet.insert(modName);
                if (!compileDirtyBytecode(modName)) {
                    return cand;
                }
                continue;
            }

            // 未重编下游 D 的全部共享泛型调用均通过重验：为指纹变化的模板签发单次热替换事务有效的 YkProvenBodyTransition
            if (!sharedProbes.empty()) {
                std::unordered_set<std::string> emittedKeys;
                for (const auto& sh : sharedProbes) {
                    std::string dedup = sh.moduleName + "|" + sh.templateKey;
                    if (!emittedKeys.insert(dedup).second) {
                        continue;
                    }
                    const auto& pActive = graph.modules.at(sh.moduleName).activeContracts;
                    const auto& pNew = batch.at(sh.moduleName).contracts;
                    auto oldActiveHash = findContractHash(pActive.exportedBodyContracts, sh.templateKey);
                    auto newHash = findContractHash(pNew.exportedBodyContracts, sh.templateKey);
                    if (oldActiveHash.has_value() && newHash.has_value() && *oldActiveHash != *newHash) {
                        transitions.push_back(OwnedTransition{modName, sh.moduleName, sh.templateKey, *oldActiveHash, *newHash});
                    }
                }
            }
        }

        cand.status = YK_DEV_STATUS_APPLIED;
        cand.readyToApply = true;
        cand.patches.reserve(patchOrder.size());
        for (const auto& mname : patchOrder) {
            cand.patches.push_back(std::move(batch.at(mname)));
        }
        cand.transitions = std::move(transitions);
        return cand;
    }

    void startWorkersUnlocked() {
        m_stop = false;
        m_compileThread = std::thread([this] { compileWorkerLoop(); });

        if (m_enableWatcher) {
            std::unordered_map<std::string, std::pair<fs::path, bool>> watchDirs;
            for (const auto& [name, rec] : m_modules) {
                (void)name;
                if (rec.kind != ModuleKind::Bytecode || rec.origin == SourceOrigin::Memory) {
                    continue;
                }
                if (rec.origin == SourceOrigin::DiskDir) {
                    std::string key = toLowerAscii(normalizePathStr(rec.rootDir));
                    watchDirs[key] = {rec.rootDir, true};
                } else if (rec.origin == SourceOrigin::DiskFiles) {
                    for (const auto& f : rec.diskFiles) {
                        fs::path parent = f.has_parent_path() ? f.parent_path() : fs::current_path();
                        std::string key = toLowerAscii(normalizePathStr(parent));
                        auto it = watchDirs.find(key);
                        if (it == watchDirs.end()) {
                            watchDirs.emplace(key, std::make_pair(parent, false));
                        }
                    }
                }
            }
            if (!watchDirs.empty()) {
                m_watcherStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (m_watcherStopEvent != nullptr) {
                    auto armedMutex = std::make_shared<std::mutex>();
                    auto armedCv = std::make_shared<std::condition_variable>();
                    auto armedRemaining = std::make_shared<size_t>(watchDirs.size());
                    for (const auto& [key, spec] : watchDirs) {
                        (void)key;
                        m_watcherThreads.emplace_back([this, dir = spec.first, subtree = spec.second, armedMutex, armedCv, armedRemaining] {
                            directoryWatcherLoop(dir, subtree, [armedMutex, armedCv, armedRemaining] {
                                std::lock_guard<std::mutex> lk(*armedMutex);
                                if (*armedRemaining > 0u) {
                                    --(*armedRemaining);
                                    if (*armedRemaining == 0u) {
                                        armedCv->notify_all();
                                    }
                                }
                            });
                        });
                    }
                    std::unique_lock<std::mutex> lk(*armedMutex);
                    armedCv->wait(lk, [&] { return *armedRemaining == 0u; });
                }
            }
        }
    }

    void stopWorkers() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        if (m_watcherStopEvent != nullptr) {
            SetEvent(m_watcherStopEvent);
        }
        m_cv.notify_all();
        m_doneCv.notify_all();

        for (auto& wt : m_watcherThreads) {
            if (wt.joinable()) {
                wt.join();
            }
        }
        m_watcherThreads.clear();
        if (m_watcherStopEvent != nullptr) {
            CloseHandle(m_watcherStopEvent);
            m_watcherStopEvent = nullptr;
        }
        if (m_compileThread.joinable()) {
            m_compileThread.join();
        }
    }

    template <typename ArmedFn> void directoryWatcherLoop(fs::path dirPath, bool watchSubtree, ArmedFn onArmed) {
        bool signaledArmed = false;
        auto signalOnce = [&] {
            if (!signaledArmed) {
                signaledArmed = true;
                onArmed();
            }
        };

        std::wstring dirW = dirPath.wstring();
        HANDLE hDir = CreateFileW(dirW.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (hDir == INVALID_HANDLE_VALUE) {
            signalOnce();
            return;
        }
        HANDLE ovEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (ovEvent == nullptr) {
            CloseHandle(hDir);
            signalOnce();
            return;
        }

        alignas(DWORD) uint8_t buffer[16384];
        constexpr DWORD kNotifyFilter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_CREATION;

        while (true) {
            ResetEvent(ovEvent);
            OVERLAPPED ov{};
            ov.hEvent = ovEvent;
            BOOL issued = ReadDirectoryChangesW(hDir, buffer, sizeof(buffer), watchSubtree ? TRUE : FALSE, kNotifyFilter, nullptr, &ov, nullptr);
            signalOnce();
            if (!issued) {
                break;
            }
            HANDLE waits[2] = {m_watcherStopEvent, ovEvent};
            DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (wr == WAIT_OBJECT_0) {
                CancelIoEx(hDir, &ov);
                DWORD cancelledBytes = 0;
                GetOverlappedResult(hDir, &ov, &cancelledBytes, TRUE);
                break;
            }
            if (wr != WAIT_OBJECT_0 + 1) {
                CancelIoEx(hDir, &ov);
                DWORD cancelledBytes = 0;
                GetOverlappedResult(hDir, &ov, &cancelledBytes, TRUE);
                break;
            }

            DWORD bytesTransferred = 0;
            BOOL ok = GetOverlappedResult(hDir, &ov, &bytesTransferred, FALSE);
            if (!ok) {
                break;
            }

            bool relevant = (bytesTransferred == 0u);
            if (!relevant) {
                size_t offset = 0;
                while (offset + sizeof(FILE_NOTIFY_INFORMATION) <= bytesTransferred) {
                    const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer + offset);
                    size_t charCount = info->FileNameLength / sizeof(WCHAR);
                    fs::path rel(std::wstring(info->FileName, charCount));
                    std::string ext = toLowerAscii(rel.extension().generic_string());
                    if (ext == ".yk") {
                        relevant = true;
                        break;
                    }
                    if (info->NextEntryOffset == 0u) {
                        break;
                    }
                    offset += info->NextEntryOffset;
                }
            }

            if (relevant) {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_stop) {
                    break;
                }
                m_diskRescanNeeded = true;
                m_workRequested = true;
                m_hasDebounce = true;
                m_debounceDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(m_debounceMs);
                ++m_requestSeq;
                m_cv.notify_all();
            }
        }

        CloseHandle(ovEvent);
        CloseHandle(hDir);
    }

    void compileWorkerLoop() {
        std::unique_lock<std::mutex> lock(m_mutex);
        while (!m_stop) {
            if (!m_workRequested) {
                m_cv.wait(lock, [&] { return m_stop || m_workRequested; });
                continue;
            }
            if (m_hasDebounce && !m_immediateWork) {
                auto now = std::chrono::steady_clock::now();
                if (now < m_debounceDeadline) {
                    auto deadline = m_debounceDeadline;
                    m_cv.wait_until(lock, deadline, [&] { return m_stop || m_immediateWork; });
                    continue;
                }
            }
            if (m_stop) {
                break;
            }

            uint64_t seq = m_requestSeq;
            bool rescanDisk = m_diskRescanNeeded;
            bool wasExplicit = m_immediateWork;
            m_workRequested = false;
            m_immediateWork = false;
            m_hasDebounce = false;
            m_diskRescanNeeded = false;
            m_compiling = true;

            struct DiskTask {
                std::string name;
                ModuleRecord snapshot;
            };
            std::vector<DiskTask> diskTasks;
            if (rescanDisk) {
                for (const auto& name : m_topoOrder) {
                    const auto& rec = m_modules.at(name);
                    if (rec.kind == ModuleKind::Bytecode && rec.origin != SourceOrigin::Memory) {
                        diskTasks.push_back(DiskTask{name, rec});
                    }
                }
            }

            lock.unlock();
            std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> diskLoaded;
            std::string diskIoErr;
            std::string diskFailedMod;
            if (rescanDisk) {
                for (const auto& dt : diskTasks) {
                    std::vector<std::pair<std::string, std::string>> srcs;
                    std::string err;
                    if (!loadDiskModuleSources(dt.snapshot, srcs, err)) {
                        diskIoErr = std::move(err);
                        diskFailedMod = dt.name;
                        break;
                    }
                    diskLoaded.emplace(dt.name, std::move(srcs));
                }
            }
            lock.lock();

            if (m_stop) {
                m_compiling = false;
                m_doneCv.notify_all();
                break;
            }

            if (!diskIoErr.empty()) {
                PreparedCandidate ioCand;
                ioCand.status = YK_DEV_STATUS_COMPILE_ERROR;
                ioCand.readyToApply = false;
                ioCand.failedModule = diskFailedMod;
                ioCand.message = diskIoErr;
                m_readyCandidate = std::move(ioCand);
                m_completedSeq = seq;
                m_compiling = false;
                m_doneCv.notify_all();
                continue;
            }

            for (auto& [dname, dsrcs] : diskLoaded) {
                auto& rec = m_modules.at(dname);
                if (rec.origin != SourceOrigin::Memory) {
                    rec.pendingSources = std::move(dsrcs);
                    rec.pendingHash = hashSources(rec.pendingSources);
                }
            }

            bool anyChangedSinceLastAttempt = false;
            std::unordered_set<std::string> dirtySet;
            std::unordered_map<std::string, std::pair<std::vector<std::pair<std::string, std::string>>, uint64_t>> latestSources;
            for (const auto& name : m_topoOrder) {
                auto& rec = m_modules.at(name);
                if (rec.kind != ModuleKind::Bytecode) {
                    continue;
                }
                if (rec.pendingHash != rec.lastAttemptedHash) {
                    anyChangedSinceLastAttempt = true;
                }
                if (rec.pendingHash != rec.activeHash || rec.pendingSources != rec.activeSources) {
                    dirtySet.insert(name);
                }
                latestSources.emplace(name, std::make_pair(rec.pendingSources, rec.pendingHash));
            }

            for (const auto& name : m_topoOrder) {
                auto& rec = m_modules.at(name);
                if (rec.kind == ModuleKind::Bytecode) {
                    rec.lastAttemptedHash = latestSources.at(name).second;
                }
            }

            if (dirtySet.empty() || (!wasExplicit && !anyChangedSinceLastAttempt)) {
                m_completedSeq = seq;
                m_compiling = false;
                m_doneCv.notify_all();
                continue;
            }

            ActiveGraphSnapshot graphSnap = captureGraphSnapshotUnlocked();
            lock.unlock();
            PreparedCandidate cand = runBackgroundCompileTransaction(graphSnap, latestSources, dirtySet);
            lock.lock();

            if (!m_workRequested) {
                m_readyCandidate = std::move(cand);
            }
            m_completedSeq = seq;
            m_compiling = false;
            m_doneCv.notify_all();
        }
    }

    YkSpace* m_space = nullptr;
    bool m_enableWatcher = false;
    uint32_t m_debounceMs = 45u;
    std::vector<std::string> m_ownedPassNames;
    std::vector<YkPluginPass> m_passes;

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::condition_variable m_doneCv;

    bool m_loaded = false;
    bool m_stop = false;
    bool m_workRequested = false;
    bool m_immediateWork = false;
    bool m_hasDebounce = false;
    bool m_diskRescanNeeded = false;
    bool m_compiling = false;
    std::chrono::steady_clock::time_point m_debounceDeadline{};
    uint64_t m_requestSeq = 0;
    uint64_t m_completedSeq = 0;
    uint64_t m_generation = 0;

    std::string m_lastError;
    std::vector<std::string> m_registrationOrder;
    std::unordered_map<std::string, ModuleRecord> m_modules;
    std::vector<std::string> m_topoOrder;
    std::unordered_map<std::string, std::vector<std::pair<std::string, bool>>> m_visibleDeps;

    std::optional<PreparedCandidate> m_readyCandidate;
    PublishedEventStorage m_published;
    YkDevEventFn m_eventCallback = nullptr;
    void* m_eventUserData = nullptr;

    HANDLE m_watcherStopEvent = nullptr;
    std::vector<std::thread> m_watcherThreads;
    std::thread m_compileThread;
};

} // namespace yk::dev

struct YkDevSession {
    yk::dev::DevSessionImpl impl;
    YkDevSession(YkSpace* space, const YkDevSessionOptions* options) : impl(space, options) {}
};

extern "C" {

YkDevSession* yk_dev_session_create(YkSpace* space, const YkDevSessionOptions* options) {
    if (space == nullptr) {
        return nullptr;
    }
    try {
        return new YkDevSession(space, options);
    } catch (...) {
        return nullptr;
    }
}

void yk_dev_session_destroy(YkDevSession* session) {
    try {
        delete session;
    } catch (...) {
    }
}

const char* yk_dev_last_error(const YkDevSession* session) {
    if (session == nullptr) {
        return "invalid YkDevSession pointer";
    }
    try {
        return session->impl.lastError();
    } catch (...) {
        return "internal ykdev error";
    }
}

const YkDevEvent* yk_dev_last_event(const YkDevSession* session) {
    if (session == nullptr) {
        return nullptr;
    }
    try {
        return session->impl.lastEvent();
    } catch (...) {
        return nullptr;
    }
}

uint64_t yk_dev_generation(const YkDevSession* session) {
    if (session == nullptr) {
        return 0u;
    }
    try {
        return session->impl.generation();
    } catch (...) {
        return 0u;
    }
}

YkStatus yk_dev_add_bytecode_module(YkDevSession* session, const YkDevModuleSpec* spec) {
    if (session == nullptr) {
        return YK_ERR_INVALID_ARG;
    }
    try {
        return session->impl.addBytecodeModule(spec);
    } catch (...) {
        return YK_ERR_OOM;
    }
}

YkStatus yk_dev_register_aot_module(YkDevSession* session, const YkDevAotModuleSpec* spec) {
    if (session == nullptr) {
        return YK_ERR_INVALID_ARG;
    }
    try {
        return session->impl.registerAotModule(spec);
    } catch (...) {
        return YK_ERR_OOM;
    }
}

YkStatus yk_dev_add_yklib_module(YkDevSession* session, const YkDevYklibModuleSpec* spec) {
    if (session == nullptr) {
        return YK_ERR_INVALID_ARG;
    }
    try {
        return session->impl.addYklibModule(spec);
    } catch (...) {
        return YK_ERR_OOM;
    }
}

YkStatus yk_dev_load_modules(YkDevSession* session) {
    if (session == nullptr) {
        return YK_ERR_INVALID_ARG;
    }
    try {
        return session->impl.loadModules();
    } catch (...) {
        return YK_ERR_OOM;
    }
}

YkStatus yk_dev_set_module_sources(YkDevSession* session, const char* module_name, const YkSourceFile* files, size_t file_count) {
    if (session == nullptr) {
        return YK_ERR_INVALID_ARG;
    }
    try {
        return session->impl.setModuleSources(module_name, files, file_count);
    } catch (...) {
        return YK_ERR_OOM;
    }
}

YkStatus yk_dev_notify_file_changed(YkDevSession* session, const char* file_path) {
    if (session == nullptr) {
        return YK_ERR_INVALID_ARG;
    }
    try {
        return session->impl.notifyFileChanged(file_path);
    } catch (...) {
        return YK_ERR_OOM;
    }
}

void yk_dev_set_event_callback(YkDevSession* session, YkDevEventFn callback, void* user_data) {
    if (session == nullptr) {
        return;
    }
    try {
        session->impl.setEventCallback(callback, user_data);
    } catch (...) {
    }
}

YkDevStatus yk_dev_poll(YkDevSession* session, const YkDevEvent** out_event) {
    if (session == nullptr) {
        if (out_event != nullptr) {
            *out_event = nullptr;
        }
        return YK_DEV_STATUS_IDLE;
    }
    try {
        return session->impl.poll(out_event);
    } catch (...) {
        if (out_event != nullptr) {
            *out_event = nullptr;
        }
        return YK_DEV_STATUS_RUNTIME_ERROR;
    }
}

YkDevStatus yk_dev_wait_and_poll(YkDevSession* session, uint32_t timeout_ms, const YkDevEvent** out_event) {
    if (session == nullptr) {
        if (out_event != nullptr) {
            *out_event = nullptr;
        }
        return YK_DEV_STATUS_IDLE;
    }
    try {
        return session->impl.waitAndPoll(timeout_ms, out_event);
    } catch (...) {
        if (out_event != nullptr) {
            *out_event = nullptr;
        }
        return YK_DEV_STATUS_RUNTIME_ERROR;
    }
}

} // extern "C"
