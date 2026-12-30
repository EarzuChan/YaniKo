#pragma once

#include "yaniko/bind.h"
#include "yaniko/runtime.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <typeindex>
#include <typeinfo>
#include <unordered_map>
#include <utility>
#include <vector>

namespace yk {

// C++20 宿主调用错误异常（仅供宿主侧便捷抛异常接口使用，绝不穿越 C11 回调边界）
class HostError : public std::runtime_error {
public:
    HostError(YkStatus status, const char* msg) : std::runtime_error((msg != nullptr && msg[0] != '\0') ? msg : "YaniKo host operation failed"), m_status(status) {}

    HostError(YkStatus status, const std::string& msg) : std::runtime_error(!msg.empty() ? msg : "YaniKo host operation failed"), m_status(status) {}

    YkStatus status() const noexcept {
        return m_status;
    }

private:
    YkStatus m_status = YK_ERR_INVALID_ARG;
};

// C++20 编译期字符串字面量 NTTP 包装（用于 yk::Class<"ui.WindowInfo", ...> 等契约声明）
template <size_t N> struct FixedString {
    char data[N]{};

    constexpr FixedString(const char (&str)[N]) noexcept {
        for (size_t i = 0; i < N; ++i) {
            data[i] = str[i];
        }
    }

    constexpr const char* c_str() const noexcept {
        return data;
    }

    constexpr std::string_view view() const noexcept {
        return std::string_view(data, N > 0 ? N - 1 : 0);
    }
};

template <size_t N1, size_t N2> constexpr bool operator==(const FixedString<N1>& a, const FixedString<N2>& b) noexcept {
    return a.view() == b.view();
}

// 平台指针宽度整数标签包装，用于在 C++ 签名中无歧义表达 NInt / NUInt
struct NInt {
    intptr_t value = 0;
};

struct NUInt {
    uintptr_t value = 0;
};

// 闭包签名中的挂起、接收者和可空性均是类型契约的一部分，物理表示统一为 YkClosure*
template <typename Sig, bool Suspend = false, bool Receiver = false> struct Fn;

template <bool Suspend, bool Receiver, typename R, typename... Args> struct Fn<R(Args...), Suspend, Receiver> {
    using Signature = R(Args...);
    static constexpr bool isSuspend = Suspend;
    YkClosure* closure = nullptr;

    constexpr Fn() noexcept = default;
    constexpr Fn(YkClosure* c) noexcept : closure(c) {}
    constexpr operator YkClosure*() const noexcept {
        return closure;
    }
};

template <typename Sig> using ClosureRef = Fn<Sig>;
template <typename Sig> using ReceiverFn = Fn<Sig, false, true>;
template <typename Sig> using SuspendFn = Fn<Sig, true>;
template <typename Sig> using SuspendReceiverFn = Fn<Sig, true, true>;

template <typename Sig, bool Suspend = false, bool Receiver = false> struct NullableFn;

template <bool Suspend, bool Receiver, typename R, typename... Args> struct NullableFn<R(Args...), Suspend, Receiver> {
    using Signature = R(Args...);
    static constexpr bool isSuspend = Suspend;
    YkClosure* closure = nullptr;

    constexpr NullableFn() noexcept = default;
    constexpr NullableFn(YkClosure* c) noexcept : closure(c) {}
    constexpr NullableFn(Fn<Signature, Suspend, Receiver> fn) noexcept : closure(fn.closure) {}
    constexpr operator YkClosure*() const noexcept {
        return closure;
    }
};

template <typename Sig> using NullableReceiverFn = NullableFn<Sig, false, true>;
template <typename Sig> using NullableSuspendFn = NullableFn<Sig, true>;
template <typename Sig> using NullableSuspendReceiverFn = NullableFn<Sig, true, true>;

template <typename Tag, bool Nullable = false> struct Ref;
template <typename Tag> using NullableRef = Ref<Tag, true>;
template <typename T = void*> class Rooted;
template <typename T> class ValueRoot;
template <typename Sig, bool Suspend = false> class FuncHandle;
template <typename Sig> using SuspendHandle = FuncHandle<Sig, true>;
template <typename R> class Task;
template <typename R> class SuspendCall;
template <typename ClassContractT> class ConstructPlan;
class SpaceRef;
class Space;

// 可空 NativeHandle? 宿主签名包装
struct NullableNativeHandle {
    YkNativeHandle* handle = nullptr;

    constexpr NullableNativeHandle() noexcept = default;
    constexpr NullableNativeHandle(YkNativeHandle* h) noexcept : handle(h) {}
    constexpr operator YkNativeHandle*() const noexcept {
        return handle;
    }
};

// 纯值或引用元素 Array<ElemT> 强类型句柄包装
template <typename ElemT, bool Nullable = false> struct ArrayRef {
    YkArray* ptr = nullptr;

    constexpr ArrayRef() noexcept = default;
    constexpr ArrayRef(YkArray* a) noexcept : ptr(a) {}
    constexpr operator YkArray*() const noexcept {
        return ptr;
    }
};

// 值类型可空包装（物理布局与 YaniKo 值可空 struct { T value; uint8_t has; } 一致）
template <typename T> struct ValueNullable {
    T value{};
    uint8_t has = 0u;
};

// Unit? 只有存在标志
template <> struct ValueNullable<void> {
    uint8_t has = 0u;
};

namespace detail {

// 异线程拒绝不会写入空间错误缓冲，调用方也不能与所属线程并发读取它
inline const char* hostErrorMessage(YkSpace* space, YkStatus status, const char* fallback = "invalid YaniKo space") noexcept {
    if (status == YK_ERR_DENIED)
        return "YaniKo host operation denied";
    return space ? yk_space_last_error(space) : fallback;
}

// 空间级 C++ 绑定上下文：只记录已在该空间成功登记的 C++ 类型到 YaniKo 类型名映射，经 runtime.h 宿主上下文槽归空间所有
struct SpaceBindContext {
    std::mutex mutex;
    std::unordered_map<std::type_index, std::vector<std::string>> typeNames;
};

inline constexpr char kSpaceBindContextKey = 0;

inline YkStatus spaceBindContext(YkSpace* space, SpaceBindContext*& out, bool create) {
    void* value = nullptr;
    YkStatus status = yk_space_try_get_host_context(space, &kSpaceBindContextKey, &value);
    if (status == YK_OK && value != nullptr) {
        out = static_cast<SpaceBindContext*>(value);
        return YK_OK;
    }
    if (status != YK_OK && status != YK_ERR_NOT_FOUND)
        return status;
    if (!create)
        return YK_ERR_NOT_FOUND;
    auto ctx = std::make_unique<SpaceBindContext>();
    status = yk_space_set_host_context(space, &kSpaceBindContextKey, ctx.get(), [](void* p) { delete static_cast<SpaceBindContext*>(p); });
    if (status == YK_OK)
        out = ctx.release();
    return status;
}

template <typename T> inline void registerSpaceHostType(SpaceBindContext* ctx, std::string_view qualifiedName) {
    std::lock_guard<std::mutex> lock(ctx->mutex);
    auto& names = ctx->typeNames[std::type_index(typeid(std::remove_cvref_t<T>))];
    if (std::find(names.begin(), names.end(), qualifiedName) == names.end()) {
        names.emplace_back(qualifiedName);
    }
}

// 当前线程正在为哪个空间计算宿主签名：由携带空间参数的 bind.hpp 入口以 RAII 设置，不形成跨空间共享状态
inline thread_local YkSpace* t_sigSpace = nullptr;

class SigSpaceScope {
public:
    explicit SigSpaceScope(YkSpace* space) noexcept : m_prev(t_sigSpace) {
        t_sigSpace = space;
    }
    ~SigSpaceScope() {
        t_sigSpace = m_prev;
    }
    SigSpaceScope(const SigSpaceScope&) = delete;
    SigSpaceScope& operator=(const SigSpaceScope&) = delete;

private:
    YkSpace* m_prev;
};

template <typename T> inline std::string spaceHostTypeSig() {
    YkSpace* space = t_sigSpace;
    SpaceBindContext* ctx = nullptr;
    YkStatus status = spaceBindContext(space, ctx, false);
    if (status == YK_ERR_DENIED)
        throw HostError(status, hostErrorMessage(space, status));
    if (ctx == nullptr) {
        throw HostError(YK_ERR_INVALID_ARG, "host C++ struct/enum type is not bound in this space; bind it via yk::structure<T>(...).bind_to(space) first");
    }
    std::lock_guard<std::mutex> lock(ctx->mutex);
    auto it = ctx->typeNames.find(std::type_index(typeid(T)));
    if (it == ctx->typeNames.end() || it->second.empty()) {
        throw HostError(YK_ERR_INVALID_ARG, "host C++ struct/enum type is not bound in this space; bind it via yk::structure<T>(...).bind_to(space) first");
    }
    if (it->second.size() > 1u) {
        std::string all;
        for (const auto& n : it->second) {
            all += (all.empty() ? "" : ", ") + n;
        }
        throw HostError(YK_ERR_INVALID_ARG, "host C++ type is mapped to several YaniKo types in this space (" + all + "); pass the YaniKo type name explicitly");
    }
    return it->second.front();
}

template <typename T>
concept HasStaticYkTypeName = requires {
    { T::yk_type_name } -> std::convertible_to<const char*>;
};

template <typename T>
concept IsClassContractTag = HasStaticYkTypeName<T> && requires {
    { T::yk_is_class_contract } -> std::convertible_to<bool>;
} && bool(T::yk_is_class_contract);

} // namespace detail

template <typename T, typename Enable = void> struct HostTypeTrait {
    // 主模板只从当前空间查询动态绑定，静态签名由专门化提供
    using SpaceBound = void;

    static std::string sig() {
        using CleanT = std::remove_cvref_t<T>;
        static_assert(std::is_class_v<CleanT> || std::is_enum_v<CleanT>, "unsupported C++ type in HostTypeTrait");
        return detail::spaceHostTypeSig<CleanT>();
    }
};

template <> struct HostTypeTrait<void> {
    static std::string sig() {
        return YK_SIG_UNIT;
    }
};

template <> struct HostTypeTrait<bool> {
    static std::string sig() {
        return YK_SIG_BOOL;
    }
};

template <> struct HostTypeTrait<int8_t> {
    static std::string sig() {
        return YK_SIG_BYTE;
    }
};

template <> struct HostTypeTrait<int16_t> {
    static std::string sig() {
        return YK_SIG_SHORT;
    }
};

template <> struct HostTypeTrait<int32_t> {
    static std::string sig() {
        return YK_SIG_INT;
    }
};

template <> struct HostTypeTrait<int64_t> {
    static std::string sig() {
        return YK_SIG_LONG;
    }
};

template <> struct HostTypeTrait<uint8_t> {
    static std::string sig() {
        return YK_SIG_UBYTE;
    }
};

template <> struct HostTypeTrait<uint16_t> {
    static std::string sig() {
        return YK_SIG_USHORT;
    }
};

template <> struct HostTypeTrait<uint32_t> {
    static std::string sig() {
        return YK_SIG_UINT;
    }
};

template <> struct HostTypeTrait<uint64_t> {
    static std::string sig() {
        return YK_SIG_ULONG;
    }
};

template <> struct HostTypeTrait<NInt> {
    static std::string sig() {
        return YK_SIG_NINT;
    }
};

template <> struct HostTypeTrait<NUInt> {
    static std::string sig() {
        return YK_SIG_NUINT;
    }
};

template <> struct HostTypeTrait<float> {
    static std::string sig() {
        return YK_SIG_FLOAT;
    }
};

template <> struct HostTypeTrait<double> {
    static std::string sig() {
        return YK_SIG_DOUBLE;
    }
};

template <> struct HostTypeTrait<char32_t> {
    static std::string sig() {
        return YK_SIG_CHAR;
    }
};

template <> struct HostTypeTrait<std::string> {
    static std::string sig() {
        return YK_SIG_STRING;
    }
};

template <> struct HostTypeTrait<std::string_view> {
    static std::string sig() {
        return YK_SIG_STRING;
    }
};

template <> struct HostTypeTrait<const char*> {
    static std::string sig() {
        return YK_SIG_STRING;
    }
};

template <> struct HostTypeTrait<YkString*> {
    static std::string sig() {
        return YK_SIG_NULLABLE(YK_SIG_STRING);
    }
};

template <> struct HostTypeTrait<const YkString*> {
    static std::string sig() {
        return YK_SIG_NULLABLE(YK_SIG_STRING);
    }
};

template <> struct HostTypeTrait<std::optional<std::string>> {
    static std::string sig() {
        return YK_SIG_NULLABLE(YK_SIG_STRING);
    }
};

template <> struct HostTypeTrait<std::optional<std::string_view>> {
    static std::string sig() {
        return YK_SIG_NULLABLE(YK_SIG_STRING);
    }
};

template <> struct HostTypeTrait<void*> {
    static std::string sig() {
        return YK_SIG_ANYREF;
    }
};

template <> struct HostTypeTrait<YkNativeHandle*> {
    static std::string sig() {
        return YK_SIG_NATIVE_HANDLE;
    }
};

template <> struct HostTypeTrait<const YkNativeHandle*> {
    static std::string sig() {
        return YK_SIG_NATIVE_HANDLE;
    }
};

template <> struct HostTypeTrait<NullableNativeHandle> {
    static std::string sig() {
        return YK_SIG_NULLABLE(YK_SIG_NATIVE_HANDLE);
    }
};

template <typename ElemT, bool Nullable> struct HostTypeTrait<ArrayRef<ElemT, Nullable>> {
    static std::string sig() {
        std::string s = "Array<" + HostTypeTrait<std::remove_cvref_t<ElemT>>::sig() + ">";
        return Nullable ? (s + "?") : s;
    }
};

template <typename T> struct HostTypeTrait<ValueNullable<T>> {
    static std::string sig() {
        return HostTypeTrait<std::remove_cvref_t<T>>::sig() + "?";
    }
};

template <typename T, size_t N> struct HostTypeTrait<std::array<T, N>> {
    static std::string sig() {
        return "InlineArray<" + HostTypeTrait<std::remove_cvref_t<T>>::sig() + "," + std::to_string(N) + ">";
    }
};

template <typename Tag, bool Nullable> struct HostTypeTrait<Ref<Tag, Nullable>> {
    static std::string sig() {
        std::string base = Tag::yk_type_name;
        return Nullable ? (base + "?") : base;
    }
};

template <typename T> struct HostTypeTrait<Rooted<T>> {
    static std::string sig() {
        if constexpr (detail::IsClassContractTag<T>) {
            return std::string(T::yk_type_name);
        } else {
            return HostTypeTrait<std::remove_cvref_t<T>>::sig();
        }
    }
};

template <bool Suspend, bool Receiver, typename R, typename... Args> struct HostTypeTrait<Fn<R(Args...), Suspend, Receiver>> {
    static std::string sig() {
        static_assert(!Receiver || sizeof...(Args) != 0, "a receiver function needs its receiver as the first argument");
        std::string s = Receiver ? (Suspend ? "SuspendReceiverFn(" : "ReceiverFn(") : (Suspend ? "SuspendFn(" : "Fn(");
        size_t idx = 0;
        ((s += (idx++ > 0 ? "," : "") + HostTypeTrait<std::remove_cvref_t<Args>>::sig()), ...);
        s += ")->" + HostTypeTrait<std::remove_cvref_t<R>>::sig();
        return s;
    }
};

template <typename Sig, bool Suspend, bool Receiver> struct HostTypeTrait<NullableFn<Sig, Suspend, Receiver>> {
    static std::string sig() {
        return "(" + HostTypeTrait<Fn<Sig, Suspend, Receiver>>::sig() + ")?";
    }
};

template <typename T> struct HostTypeTrait<T, std::void_t<decltype(T::yk_type_name)>> {
    static std::string sig() {
        return std::string(T::yk_type_name);
    }
};

#define YK_DECLARE_HOST_TYPE(CppType, QualifiedYkName)                                                                                                                                                                                         \
    template <> struct ::yk::HostTypeTrait<CppType, void> {                                                                                                                                                                                    \
        static std::string sig() {                                                                                                                                                                                                             \
            return QualifiedYkName;                                                                                                                                                                                                            \
        }                                                                                                                                                                                                                                      \
    }

#define YK_DECLARE_HOST_STRUCT(CppType, QualifiedYkName) YK_DECLARE_HOST_TYPE(CppType, QualifiedYkName)

#define YK_DECLARE_HOST_CLASS(TagIdent, QualifiedYkName)                                                                                                                                                                                       \
    struct TagIdent {                                                                                                                                                                                                                          \
        static constexpr const char* yk_type_name = QualifiedYkName;                                                                                                                                                                           \
        static constexpr bool yk_is_class_contract = true;                                                                                                                                                                                     \
    }

// 向前声明属性/方法模板辅助，供 Ref<T> 与 Rooted<T> 成员函数调用
template <typename PropT> inline YkStatus get_prop(YkSpace* space, const char* qualifiedTypeName, const void* instanceOrValue, const char* propName, PropT& outVal);
template <typename PropT> inline YkStatus set_prop(YkSpace* space, const char* qualifiedTypeName, void* instanceOrValue, const char* propName, const PropT& inVal);
template <typename RetT, typename... Args> inline YkStatus call_method(YkSpace* space, const char* qualifiedTypeName, void* instanceOrValue, const char* methodName, RetT* outRet, const Args&... args);

// 编译期 yk::Class 契约成员构件
template <typename... Args> struct Constructor {
    static constexpr size_t arity = sizeof...(Args);
    using ArgTuple = std::tuple<Args...>;
};

template <FixedString Name, typename PropT, bool Writable = false> struct Property {
    static constexpr FixedString prop_name = Name;
    using ValueType = PropT;
    static constexpr bool is_writable = Writable;
};

template <FixedString Name, typename PropT> using ReadOnlyProperty = Property<Name, PropT, false>;
template <FixedString Name, typename PropT> using WritableProperty = Property<Name, PropT, true>;

template <FixedString Name, typename FnSig> struct Method;

template <FixedString Name, typename R, typename... Args> struct Method<Name, R(Args...)> {
    static constexpr FixedString method_name = Name;
    using ReturnType = R;
    using ArgTuple = std::tuple<Args...>;
    static constexpr size_t arity = sizeof...(Args);
};

namespace detail {

template <typename SpecT> struct IsCtorSpec : std::false_type {};
template <typename... Args> struct IsCtorSpec<Constructor<Args...>> : std::true_type {};

template <FixedString TargetName, typename... Specs> struct LookupClassProperty {
    static constexpr bool found = false;
    using Type = void;
    static constexpr bool writable = false;
};

template <FixedString TargetName, FixedString CurName, typename PropT, bool Writable, typename... Rest> struct LookupClassProperty<TargetName, Property<CurName, PropT, Writable>, Rest...> {
    static constexpr bool match = (TargetName == CurName);
    using Next = LookupClassProperty<TargetName, Rest...>;
    static constexpr bool found = match || Next::found;
    using Type = std::conditional_t<match, PropT, typename Next::Type>;
    static constexpr bool writable = match ? Writable : Next::writable;
};

template <FixedString TargetName, typename OtherSpec, typename... Rest> struct LookupClassProperty<TargetName, OtherSpec, Rest...> : LookupClassProperty<TargetName, Rest...> {};

template <FixedString TargetName, size_t Arity, typename... Specs> struct LookupClassMethod {
    static constexpr bool found = false;
    using ReturnType = void;
};

template <FixedString TargetName, size_t Arity, FixedString CurName, typename R, typename... MArgs, typename... Rest> struct LookupClassMethod<TargetName, Arity, Method<CurName, R(MArgs...)>, Rest...> {
    static constexpr bool match = (TargetName == CurName) && (sizeof...(MArgs) == Arity);
    using Next = LookupClassMethod<TargetName, Arity, Rest...>;
    static constexpr bool found = match || Next::found;
    using ReturnType = std::conditional_t<match, R, typename Next::ReturnType>;
};

template <FixedString TargetName, size_t Arity, typename OtherSpec, typename... Rest> struct LookupClassMethod<TargetName, Arity, OtherSpec, Rest...> : LookupClassMethod<TargetName, Arity, Rest...> {};

} // namespace detail

// 轻量借用引用包装（用于 @Native 参数与单次宿主调用期零根表开销访问，自动携带当前调用 YkSpace*）
template <typename Tag, bool Nullable> struct Ref {
    void* ptr = nullptr;
    YkSpace* space = nullptr;

    constexpr Ref() noexcept = default;
    constexpr Ref(std::nullptr_t) noexcept : ptr(nullptr), space(nullptr) {}
    constexpr Ref(void* p, YkSpace* sp = nullptr) noexcept : ptr(p), space(sp) {}

    template <bool OtherNull, typename = std::enable_if_t<Nullable && !OtherNull>> constexpr Ref(const Ref<Tag, OtherNull>& nonNullRef) noexcept : ptr(nonNullRef.ptr), space(nonNullRef.space) {}

    constexpr operator void*() const noexcept {
        return ptr;
    }

    constexpr void* raw() const noexcept {
        return ptr;
    }

    constexpr explicit operator bool() const noexcept {
        return ptr != nullptr;
    }

    template <typename PropT> YkStatus try_get_prop(YkSpace* sp, const char* propName, PropT& outVal) const {
        return ::yk::get_prop<PropT>(sp, Tag::yk_type_name, ptr, propName, outVal);
    }

    template <typename PropT> YkStatus try_get_prop(const char* propName, PropT& outVal) const {
        return try_get_prop<PropT>(space, propName, outVal);
    }

    template <typename PropT> PropT get_prop(YkSpace* sp, const char* propName) const {
        PropT out{};
        YkStatus st = try_get_prop<PropT>(sp, propName, out);
        if (st != YK_OK) {
            throw HostError(st, detail::hostErrorMessage(sp, st, "null YkSpace in Ref::get_prop"));
        }
        return out;
    }

    template <typename PropT> PropT get_prop(const char* propName) const {
        return get_prop<PropT>(space, propName);
    }

    template <FixedString PropName> auto get_prop() const {
        using PropInfo = typename Tag::template PropLookup<PropName>;
        static_assert(PropInfo::found, "property name not declared on yk::Class contract");
        return get_prop<typename PropInfo::Type>(space, PropName.c_str());
    }

    template <typename PropT> YkStatus set_prop(YkSpace* sp, const char* propName, const PropT& inVal) const {
        return ::yk::set_prop<PropT>(sp, Tag::yk_type_name, ptr, propName, inVal);
    }

    template <typename PropT> YkStatus set_prop(const char* propName, const PropT& inVal) const {
        return set_prop<PropT>(space, propName, inVal);
    }

    template <FixedString PropName, typename PropT> YkStatus set_prop(const PropT& inVal) const {
        using PropInfo = typename Tag::template PropLookup<PropName>;
        static_assert(PropInfo::found, "property name not declared on yk::Class contract");
        static_assert(PropInfo::writable, "cannot call set_prop on a read-only yk::Property");
        return set_prop<PropT>(space, PropName.c_str(), inVal);
    }

    template <typename RetT = void, typename... Args> YkStatus try_call(YkSpace* sp, const char* methodName, RetT* outRet, const Args&... args) const {
        return ::yk::call_method<RetT>(sp, Tag::yk_type_name, ptr, methodName, outRet, args...);
    }

    template <typename RetT = void, typename... Args> YkStatus try_call(const char* methodName, RetT* outRet, const Args&... args) const {
        return try_call<RetT>(space, methodName, outRet, args...);
    }

    template <typename RetT = void, typename... Args> RetT call(YkSpace* sp, const char* methodName, const Args&... args) const {
        if constexpr (std::is_void_v<RetT>) {
            YkStatus st = try_call<void>(sp, methodName, nullptr, args...);
            if (st != YK_OK) {
                throw HostError(st, detail::hostErrorMessage(sp, st, "null YkSpace in Ref::call"));
            }
        } else {
            RetT out{};
            YkStatus st = try_call<RetT>(sp, methodName, &out, args...);
            if (st != YK_OK) {
                throw HostError(st, detail::hostErrorMessage(sp, st, "null YkSpace in Ref::call"));
            }
            return out;
        }
    }

    template <typename RetT = void, typename... Args> RetT call(const char* methodName, const Args&... args) const {
        return call<RetT>(space, methodName, args...);
    }

    template <FixedString MethodName, typename... Args> auto call(const Args&... args) const {
        using MethodInfo = typename Tag::template MethodLookup<MethodName, sizeof...(Args)>;
        static_assert(MethodInfo::found, "method name/arity not declared on yk::Class contract");
        return call<typename MethodInfo::ReturnType>(space, MethodName.c_str(), args...);
    }
};

namespace detail {

template <typename T> struct IsRefWrapper : std::false_type {};
template <typename Tag, bool Nullable> struct IsRefWrapper<Ref<Tag, Nullable>> : std::true_type {};

template <typename T> struct IsFnWrapper : std::false_type {};
template <typename Sig, bool Suspend, bool Receiver> struct IsFnWrapper<Fn<Sig, Suspend, Receiver>> : std::true_type {};
template <typename Sig, bool Suspend, bool Receiver> struct IsFnWrapper<NullableFn<Sig, Suspend, Receiver>> : std::true_type {};

template <typename T> struct IsArrayRefWrapper : std::false_type {};
template <typename ElemT, bool Nullable> struct IsArrayRefWrapper<ArrayRef<ElemT, Nullable>> : std::true_type {};

template <typename T> struct IsRootedWrapper : std::false_type {};
template <typename T> struct IsRootedWrapper<Rooted<T>> : std::true_type {};

template <typename T> inline void* extractRawGcPtr(const T& v) noexcept {
    if constexpr (std::is_pointer_v<T>) {
        return const_cast<void*>(static_cast<const void*>(v));
    } else if constexpr (IsRootedWrapper<std::remove_cvref_t<T>>::value) {
        return v.raw();
    } else if constexpr (requires { v.ptr; }) {
        return const_cast<void*>(static_cast<const void*>(v.ptr));
    } else if constexpr (requires { v.handle; }) {
        return static_cast<void*>(v.handle);
    } else if constexpr (requires { v.closure; }) {
        return static_cast<void*>(v.closure);
    } else {
        return nullptr;
    }
}

template <typename StructT, typename FieldT> size_t computeMemberOffset(FieldT StructT::* member) noexcept {
    if constexpr (std::is_default_constructible_v<StructT>) {
        StructT dummy{};
        const auto* base = reinterpret_cast<const uint8_t*>(std::addressof(dummy));
        const auto* fieldPtr = reinterpret_cast<const uint8_t*>(std::addressof(dummy.*member));
        return static_cast<size_t>(fieldPtr - base);
    } else {
        static_assert(std::is_trivially_copyable_v<StructT>, "non-default-constructible struct must be trivially copyable or pass explicit byteOffset");
        alignas(StructT) uint8_t rawBuf[sizeof(StructT)]{};
        const auto* obj = reinterpret_cast<const StructT*>(rawBuf);
        const auto* fieldPtr = reinterpret_cast<const uint8_t*>(std::addressof(obj->*member));
        return static_cast<size_t>(fieldPtr - rawBuf);
    }
}

template <typename T> struct AbiParamTrait;

// 顶层参数和结果可逐个转换，内联数组元素与值可空的载荷按原样拷贝，不能含宿主视图或额外的空间指针
enum class AbiPosition {
    Direct,
    ArrayElement,
    NullableValue
};
template <typename T, AbiPosition Pos = AbiPosition::Direct>
inline constexpr bool supportedAbiLayout = [] {
    if constexpr (Pos == AbiPosition::Direct)
        return true;
    else if constexpr (std::is_void_v<T>)
        return Pos == AbiPosition::NullableValue;
    else if constexpr (!std::is_trivially_copyable_v<T> || IsClassContractTag<T>)
        return false;
    else if constexpr (std::is_pointer_v<T> || IsFnWrapper<T>::value || IsArrayRefWrapper<T>::value || std::is_same_v<T, NullableNativeHandle>)
        return Pos == AbiPosition::ArrayElement && !std::is_same_v<T, const char*>;
    else
        return std::is_same_v<T, typename AbiParamTrait<T>::AbiT> || std::is_same_v<T, bool> || std::is_same_v<T, char32_t>;
}();
template <typename T, size_t N, AbiPosition Pos> inline constexpr bool supportedAbiLayout<std::array<T, N>, Pos> = N > 0 && supportedAbiLayout<std::remove_cv_t<T>, AbiPosition::ArrayElement>;
template <typename T, AbiPosition Pos> inline constexpr bool supportedAbiLayout<ValueNullable<T>, Pos> = Pos != AbiPosition::NullableValue && supportedAbiLayout<std::remove_cv_t<T>, AbiPosition::NullableValue>;

template <typename Sig> inline constexpr bool supportedCallLayout = false;
template <typename R, typename... Args> inline constexpr bool supportedCallLayout<R(Args...)> = supportedAbiLayout<std::remove_cvref_t<R>> && (supportedAbiLayout<std::remove_cvref_t<Args>> && ...);

template <typename T> struct AbiParamTrait {
    using CleanT = std::remove_cvref_t<T>;
    using AbiT = CleanT;

    static_assert(std::is_trivially_copyable_v<CleanT>, "yk_bind parameters must be trivially copyable structs/scalars, std::string_view, or runtime pointers");
    static_assert(supportedAbiLayout<CleanT>, "inline array or nullable parameter requires ABI-compatible storage");

    static CleanT fromAbi(const AbiT& raw, YkSpace* /*space*/ = nullptr) {
        return raw;
    }
};

template <> struct AbiParamTrait<bool> {
    using AbiT = uint8_t;

    static bool fromAbi(uint8_t raw, YkSpace* /*space*/ = nullptr) {
        return raw != 0u;
    }
};

template <> struct AbiParamTrait<char32_t> {
    using AbiT = uint32_t;

    static char32_t fromAbi(uint32_t raw, YkSpace* /*space*/ = nullptr) {
        return static_cast<char32_t>(raw);
    }
};

template <> struct AbiParamTrait<const char*> {
    using AbiT = const YkString*;

    static const char* fromAbi(const YkString* str, YkSpace* /*space*/ = nullptr) {
        return (str != nullptr) ? yk_string_data(str) : "";
    }
};

template <> struct AbiParamTrait<std::string_view> {
    using AbiT = const YkString*;

    static std::string_view fromAbi(const YkString* str, YkSpace* /*space*/ = nullptr) {
        if (str == nullptr) {
            return {};
        }
        return std::string_view(yk_string_data(str), yk_string_len(str));
    }
};

template <> struct AbiParamTrait<std::string> {
    using AbiT = const YkString*;

    static std::string fromAbi(const YkString* str, YkSpace* /*space*/ = nullptr) {
        if (str == nullptr) {
            return {};
        }
        return std::string(yk_string_data(str), yk_string_len(str));
    }
};

template <> struct AbiParamTrait<std::optional<std::string_view>> {
    using AbiT = const YkString*;

    static std::optional<std::string_view> fromAbi(const YkString* str, YkSpace* /*space*/ = nullptr) {
        if (str == nullptr) {
            return std::nullopt;
        }
        return std::string_view(yk_string_data(str), yk_string_len(str));
    }
};

template <> struct AbiParamTrait<std::optional<std::string>> {
    using AbiT = const YkString*;

    static std::optional<std::string> fromAbi(const YkString* str, YkSpace* /*space*/ = nullptr) {
        if (str == nullptr) {
            return std::nullopt;
        }
        return std::string(yk_string_data(str), yk_string_len(str));
    }
};

template <typename T>
    requires IsFnWrapper<T>::value
struct AbiParamTrait<T> {
    using AbiT = YkClosure*;

