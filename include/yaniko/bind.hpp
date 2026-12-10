#pragma once

#include "yaniko/runtime.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

namespace yk {

namespace detail {

template <typename T> struct AbiParamTrait {
    using CleanT = std::remove_cvref_t<T>;
    using AbiT = CleanT;

    static_assert(std::is_trivially_copyable_v<CleanT>, "yk_bind parameters must be trivially copyable structs/scalars, std::string_view, or runtime pointers");

    static CleanT fromAbi(const AbiT& raw) {
        return raw;
    }
};

template <> struct AbiParamTrait<bool> {
    using AbiT = uint8_t;

    static bool fromAbi(uint8_t raw) {
        return raw != 0u;
    }
};

template <> struct AbiParamTrait<char32_t> {
    using AbiT = uint32_t;

    static char32_t fromAbi(uint32_t raw) {
        return static_cast<char32_t>(raw);
    }
};

template <> struct AbiParamTrait<std::string_view> {
    using AbiT = const YkString*;

    static std::string_view fromAbi(const YkString* str) {
        if (str == nullptr) {
            return {};
        }
        return std::string_view(yk_string_data(str), yk_string_len(str));
    }
};

template <typename R> inline void writeReturnVal(YkSpace* space, void* ret, R&& value) {
    if (ret == nullptr) {
        return;
    }
    using CleanR = std::remove_cvref_t<R>;
    if constexpr (std::is_same_v<CleanR, bool>) {
        uint8_t b = value ? 1u : 0u;
        std::memcpy(ret, &b, sizeof(b));
    } else if constexpr (std::is_same_v<CleanR, char32_t>) {
        uint32_t cp = static_cast<uint32_t>(value);
        std::memcpy(ret, &cp, sizeof(cp));
    } else if constexpr (std::is_same_v<CleanR, std::string> || std::is_same_v<CleanR, std::string_view>) {
        YkString* s = yk_string_new(space, value.data(), static_cast<uint32_t>(value.size()));
        std::memcpy(ret, &s, sizeof(s));
    } else if constexpr (std::is_same_v<CleanR, const char*>) {
        YkString* s = yk_string_from_cstr(space, value);
        std::memcpy(ret, &s, sizeof(s));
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

template <typename TupleT, size_t Index> decltype(auto) readParamAt(const void* args) {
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
    return AbiParamTrait<ParamT>::fromAbi(raw);
}

template <typename FnPtr> struct FuncTraits;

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

template <auto Fn, typename Traits, size_t... Is> void invokeBoundImpl(YkSpace* space, void* args, void* ret, std::index_sequence<Is...>) {
    using TupleT = typename Traits::ArgTuple;
    using RetT = typename Traits::Ret;
    if constexpr (Traits::hasSpaceParam) {
        if constexpr (std::is_void_v<RetT>) {
            (void)ret;
            Fn(space, readParamAt<TupleT, Is>(args)...);
        } else {
            writeReturnVal(space, ret, Fn(space, readParamAt<TupleT, Is>(args)...));
        }
    } else {
        if constexpr (std::is_void_v<RetT>) {
            (void)space;
            (void)ret;
            Fn(readParamAt<TupleT, Is>(args)...);
        } else {
            writeReturnVal(space, ret, Fn(readParamAt<TupleT, Is>(args)...));
        }
    }
}

template <auto Fn> void boundNativeThunk(YkSpace* space, void* args, void* ret) noexcept {
    try {
        using FnPtr = std::decay_t<decltype(Fn)>;
        using Traits = FuncTraits<FnPtr>;
        constexpr size_t arity = std::tuple_size_v<typename Traits::ArgTuple>;
        invokeBoundImpl<Fn, Traits>(space, args, ret, std::make_index_sequence<arity>{});
    } catch (const std::exception& ex) {
        yk_panic(space, (ex.what() != nullptr && ex.what()[0] != '\0') ? ex.what() : "uncaught C++ exception in native callback");
    } catch (...) {
        yk_panic(space, "uncaught C++ exception in native callback");
    }
}

} // namespace detail

template <auto Fn> constexpr YkNativeFn yk_bind() noexcept {
    return &detail::boundNativeThunk<Fn>;
}

} // namespace yk

using yk::yk_bind;