    static T fromAbi(YkClosure* raw, YkSpace* /*space*/ = nullptr) {
        return T(raw);
    }
};

template <typename Tag, bool Nullable> struct AbiParamTrait<Ref<Tag, Nullable>> {
    using AbiT = void*;

    static Ref<Tag, Nullable> fromAbi(void* raw, YkSpace* space = nullptr) {
        return Ref<Tag, Nullable>(raw, space);
    }
};

template <typename T> struct AbiParamTrait<Rooted<T>> {
    using AbiT = void*;

    static Rooted<T> fromAbi(void* raw, YkSpace* space = nullptr) {
        if constexpr (IsClassContractTag<T>) {
            return Rooted<T>(space, raw);
        } else {
            return Rooted<T>(space, AbiParamTrait<std::remove_cvref_t<T>>::fromAbi(reinterpret_cast<typename AbiParamTrait<std::remove_cvref_t<T>>::AbiT>(raw), space));
        }
    }
};

template <> struct AbiParamTrait<NullableNativeHandle> {
    using AbiT = YkNativeHandle*;

    static NullableNativeHandle fromAbi(YkNativeHandle* raw, YkSpace* /*space*/ = nullptr) {
        return NullableNativeHandle(raw);
    }
};

template <typename ElemT, bool Nullable> struct AbiParamTrait<ArrayRef<ElemT, Nullable>> {
    using AbiT = YkArray*;

    static ArrayRef<ElemT, Nullable> fromAbi(YkArray* raw, YkSpace* /*space*/ = nullptr) {
        return ArrayRef<ElemT, Nullable>(raw);
    }
};

template <typename R> inline void writeReturnVal(YkSpace* space, void* ret, R&& value) {
    if (ret == nullptr) {
        return;
    }
    using CleanR = std::remove_cvref_t<R>;
    static_assert(supportedAbiLayout<CleanR>, "inline array or nullable result requires ABI-compatible storage");
    if constexpr (std::is_same_v<CleanR, bool>) {
        uint8_t b = value ? 1u : 0u;
        std::memcpy(ret, &b, sizeof(b));
    } else if constexpr (std::is_same_v<CleanR, char32_t>) {
        uint32_t cp = static_cast<uint32_t>(value);
        std::memcpy(ret, &cp, sizeof(cp));
    } else if constexpr (std::is_same_v<CleanR, std::string> || std::is_same_v<CleanR, std::string_view>) {
        YkString* s = yk_string_new(space, value.data(), static_cast<uint32_t>(value.size()));
        std::memcpy(ret, &s, sizeof(s));
    } else if constexpr (std::is_same_v<CleanR, std::optional<std::string>> || std::is_same_v<CleanR, std::optional<std::string_view>>) {
        YkString* s = value.has_value() ? yk_string_new(space, value->data(), static_cast<uint32_t>(value->size())) : nullptr;
        std::memcpy(ret, &s, sizeof(s));
    } else if constexpr (std::is_same_v<CleanR, const char*>) {
        YkString* s = yk_string_from_cstr(space, value);
        std::memcpy(ret, &s, sizeof(s));
    } else if constexpr (IsRefWrapper<CleanR>::value || IsArrayRefWrapper<CleanR>::value) {
        (void)space;
        void* p = value.ptr;
        std::memcpy(ret, &p, sizeof(p));
    } else if constexpr (IsFnWrapper<CleanR>::value) {
        (void)space;
        YkClosure* c = value.closure;
        std::memcpy(ret, &c, sizeof(c));
    } else if constexpr (std::is_same_v<CleanR, NullableNativeHandle>) {
        (void)space;
        YkNativeHandle* h = value.handle;
        std::memcpy(ret, &h, sizeof(h));
    } else if constexpr (IsRootedWrapper<CleanR>::value) {
        (void)space;
        void* p = value.raw();
        std::memcpy(ret, &p, sizeof(p));
    } else {
        (void)space;
        std::memcpy(ret, &value, sizeof(CleanR));
    }
}

constexpr size_t alignUpOffset(size_t offset, size_t align) noexcept {
    if (align <= 1u) {
        return offset;
    }
    return (offset + align - 1u) & ~(align - 1u);
}

template <size_t Index, typename TupleT> constexpr size_t calcParamOffset() noexcept {
    if constexpr (Index == 0) {
        return 0;
    } else {
        using PrevParamT = std::remove_cvref_t<std::tuple_element_t<Index - 1, TupleT>>;
        using PrevAbiT = typename AbiParamTrait<PrevParamT>::AbiT;
        using CurParamT = std::remove_cvref_t<std::tuple_element_t<Index, TupleT>>;
        using CurAbiT = typename AbiParamTrait<CurParamT>::AbiT;
        size_t prevEnd = calcParamOffset<Index - 1, TupleT>() + sizeof(PrevAbiT);
        return alignUpOffset(prevEnd, alignof(CurAbiT));
    }
}

template <typename TupleT, size_t Index> decltype(auto) readParamAt(YkSpace* space, const void* args) {
    using RawParamT = std::tuple_element_t<Index, TupleT>;
    static_assert(!std::is_lvalue_reference_v<RawParamT> || std::is_const_v<std::remove_reference_t<RawParamT>>, "yk_bind does not support non-const lvalue reference parameters");
    static_assert(!std::is_rvalue_reference_v<RawParamT> || std::is_const_v<std::remove_reference_t<RawParamT>>, "yk_bind does not support non-const rvalue reference parameters");
    using ParamT = std::remove_cvref_t<RawParamT>;
    using AbiT = typename AbiParamTrait<ParamT>::AbiT;
    constexpr size_t off = calcParamOffset<Index, TupleT>();
    AbiT raw{};
    if (args != nullptr) {
        std::memcpy(&raw, static_cast<const uint8_t*>(args) + off, sizeof(AbiT));
    }
    return AbiParamTrait<ParamT>::fromAbi(raw, space);
}

template <typename FnLike> struct FuncTraits;

template <typename R, typename... Args> struct FuncTraits<R (*)(Args...)> {
    using Ret = R;
    using ArgTuple = std::tuple<Args...>;
    static constexpr bool hasSpaceParam = false;
};

template <typename R, typename... Args> struct FuncTraits<R (*)(YkSpace*, Args...)> {
    using Ret = R;
    using ArgTuple = std::tuple<Args...>;
    static constexpr bool hasSpaceParam = true;
};

template <typename R, typename... Args> struct FuncTraits<R (*)(Args...) noexcept> : FuncTraits<R (*)(Args...)> {};

template <typename R, typename... Args> struct FuncTraits<R (*)(YkSpace*, Args...) noexcept> : FuncTraits<R (*)(YkSpace*, Args...)> {};

template <typename ClassT, typename R, typename... Args> struct MemberCallTraits {
    using Ret = R;
    using ArgTuple = std::tuple<Args...>;
    using FnPtrType = R (*)(Args...);
    static constexpr bool hasSpaceParam = false;
};

template <typename ClassT, typename R, typename... Args> struct MemberCallTraits<ClassT, R, YkSpace*, Args...> {
    using Ret = R;
    using ArgTuple = std::tuple<Args...>;
    using FnPtrType = R (*)(YkSpace*, Args...);
    static constexpr bool hasSpaceParam = true;
};

template <typename CallableT> struct CallableOperatorTraits;

template <typename ClassT, typename R, typename... Args> struct CallableOperatorTraits<R (ClassT::*)(Args...) const> : MemberCallTraits<ClassT, R, Args...> {};
template <typename ClassT, typename R, typename... Args> struct CallableOperatorTraits<R (ClassT::*)(Args...) const noexcept> : MemberCallTraits<ClassT, R, Args...> {};
template <typename ClassT, typename R, typename... Args> struct CallableOperatorTraits<R (ClassT::*)(Args...)> : MemberCallTraits<ClassT, R, Args...> {};
template <typename ClassT, typename R, typename... Args> struct CallableOperatorTraits<R (ClassT::*)(Args...) noexcept> : MemberCallTraits<ClassT, R, Args...> {};

template <typename CallableT>
    requires requires { &std::remove_cvref_t<CallableT>::operator(); }
struct FuncTraits<CallableT> : CallableOperatorTraits<decltype(&std::remove_cvref_t<CallableT>::operator())> {};

template <typename Traits, typename FnCallable, size_t... Is> void invokeCallableBoundImpl(FnCallable&& fn, YkSpace* space, void* args, void* ret, std::index_sequence<Is...>) {
    using TupleT = typename Traits::ArgTuple;
    using RetT = typename Traits::Ret;
    if constexpr (Traits::hasSpaceParam) {
        if constexpr (std::is_void_v<RetT>) {
            (void)ret;
            fn(space, readParamAt<TupleT, Is>(space, args)...);
        } else {
            writeReturnVal(space, ret, fn(space, readParamAt<TupleT, Is>(space, args)...));
        }
    } else {
        if constexpr (std::is_void_v<RetT>) {
            (void)ret;
            fn(readParamAt<TupleT, Is>(space, args)...);
        } else {
            writeReturnVal(space, ret, fn(readParamAt<TupleT, Is>(space, args)...));
        }
    }
}

template <auto Fn> void boundNativeThunk(YkSpace* space, void* args, void* ret) noexcept {
    try {
        using FnPtr = std::decay_t<decltype(Fn)>;
        using Traits = FuncTraits<FnPtr>;
        constexpr size_t arity = std::tuple_size_v<typename Traits::ArgTuple>;
        invokeCallableBoundImpl<Traits>(Fn, space, args, ret, std::make_index_sequence<arity>{});
    } catch (const std::exception& ex) {
        yk_panic(space, (ex.what() != nullptr && ex.what()[0] != '\0') ? ex.what() : "uncaught C++ exception in native callback");
    } catch (...) {
        yk_panic(space, "uncaught C++ exception in native callback");
    }
}

// 无捕获空 Lambda / 函子编译期专属静态桩（每个 Lambda 表达式拥有独立 C++ 类型，零全局槽占用）
template <typename StatelessCallableT> void statelessCallableNativeThunk(YkSpace* space, void* args, void* ret) noexcept {
    try {
        using Traits = FuncTraits<StatelessCallableT>;
        constexpr size_t arity = std::tuple_size_v<typename Traits::ArgTuple>;
        if constexpr (std::is_default_constructible_v<StatelessCallableT>) {
            StatelessCallableT instance{};
            invokeCallableBoundImpl<Traits>(instance, space, args, ret, std::make_index_sequence<arity>{});
        } else {
            alignas(StatelessCallableT) uint8_t storage[sizeof(StatelessCallableT)]{};
            auto* instance = reinterpret_cast<const StatelessCallableT*>(storage);
            invokeCallableBoundImpl<Traits>(*instance, space, args, ret, std::make_index_sequence<arity>{});
        }
    } catch (const std::exception& ex) {
        yk_panic(space, (ex.what() != nullptr && ex.what()[0] != '\0') ? ex.what() : "uncaught C++ exception in native callback");
    } catch (...) {
        yk_panic(space, "uncaught C++ exception in native callback");
    }
}

// 运行期传入的普通函数指针经 yk_space_bind_native_ex 的宿主载荷携带，零静态槽上限、零动态代码（ACG 兼容）
template <typename FnPtrT> void runtimeFnPtrThunk(YkSpace* space, void* userData, void* args, void* ret) noexcept {
    try {
        using Traits = FuncTraits<FnPtrT>;
        constexpr size_t arity = std::tuple_size_v<typename Traits::ArgTuple>;
        FnPtrT fn = reinterpret_cast<FnPtrT>(reinterpret_cast<uintptr_t>(userData));
        invokeCallableBoundImpl<Traits>(fn, space, args, ret, std::make_index_sequence<arity>{});
    } catch (const std::exception& ex) {
        yk_panic(space, (ex.what() != nullptr && ex.what()[0] != '\0') ? ex.what() : "uncaught C++ exception in native callback");
    } catch (...) {
        yk_panic(space, "uncaught C++ exception in native callback");
    }
}

template <typename TupleT, size_t... Is> std::vector<std::string> buildTupleParamSigs(std::index_sequence<Is...>) {
    return {HostTypeTrait<std::remove_cvref_t<std::tuple_element_t<Is, TupleT>>>::sig()...};
}

// 同步和挂起入口共用签名及其字符串存储，具体入口决定所需的调用效果
template <typename R, typename TupleT> class HostCallSignature {
    static constexpr size_t arity = std::tuple_size_v<TupleT>;

public:
    explicit HostCallSignature(YkSpace* space) {
        SigSpaceScope scope(space);
        m_params = buildTupleParamSigs<TupleT>(std::make_index_sequence<arity>{});
        for (size_t i = 0; i < arity; ++i)
            m_ptrs[i] = m_params[i].c_str();
        m_result = HostTypeTrait<std::remove_cvref_t<R>>::sig();
        m_sig = {0u, static_cast<uint32_t>(arity), arity ? m_ptrs.data() : nullptr, m_result.c_str()};
    }

    HostCallSignature(const HostCallSignature&) = delete;
    HostCallSignature& operator=(const HostCallSignature&) = delete;

    const YkHostFuncSig* get() const noexcept {
        return &m_sig;
    }

private:
    std::vector<std::string> m_params;
    std::array<const char*, arity> m_ptrs{};
    std::string m_result;
    YkHostFuncSig m_sig{};
};

template <typename Traits> YkStatus bindThunkWithTraits(YkSpace* space, const char* name, YkNativeFn thunk) {
    if (thunk == nullptr) {
        return YK_ERR_INVALID_ARG;
    }
    try {
        HostCallSignature<typename Traits::Ret, typename Traits::ArgTuple> sig(space);
        return yk_space_bind_native(space, name, thunk, sig.get());
    } catch (const HostError& e) {
        return e.status();
    }
}

// 析构与 noexcept 释放路径无法上抛：释放失败说明宿主在错误线程、Finalizer 中或空间销毁后释放资源，立即终止而不静默泄漏
[[noreturn]] inline void releaseFailed(YkStatus st, const char* what) noexcept {
    std::fprintf(stderr, "yaniko: %s failed with status %d (release on the owning thread before destroying the space)\n", what, static_cast<int>(st));
    std::fflush(stderr);
    std::terminate();
}

class ScopedTempRoots {
public:
    explicit ScopedTempRoots(YkSpace* space) noexcept : m_space(space) {}

    ScopedTempRoots(const ScopedTempRoots&) = delete;
    ScopedTempRoots& operator=(const ScopedTempRoots&) = delete;

    ~ScopedTempRoots() {
        for (void* obj : m_objs) {
            YkStatus st = yk_root_remove(m_space, obj);
            if (st != YK_OK) {
                releaseFailed(st, "yk_root_remove of a temporary call root");
            }
        }
    }

    void add(void* obj) {
        if (m_space != nullptr && obj != nullptr) {
            m_objs.push_back(obj);
            YkStatus st = yk_root_add(m_space, obj);
            if (st != YK_OK) {
                m_objs.pop_back();
                throw HostError(st, detail::hostErrorMessage(m_space, st));
            }
        }
    }

    template <typename T> void keepBorrowed(const T& value) {
        if constexpr (IsRefWrapper<T>::value || IsArrayRefWrapper<T>::value || IsFnWrapper<T>::value || std::is_same_v<T, NullableNativeHandle> || std::is_same_v<T, void*> || std::is_same_v<T, YkString*> ||
                      std::is_same_v<T, const YkString*> || std::is_same_v<T, YkNativeHandle*> || std::is_same_v<T, const YkNativeHandle*>)
            add(extractRawGcPtr(value));
    }

    template <typename T, size_t N> void keepBorrowed(const std::array<T, N>& values) {
        for (const auto& element : values)
            keepBorrowed(element);
    }

    template <typename T> void keepBorrowed(const ValueNullable<T>& value) {
        if constexpr (!std::is_void_v<T>) {
            if (value.has)
                keepBorrowed(value.value);
        }
    }

private:
    YkSpace* m_space = nullptr;
    std::vector<void*> m_objs;
};

template <typename T> auto normalizeCallArg(const T& a) {
    using RawT = std::remove_reference_t<T>;
    if constexpr (std::is_array_v<RawT> && std::is_same_v<std::remove_cv_t<std::remove_extent_t<RawT>>, char>) {
        return static_cast<const char*>(a);
    } else {
        return a;
    }
}

template <typename T> typename AbiParamTrait<std::remove_cvref_t<T>>::AbiT toHostCallAbi(YkSpace* space, ScopedTempRoots& roots, const T& val) {
    using CleanT = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<CleanT, bool>) {
        return static_cast<uint8_t>(val ? 1u : 0u);
    } else if constexpr (std::is_same_v<CleanT, char32_t>) {
        return static_cast<uint32_t>(val);
    } else if constexpr (std::is_same_v<CleanT, std::string> || std::is_same_v<CleanT, std::string_view>) {
        YkString* s = yk_string_new(space, val.data(), static_cast<uint32_t>(val.size()));
        roots.add(s);
        return s;
    } else if constexpr (std::is_same_v<CleanT, const char*>) {
        YkString* s = yk_string_from_cstr(space, val != nullptr ? val : "");
        roots.add(s);
        return s;
    } else if constexpr (std::is_same_v<CleanT, std::optional<std::string>> || std::is_same_v<CleanT, std::optional<std::string_view>>) {
        if (!val.has_value()) {
            return nullptr;
        }
        YkString* s = yk_string_new(space, val->data(), static_cast<uint32_t>(val->size()));
        roots.add(s);
        return s;
    } else if constexpr (IsRootedWrapper<CleanT>::value) {
        return val.raw();
    } else if constexpr (IsRefWrapper<CleanT>::value || IsArrayRefWrapper<CleanT>::value) {
        return val.ptr;
    } else if constexpr (std::is_same_v<CleanT, NullableNativeHandle>) {
        return val.handle;
    } else if constexpr (IsFnWrapper<CleanT>::value) {
        return val.closure;
    } else {
        (void)space;
        (void)roots;
        return val;
    }
}

template <typename TupleT, size_t... Is> std::vector<uint8_t> packHostCallArgs(YkSpace* space, ScopedTempRoots& roots, const TupleT& tup, std::index_sequence<Is...>) {
    if constexpr (sizeof...(Is) == 0) {
        (void)space;
        (void)roots;
        (void)tup;
        return {};
    } else {
        constexpr size_t lastIdx = sizeof...(Is) - 1u;
        using LastT = std::remove_cvref_t<std::tuple_element_t<lastIdx, TupleT>>;
        using LastAbiT = typename AbiParamTrait<LastT>::AbiT;
        constexpr size_t totalBytes = calcParamOffset<lastIdx, TupleT>() + sizeof(LastAbiT);
        std::vector<uint8_t> buf(totalBytes, 0u);
        auto writeOne = [&]<size_t I>() {
            using CurT = std::remove_cvref_t<std::tuple_element_t<I, TupleT>>;
            using CurAbiT = typename AbiParamTrait<CurT>::AbiT;
            constexpr size_t off = calcParamOffset<I, TupleT>();
            CurAbiT abiVal = toHostCallAbi(space, roots, std::get<I>(tup));
            std::memcpy(buf.data() + off, &abiVal, sizeof(CurAbiT));
        };
        (writeOne.template operator()<Is>(), ...);
        return buf;
    }
}

} // namespace detail

template <auto Fn> constexpr YkNativeFn yk_bind() noexcept {
    return &detail::boundNativeThunk<Fn>;
}

// 自动从 C++ 函数指针 NTTP 提取强签名契约并注册到 YkSpace
template <auto Fn> inline YkStatus bind_native(YkSpace* space, const char* name) {
    using FnPtr = std::decay_t<decltype(Fn)>;
    using Traits = detail::FuncTraits<FnPtr>;
    return detail::bindThunkWithTraits<Traits>(space, name, yk_bind<Fn>());
}

// 支持传入运行期函数指针或无捕获 Lambda：space.bind("host.fn", &fn) / bind_native(space, "host.fn", [](...) { ... })
template <typename F>
    requires(!std::is_same_v<std::decay_t<F>, YkNativeFn>)
inline YkStatus bind_native(YkSpace* space, const char* name, F&& fn) {
    using CleanF = std::decay_t<F>;
    using Traits = detail::FuncTraits<CleanF>;
    if constexpr (std::is_pointer_v<CleanF> && std::is_function_v<std::remove_pointer_t<CleanF>>) {
        if (fn == nullptr) {
            return YK_ERR_INVALID_ARG;
        }
        try {
            detail::HostCallSignature<typename Traits::Ret, typename Traits::ArgTuple> sig(space);
            return yk_space_bind_native_ex(space, name, &detail::runtimeFnPtrThunk<CleanF>, reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(fn)), nullptr, sig.get());
        } catch (const HostError& e) {
            return e.status();
        }
    } else {
        static_assert(std::is_empty_v<CleanF>, "yk_space_bind_native requires a function pointer or captureless lambda; for stateful C++ callables use space.closure<Sig>(...)");
        return detail::bindThunkWithTraits<Traits>(space, name, &detail::statelessCallableNativeThunk<CleanF>);
    }
}

// 允许调用方对原始回调或特定擦除指针显式提供参数/返回类型名
inline YkStatus bind_raw_native(YkSpace* space, const char* name, YkNativeFn fn, std::initializer_list<const char*> paramTypes, const char* returnType) {
    std::vector<const char*> params(paramTypes.begin(), paramTypes.end());
    YkHostFuncSig sig{};
    sig.is_val = 0u;
    sig.param_count = static_cast<uint32_t>(params.size());
    sig.param_types = params.empty() ? nullptr : params.data();
    sig.return_type = returnType;
    return yk_space_bind_native(space, name, fn, &sig);
}

template <auto Fn> inline YkStatus bind_native(YkSpace* space, const char* name, std::initializer_list<const char*> paramTypes, const char* returnType) {
    return bind_raw_native(space, name, yk_bind<Fn>(), paramTypes, returnType);
}

// 空间无关的宿主既有 C/C++ struct 强布局契约描述器（自动登记 HostTypeTrait 动态签名并推导成员偏移）
template <typename StructT> class StructDescriptor {
public:
    explicit StructDescriptor(std::string qualifiedName) : m_name(std::move(qualifiedName)) {}

    template <typename FieldT> StructDescriptor& field(const char* fieldName, FieldT StructT::* member) {
        return field(fieldName, member, detail::computeMemberOffset<StructT>(member));
    }

    template <typename FieldT> StructDescriptor& field(const char* fieldName, FieldT StructT::* /*member*/, size_t byteOffset) {
        using CleanF = std::remove_cvref_t<FieldT>;
        FieldItem item;
        item.name = fieldName;
        item.sigFn = &HostTypeTrait<CleanF>::sig;
        item.offset = static_cast<uint32_t>(byteOffset);
        item.size = static_cast<uint32_t>(sizeof(CleanF));
        item.align = static_cast<uint32_t>(alignof(CleanF));
        m_fields.push_back(std::move(item));
        return *this;
    }

    YkStatus bind_to(YkSpace* space) const {
        detail::SigSpaceScope ykSigScope(space);
        std::vector<std::string> sigs;
        sigs.reserve(m_fields.size());
        try {
            for (const auto& f : m_fields) {
                sigs.push_back(f.sigFn());
            }
        } catch (const HostError& e) {
            return e.status();
        }
        std::vector<YkHostFieldSpec> cFields;
        cFields.reserve(m_fields.size());
        for (size_t i = 0; i < m_fields.size(); ++i) {
            const auto& f = m_fields[i];
            cFields.push_back(YkHostFieldSpec{f.name.c_str(), sigs[i].c_str(), f.offset, f.size, f.align});
        }
        YkHostTypeSpec spec{};
        spec.qualified_name = m_name.c_str();
        spec.kind = YK_HOST_TYPE_STRUCT;
        spec.flags = YK_HOST_BIND_RAW_LAYOUT;
        spec.size = static_cast<uint32_t>(sizeof(StructT));
        spec.align = static_cast<uint32_t>(alignof(StructT));
        spec.field_count = static_cast<uint32_t>(cFields.size());
        spec.fields = cFields.empty() ? nullptr : cFields.data();
        /* 先取得空间级映射上下文，C 层登记成功后映射更新不会再失败，C11 与 C++20 结果一致 */
        detail::SpaceBindContext* ctx = nullptr;
        YkStatus st = detail::spaceBindContext(space, ctx, true);
        if (st != YK_OK)
            return st;
        st = yk_space_bind_type(space, &spec);
        if (st == YK_OK) {
            detail::registerSpaceHostType<StructT>(ctx, m_name);
        }
        return st;
    }

private:
    struct FieldItem {
        std::string name;
        std::string (*sigFn)() = nullptr;
        uint32_t offset = 0;
        uint32_t size = 0;
        uint32_t align = 1;
    };

    std::string m_name;
    std::vector<FieldItem> m_fields;
};

template <typename StructT> inline StructDescriptor<StructT> structure(std::string qualifiedName) {
    return StructDescriptor<StructT>(std::move(qualifiedName));
}

// 兼容既有代码的带空间 C++ struct 契约构造器
template <typename StructT> class StructBinder {
public:
    StructBinder(YkSpace* space, std::string qualifiedName) : m_space(space), m_desc(std::move(qualifiedName)) {}

    template <typename FieldT> StructBinder& field(const char* fieldName, FieldT StructT::* member) {
        m_desc.field(fieldName, member);
        return *this;
    }

    template <typename FieldT> StructBinder& field(const char* fieldName, FieldT StructT::* member, size_t byteOffset) {
        m_desc.field(fieldName, member, byteOffset);
        return *this;
    }

    YkStatus bind() const {
        return m_desc.bind_to(m_space);
    }

    YkStatus bind_to(YkSpace* space) const {
        return m_desc.bind_to(space);
    }

private:
    YkSpace* m_space = nullptr;
    StructDescriptor<StructT> m_desc;
};

// 编译期声明式 struct 成员映射：yk::Struct<"ui.Vec2", Vector2, yk::Member<"x", &Vector2::x>, ...>
template <FixedString Name, auto MemberPtr> struct Member {
    static constexpr FixedString field_name = Name;
    static constexpr auto member_ptr = MemberPtr;
};

namespace detail {

template <typename MemberPtrT> struct MemberPtrTraits;

template <typename StructT, typename FieldT> struct MemberPtrTraits<FieldT StructT::*> {
    using StructType = StructT;
    using FieldType = std::remove_cvref_t<FieldT>;
};

} // namespace detail

template <FixedString QualifiedName, typename StructT, typename... Members> struct Struct {
    static constexpr const char* yk_type_name = QualifiedName.data;
    using CppType = StructT;
    static YkStatus bind_to(YkSpace* space) {
        StructDescriptor<StructT> desc(std::string(QualifiedName.view()));
        (desc.field(Members::field_name.c_str(), Members::member_ptr), ...);
        return desc.bind_to(space);
    }
};

// 空间无关的 C++ enum（含无载荷枚举与带载荷标签联合结构体）契约描述器
struct EnumPayloadField {
    std::string name;
    std::string (*sigFn)() = nullptr;
    uint32_t offset = 0;
    uint32_t size = 0;
    uint32_t align = 1;

    template <typename FieldT> static EnumPayloadField make(const char* fieldName, size_t byteOffset) {
        using CleanF = std::remove_cvref_t<FieldT>;
        return EnumPayloadField{fieldName, &HostTypeTrait<CleanF>::sig, static_cast<uint32_t>(byteOffset), static_cast<uint32_t>(sizeof(CleanF)), static_cast<uint32_t>(alignof(CleanF))};
    }
};

template <typename EnumT> class EnumDescriptor {
public:
    explicit EnumDescriptor(std::string qualifiedName) : m_name(std::move(qualifiedName)) {}

    template <typename OrdT = EnumT> EnumDescriptor& variant(const char* variantName, OrdT enumVal) {
        VariantItem v;
        v.name = variantName;
        v.ordinal = static_cast<uint32_t>(enumVal);
        m_variants.push_back(std::move(v));
        return *this;
    }

    EnumDescriptor& payload_variant(const char* variantName, uint32_t ordinal, std::initializer_list<EnumPayloadField> fields) {
        VariantItem v;
        v.name = variantName;
        v.ordinal = ordinal;
        v.fields.assign(fields.begin(), fields.end());
        m_variants.push_back(std::move(v));
        return *this;
    }

    YkStatus bind_to(YkSpace* space) const {
        detail::SigSpaceScope ykSigScope(space);
        std::vector<std::vector<std::string>> fieldSigs(m_variants.size());
        try {
            for (size_t vi = 0; vi < m_variants.size(); ++vi) {
                for (const auto& f : m_variants[vi].fields) {
                    fieldSigs[vi].push_back(f.sigFn());
                }
            }
        } catch (const HostError& e) {
            return e.status();
        }
        std::vector<std::vector<YkHostFieldSpec>> fieldStorage(m_variants.size());
        std::vector<YkHostEnumVariantSpec> cVars;
        cVars.reserve(m_variants.size());
        for (size_t vi = 0; vi < m_variants.size(); ++vi) {
            const auto& v = m_variants[vi];
            fieldStorage[vi].reserve(v.fields.size());
            for (size_t fi = 0; fi < v.fields.size(); ++fi) {
                const auto& f = v.fields[fi];
                fieldStorage[vi].push_back(YkHostFieldSpec{f.name.c_str(), fieldSigs[vi][fi].c_str(), f.offset, f.size, f.align});
            }
            cVars.push_back(YkHostEnumVariantSpec{v.name.c_str(), v.ordinal, static_cast<uint32_t>(fieldStorage[vi].size()), fieldStorage[vi].empty() ? nullptr : fieldStorage[vi].data()});
        }
        YkHostTypeSpec spec{};
        spec.qualified_name = m_name.c_str();
        spec.kind = YK_HOST_TYPE_ENUM;
        spec.flags = YK_HOST_BIND_RAW_LAYOUT;
        spec.size = static_cast<uint32_t>(sizeof(EnumT));
        spec.align = static_cast<uint32_t>(alignof(EnumT));
        spec.variant_count = static_cast<uint32_t>(cVars.size());
        spec.variants = cVars.empty() ? nullptr : cVars.data();
        /* 先取得空间级映射上下文，C 层登记成功后映射更新不会再失败，C11 与 C++20 结果一致 */
        detail::SpaceBindContext* ctx = nullptr;
        YkStatus st = detail::spaceBindContext(space, ctx, true);
        if (st != YK_OK)
            return st;
        st = yk_space_bind_type(space, &spec);
        if (st == YK_OK) {
            detail::registerSpaceHostType<EnumT>(ctx, m_name);
        }
        return st;
    }

private:
    struct VariantItem {
        std::string name;
        uint32_t ordinal = 0;
        std::vector<EnumPayloadField> fields;
    };

    std::string m_name;
    std::vector<VariantItem> m_variants;
};

template <typename EnumT> inline EnumDescriptor<EnumT> enumeration(std::string qualifiedName) {
    return EnumDescriptor<EnumT>(std::move(qualifiedName));
}

// 兼容既有代码的带空间 C++ enum 契约构造器
template <typename EnumT> class EnumBinder {
public:
    EnumBinder(YkSpace* space, std::string qualifiedName) : m_space(space), m_desc(std::move(qualifiedName)) {}

    EnumBinder& variant(const char* variantName, EnumT enumVal) {
        m_desc.variant(variantName, enumVal);
        return *this;
    }

    EnumBinder& payload_variant(const char* variantName, uint32_t ordinal, std::initializer_list<EnumPayloadField> fields) {
        m_desc.payload_variant(variantName, ordinal, fields);
        return *this;
    }

    YkStatus bind() const {
        return m_desc.bind_to(m_space);
    }

    YkStatus bind_to(YkSpace* space) const {
        return m_desc.bind_to(space);
    }

private:
    YkSpace* m_space = nullptr;
    EnumDescriptor<EnumT> m_desc;
};

template <FixedString Name, auto EnumVal> struct EnumValue {
    static constexpr FixedString variant_name = Name;
    static constexpr auto value = EnumVal;
};

template <FixedString QualifiedName, typename EnumT, typename... Values> struct Enum {
    static constexpr const char* yk_type_name = QualifiedName.data;
    using CppType = EnumT;
    static YkStatus bind_to(YkSpace* space) {
        EnumDescriptor<EnumT> desc(std::string(QualifiedName.view()));
        (desc.variant(Values::variant_name.c_str(), Values::value), ...);
        return desc.bind_to(space);
    }
};

// 空间无关的运行期 class 契约描述器
class ClassDescriptor {
public:
    explicit ClassDescriptor(std::string qualifiedName) : m_name(std::move(qualifiedName)) {}

    template <typename... Args> ClassDescriptor& ctor() {
        m_ctors.push_back(std::vector<SigFn>{&HostTypeTrait<std::remove_cvref_t<Args>>::sig...});
        return *this;
    }

    template <typename PropT> ClassDescriptor& prop_ro(const char* propName) {
        m_props.push_back(PropItem{propName, &HostTypeTrait<std::remove_cvref_t<PropT>>::sig, false});
        return *this;
    }

    template <typename PropT> ClassDescriptor& prop_rw(const char* propName) {
        m_props.push_back(PropItem{propName, &HostTypeTrait<std::remove_cvref_t<PropT>>::sig, true});
        return *this;
    }

    template <typename RetT, typename... Args> ClassDescriptor& method(const char* methodName) {
        MethodItem m;
        m.name = methodName;
        m.paramSigs = {&HostTypeTrait<std::remove_cvref_t<Args>>::sig...};
        m.retSig = &HostTypeTrait<std::remove_cvref_t<RetT>>::sig;
        m_methods.push_back(std::move(m));
        return *this;
    }

    // 成员签名在登记到具体空间时才按该空间的类型映射解析
    YkStatus bind_to(YkSpace* space) const {
        detail::SigSpaceScope ykSigScope(space);
        std::vector<std::vector<std::string>> ctorSigs(m_ctors.size());
        std::vector<std::string> propSigs;
        std::vector<std::vector<std::string>> methodSigs(m_methods.size());
        std::vector<std::string> methodRets;
        try {
            for (size_t ci = 0; ci < m_ctors.size(); ++ci) {
                for (SigFn f : m_ctors[ci]) {
                    ctorSigs[ci].push_back(f());
                }
            }
            for (const auto& p : m_props) {
                propSigs.push_back(p.sigFn());
            }
            for (size_t mi = 0; mi < m_methods.size(); ++mi) {
                for (SigFn f : m_methods[mi].paramSigs) {
                    methodSigs[mi].push_back(f());
                }
                methodRets.push_back(m_methods[mi].retSig());
            }
        } catch (const HostError& e) {
            return e.status();
        }
        std::vector<std::vector<const char*>> ctorParamPtrs(m_ctors.size());
        std::vector<YkHostCtorSpec> cCtors;
        cCtors.reserve(m_ctors.size());
        for (size_t ci = 0; ci < m_ctors.size(); ++ci) {
            for (const auto& ps : ctorSigs[ci]) {
                ctorParamPtrs[ci].push_back(ps.c_str());
            }
            cCtors.push_back(YkHostCtorSpec{static_cast<uint32_t>(ctorParamPtrs[ci].size()), ctorParamPtrs[ci].empty() ? nullptr : ctorParamPtrs[ci].data()});
        }
        std::vector<YkHostPropSpec> cProps;
        cProps.reserve(m_props.size());
        for (size_t pi = 0; pi < m_props.size(); ++pi) {
            cProps.push_back(YkHostPropSpec{m_props[pi].name.c_str(), propSigs[pi].c_str(), static_cast<uint8_t>(m_props[pi].writable ? 1u : 0u)});
        }
        std::vector<std::vector<const char*>> methodParamPtrs(m_methods.size());
        std::vector<YkHostMethodSpec> cMethods;
        cMethods.reserve(m_methods.size());
        for (size_t mi = 0; mi < m_methods.size(); ++mi) {
            for (const auto& ps : methodSigs[mi]) {
                methodParamPtrs[mi].push_back(ps.c_str());
            }
            cMethods.push_back(YkHostMethodSpec{m_methods[mi].name.c_str(), static_cast<uint32_t>(methodParamPtrs[mi].size()), methodParamPtrs[mi].empty() ? nullptr : methodParamPtrs[mi].data(), methodRets[mi].c_str()});
        }
        YkHostTypeSpec spec{};
        spec.qualified_name = m_name.c_str();
        spec.kind = YK_HOST_TYPE_CLASS;
        spec.flags = YK_HOST_BIND_CONTRACT_ONLY;
        spec.size = static_cast<uint32_t>(sizeof(void*));
        spec.align = static_cast<uint32_t>(alignof(void*));
        spec.ctor_count = static_cast<uint32_t>(cCtors.size());
        spec.ctors = cCtors.empty() ? nullptr : cCtors.data();
        spec.prop_count = static_cast<uint32_t>(cProps.size());
        spec.props = cProps.empty() ? nullptr : cProps.data();
        spec.method_count = static_cast<uint32_t>(cMethods.size());
        spec.methods = cMethods.empty() ? nullptr : cMethods.data();
        return yk_space_bind_type(space, &spec);
    }

private:
    using SigFn = std::string (*)();

    struct PropItem {
        std::string name;
        SigFn sigFn = nullptr;
        bool writable = false;
    };

    struct MethodItem {
        std::string name;
        std::vector<SigFn> paramSigs;
        SigFn retSig = nullptr;
    };

    std::string m_name;
    std::vector<std::vector<SigFn>> m_ctors;
    std::vector<PropItem> m_props;
    std::vector<MethodItem> m_methods;
};

inline ClassDescriptor class_contract(std::string qualifiedName) {
    return ClassDescriptor(std::move(qualifiedName));
}

// 兼容既有代码的带空间 C++ class 契约构造器
class ClassBinder {
public:
    ClassBinder(YkSpace* space, std::string qualifiedName) : m_space(space), m_desc(std::move(qualifiedName)) {}

    template <typename... Args> ClassBinder& ctor() {
        m_desc.ctor<Args...>();
        return *this;
    }

    template <typename PropT> ClassBinder& prop_ro(const char* propName) {
        m_desc.prop_ro<PropT>(propName);
        return *this;
    }

    template <typename PropT> ClassBinder& prop_rw(const char* propName) {
        m_desc.prop_rw<PropT>(propName);
        return *this;
    }

    template <typename RetT, typename... Args> ClassBinder& method(const char* methodName) {
        m_desc.method<RetT, Args...>(methodName);
        return *this;
    }

    YkStatus bind() const {
        return m_desc.bind_to(m_space);
    }

    YkStatus bind_to(YkSpace* space) const {
        return m_desc.bind_to(space);
    }

private:
    YkSpace* m_space = nullptr;
    ClassDescriptor m_desc;
};

// C++20 @Native val 延迟构造实参包装（自包含持有字节拷贝或 UTF-8 字符串，传递安全）
class HostArg {
public:
    template <typename T> static HostArg val(const T& v) {
        using CleanT = std::remove_cvref_t<T>;
        HostArg out;
        out.m_kind = YK_ARG_VALUE;
        out.m_sigFn = &HostTypeTrait<CleanT>::sig;
        if constexpr (std::is_same_v<CleanT, bool>) {
            uint8_t b = v ? 1u : 0u;
            out.m_bytes.assign(&b, &b + 1u);
        } else if constexpr (std::is_same_v<CleanT, char32_t>) {
            uint32_t cp = static_cast<uint32_t>(v);
            const auto* p = reinterpret_cast<const uint8_t*>(&cp);
            out.m_bytes.assign(p, p + sizeof(cp));
        } else {
            static_assert(std::is_trivially_copyable_v<CleanT>, "HostArg::val requires trivially copyable value type");
            const auto* p = reinterpret_cast<const uint8_t*>(&v);
            out.m_bytes.assign(p, p + sizeof(CleanT));
        }
        return out;
    }

    static HostArg raw_val(std::string typeSig, const void* ptr, size_t size) {
        HostArg out;
        out.m_kind = YK_ARG_VALUE;
        out.m_typeSig = std::move(typeSig);
        if (ptr != nullptr && size > 0u) {
            const auto* p = static_cast<const uint8_t*>(ptr);
            out.m_bytes.assign(p, p + size);
        }
        return out;
    }

    static HostArg str(std::string_view sv, std::string typeSig = YK_SIG_STRING) {
        HostArg out;
        out.m_kind = YK_ARG_UTF8_STR;
        out.m_typeSig = std::move(typeSig);
        out.m_str.assign(sv.data(), sv.size());
        return out;
    }

    static HostArg ref(std::string typeSig, void* obj) {
        HostArg out;
        out.m_kind = YK_ARG_REF;
        out.m_typeSig = std::move(typeSig);
        out.m_ref = obj;
        return out;
    }

    template <typename Tag, bool Nullable> static HostArg ref(Ref<Tag, Nullable> r) {
        return ref(HostTypeTrait<Ref<Tag, Nullable>>::sig(), r.ptr);
    }

    // 值实参的类型签名在交给具体空间时才按该空间的类型映射解析
    void resolveSig() const {
        if (m_typeSig.empty() && m_sigFn != nullptr) {
            m_typeSig = m_sigFn();
        }
    }

    YkHostArg toCApi() const noexcept {
        if (m_kind == YK_ARG_UTF8_STR) {
            return YkHostArg{YK_ARG_UTF8_STR, m_typeSig.c_str(), m_str.data(), m_str.size()};
        }
        if (m_kind == YK_ARG_REF) {
            return YkHostArg{YK_ARG_REF, m_typeSig.c_str(), m_ref, sizeof(void*)};
        }
        return YkHostArg{YK_ARG_VALUE, m_typeSig.c_str(), m_bytes.empty() ? nullptr : m_bytes.data(), m_bytes.size()};
    }

private:
    YkHostArgKind m_kind = YK_ARG_VALUE;
    mutable std::string m_typeSig;
    std::string (*m_sigFn)() = nullptr;
    std::vector<uint8_t> m_bytes;
    std::string m_str;
    void* m_ref = nullptr;
};

namespace detail {

template <typename ArgRange> YkStatus hostArgsToCApi(YkSpace* space, const ArgRange& args, std::vector<YkHostArg>& out) {
    detail::SigSpaceScope ykSigScope(space);
    try {
        for (const auto& a : args) {
            a.resolveSig();
            out.push_back(a.toCApi());
        }
    } catch (const HostError& e) {
        return e.status();
    }
    return YK_OK;
}

template <typename T> HostArg autoMakeHostArg(const T& arg) {
    using CleanT = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<CleanT, HostArg>) {
        return arg;
    } else if constexpr (std::is_same_v<CleanT, std::string> || std::is_same_v<CleanT, std::string_view>) {
        return HostArg::str(arg);
    } else if constexpr (std::is_same_v<CleanT, const char*> || std::is_same_v<CleanT, char*>) {
        return HostArg::str(arg != nullptr ? std::string_view(arg) : std::string_view{});
    } else if constexpr (std::is_array_v<T> && std::is_same_v<std::remove_cv_t<std::remove_extent_t<T>>, char>) {
        return HostArg::str(std::string_view(arg));
    } else if constexpr (IsRootedWrapper<CleanT>::value) {
        return HostArg::ref(HostTypeTrait<CleanT>::sig(), arg.raw());
    } else if constexpr (requires { arg.ptr; }) {
        return HostArg::ref(HostTypeTrait<CleanT>::sig(), arg.ptr);
    } else if constexpr (requires { arg.handle; }) {
        return HostArg::ref(HostTypeTrait<CleanT>::sig(), arg.handle);
    } else if constexpr (requires { arg.closure; }) {
        return HostArg::ref(HostTypeTrait<CleanT>::sig(), arg.closure);
    } else {
        return HostArg::val(arg);
    }
}

template <typename SpecT> void appendClassSpecToDescriptor(ClassDescriptor& desc) {
    if constexpr (IsCtorSpec<SpecT>::value) {
        [&]<typename... CArgs>(std::tuple<CArgs...>*) { desc.ctor<CArgs...>(); }(static_cast<typename SpecT::ArgTuple*>(nullptr));
    } else if constexpr (requires { SpecT::prop_name; }) {
        if constexpr (SpecT::is_writable) {
            desc.prop_rw<typename SpecT::ValueType>(SpecT::prop_name.c_str());
        } else {
            desc.prop_ro<typename SpecT::ValueType>(SpecT::prop_name.c_str());
        }
    } else if constexpr (requires { SpecT::method_name; }) {
        [&]<typename... MArgs>(std::tuple<MArgs...>*) { desc.method<typename SpecT::ReturnType, MArgs...>(SpecT::method_name.c_str()); }(static_cast<typename SpecT::ArgTuple*>(nullptr));
    }
}

} // namespace detail

// 同模块 @Native val 强类型延迟构造计划（由 WindowInfo::construct(...) 产出，供 space.provide(...) 消费）
template <typename ClassContractT> class ConstructPlan {
public:
    explicit ConstructPlan(std::vector<HostArg> args) : m_args(std::move(args)) {}

    static constexpr const char* qualified_name() noexcept {
        return ClassContractT::yk_type_name;
    }

    const std::vector<HostArg>& args() const noexcept {
        return m_args;
    }

    YkStatus provide_to(YkSpace* space, const char* nativeValName) const {
        std::vector<YkHostArg> cArgs;
        cArgs.reserve(m_args.size());
        if (YkStatus st = detail::hostArgsToCApi(space, m_args, cArgs); st != YK_OK) {
            return st;
        }
        return yk_space_provide_construct(space, nativeValName, ClassContractT::yk_type_name, static_cast<uint32_t>(cArgs.size()), cArgs.empty() ? nullptr : cArgs.data());
    }

private:
    std::vector<HostArg> m_args;
};

namespace detail {

template <typename T> struct IsConstructPlan : std::false_type {};
template <typename C> struct IsConstructPlan<ConstructPlan<C>> : std::true_type {};

} // namespace detail

// 编译期声明式 public class 契约：yk::Class<"ui.WindowInfo", yk::Constructor<...>, yk::Property<...>, yk::Method<...>>
template <FixedString QualifiedName, typename... Specs> struct Class {
    static constexpr const char* yk_type_name = QualifiedName.data;
    static constexpr bool yk_is_class_contract = true;
    using RefType = ::yk::Ref<Class, false>;
    using NullableRefType = ::yk::Ref<Class, true>;

    template <FixedString PropName> using PropLookup = detail::LookupClassProperty<PropName, Specs...>;
    template <FixedString MethodName, size_t Arity> using MethodLookup = detail::LookupClassMethod<MethodName, Arity, Specs...>;

    static constexpr bool has_any_ctor_spec = (detail::IsCtorSpec<Specs>::value || ...);

    template <size_t Arity> static constexpr bool matches_declared_ctor_arity() noexcept {
        if constexpr (!has_any_ctor_spec) {
            return true;
        } else {
            return ((detail::IsCtorSpec<Specs>::value && ([]<typename S>() constexpr {
                         if constexpr (detail::IsCtorSpec<S>::value) {
                             return S::arity == Arity;
                         } else {
                             return false;
                         }
                     }.template operator()<Specs>())) ||
                    ...);
        }
    }

    template <typename... Args> static ConstructPlan<Class> construct(const Args&... args) {
        static_assert(matches_declared_ctor_arity<sizeof...(Args)>(), "argument count does not match any yk::Constructor declared on yk::Class");
        return ConstructPlan<Class>(std::vector<HostArg>{detail::autoMakeHostArg(args)...});
    }

    static YkStatus bind_to(YkSpace* space) {
        ClassDescriptor desc(std::string(QualifiedName.view()));
        (detail::appendClassSpecToDescriptor<Specs>(desc), ...);
        return desc.bind_to(space);
    }
};

// C++20 @Native val 直接值/引用提供与延迟构造计划辅助函数
inline YkStatus provide_ref(YkSpace* space, const char* name, const char* typeSig, void* obj) {
    return yk_space_provide_ref(space, name, typeSig, obj);
}

template <typename Tag, bool Nullable> inline YkStatus provide_ref(YkSpace* space, const char* name, Ref<Tag, Nullable> r) {
    detail::SigSpaceScope ykSigScope(space);
    std::string sig = HostTypeTrait<Ref<Tag, Nullable>>::sig();
    return yk_space_provide_ref(space, name, sig.c_str(), r.ptr);
}

template <typename T> inline YkStatus provide_val(YkSpace* space, const char* name, const T& val) {
    detail::SigSpaceScope ykSigScope(space);
    using CleanT = std::remove_cvref_t<T>;
    if constexpr (detail::IsConstructPlan<CleanT>::value) {
        return val.provide_to(space, name);
    } else if constexpr (std::is_same_v<CleanT, std::string> || std::is_same_v<CleanT, std::string_view>) {
        YkString* s = yk_string_new(space, val.data(), static_cast<uint32_t>(val.size()));
        return yk_space_provide_ref(space, name, YK_SIG_STRING, s);
    } else if constexpr (std::is_same_v<CleanT, const char*> || (std::is_array_v<T> && std::is_same_v<std::remove_cv_t<std::remove_extent_t<T>>, char>)) {
        YkString* s = yk_string_from_cstr(space, val);
        return yk_space_provide_ref(space, name, YK_SIG_STRING, s);
    } else if constexpr (detail::IsRootedWrapper<CleanT>::value) {
        std::string sig = HostTypeTrait<CleanT>::sig();
        return yk_space_provide_ref(space, name, sig.c_str(), val.raw());
    } else if constexpr (requires { val.ptr; }) {
        std::string sig = HostTypeTrait<CleanT>::sig();
        return yk_space_provide_ref(space, name, sig.c_str(), val.ptr);
    } else if constexpr (requires { val.handle; }) {
        std::string sig = HostTypeTrait<CleanT>::sig();
        return yk_space_provide_ref(space, name, sig.c_str(), val.handle);
    } else if constexpr (requires { val.closure; }) {
        std::string sig = HostTypeTrait<CleanT>::sig();
        return yk_space_provide_ref(space, name, sig.c_str(), val.closure);
    } else if constexpr (std::is_same_v<CleanT, bool>) {
        uint8_t b = val ? 1u : 0u;
        return yk_space_provide_val(space, name, YK_SIG_BOOL, &b, sizeof(b));
    } else if constexpr (std::is_same_v<CleanT, char32_t>) {
        uint32_t cp = static_cast<uint32_t>(val);
        return yk_space_provide_val(space, name, YK_SIG_CHAR, &cp, sizeof(cp));
    } else {
        std::string sig = HostTypeTrait<CleanT>::sig();
        return yk_space_provide_val(space, name, sig.c_str(), &val, sizeof(CleanT));
    }
}

inline YkStatus provide_construct(YkSpace* space, const char* name, const char* qualifiedTypeName, std::initializer_list<HostArg> args) {
    std::vector<YkHostArg> cArgs;
    cArgs.reserve(args.size());
    if (YkStatus st = detail::hostArgsToCApi(space, args, cArgs); st != YK_OK) {
        return st;
    }
    return yk_space_provide_construct(space, name, qualifiedTypeName, static_cast<uint32_t>(cArgs.size()), cArgs.empty() ? nullptr : cArgs.data());
}

template <typename... Args> inline YkStatus provide_construct_args(YkSpace* space, const char* name, const char* qualifiedTypeName, const Args&... args) {
    detail::SigSpaceScope ykSigScope(space);
    std::vector<HostArg> held = {detail::autoMakeHostArg(args)...};
    std::vector<YkHostArg> cArgs;
    cArgs.reserve(held.size());
    if (YkStatus st = detail::hostArgsToCApi(space, held, cArgs); st != YK_OK) {
        return st;
    }
    return yk_space_provide_construct(space, name, qualifiedTypeName, static_cast<uint32_t>(cArgs.size()), cArgs.empty() ? nullptr : cArgs.data());
}

// C++20 合法宿主构造、公开属性读写与公开方法调用辅助函数
template <typename... Args> inline YkStatus construct_into(YkSpace* space, const char* qualifiedTypeName, void* outResultBuf, const Args&... args) {
    try {
        detail::SigSpaceScope ykSigScope(space);
        auto tup = std::make_tuple(detail::normalizeCallArg(args)...);
        using TupleT = decltype(tup);
        constexpr size_t arity = sizeof...(Args);
        std::vector<std::string> paramStrs = detail::buildTupleParamSigs<TupleT>(std::make_index_sequence<arity>{});
        std::vector<const char*> paramPtrs;
        paramPtrs.reserve(paramStrs.size());
        for (const auto& s : paramStrs) {
            paramPtrs.push_back(s.c_str());
        }
        detail::ScopedTempRoots roots(space);
        std::vector<uint8_t> packed = detail::packHostCallArgs(space, roots, tup, std::make_index_sequence<arity>{});
        return yk_space_construct(space, qualifiedTypeName, static_cast<uint32_t>(arity), paramPtrs.empty() ? nullptr : paramPtrs.data(), packed.empty() ? nullptr : packed.data(), outResultBuf);
    } catch (const HostError& e) {
        return e.status();
    }
}

template <typename ResultT, typename... Args> inline YkStatus construct(YkSpace* space, const char* qualifiedTypeName, ResultT& outResult, const Args&... args) {
    using CleanR = std::remove_cvref_t<ResultT>;
    using AbiR = typename detail::AbiParamTrait<CleanR>::AbiT;
    AbiR raw{};
    YkStatus st = construct_into(space, qualifiedTypeName, &raw, args...);
    if (st == YK_OK) {
        outResult = detail::AbiParamTrait<CleanR>::fromAbi(raw, space);
    }
    return st;
}

template <typename PropT> inline YkStatus get_prop(YkSpace* space, const char* qualifiedTypeName, const void* instanceOrValue, const char* propName, PropT& outVal) {
    try {
        detail::SigSpaceScope ykSigScope(space);
        using CleanP = std::remove_cvref_t<PropT>;
        using AbiP = typename detail::AbiParamTrait<CleanP>::AbiT;
        std::string sig = HostTypeTrait<CleanP>::sig();
        AbiP raw{};
        YkStatus st = yk_space_get_prop(space, qualifiedTypeName, instanceOrValue, propName, sig.c_str(), &raw);
        if (st == YK_OK) {
            outVal = detail::AbiParamTrait<CleanP>::fromAbi(raw, space);
        }
        return st;
    } catch (const HostError& e) {
        return e.status();
    }
}

template <typename PropT> inline YkStatus set_prop(YkSpace* space, const char* qualifiedTypeName, void* instanceOrValue, const char* propName, const PropT& inVal) {
    try {
        detail::SigSpaceScope ykSigScope(space);
        auto normVal = detail::normalizeCallArg(inVal);
        using EffP = std::remove_cvref_t<decltype(normVal)>;
        using AbiP = typename detail::AbiParamTrait<EffP>::AbiT;
        std::string sig = HostTypeTrait<EffP>::sig();
        detail::ScopedTempRoots roots(space);
        AbiP abiVal = detail::toHostCallAbi(space, roots, normVal);
        return yk_space_set_prop(space, qualifiedTypeName, instanceOrValue, propName, sig.c_str(), &abiVal);
    } catch (const HostError& e) {
        return e.status();
    }
}

template <typename RetT, typename... Args> inline YkStatus call_method(YkSpace* space, const char* qualifiedTypeName, void* instanceOrValue, const char* methodName, RetT* outRet, const Args&... args) {
    try {
        detail::SigSpaceScope ykSigScope(space);
        auto tup = std::make_tuple(detail::normalizeCallArg(args)...);
        using TupleT = decltype(tup);
        constexpr size_t arity = sizeof...(Args);
        std::vector<std::string> paramStrs = detail::buildTupleParamSigs<TupleT>(std::make_index_sequence<arity>{});
        std::vector<const char*> paramPtrs;
        paramPtrs.reserve(paramStrs.size());
        for (const auto& s : paramStrs) {
            paramPtrs.push_back(s.c_str());
        }
        std::string retSig = HostTypeTrait<std::remove_cvref_t<RetT>>::sig();
        detail::ScopedTempRoots roots(space);
        std::vector<uint8_t> packed = detail::packHostCallArgs(space, roots, tup, std::make_index_sequence<arity>{});
        if constexpr (std::is_void_v<RetT>) {
            (void)outRet;
            return yk_space_call_method(space, qualifiedTypeName, instanceOrValue, methodName, static_cast<uint32_t>(arity), paramPtrs.empty() ? nullptr : paramPtrs.data(), retSig.c_str(), packed.empty() ? nullptr : packed.data(), nullptr);
        } else {
            using CleanR = std::remove_cvref_t<RetT>;
            using AbiR = typename detail::AbiParamTrait<CleanR>::AbiT;
            AbiR raw{};
            YkStatus st =
                yk_space_call_method(space, qualifiedTypeName, instanceOrValue, methodName, static_cast<uint32_t>(arity), paramPtrs.empty() ? nullptr : paramPtrs.data(), retSig.c_str(), packed.empty() ? nullptr : packed.data(), &raw);
            if (st == YK_OK && outRet != nullptr) {
                *outRet = detail::AbiParamTrait<CleanR>::fromAbi(raw, space);
            }
            return st;
        }
    } catch (const HostError& e) {
        return e.status();
    }
}

template <typename... Args> inline YkStatus call_method_void(YkSpace* space, const char* qualifiedTypeName, void* instanceOrValue, const char* methodName, const Args&... args) {
    return call_method<void>(space, qualifiedTypeName, instanceOrValue, methodName, nullptr, args...);
}

namespace detail {

inline void expectOk(YkSpace* space, YkStatus status) {
    if (status != YK_OK)
        throw HostError(status, hostErrorMessage(space, status));
}

template <typename Operation> YkStatus hostStatus(Operation&& op) {
    try {
        return op();
    } catch (const HostError& e) {
        return e.status();
    } catch (const std::bad_alloc&) {
        return YK_ERR_OOM;
    }
}

// 结果先按脚本 ABI 接收，仅在成功后更新调用方的值或显式根
template <typename R, typename Read> YkStatus readHostResult(YkSpace* space, R* out, Read&& read) {
    if constexpr (std::is_void_v<R>) {
        return read(nullptr, 0u);
    } else {
        using Abi = AbiParamTrait<std::remove_cvref_t<R>>;
        typename Abi::AbiT raw{};
        YkStatus st = read(&raw, sizeof(raw));
        if (st == YK_OK && out)
            *out = Abi::fromAbi(raw, space);
        return st;
    }
}

// 签名只在需要按名字或闭包调用时构造，显式句柄只需打包实参
template <typename T> inline constexpr bool allocatesCallString = std::is_same_v<typename AbiParamTrait<T>::AbiT, const YkString*> && !std::is_same_v<T, const YkString*>;

// 动态绑定的 struct / enum 已核验为纯值，静态签名还可表示单个引用或含引用的复合值
template <typename T>
inline constexpr bool needsCallValueRoot = std::is_class_v<T> && std::is_same_v<typename AbiParamTrait<T>::AbiT, T> && !std::is_same_v<T, NInt> && !std::is_same_v<T, NUInt> && !requires { typename HostTypeTrait<T>::SpaceBound; };
template <> inline constexpr bool needsCallValueRoot<void> = false;
template <typename T> inline constexpr bool needsCallValueRoot<ValueNullable<T>> = needsCallValueRoot<T>;
template <typename T, size_t N> inline constexpr bool needsCallValueRoot<std::array<T, N>> = needsCallValueRoot<T>;

template <typename T> auto keepCallArg(YkSpace* space, ScopedTempRoots& roots, const T& value) {
    if constexpr (needsCallValueRoot<T>) {
        SigSpaceScope scope(space);
        auto sig = HostTypeTrait<T>::sig();
        ValueRoot<T> root;
        expectOk(space, yk_call_arg_root_create(space, sig.c_str(), &value, sizeof(value), &root.m_root));
        return root;
    } else {
        roots.keepBorrowed(value);
        return std::tuple<>();
    }
}

template <typename Invoke, typename... Args> YkStatus withCallArgs(YkSpace* space, YkClosure* closure, Invoke&& invoke, const Args&... args) {
    if (!space)
        return YK_ERR_INVALID_ARG;
    auto tup = std::make_tuple(normalizeCallArg(args)...);
    ScopedTempRoots roots(space);
    auto invokePacked = [&] {
        auto packed = packHostCallArgs(space, roots, tup, std::index_sequence_for<Args...>{});
        return invoke.template operator()<decltype(tup)>(packed.empty() ? nullptr : packed.data(), packed.size());
    };
    // 打包字符串可能触发收集，须先保活所有尚未交给运行时的借用引用
    if constexpr ((allocatesCallString<decltype(normalizeCallArg(args))> || ...)) {
        roots.add(closure);
        return std::apply(
            [&](const auto&... values) {
                [[maybe_unused]] auto valueRoots = std::tuple{keepCallArg(space, roots, values)...};
                return invokePacked();
            },
            tup);
    } else {
        return invokePacked();
    }
}

// 空间拥有的句柄仅在成功释放后失效，错误线程上显式调用 release() 后仍可交回原线程
template <typename Handle, YkStatus (*Release)(YkSpace*, Handle*)> class HandleOwner {
protected:
    constexpr HandleOwner() noexcept = default;
    constexpr HandleOwner(YkSpace* space, Handle* handle) noexcept : m_space(space), m_handle(handle) {}

    HandleOwner(const HandleOwner&) = delete;
    HandleOwner& operator=(const HandleOwner&) = delete;

    HandleOwner(HandleOwner&& other) noexcept : m_space(std::exchange(other.m_space, nullptr)), m_handle(std::exchange(other.m_handle, nullptr)) {}

    HandleOwner& operator=(HandleOwner&& other) noexcept {
        if (this != &other) {
            reset();
            m_space = std::exchange(other.m_space, nullptr);
            m_handle = std::exchange(other.m_handle, nullptr);
        }
        return *this;
    }

    ~HandleOwner() {
        reset();
    }

    YkSpace* m_space = nullptr;
    Handle* m_handle = nullptr;

public:
    YkStatus release() noexcept {
        if (valid()) {
            YkStatus st = Release(m_space, m_handle);
            if (st != YK_OK)
                return st;
        }
        detach();
        return YK_OK;
    }

    void reset() noexcept {
        YkStatus st = release();
        if (st != YK_OK)
            releaseFailed(st, std::is_same_v<Handle, YkTask> ? "yk_task_release" : "yk_func_handle_release");
    }

    Handle* detach() noexcept {
        m_space = nullptr;
        return std::exchange(m_handle, nullptr);
    }

    constexpr Handle* raw() const noexcept {
        return m_handle;
    }

    constexpr YkSpace* space() const noexcept {
        return m_space;
    }

    constexpr bool valid() const noexcept {
        return m_space != nullptr && m_handle != nullptr;
    }

    constexpr explicit operator bool() const noexcept {
        return valid();
    }
};

template <typename Sig> struct HostSigBuilder;

} // namespace detail

// 强类型模块公开导出函数与闭包调用辅助（自动生成 YkHostFuncSig、打包参数并维护调用期临时根）
template <typename RetT = void, typename... Args> inline YkStatus call_module_fn(YkSpace* space, const char* moduleName, const char* funcName, RetT* outRet, const Args&... args) {
    return detail::hostStatus([&] {
        return detail::withCallArgs(
            space, nullptr,
            [&]<typename Tuple>(void* packed, size_t) {
                detail::HostCallSignature<RetT, Tuple> sig(space);
                return detail::readHostResult(space, outRet, [&](void* out, size_t) { return yk_space_call(space, moduleName, funcName, sig.get(), packed, out); });
            },
            args...);
    });
}

template <typename RetT = void, typename... Args> inline YkStatus invoke_closure(YkSpace* space, YkClosure* closure, RetT* outRet, const Args&... args) {
    return detail::hostStatus([&] {
        return detail::withCallArgs(
            space, closure,
            [&]<typename Tuple>(void* packed, size_t) {
                detail::HostCallSignature<RetT, Tuple> sig(space);
                return detail::readHostResult(space, outRet, [&](void* out, size_t) { return yk_closure_call(space, closure, sig.get(), packed, out); });
            },
            args...);
    });
}

// 任务句柄析构只分离，显式 cancel() 才请求取消。结果内借用的引用在释放句柄前有效
template <typename R> class Task : public detail::HandleOwner<YkTask, yk_task_release> {
    static_assert(std::is_same_v<R, std::remove_cvref_t<R>>, "Task requires a value result or void");

public:
    using ReturnType = R;
    constexpr Task() noexcept = default;

    YkStatus step() const noexcept {
        return yk_task_step(m_space, m_handle);
    }

    YkStatus run() const noexcept {
        return yk_task_run(m_space, m_handle);
    }

    YkStatus cancel() const noexcept {
        return yk_task_cancel(m_space, m_handle);
    }

    YkStatus try_state(YkTaskState& out) const noexcept {
        return yk_task_state(m_space, m_handle, &out);
    }

    YkTaskState state() const {
        YkTaskState out{};
        detail::expectOk(m_space, try_state(out));
        return out;
    }

    YkStatus try_result(R* out) const {
        return detail::hostStatus([&] { return detail::readHostResult(m_space, out, [&](void* raw, size_t size) { return yk_task_result(m_space, m_handle, raw, size); }); });
    }

    R result() const {
        if constexpr (std::is_void_v<R>) {
            detail::expectOk(m_space, try_result(nullptr));
        } else {
            R out{};
            detail::expectOk(m_space, try_result(&out));
            return out;
        }
    }

private:
    friend class SpaceRef;
    template <typename, bool> friend class FuncHandle;
    template <typename> friend struct detail::HostSigBuilder;

    template <typename Start, typename... Args> static YkStatus tryStart(YkSpace* space, YkClosure* closure, Task& out, Start&& start, const Args&... args) {
        return detail::withCallArgs(
            space, closure,
            [&]<typename Tuple>(void* packed, size_t size) {
                if (YkStatus st = out.release(); st != YK_OK)
                    return st;
                YkTask* raw = nullptr;
                YkStatus st = start.template operator()<Tuple>(packed, size, &raw);
                // 首次执行就 panic 时也可能已经交付终态句柄
                if (raw) {
                    out.m_space = space;
                    out.m_handle = raw;
                }
                return st;
            },
            args...);
    }
};

// 模块公开顶层函数显式句柄 RAII 包装（热替换期间保护契约，兼容热替换后自动走新实现）
template <bool Suspend, typename R, typename... SigArgs> class FuncHandle<R(SigArgs...), Suspend> : public detail::HandleOwner<YkFuncHandle, yk_func_handle_release> {
public:
    using ReturnType = R;

    constexpr FuncHandle() noexcept = default;
    constexpr FuncHandle(YkSpace* space, YkFuncHandle* handle) noexcept : HandleOwner(space, handle) {}

    template <typename... CallArgs>
        requires(!Suspend)
    YkStatus try_call(R* outRet, const CallArgs&... args) const {
        static_assert(sizeof...(SigArgs) == sizeof...(CallArgs), "argument count mismatch in FuncHandle::try_call");
        if (!valid())
            return YK_ERR_INVALID_ARG;
        return detail::hostStatus([&] {
            return detail::withCallArgs(
                m_space, nullptr, [&]<typename>(void* packed, size_t) { return detail::readHostResult(m_space, outRet, [&](void* out, size_t) { return yk_func_handle_call(m_space, m_handle, packed, out); }); },
                static_cast<std::remove_cvref_t<SigArgs>>(args)...);
        });
    }

    template <typename... CallArgs>
        requires(!Suspend)
    R operator()(const CallArgs&... args) const {
        if constexpr (std::is_void_v<R>) {
            detail::expectOk(m_space, try_call(nullptr, args...));
        } else {
            R out{};
            detail::expectOk(m_space, try_call(&out, args...));
            return out;
        }
    }

    template <typename... CallArgs>
        requires Suspend
    YkStatus try_start(Task<R>& out, const CallArgs&... args) const {
        static_assert(sizeof...(SigArgs) == sizeof...(CallArgs), "argument count mismatch in SuspendHandle::try_start");
        if (!valid())
            return YK_ERR_INVALID_ARG;
        return detail::hostStatus([&] {
            return Task<R>::tryStart(m_space, nullptr, out, [&]<typename>(void* packed, size_t size, YkTask** raw) { return yk_func_handle_start(m_space, m_handle, packed, size, raw); }, static_cast<std::remove_cvref_t<SigArgs>>(args)...);
        });
    }

    template <typename... CallArgs>
        requires Suspend
    Task<R> start(const CallArgs&... args) const {
        Task<R> out;
        detail::expectOk(m_space, try_start(out, args...));
        return out;
    }
};

namespace detail {

template <typename R, typename... Args> struct HostSigBuilder<R(Args...)> {
    using Signature = HostCallSignature<R, std::tuple<std::remove_cvref_t<Args>...>>;
    using Result = R;

    template <bool Suspend> static YkStatus resolve(YkSpace* space, const char* moduleName, const char* funcName, FuncHandle<R(Args...), Suspend>& outHandle) {
        return hostStatus([&] {
            if (YkStatus st = outHandle.release(); st != YK_OK)
                return st;
            Signature sig(space);
            YkFuncHandle* raw = nullptr;
            auto resolve = Suspend ? yk_space_resolve_suspend : yk_space_resolve_func;
            YkStatus st = resolve(space, moduleName, funcName, sig.get(), &raw);
            if (st == YK_OK)
                outHandle = FuncHandle<R(Args...), Suspend>(space, raw);
            return st;
        });
    }

    static YkStatus unbind_call(YkSpace* space, const char* moduleName, const char* funcName) {
        return hostStatus([&] {
            Signature sig(space);
            return yk_space_unbind_call(space, moduleName, funcName, sig.get());
        });
    }

    template <typename... CallArgs> static YkStatus startClosure(YkSpace* space, YkClosure* closure, Task<R>& out, const CallArgs&... args) {
        static_assert(sizeof...(Args) == sizeof...(CallArgs), "argument count mismatch in suspend closure");
        if (!closure)
            return YK_ERR_INVALID_ARG;
        return hostStatus([&] {
            return Task<R>::tryStart(
                space, closure, out,
                [&]<typename>(void* packed, size_t size, YkTask** raw) {
                    Signature sig(space);
                    return yk_closure_start(space, closure, sig.get(), packed, size, raw);
                },
                static_cast<std::remove_cvref_t<Args>>(args)...);
        });
    }
};

} // namespace detail

template <typename Sig> inline YkStatus resolve_func(YkSpace* space, const char* moduleName, const char* funcName, FuncHandle<Sig>& outHandle) {
    return detail::HostSigBuilder<Sig>::resolve(space, moduleName, funcName, outHandle);
}

template <typename Sig> inline YkStatus unbind_call_fn(YkSpace* space, const char* moduleName, const char* funcName) {
    return detail::HostSigBuilder<Sig>::unbind_call(space, moduleName, funcName);
}

namespace detail {

template <typename CallableT, typename RetT, typename TupleT, size_t... Is>
void invokeHostClosureImpl(YkSpace* space, CallableT& fn, const void* const* capturedRefs, uint32_t capturedRefCount, void* args, void* ret, std::index_sequence<Is...>) {
    if constexpr (std::is_invocable_v<CallableT&, YkSpace*, const void* const*, uint32_t, std::tuple_element_t<Is, TupleT>...>) {
        if constexpr (std::is_void_v<RetT>) {
            (void)ret;
            fn(space, capturedRefs, capturedRefCount, readParamAt<TupleT, Is>(space, args)...);
        } else {
            writeReturnVal(space, ret, static_cast<RetT>(fn(space, capturedRefs, capturedRefCount, readParamAt<TupleT, Is>(space, args)...)));
        }
    } else if constexpr (std::is_invocable_v<CallableT&, YkSpace*, std::tuple_element_t<Is, TupleT>...>) {
        (void)capturedRefs;
        (void)capturedRefCount;
        if constexpr (std::is_void_v<RetT>) {
            (void)ret;
            fn(space, readParamAt<TupleT, Is>(space, args)...);
        } else {
            writeReturnVal(space, ret, static_cast<RetT>(fn(space, readParamAt<TupleT, Is>(space, args)...)));
        }
    } else {
        (void)capturedRefs;
        (void)capturedRefCount;
        if constexpr (std::is_void_v<RetT>) {
            (void)ret;
            fn(readParamAt<TupleT, Is>(space, args)...);
        } else {
            writeReturnVal(space, ret, static_cast<RetT>(fn(readParamAt<TupleT, Is>(space, args)...)));
        }
    }
}

} // namespace detail

// C++20 按宿主原生类型自动生成唯一非零类型标签，并提供类型安全的 NativeHandle 包装辅助函数
template <typename NativeT> inline uint64_t native_type_tag() noexcept {
    static const uint64_t tag = yk_bind_native_tag(typeid(NativeT).name());
    return tag;
}

template <typename NativeT> inline YkNativeHandle* make_native_handle(YkSpace* space, NativeT* ptr, YkFinalizerFn finalizer = nullptr) {
    return yk_native_handle_new(space, native_type_tag<NativeT>(), static_cast<void*>(ptr), finalizer);
}

template <typename NativeT> inline YkNativeHandle* make_owned_native_handle(YkSpace* space, NativeT* ptr) {
    YkFinalizerFn fin = +[](void* raw) noexcept { delete static_cast<NativeT*>(raw); };
    YkNativeHandle* h = yk_native_handle_new(space, native_type_tag<NativeT>(), static_cast<void*>(ptr), fin);
    if (h == nullptr && ptr != nullptr) {
        delete ptr;
    }
    return h;
}

// 借用或夺取原生指针：被门禁拒绝、句柄不属于该空间或类型不符时返回非 YK_OK 且输出为 nullptr
template <typename NativeT> inline YkStatus get_native_handle(YkSpace* space, const YkNativeHandle* handle, NativeT*& out) noexcept {
    void* raw = nullptr;
    YkStatus st = yk_native_handle_get(space, handle, native_type_tag<NativeT>(), &raw);
    out = static_cast<NativeT*>(raw);
    return st;
}

template <typename NativeT> inline YkStatus take_native_handle(YkSpace* space, YkNativeHandle* handle, NativeT*& out) noexcept {
    void* raw = nullptr;
    YkStatus st = yk_native_handle_take(space, handle, native_type_tag<NativeT>(), &raw);
    out = static_cast<NativeT*>(raw);
    return st;
}

// 便利形式：失败时抛出 HostError，已被夺取时返回 nullptr
template <typename NativeT> inline NativeT* get_native_handle(YkSpace* space, const YkNativeHandle* handle) {
    NativeT* out = nullptr;
    YkStatus st = get_native_handle<NativeT>(space, handle, out);
    if (st != YK_OK) {
        throw HostError(st, detail::hostErrorMessage(space, st));
    }
    return out;
}

template <typename NativeT> inline NativeT* take_native_handle(YkSpace* space, YkNativeHandle* handle) {
    NativeT* out = nullptr;
    YkStatus st = take_native_handle<NativeT>(space, handle, out);
    if (st != YK_OK) {
        throw HostError(st, detail::hostErrorMessage(space, st));
    }
    return out;
}

namespace detail {

template <typename T> struct RootedUnderlying {
    using StorageType = T;
    using ClassTag = void;
    static constexpr bool isClassTag = false;
    static constexpr bool isTypedClassRef = false;
};

template <typename ClassT>
    requires IsClassContractTag<ClassT>
struct RootedUnderlying<ClassT> {
    using StorageType = Ref<ClassT, false>;
    using ClassTag = ClassT;
    static constexpr bool isClassTag = true;
    static constexpr bool isTypedClassRef = true;
};

template <typename Tag, bool Nullable> struct RootedUnderlying<Ref<Tag, Nullable>> {
    using StorageType = Ref<Tag, Nullable>;
    using ClassTag = Tag;
    static constexpr bool isClassTag = false;
    static constexpr bool isTypedClassRef = true;
};

// 字符串转换结果指向字符区或持有副本，只有原始 GC 对象地址能登记为根
template <typename T> inline constexpr bool supportedRootStorage = std::is_pointer_v<typename AbiParamTrait<T>::AbiT> && !allocatesCallString<T> && !IsRootedWrapper<T>::value;

} // namespace detail

// 跨宿主调用长期持有 GC 引用的 RAII 显式根包装（支持 Rooted<WindowInfo>、Rooted<Ref<T>>、Rooted<Fn<Sig>>、Rooted<ArrayRef<T>> 与裸指针）
template <typename T> class Rooted {
    using Meta = detail::RootedUnderlying<T>;
    using StorageT = typename Meta::StorageType;
    static_assert(detail::supportedRootStorage<std::remove_cvref_t<StorageT>>, "Rooted requires a GC reference. For text, copy to std::string or root a YkString pointer");

public:
    Rooted() noexcept = default;

    Rooted(YkSpace* space, StorageT ref) : m_space(space), m_ref(ref) {
        syncSpaceOnRef();
        addRootOrThrow(raw());
    }

    Rooted(YkSpace* space, void* rawPtr)
        requires(Meta::isClassTag)
        : m_space(space), m_ref(rawPtr, space) {
        addRootOrThrow(rawPtr);
    }

    explicit Rooted(StorageT ref)
        requires(Meta::isTypedClassRef)
        : m_space(ref.space), m_ref(ref) {
        addRootOrThrow(m_ref.ptr);
    }

    Rooted(const Rooted& other) : m_space(other.m_space), m_ref(other.m_ref) {
        addRootOrThrow(raw());
    }

    Rooted& operator=(const Rooted& other) {
        if (this != &other) {
            reset();
            m_space = other.m_space;
            m_ref = other.m_ref;
            addRootOrThrow(raw());
        }
        return *this;
    }

    Rooted(Rooted&& other) noexcept : m_space(other.m_space), m_ref(other.m_ref) {
        other.m_space = nullptr;
        other.m_ref = StorageT{};
    }

    Rooted& operator=(Rooted&& other) noexcept {
        if (this != &other) {
            reset();
            m_space = other.m_space;
            m_ref = other.m_ref;
            other.m_space = nullptr;
            other.m_ref = StorageT{};
        }
        return *this;
    }

    ~Rooted() {
        reset();
    }

    // 解除显式根：失败时保留根并返回状态，可在所属线程重试
    YkStatus release() noexcept {
        void* p = raw();
        if (m_space != nullptr && p != nullptr) {
            YkStatus st = yk_root_remove(m_space, p);
            if (st != YK_OK) {
                return st;
            }
        }
        m_space = nullptr;
        m_ref = StorageT{};
        return YK_OK;
    }

    void reset() noexcept {
        YkStatus st = release();
        if (st != YK_OK) {
            detail::releaseFailed(st, "yk_root_remove of yk::Rooted");
        }
    }

    YkSpace* space() const noexcept {
        return m_space;
    }

    void* raw() const noexcept {
        return detail::extractRawGcPtr(m_ref);
    }

    explicit operator bool() const noexcept {
        return raw() != nullptr;
    }

    const StorageT& get() const noexcept {
        return m_ref;
    }

    operator StorageT() const noexcept {
        return m_ref;
    }

    template <typename U = T, typename = std::enable_if_t<detail::RootedUnderlying<U>::isClassTag>> operator Ref<U, true>() const noexcept {
        return Ref<U, true>(m_ref.ptr, m_space);
    }

    template <typename U = T, typename = std::enable_if_t<detail::IsFnWrapper<U>::value>> operator YkClosure*() const noexcept {
        return m_ref.closure;
    }

    template <typename U = T, typename = std::enable_if_t<detail::IsArrayRefWrapper<U>::value>> operator YkArray*() const noexcept {
        return m_ref.ptr;
    }

    template <typename PropT>
        requires(Meta::isTypedClassRef)
    YkStatus try_get_prop(const char* propName, PropT& outVal) const {
        return m_ref.template try_get_prop<PropT>(m_space, propName, outVal);
    }

    template <typename PropT>
        requires(Meta::isTypedClassRef)
    PropT get_prop(const char* propName) const {
        return m_ref.template get_prop<PropT>(m_space, propName);
    }

    template <FixedString PropName>
        requires(Meta::isTypedClassRef)
    auto get_prop() const {
        return Ref<typename Meta::ClassTag, false>(raw(), m_space).template get_prop<PropName>();
    }

    template <typename PropT>
        requires(Meta::isTypedClassRef)
    YkStatus set_prop(const char* propName, const PropT& inVal) const {
        return m_ref.template set_prop<PropT>(m_space, propName, inVal);
    }

    template <FixedString PropName, typename PropT>
        requires(Meta::isTypedClassRef)
    YkStatus set_prop(const PropT& inVal) const {
        return Ref<typename Meta::ClassTag, false>(raw(), m_space).template set_prop<PropName>(inVal);
    }

    template <typename RetT = void, typename... Args>
        requires(Meta::isTypedClassRef)
    YkStatus try_call(const char* methodName, RetT* outRet, const Args&... args) const {
        return m_ref.template try_call<RetT>(m_space, methodName, outRet, args...);
    }

    template <typename RetT = void, typename... Args>
        requires(Meta::isTypedClassRef)
    RetT call(const char* methodName, const Args&... args) const {
        return m_ref.template call<RetT>(m_space, methodName, args...);
    }

    template <FixedString MethodName, typename... Args>
        requires(Meta::isTypedClassRef)
    auto call(const Args&... args) const {
        return Ref<typename Meta::ClassTag, false>(raw(), m_space).template call<MethodName>(args...);
    }

    template <typename... CallArgs>
        requires(detail::IsFnWrapper<T>::value && !T::isSuspend)
    auto operator()(const CallArgs&... args) const {
        return invokeFnHelper(static_cast<typename T::Signature*>(nullptr), args...);
    }

    template <typename... CallArgs>
        requires(detail::IsFnWrapper<T>::value && T::isSuspend)
    auto start(const CallArgs&... args) const {
        using Builder = detail::HostSigBuilder<typename T::Signature>;
        Task<typename Builder::Result> out;
        detail::expectOk(m_space, Builder::startClosure(m_space, m_ref.closure, out, args...));
        return out;
    }

private:
    void syncSpaceOnRef() noexcept {
        if constexpr (Meta::isTypedClassRef) {
            m_ref.space = m_space;
        }
    }

    template <typename R, typename... SigArgs, typename... CallArgs> R invokeFnHelper(R (*)(SigArgs...), const CallArgs&... args) const {
        static_assert(sizeof...(SigArgs) == sizeof...(CallArgs), "argument count mismatch in Rooted<Fn<...>>::operator()");
        // 按闭包声明签名转换后再打包，不能用调用点实参类型决定 ABI 布局
        if constexpr (std::is_void_v<R>) {
            YkStatus st = invoke_closure<void, std::remove_cvref_t<SigArgs>...>(m_space, m_ref.closure, nullptr, static_cast<std::remove_cvref_t<SigArgs>>(args)...);
            if (st != YK_OK) {
                throw HostError(st, detail::hostErrorMessage(m_space, st, "closure call failed"));
            }
        } else {
            R out{};
            YkStatus st = invoke_closure<R, std::remove_cvref_t<SigArgs>...>(m_space, m_ref.closure, &out, static_cast<std::remove_cvref_t<SigArgs>>(args)...);
            if (st != YK_OK) {
                throw HostError(st, detail::hostErrorMessage(m_space, st, "closure call failed"));
            }
            return out;
        }
    }

    // 登记失败时清空并抛出，构造失败的对象不会显示为有效
    void addRootOrThrow(void* p) {
        if (m_space == nullptr || p == nullptr) {
            return;
        }
        YkStatus st = yk_root_add(m_space, p);
        if (st != YK_OK) {
            YkSpace* sp = m_space;
            m_space = nullptr;
            m_ref = StorageT{};
            throw HostError(st, detail::hostErrorMessage(sp, st));
        }
    }

    YkSpace* m_space = nullptr;
    StorageT m_ref{};
};

// 含嵌套 GC 引用复合值类型（struct / enum / 值可空 / InlineArray）的 RAII 托管根槽包装
template <typename T> class ValueRoot {
    static_assert(detail::supportedAbiLayout<std::remove_cvref_t<T>>, "inline array or nullable root requires ABI-compatible storage");

public:
    ValueRoot() noexcept = default;

    ValueRoot(YkSpace* space, const T& initialVal) {
        detail::SigSpaceScope ykSigScope(space);
        std::string sig = HostTypeTrait<std::remove_cvref_t<T>>::sig();
        YkStatus st = yk_value_root_create(space, sig.c_str(), &initialVal, &m_root);
        if (st != YK_OK) {
            throw HostError(st, detail::hostErrorMessage(space, st, "null YkSpace in ValueRoot"));
        }
    }

    ValueRoot(YkSpace* space, const char* typeSig, const T& initialVal) {
        YkStatus st = yk_value_root_create(space, typeSig, &initialVal, &m_root);
        if (st != YK_OK) {
            throw HostError(st, detail::hostErrorMessage(space, st, "null YkSpace in ValueRoot"));
        }
    }

    ValueRoot(const ValueRoot&) = delete;
    ValueRoot& operator=(const ValueRoot&) = delete;

    ValueRoot(ValueRoot&& other) noexcept : m_root(other.m_root) {
        other.m_root = nullptr;
    }

    ValueRoot& operator=(ValueRoot&& other) noexcept {
        if (this != &other) {
            reset();
            m_root = other.m_root;
            other.m_root = nullptr;
        }
        return *this;
    }

    ~ValueRoot() {
        reset();
    }

    static YkStatus create(YkSpace* space, const T& initialVal, ValueRoot<T>& out) {
        detail::SigSpaceScope ykSigScope(space);
        out.reset();
        std::string sig = HostTypeTrait<std::remove_cvref_t<T>>::sig();
        return yk_value_root_create(space, sig.c_str(), &initialVal, &out.m_root);
    }

    static YkStatus create_with_sig(YkSpace* space, const char* typeSig, const T& initialVal, ValueRoot<T>& out) {
        out.reset();
        return yk_value_root_create(space, typeSig, &initialVal, &out.m_root);
    }

    const T* get() const noexcept {
        return static_cast<const T*>(yk_value_root_get(m_root));
    }

    const T* operator->() const noexcept {
        return get();
    }

    const T& operator*() const noexcept {
        return *get();
    }

    explicit operator bool() const noexcept {
        return m_root != nullptr;
    }

    YkStatus set(const T& newVal) {
        return yk_value_root_set(m_root, &newVal);
    }

    YkValueRoot* raw() const noexcept {
        return m_root;
    }

    // 销毁托管根：失败时保留并返回状态，可在所属线程重试
    YkStatus release() noexcept {
        if (m_root != nullptr) {
            YkStatus st = yk_value_root_destroy(m_root);
            if (st != YK_OK) {
                return st;
            }
            m_root = nullptr;
        }
        return YK_OK;
    }

    void reset() noexcept {
        YkStatus st = release();
        if (st != YK_OK) {
            detail::releaseFailed(st, "yk_value_root_destroy");
        }
    }

private:
    template <typename U> friend auto detail::keepCallArg(YkSpace*, detail::ScopedTempRoots&, const U&);
    YkValueRoot* m_root = nullptr;
};

// 纯值 Array<ElemT> 创建与零拷贝 std::span 访问辅助函数
template <typename ElemT> inline YkStatus make_value_array(YkSpace* space, std::span<const ElemT> values, ArrayRef<ElemT>& outArr) {
    detail::SigSpaceScope ykSigScope(space);
    static_assert(std::is_trivially_copyable_v<ElemT>, "make_value_array requires a trivially copyable pure-value element type");
    std::string sig = HostTypeTrait<std::remove_cvref_t<ElemT>>::sig();
    YkArray* raw = nullptr;
    YkStatus st = yk_array_new_values(space, sig.c_str(), static_cast<int32_t>(values.size()), values.empty() ? nullptr : values.data(), &raw);
    outArr.ptr = (st == YK_OK) ? raw : nullptr;
    return st;
}

template <typename ElemT> inline std::span<const ElemT> array_span_ro(YkSpace* space, const YkArray* arr) {
    detail::SigSpaceScope ykSigScope(space);
    static_assert(std::is_trivially_copyable_v<ElemT>, "array_span_ro requires a trivially copyable pure-value element type");
    std::string sig = HostTypeTrait<std::remove_cvref_t<ElemT>>::sig();
    size_t byteLen = 0u;
    const void* data = yk_array_data_ro(space, arr, sig.c_str(), &byteLen);
    if (data == nullptr) {
        return {};
    }
    return std::span<const ElemT>(static_cast<const ElemT*>(data), byteLen / sizeof(ElemT));
}

template <typename ElemT> inline std::span<ElemT> array_span_mut(YkSpace* space, YkArray* arr) {
    detail::SigSpaceScope ykSigScope(space);
    static_assert(std::is_trivially_copyable_v<ElemT>, "array_span_mut requires a trivially copyable pure-value element type");
    std::string sig = HostTypeTrait<std::remove_cvref_t<ElemT>>::sig();
    size_t byteLen = 0u;
    void* data = yk_array_data_mut(space, arr, sig.c_str(), &byteLen);
    if (data == nullptr) {
        return {};
    }
    return std::span<ElemT>(static_cast<ElemT*>(data), byteLen / sizeof(ElemT));
}

// 将 C++ 可调用对象（函数指针、带状态 lambda、函子）与可选托管引用捕获集封装为标准 YkClosure*
template <typename Sig, typename F> inline YkStatus make_host_closure(YkSpace* space, F&& callable, std::span<void* const> capturedRefs, Fn<Sig>& outClosure);

template <typename R, typename... Args, typename F> inline YkStatus make_host_closure_impl(YkSpace* space, F&& callable, std::span<void* const> capturedRefs, Fn<R(Args...)>& outClosure) {
    detail::SigSpaceScope ykSigScope(space);
    outClosure.closure = nullptr;
    using CallableT = std::decay_t<F>;
    using TupleT = std::tuple<Args...>;
    using RetT = std::remove_cvref_t<R>;
    static_assert(std::is_invocable_v<CallableT&, YkSpace*, const void* const*, uint32_t, Args...> || std::is_invocable_v<CallableT&, YkSpace*, Args...> || std::is_invocable_v<CallableT&, Args...>,
                  "callable signature does not match make_host_closure<R(Args...)>");

    constexpr size_t arity = sizeof...(Args);
    std::vector<std::string> paramStrs = detail::buildTupleParamSigs<TupleT>(std::make_index_sequence<arity>{});
    std::vector<const char*> paramPtrs;
    paramPtrs.reserve(paramStrs.size());
    for (const auto& s : paramStrs) {
        paramPtrs.push_back(s.c_str());
    }
    std::string retStr = HostTypeTrait<RetT>::sig();

    YkHostFuncSig sig{};
    sig.is_val = 0u;
    sig.param_count = static_cast<uint32_t>(paramPtrs.size());
    sig.param_types = paramPtrs.empty() ? nullptr : paramPtrs.data();
    sig.return_type = retStr.c_str();

    CallableT* holder = new CallableT(std::forward<F>(callable));
    YkHostClosureFn thunk = +[](YkSpace* sp, void* ud, const void* const* caps, uint32_t capCount, void* args, void* ret) noexcept {
        try {
            auto* self = static_cast<CallableT*>(ud);
            detail::invokeHostClosureImpl<CallableT, RetT, TupleT>(sp, *self, caps, capCount, args, ret, std::make_index_sequence<arity>{});
        } catch (const std::exception& ex) {
            yk_panic(sp, (ex.what() != nullptr && ex.what()[0] != '\0') ? ex.what() : "uncaught C++ exception in host closure");
        } catch (...) {
            yk_panic(sp, "uncaught C++ exception in host closure");
        }
    };
    YkHostCleanupFn cleanup = +[](void* ud) noexcept { delete static_cast<CallableT*>(ud); };

    YkClosure* raw = nullptr;
    YkStatus st = yk_closure_from_host(space, &sig, thunk, holder, cleanup, static_cast<uint32_t>(capturedRefs.size()), capturedRefs.empty() ? nullptr : const_cast<void* const*>(capturedRefs.data()), &raw);
    if (st != YK_OK) {
        delete holder;
        return st;
    }
    outClosure.closure = raw;
    return YK_OK;
}

template <typename Sig, typename F> struct HostClosureBuilder;

template <typename R, typename... Args, typename F> struct HostClosureBuilder<R(Args...), F> {
    static YkStatus build(YkSpace* space, F&& callable, std::span<void* const> capturedRefs, Fn<R(Args...)>& outClosure) {
        return make_host_closure_impl<R, Args...>(space, std::forward<F>(callable), capturedRefs, outClosure);
    }
};

template <typename Sig, typename F> inline YkStatus make_host_closure(YkSpace* space, F&& callable, std::span<void* const> capturedRefs, Fn<Sig>& outClosure) {
    return HostClosureBuilder<Sig, F>::build(space, std::forward<F>(callable), capturedRefs, outClosure);
}

template <typename Sig, typename F> inline YkStatus make_host_closure(YkSpace* space, F&& callable, std::initializer_list<void*> capturedRefs, Fn<Sig>& outClosure) {
    return HostClosureBuilder<Sig, F>::build(space, std::forward<F>(callable), std::span<void* const>(capturedRefs.begin(), capturedRefs.size()), outClosure);
}

template <typename Sig, typename F> inline YkStatus make_host_closure(YkSpace* space, F&& callable, Fn<Sig>& outClosure) {
    return HostClosureBuilder<Sig, F>::build(space, std::forward<F>(callable), std::span<void* const>{}, outClosure);
}

// 非拥有式 YkSpace* C++20 强类型视图封装
namespace detail {

// 可撤销的登记和已接管的载荷都在原线程销毁，清理回调禁止重入或抛出
template <typename T> void deleteHostObject(void* ptr) noexcept {
    static_assert(std::is_nothrow_destructible_v<T>, "host cleanup must not throw");
    delete static_cast<T*>(ptr);
}

// 回调失败交回运行时，在原生帧退出后再报告 panic
template <typename Operation> YkStatus callbackStatus(Operation&& op) noexcept {
    try {
        return hostStatus(std::forward<Operation>(op));
    } catch (...) {
        return YK_ERR_PANIC;
    }
}

template <typename Sig, typename Callable> struct SuspendBinding;

// 生产线程只传独立数据。识别 SDK 的借用和空间资源，自定义载荷内各字段仍由宿主保证
template <typename T>
inline constexpr bool independentAsyncPayload = std::is_same_v<T, std::remove_cvref_t<T>> && !std::is_pointer_v<T> && !IsRootedWrapper<T>::value && !IsRefWrapper<T>::value && !IsFnWrapper<T>::value && !IsArrayRefWrapper<T>::value &&
                                                !std::is_same_v<T, NullableNativeHandle> && !std::is_same_v<T, SpaceRef> && !std::is_same_v<T, Space>;
template <typename T> inline constexpr bool independentAsyncPayload<Task<T>> = false;
template <typename T> inline constexpr bool independentAsyncPayload<ValueRoot<T>> = false;
template <typename T> inline constexpr bool independentAsyncPayload<SuspendCall<T>> = false;
template <typename Sig, bool Suspend> inline constexpr bool independentAsyncPayload<FuncHandle<Sig, Suspend>> = false;
template <typename C, typename Traits> inline constexpr bool independentAsyncPayload<std::basic_string_view<C, Traits>> = false;
template <typename T, size_t N> inline constexpr bool independentAsyncPayload<std::span<T, N>> = false;
template <typename T> inline constexpr bool independentAsyncPayload<std::optional<T>> = independentAsyncPayload<T>;
template <typename T> inline constexpr bool independentAsyncPayload<ValueNullable<T>> = independentAsyncPayload<T>;
template <typename T, size_t N> inline constexpr bool independentAsyncPayload<std::array<T, N>> = independentAsyncPayload<T>;

} // namespace detail

// 生产端凭据可复制并跨线程传递。仅保存凭据引用和静态转换桩，不持有空间、任务或脚本对象
template <typename R, typename Payload = R>
    requires(detail::independentAsyncPayload<Payload> && detail::supportedAbiLayout<std::remove_cvref_t<R>>)
class AsyncToken {
public:
    constexpr AsyncToken() noexcept = default;

    AsyncToken(const AsyncToken& other) noexcept : m_token(other.m_token), m_convert(other.m_convert) {
        if (m_token)
            yk_async_retain(m_token);
    }

    AsyncToken(AsyncToken&& other) noexcept : m_token(std::exchange(other.m_token, nullptr)), m_convert(std::exchange(other.m_convert, nullptr)) {}

    AsyncToken& operator=(AsyncToken other) noexcept {
        std::swap(m_token, other.m_token);
        std::swap(m_convert, other.m_convert);
        return *this;
    }

    ~AsyncToken() {
        reset();
    }

    void reset() noexcept {
        if (m_token)
            yk_async_release(m_token);
        m_token = nullptr;
        m_convert = nullptr;
    }

    constexpr explicit operator bool() const noexcept {
        return m_token != nullptr;
    }

    YkAsyncToken* raw() const noexcept {
        return m_token;
    }

    uint64_t id() const noexcept {
        return m_token ? yk_async_id(m_token) : 0u;
    }

    // 成功才转移载荷，拒绝时保留调用方的独占所有权
    template <typename T>
        requires(std::is_same_v<T, Payload> && !std::is_void_v<T>)
    YkStatus post(std::unique_ptr<T>& payload) const noexcept {
        if (!m_token || !payload)
            return YK_ERR_INVALID_ARG;
        T* ptr = payload.release();
        YkStatus st = yk_async_post(m_token, ptr, &detail::deleteHostObject<T>);
        if (st != YK_OK)
            payload.reset(ptr);
        return st;
    }

    // 值形式投递失败时由当前线程销毁这份副本
    template <typename T>
        requires(!std::is_void_v<Payload> && std::is_convertible_v<T&&, Payload>)
    YkStatus post(T&& value) const {
        return detail::hostStatus([&] {
            auto payload = std::make_unique<Payload>(std::forward<T>(value));
            return post(payload);
        });
    }

    YkStatus post() const noexcept
        requires std::is_void_v<Payload>
    {
        return m_token ? yk_async_post(m_token, nullptr, nullptr) : YK_ERR_INVALID_ARG;
    }

private:
    friend class SpaceRef;
    friend class SuspendCall<R>;

    template <typename F> static YkStatus create(YkSpace* space, AsyncToken& out, F&& convert) {
        using Callable = std::decay_t<F>;
        if constexpr (std::is_pointer_v<Callable>) {
            if (!convert)
                return YK_ERR_INVALID_ARG;
        }
        return detail::hostStatus([&] {
            auto resource = std::make_unique<Callable>(std::forward<F>(convert));
            AsyncToken fresh;
            YkStatus st = yk_async_create(space, resource.get(), &detail::deleteHostObject<Callable>, &fresh.m_token);
            if (st == YK_OK) {
                resource.release();
                fresh.m_convert = &convertResult<Callable>;
                out = std::move(fresh);
            }
            return st;
        });
    }

    template <typename Callable> static YkStatus convertResult(YkSpace* space, void* resource, void* payload, void* ret) noexcept {
        return detail::callbackStatus([&] {
            auto& fn = *static_cast<Callable*>(resource);
            auto apply = [&](auto&... values) {
                auto convert = [&]() -> decltype(auto) {
                    if constexpr (std::is_invocable_v<Callable&, YkSpace*, decltype(values)...>)
                        return fn(space, values...);
                    else
                        return fn(values...);
                };
                if constexpr (std::is_void_v<R>) {
                    static_assert(std::is_void_v<decltype(convert())>, "Unit conversion must return void");
                    convert();
                } else {
                    static_assert(std::is_convertible_v<decltype(convert()), R>, "async converter must produce the declared script result");
                    detail::writeReturnVal(space, ret, static_cast<R>(convert()));
                }
            };
            if constexpr (std::is_void_v<Payload>) {
                apply();
            } else {
                if (!payload)
                    return YK_ERR_INVALID_ARG;
                apply(*static_cast<Payload*>(payload));
            }
            return YK_OK;
        });
    }

    YkAsyncToken* m_token = nullptr;
    YkAsyncConvertFn m_convert = nullptr;
};

// 仅在一次 @Native suspend fun 的回调栈内有效，成功时恰好选择一次完成、让出、定时或等待
template <typename R> class SuspendCall {
public:
    SuspendCall(const SuspendCall&) = delete;
    SuspendCall& operator=(const SuspendCall&) = delete;

    YkSpace* space() const noexcept {
        return m_space;
    }

    template <typename T>
        requires(!std::is_void_v<R> && std::is_convertible_v<T&&, R>)
    YkStatus complete(T&& value) {
        return choose([&] {
            detail::writeReturnVal(m_space, m_ret, static_cast<R>(std::forward<T>(value)));
            return YK_OK;
        });
    }

    YkStatus complete() noexcept
        requires std::is_void_v<R>
    {
        return choose([] { return YK_OK; });
    }

    YkStatus yield() noexcept
        requires std::is_void_v<R>
    {
        return choose([&] { return yk_suspend_yield(m_call); });
    }

    YkStatus delay(uint64_t milliseconds) noexcept
        requires std::is_void_v<R>
    {
        return choose([&] { return yk_suspend_delay(m_call, milliseconds); });
    }

    template <typename Payload> YkStatus await(const AsyncToken<R, Payload>& token) noexcept {
        // 不从脚本给出的编号猜测载荷类型，必须交回与转换桩成对的凭据
        return choose([&] { return token ? yk_suspend_await(m_call, token.id(), token.m_convert) : YK_ERR_INVALID_ARG; });
    }

private:
    template <typename, typename> friend struct detail::SuspendBinding;

    SuspendCall(YkSpace* space, YkSuspendCall* call, void* ret) noexcept : m_space(space), m_call(call), m_ret(ret) {}

    template <typename Operation> YkStatus choose(Operation&& op) {
        if (m_chosen)
            return m_status = YK_ERR_DENIED;
        m_chosen = true;
        return m_status = op();
    }

    YkSpace* m_space;
    YkSuspendCall* m_call;
    void* m_ret;
    YkStatus m_status = YK_ERR_INVALID_ARG;
    bool m_chosen = false;
};

namespace detail {

template <typename Callable, typename R, typename... Args> struct SuspendBinding<R(Args...), Callable> {
    using Tuple = std::tuple<Args...>;

    static YkStatus bind(YkSpace* space, const char* name, auto&& fn) {
        if constexpr (std::is_pointer_v<Callable>) {
            if (!fn)
                return YK_ERR_INVALID_ARG;
        }
        return hostStatus([&] {
            HostCallSignature<R, Tuple> sig(space);
            auto resource = std::make_unique<Callable>(std::forward<decltype(fn)>(fn));
            return yk_space_bind_suspend(space, name, invoke, resource.release(), &deleteHostObject<Callable>, sig.get());
        });
    }

    static YkStatus invoke(YkSpace* space, void* data, YkSuspendCall* call, void* args, void* ret) noexcept {
        return callbackStatus([&] {
            auto& fn = *static_cast<Callable*>(data);
            SuspendCall<R> context(space, call, ret);
            auto apply = [&]<size_t... Is>(std::index_sequence<Is...>) -> YkStatus { return fn(context, readParamAt<Tuple, Is>(space, args)...); };
            YkStatus st = apply(std::index_sequence_for<Args...>{});
            return st == YK_OK ? context.m_status : st;
        });
    }
};

} // namespace detail

template <typename Sig, typename F>
    requires detail::supportedCallLayout<Sig>
YkStatus bind_suspend(YkSpace* space, const char* name, F&& fn) {
    return detail::SuspendBinding<Sig, std::decay_t<F>>::bind(space, name, std::forward<F>(fn));
}

class SpaceRef {
public:
    constexpr SpaceRef() noexcept = default;
    constexpr SpaceRef(YkSpace* space) noexcept : m_space(space) {}

    constexpr YkSpace* raw() const noexcept {
        return m_space;
    }

    constexpr operator YkSpace*() const noexcept {
        return m_space;
    }

    constexpr explicit operator bool() const noexcept {
        return m_space != nullptr;
    }

    std::string_view last_error() const noexcept {
        const char* err = (m_space != nullptr) ? yk_space_last_error(m_space) : nullptr;
        return (err != nullptr) ? std::string_view(err) : std::string_view{};
    }

    YkStatus register_std_natives() const {
        return yk_space_register_std_natives(m_space);
    }

    YkStatus set_panic_hook(YkPanicHookFn hook, void* userData = nullptr) const {
        return yk_space_set_panic_hook(m_space, hook, userData);
    }

    YkStatus set_vm_max_frames(uint32_t maxFrames) const {
        return yk_space_set_vm_max_frames(m_space, maxFrames);
    }

    YkStatus set_external_enabled(bool enabled) const {
        return yk_space_set_external_enabled(m_space, enabled ? 1 : 0);
    }

    bool external_enabled() const {
        return yk_space_get_external_enabled(m_space) != 0;
    }

    YkStatus add_external_search_dir(const char* dirUtf8) const {
        return yk_space_add_external_search_dir(m_space, dirUtf8);
    }

    YkStatus pin_current_thread() const {
        return yk_space_pin_current_thread(m_space);
    }

    YkStatus unpin_thread() const {
        return yk_space_unpin_thread(m_space);
    }

    uint32_t pinned_thread_id() const {
        return yk_space_get_pinned_thread_id(m_space);
    }

    YkStatus collect_gc() const {
        return yk_gc_collect(m_space);
    }

    int step_gc(size_t workBudget) const {
        return yk_gc_step(m_space, workBudget);
    }

    YkGcStats gc_stats() const {
        YkGcStats stats{};
        yk_gc_stats(m_space, &stats);
        return stats;
    }

    YkStatus set_gc_stress(bool enabled) const {
        return yk_space_set_gc_stress(m_space, enabled ? 1 : 0);
    }

    bool gc_stress() const {
        return yk_space_get_gc_stress(m_space) != 0;
    }

    template <typename ContractT> YkStatus bind_type() const {
        return ContractT::bind_to(m_space);
    }

    template <typename DescriptorT> YkStatus bind_type(const DescriptorT& desc) const {
        if constexpr (std::is_same_v<std::remove_cvref_t<DescriptorT>, YkHostTypeSpec>) {
            return yk_space_bind_type(m_space, &desc);
        } else {
            return desc.bind_to(m_space);
        }
    }

    template <auto Fn> YkStatus bind(const char* name) const {
        return bind_native<Fn>(m_space, name);
    }

    template <typename F> YkStatus bind(const char* name, F&& fn) const {
        return bind_native(m_space, name, std::forward<F>(fn));
    }

    template <typename Sig, typename F>
        requires detail::supportedCallLayout<Sig>
    YkStatus bind_suspend(const char* name, F&& fn) const {
        return ::yk::bind_suspend<Sig>(m_space, name, std::forward<F>(fn));
    }

    YkStatus bind_raw(const char* name, YkNativeFn fn, std::initializer_list<const char*> paramTypes, const char* returnType) const {
        return bind_raw_native(m_space, name, fn, paramTypes, returnType);
    }

    template <typename T> YkStatus provide(const char* name, const T& val) const {
        return provide_val(m_space, name, val);
    }

    template <typename ClassT> YkStatus provide_null(const char* name) const {
        std::string sig = std::string(ClassT::yk_type_name) + "?";
        return yk_space_provide_ref(m_space, name, sig.c_str(), nullptr);
    }

    template <typename ClassT, typename... Args> YkStatus provide_construct(const char* name, const Args&... args) const {
        return provide_construct_args(m_space, name, ClassT::yk_type_name, args...);
    }

    YkStatus load_module(const uint8_t* data, size_t size, std::string* outModuleName = nullptr) const {
        if (outModuleName == nullptr) {
            return yk_space_load_module(m_space, data, size, nullptr, 0u);
        }
        char buf[256] = {0};
        YkStatus st = yk_space_load_module(m_space, data, size, buf, sizeof(buf));
        if (st == YK_OK) {
            *outModuleName = buf;
        }
        return st;
    }

    YkStatus load_module(std::span<const uint8_t> bytes, std::string* outModuleName = nullptr) const {
        return load_module(bytes.data(), bytes.size(), outModuleName);
    }

    YkStatus load_module_file(const char* pathUtf8, std::string* outModuleName = nullptr) const {
        if (outModuleName == nullptr) {
            return yk_space_load_module_file(m_space, pathUtf8, nullptr, 0u);
        }
        char buf[256] = {0};
        YkStatus st = yk_space_load_module_file(m_space, pathUtf8, buf, sizeof(buf));
        if (st == YK_OK) {
            *outModuleName = buf;
        }
        return st;
    }

    YkStatus call_main(const char* moduleName, int32_t* outExitCode = nullptr) const {
        return yk_space_call_main(m_space, moduleName, outExitCode);
    }

    YkStatus call_test_entry(const char* moduleName, const char* entrySymbol) const {
        return yk_space_call_test_entry(m_space, moduleName, entrySymbol);
    }

    template <typename Sig> YkStatus try_resolve(const char* moduleName, const char* funcName, FuncHandle<Sig>& outHandle) const {
        return resolve_func<Sig>(m_space, moduleName, funcName, outHandle);
    }

    template <typename Sig> FuncHandle<Sig> resolve(const char* moduleName, const char* funcName) const {
        FuncHandle<Sig> out;
        YkStatus st = try_resolve<Sig>(moduleName, funcName, out);
        if (st != YK_OK) {
            throw HostError(st, detail::hostErrorMessage(m_space, st));
        }
        return out;
    }

    template <typename Sig> YkStatus try_resolve_suspend(const char* moduleName, const char* funcName, SuspendHandle<Sig>& outHandle) const {
        return detail::HostSigBuilder<Sig>::resolve(m_space, moduleName, funcName, outHandle);
    }

    template <typename Sig> SuspendHandle<Sig> resolve_suspend(const char* moduleName, const char* funcName) const {
        SuspendHandle<Sig> out;
        detail::expectOk(m_space, try_resolve_suspend(moduleName, funcName, out));
        return out;
    }

    template <typename R, typename... Args> YkStatus try_start(const char* moduleName, const char* funcName, Task<R>& out, const Args&... args) const {
        return detail::hostStatus([&] {
            return Task<R>::tryStart(
                m_space, nullptr, out,
                [&]<typename Tuple>(void* packed, size_t size, YkTask** raw) {
                    detail::HostCallSignature<R, Tuple> sig(m_space);
                    return yk_space_start_task(m_space, moduleName, funcName, sig.get(), packed, size, raw);
                },
                args...);
        });
    }

    template <typename R = void, typename... Args> Task<R> start(const char* moduleName, const char* funcName, const Args&... args) const {
        Task<R> out;
        detail::expectOk(m_space, try_start(moduleName, funcName, out, args...));
        return out;
    }

    template <typename Closure, typename... Args>
        requires(detail::IsFnWrapper<Closure>::value && Closure::isSuspend)
    YkStatus try_start(Closure closure, Task<typename detail::HostSigBuilder<typename Closure::Signature>::Result>& out, const Args&... args) const {
        return detail::HostSigBuilder<typename Closure::Signature>::startClosure(m_space, closure.closure, out, args...);
    }

    template <typename Closure, typename... Args>
        requires(detail::IsFnWrapper<Closure>::value && Closure::isSuspend)
    auto start(Closure closure, const Args&... args) const {
        Task<typename detail::HostSigBuilder<typename Closure::Signature>::Result> out;
        detail::expectOk(m_space, try_start(closure, out, args...));
        return out;
    }

    YkStatus try_pump(uint32_t budget, uint32_t& steps) const noexcept {
        return yk_space_pump(m_space, budget, &steps);
    }

    uint32_t pump(uint32_t budget) const {
        uint32_t steps = 0;
        detail::expectOk(m_space, try_pump(budget, steps));
        return steps;
    }

    YkTaskStats task_stats() const {
        YkTaskStats stats{};
        detail::expectOk(m_space, yk_space_task_stats(m_space, &stats));
        return stats;
    }

    YkStatus set_clock(uint64_t (*clock)(void*) noexcept, void* userData = nullptr) const noexcept {
        return yk_space_set_clock(m_space, clock, userData);
    }

    uint32_t next_timeout() const {
        uint32_t ms = 0;
        detail::expectOk(m_space, yk_space_next_timeout(m_space, &ms));
        return ms;
    }

    void* completion_event() const {
        void* event = nullptr;
        detail::expectOk(m_space, yk_space_completion_event(m_space, &event));
        return event;
    }

    template <typename R, typename Payload, typename F> YkStatus try_async(AsyncToken<R, Payload>& out, F&& convert) const {
        return AsyncToken<R, Payload>::create(m_space, out, std::forward<F>(convert));
    }

    template <typename R, typename Payload = R, typename F> AsyncToken<R, Payload> async(F&& convert) const {
        AsyncToken<R, Payload> out;
        detail::expectOk(m_space, try_async(out, std::forward<F>(convert)));
        return out;
    }

    template <typename R> AsyncToken<R> async() const {
        if constexpr (std::is_void_v<R>)
            return async<R>([] {});
        else
            return async<R>([](const R& value) -> const R& { return value; });
    }

    template <typename R, typename Payload> YkStatus abandon(const AsyncToken<R, Payload>& token) const noexcept {
        return yk_async_abandon(m_space, token.id());
    }

    template <typename Sig> YkStatus unbind_call(const char* moduleName, const char* funcName) const {
        return unbind_call_fn<Sig>(m_space, moduleName, funcName);
    }

    template <typename RetT = void, typename... Args> YkStatus try_call(const char* moduleName, const char* funcName, RetT* outRet, const Args&... args) const {
        return call_module_fn<RetT>(m_space, moduleName, funcName, outRet, args...);
    }

    template <typename RetT = void, typename... Args> RetT call(const char* moduleName, const char* funcName, const Args&... args) const {
        if constexpr (std::is_void_v<RetT>) {
            YkStatus st = try_call<void>(moduleName, funcName, nullptr, args...);
            if (st != YK_OK) {
                throw HostError(st, detail::hostErrorMessage(m_space, st));
            }
        } else {
            RetT out{};
            YkStatus st = try_call<RetT>(moduleName, funcName, &out, args...);
            if (st != YK_OK) {
                throw HostError(st, detail::hostErrorMessage(m_space, st));
            }
            return out;
        }
    }

    template <typename TargetT, typename... Args>
        requires(detail::IsClassContractTag<TargetT>)
    YkStatus try_make(Rooted<TargetT>& outRooted, const Args&... args) const {
        if constexpr (requires { TargetT::template matches_declared_ctor_arity<sizeof...(Args)>(); }) {
            static_assert(TargetT::template matches_declared_ctor_arity<sizeof...(Args)>(), "argument count does not match any yk::Constructor declared on yk::Class");
        }
        outRooted.reset();
        Ref<TargetT, false> tmpRef{};
        YkStatus st = construct(m_space, TargetT::yk_type_name, tmpRef, args...);
        if (st == YK_OK) {
            outRooted = Rooted<TargetT>(m_space, tmpRef);
        }
        return st;
    }

    template <typename TargetT, typename... Args>
        requires(detail::IsClassContractTag<TargetT>)
    Rooted<TargetT> make(const Args&... args) const {
        Rooted<TargetT> out;
        YkStatus st = try_make<TargetT>(out, args...);
        if (st != YK_OK) {
            throw HostError(st, detail::hostErrorMessage(m_space, st));
        }
        return out;
    }

    template <typename ValueStructT, typename... Args>
        requires(!detail::IsClassContractTag<ValueStructT>)
    ValueStructT make_value(const char* qualifiedTypeName, const Args&... args) const {
        ValueStructT out{};
        YkStatus st = construct(m_space, qualifiedTypeName, out, args...);
        if (st != YK_OK) {
            throw HostError(st, detail::hostErrorMessage(m_space, st));
        }
        return out;
    }

    template <typename Sig, typename F, typename... TrackedRefs> YkStatus try_closure(Rooted<ClosureRef<Sig>>& outClosure, F&& callable, const TrackedRefs&... trackedRefs) const {
        outClosure.reset();
        std::array<void*, sizeof...(TrackedRefs)> rawRefs = {detail::extractRawGcPtr(trackedRefs)...};
        ClosureRef<Sig> fnHandle{};
        YkStatus st = make_host_closure<Sig>(m_space, std::forward<F>(callable), std::span<void* const>(rawRefs.data(), rawRefs.size()), fnHandle);
        if (st == YK_OK) {
            outClosure = Rooted<ClosureRef<Sig>>(m_space, fnHandle);
        }
        return st;
    }

    template <typename Sig, typename F, typename... TrackedRefs> Rooted<ClosureRef<Sig>> closure(F&& callable, const TrackedRefs&... trackedRefs) const {
        Rooted<ClosureRef<Sig>> out;
        YkStatus st = try_closure<Sig>(out, std::forward<F>(callable), trackedRefs...);
        if (st != YK_OK) {
            throw HostError(st, detail::hostErrorMessage(m_space, st));
        }
        return out;
    }

    template <typename T> YkStatus try_value_root(const T& initialVal, ValueRoot<T>& out) const {
        return ValueRoot<T>::create(m_space, initialVal, out);
    }

    template <typename T> ValueRoot<T> value_root(const T& initialVal) const {
        return ValueRoot<T>(m_space, initialVal);
    }

    template <typename ElemT> YkStatus try_array(std::span<const ElemT> values, Rooted<ArrayRef<ElemT>>& out) const {
        out.reset();
        ArrayRef<ElemT> arr{};
        YkStatus st = make_value_array<ElemT>(m_space, values, arr);
        if (st == YK_OK) {
            out = Rooted<ArrayRef<ElemT>>(m_space, arr);
        }
        return st;
    }

    template <typename ElemT> Rooted<ArrayRef<ElemT>> array(std::span<const ElemT> values) const {
        Rooted<ArrayRef<ElemT>> out;
        YkStatus st = try_array<ElemT>(values, out);
        if (st != YK_OK) {
            throw HostError(st, detail::hostErrorMessage(m_space, st));
        }
        return out;
    }

    Rooted<ArrayRef<uint8_t>> byte_array(std::span<const uint8_t> bytes) const {
        YkArray* raw = yk_byte_array_new(m_space, bytes.empty() ? nullptr : bytes.data(), static_cast<int32_t>(bytes.size()));
        if (raw == nullptr) {
            throw HostError(YK_ERR_OOM, std::string(last_error()));
        }
        return Rooted<ArrayRef<uint8_t>>(m_space, ArrayRef<uint8_t>(raw));
    }

    template <typename ElemT> std::span<const ElemT> array_span_ro(const YkArray* arr) const {
        return ::yk::array_span_ro<ElemT>(m_space, arr);
    }

    template <typename ElemT> std::span<ElemT> array_span_mut(YkArray* arr) const {
        return ::yk::array_span_mut<ElemT>(m_space, arr);
    }

    template <typename NativeT> Rooted<YkNativeHandle*> native_handle(NativeT* ptr, YkFinalizerFn finalizer = nullptr) const {
        YkNativeHandle* h = make_native_handle<NativeT>(m_space, ptr, finalizer);
        if (h == nullptr) {
            throw HostError(YK_ERR_OOM, std::string(last_error()));
        }
        return Rooted<YkNativeHandle*>(m_space, h);
    }

    template <typename NativeT> Rooted<YkNativeHandle*> owned_native_handle(NativeT* ptr) const {
        YkNativeHandle* h = make_owned_native_handle<NativeT>(m_space, ptr);
        if (h == nullptr) {
            throw HostError(YK_ERR_OOM, std::string(last_error()));
        }
        return Rooted<YkNativeHandle*>(m_space, h);
    }

    template <typename T> YkStatus copy_value_to(YkSpace* dstSpace, const T& srcVal, T& dstVal) const {
        detail::SigSpaceScope ykSigScope(m_space);
        std::string sig = HostTypeTrait<std::remove_cvref_t<T>>::sig();
        return yk_space_copy_value(m_space, dstSpace, sig.c_str(), &srcVal, &dstVal);
    }

protected:
    YkSpace* m_space = nullptr;
};

// 拥有 YkSpace* 生命周期的 RAII 空间封装（默认自动注册标准库内部原语白名单，可移动不可拷贝）
class Space : public SpaceRef {
public:
    explicit Space(bool autoRegisterStdNatives = true) : SpaceRef(yk_space_create()) {
        if (m_space == nullptr) {
            throw HostError(YK_ERR_OOM, "yk_space_create returned nullptr");
        }
        if (autoRegisterStdNatives) {
            YkStatus st = yk_space_register_std_natives(m_space);
            if (st != YK_OK) {
                std::string msg = yk_space_last_error(m_space);
                (void)yk_space_destroy(m_space);
                m_space = nullptr;
                throw HostError(st, msg);
            }
        }
    }

    explicit Space(YkSpace* existingOwned) noexcept : SpaceRef(existingOwned) {}

    Space(const Space&) = delete;
    Space& operator=(const Space&) = delete;

    Space(Space&& other) noexcept : SpaceRef(other.m_space) {
        other.m_space = nullptr;
    }

    Space& operator=(Space&& other) noexcept {
        if (this != &other) {
            reset();
            m_space = other.m_space;
            other.m_space = nullptr;
        }
        return *this;
    }

    ~Space() {
        reset();
    }

    SpaceRef view() const noexcept {
        return SpaceRef(m_space);
    }

    YkSpace* release() noexcept {
        YkSpace* tmp = m_space;
        m_space = nullptr;
        return tmp;
    }

    // 销毁空间：失败时保留所有权并返回状态，可在所属线程重试
    YkStatus destroy() noexcept {
        if (m_space != nullptr) {
            YkStatus st = yk_space_destroy(m_space);
            if (st != YK_OK) {
                return st;
            }
            m_space = nullptr;
        }
        return YK_OK;
    }

    void reset(YkSpace* newSpace = nullptr) noexcept {
        YkStatus st = destroy();
        if (st != YK_OK) {
            detail::releaseFailed(st, "yk_space_destroy");
        }
        m_space = newSpace;
    }
};

} // namespace yk

using yk::yk_bind;
