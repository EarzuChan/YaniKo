#include "c11_host_suite.h"

#include "yaniko/bind.h"
#include "yaniko/runtime.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 纯 C11 宿主测试模块源码（同时编译为 .ykb 与 .ykn 以验证 VM、AOT 文件、AOT 字节与混跑） */
static const char k_c11_dual_mod_src[] = "namespace c11_dual_mod\n"
                                         "\n"
                                         "public struct CVec2(public var x: Float, public var y: Float)\n"
                                         "\n"
                                         "public struct CRect(public var min_pt: CVec2, public var max_pt: CVec2, public var layer: Int?)\n"
                                         "\n"
                                         "public struct CGuardedCounter(public var count: Int, private var edits: Int = 0) {\n"
                                         "    init {\n"
                                         "        if (count < 0) {\n"
                                         "            panic(\"negative counter\")\n"
                                         "        }\n"
                                         "    }\n"
                                         "    public val editCount: Int\n"
                                         "        get() = edits\n"
                                         "    public mutating fun add(delta: Int): Int {\n"
                                         "        count += delta\n"
                                         "        edits += 1\n"
                                         "        return count\n"
                                         "    }\n"
                                         "}\n"
                                         "\n"
                                         "public enum CBlendMode {\n"
                                         "    Opaque,\n"
                                         "    Alpha,\n"
                                         "    Additive\n"
                                         "}\n"
                                         "\n"
                                         "public enum CCommand {\n"
                                         "    Nop,\n"
                                         "    DrawRect(w: Int, h: Long)\n"
                                         "}\n"
                                         "\n"
                                         "public class CWindow(public val title: String, public var size: CVec2) {\n"
                                         "    public var revision: Int = 1\n"
                                         "        private set\n"
                                         "    public var onTick: ((Int) -> Int)? = null\n"
                                         "    public var scaledWidth: Int\n"
                                         "        get() = (size.x * 10.0f).toInt()\n"
                                         "        set(v) {\n"
                                         "            size = CVec2(v.toFloat() / 10.0f, size.y)\n"
                                         "            revision += 1\n"
                                         "        }\n"
                                         "    init {\n"
                                         "        revision += 1\n"
                                         "    }\n"
                                         "    public fun area(): Float = size.x * size.y\n"
                                         "    public fun resize(next: CVec2, note: String): String {\n"
                                         "        size = next\n"
                                         "        revision += 1\n"
                                         "        return title + \":\" + note + \":\" + revision.toString()\n"
                                         "    }\n"
                                         "}\n"
                                         "\n"
                                         "@Native(\"c11.on_init\")\n"
                                         "fun nativeOnInit(): Int\n"
                                         "\n"
                                         "@Native(\"c11.expand_rect\")\n"
                                         "fun nativeExpandRect(r: CRect, pad: Float, blend: CBlendMode): CRect\n"
                                         "\n"
                                         "@Native(\"c11.eval_cmd\")\n"
                                         "fun nativeEvalCmd(cmd: CCommand): Long\n"
                                         "\n"
                                         "@Native(\"c11.res_open\")\n"
                                         "fun nativeResOpen(code: Int): NativeHandle\n"
                                         "\n"
                                         "@Native(\"c11.res_read\")\n"
                                         "fun nativeResRead(h: NativeHandle): Int\n"
                                         "\n"
                                         "@Native(\"c11.res_close\")\n"
                                         "fun nativeResClose(h: NativeHandle): Boolean\n"
                                         "\n"
                                         "@Native(\"c11.forbidden_hit\")\n"
                                         "fun nativeForbiddenHit(): Int\n"
                                         "\n"
                                         "@Native(\"c11.bad_ret_clo\")\n"
                                         "fun nativeBadRetClo(): (Int) -> Int\n"
                                         "\n"
                                         "@Native(\"c11.init_cb\")\n"
                                         "public val INIT_CB: (Int) -> Int\n"
                                         "\n"
                                         "@Native(\"c11.default_vec\")\n"
                                         "public val DEFAULT_VEC: CVec2\n"
                                         "\n"
                                         "@Native(\"c11.app_name\")\n"
                                         "public val APP_NAME: String\n"
                                         "\n"
                                         "@Native(\"c11.main_win\")\n"
                                         "public val MAIN_WIN: CWindow\n"
                                         "\n"
                                         "val initMarker: Int = nativeOnInit()\n"
                                         "val bootSummary: String = APP_NAME + \"|\" + MAIN_WIN.title + \"|\" + ((MAIN_WIN.area() + DEFAULT_VEC.x + DEFAULT_VEC.y).toInt()).toString()\n"
                                         "\n"
                                         "public class CResource : AutoCloseable {\n"
                                         "    private val _h: NativeHandle\n"
                                         "    internal constructor(h: NativeHandle) {\n"
                                         "        _h = h\n"
                                         "    }\n"
                                         "    public fun read(): Int = nativeResRead(_h)\n"
                                         "    public override fun close() {\n"
                                         "        nativeResClose(_h)\n"
                                         "    }\n"
                                         "}\n"
                                         "\n"
                                         "public struct CCompositeHolder(public val label: String, public val win: CWindow)\n"
                                         "\n"
                                         "public enum CCompositeEvent {\n"
                                         "    Idle,\n"
                                         "    Focused(tag: String, win: CWindow)\n"
                                         "}\n"
                                         "\n"
                                         "public struct CCopyBundle(public val name: String, public val bytes: Array<UByte>, public val extent: CVec2)\n"
                                         "\n"
                                         "public fun getBootSummary(): String = bootSummary\n"
                                         "public fun getMainWindow(): CWindow = MAIN_WIN\n"
                                         "public fun isMainWindow(w: CWindow): Boolean = (w === MAIN_WIN)\n"
                                         "\n"
                                         "public fun testRectAndEnumRoundtrip(pad: Float): Long {\n"
                                         "    val r0 = CRect(CVec2(1.0f, 2.0f), CVec2(5.0f, 6.0f), 10)\n"
                                         "    val r1 = nativeExpandRect(r0, pad, CBlendMode.Alpha)\n"
                                         "    val w = (r1.max_pt.x - r1.min_pt.x).toInt()\n"
                                         "    val h = ((r1.max_pt.y - r1.min_pt.y).toInt() + (r1.layer ?: 0)).toLong()\n"
                                         "    return nativeEvalCmd(CCommand.DrawRect(w, h)) + nativeEvalCmd(CCommand.Nop)\n"
                                         "}\n"
                                         "\n"
                                         "public fun useResourceOnce(code: Int): Int {\n"
                                         "    val r = CResource(nativeResOpen(code))\n"
                                         "    val v = r.use { it.read() * 10 }\n"
                                         "    val after = r.read()\n"
                                         "    r.close()\n"
                                         "    return v + (if (after == -1) 3 else 0)\n"
                                         "}\n"
                                         "\n"
                                         "public fun leakUnclosedResource(code: Int): Int {\n"
                                         "    val r = CResource(nativeResOpen(code))\n"
                                         "    return r.read()\n"
                                         "}\n"
                                         "\n"
                                         "public fun processBytes(arr: Array<UByte>): Int {\n"
                                         "    val xs: List<UByte> = arr\n"
                                         "    var acc = xs.size * 100\n"
                                         "    for (b in xs) {\n"
                                         "        acc += b.toInt()\n"
                                         "    }\n"
                                         "    if (arr.size > 0) {\n"
                                         "        arr[0] = (arr[0].toInt() + 9).toUByte()\n"
                                         "    }\n"
                                         "    return acc\n"
                                         "}\n"
                                         "\n"
                                         "public fun processVecArray(arr: Array<CVec2>): Float {\n"
                                         "    var sum = 0.0f\n"
                                         "    for (v in arr) {\n"
                                         "        sum += v.x + v.y\n"
                                         "    }\n"
                                         "    if (arr.size > 1) {\n"
                                         "        arr[1] = CVec2(arr[1].x + 5.0f, arr[1].y + 7.0f)\n"
                                         "    }\n"
                                         "    return sum\n"
                                         "}\n"
                                         "\n"
                                         "public fun makeCompositeHolder(label: String, w: Float, h: Float): CCompositeHolder {\n"
                                         "    return CCompositeHolder(label, CWindow(label + \"_w\", CVec2(w, h)))\n"
                                         "}\n"
                                         "\n"
                                         "public fun readCompositeHolder(h: CCompositeHolder): String {\n"
                                         "    return h.label + \":\" + h.win.title + \":\" + (h.win.area().toInt()).toString()\n"
                                         "}\n"
                                         "\n"
                                         "public fun makeCompositeEvent(tag: String, w: Float, h: Float): CCompositeEvent {\n"
                                         "    return CCompositeEvent.Focused(tag, CWindow(tag + \"_ev\", CVec2(w, h)))\n"
                                         "}\n"
                                         "\n"
                                         "public fun readCompositeEvent(ev: CCompositeEvent): String {\n"
                                         "    return when (ev) {\n"
                                         "        is CCompositeEvent.Idle -> \"idle\"\n"
                                         "        is CCompositeEvent.Focused -> ev.tag + \":\" + ev.win.title + \":\" + (ev.win.area().toInt()).toString()\n"
                                         "    }\n"
                                         "}\n"
                                         "\n"
                                         "public fun makeCopyBundle(name: String, b0: Int, b1: Int, vx: Float, vy: Float): CCopyBundle {\n"
                                         "    val arr = Array<UByte>(2) { i -> if (i == 0) b0.toUByte() else b1.toUByte() }\n"
                                         "    return CCopyBundle(name, arr, CVec2(vx, vy))\n"
                                         "}\n"
                                         "\n"
                                         "public fun inspectCopyBundle(b: CCopyBundle): String {\n"
                                         "    val sum = b.bytes[0].toInt() + b.bytes[1].toInt()\n"
                                         "    return b.name + \"|\" + sum.toString() + \"|\" + ((b.extent.x + b.extent.y).toInt()).toString()\n"
                                         "}\n"
                                         "\n"
                                         "public fun fireWindowTick(w: CWindow, step: Int): Int {\n"
                                         "    val cb = w.onTick\n"
                                         "    return cb?.invoke(step) ?: -1\n"
                                         "}\n"
                                         "\n"
                                         "public fun selectOrderA(v: Int): Int = 1\n"
                                         "public fun selectOrderA(v: Float): Int = 2\n"
                                         "\n"
                                         "public fun selectOrderB(v: Float): Int = 2\n"
                                         "public fun selectOrderB(v: Int): Int = 1\n"
                                         "\n"
                                         "public fun checkScriptSelect(): Int = selectOrderA(42.0f) * 10 + selectOrderB(42.0f)\n"
                                         "\n"
                                         "private fun privSecret(x: Int): Int = nativeForbiddenHit() + x\n"
                                         "internal fun internalSecret(x: Int): Int = nativeForbiddenHit() + x\n"
                                         "@PublishedApi\n"
                                         "internal fun publishedInternalSecret(x: Int): Int = nativeForbiddenHit() + x\n"
                                         "public fun retCheckOnly(x: Int): Int = nativeForbiddenHit() + x\n"
                                         "\n"
                                         "public fun invokeInitCb(x: Int): Int = INIT_CB(x)\n"
                                         "public fun makeAdderClosure(base: Int): (Int) -> Int = { x: Int -> base + x }\n"
                                         "public fun triggerBadNativeRetClo(): Int = nativeBadRetClo()(5)\n";

static const char k_c11_peer_mod_src[] = "namespace c11_peer_mod\n"
                                         "\n"
                                         "import c11_dual_mod.*\n"
                                         "\n"
                                         "public fun peerMeasureMainAndCustom(extra: CWindow): Int {\n"
                                         "    return (MAIN_WIN.area() + extra.area() + DEFAULT_VEC.x).toInt()\n"
                                         "}\n";

const char* c11_host_suite_yk_source(void) {
    return k_c11_dual_mod_src;
}

const char* c11_host_suite_peer_yk_source(void) {
    return k_c11_peer_mod_src;
}

typedef struct CVec2 {
    float x;
    float y;
} CVec2;

YK_DEFINE_VALUE_NULLABLE_TYPE(COptI32, int32_t);

typedef struct CRect {
    CVec2 min_pt;
    CVec2 max_pt;
    COptI32 layer;
} CRect;

typedef enum CBlendMode {
    C_BLEND_OPAQUE = 0,
    C_BLEND_ALPHA = 1,
    C_BLEND_ADDITIVE = 2
} CBlendMode;

typedef struct CCommand {
    int32_t tag;
    union {
        struct {
            int32_t w;
            int64_t h;
        } draw_rect;
    } payload;
} CCommand;

typedef struct C11ResHandle {
    int32_t code;
    int* release_count;
} C11ResHandle;

typedef struct C11ClosureCtx {
    int32_t calls;
    int* destroy_count;
} C11ClosureCtx;

static int g_c11_init_runs = 0;
static int g_c11_res_releases = 0;
static int g_c11_forbidden_hits = 0;

#define C11_CHECK(cond)                                                                                                                                                                                                                        \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            fprintf(stderr, "C11_CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                                                                                                                     \
            return 0;                                                                                                                                                                                                                          \
        }                                                                                                                                                                                                                                      \
    } while (0)

static uint64_t c11_res_tag(void) {
    return yk_bind_native_tag("C11DualResource");
}

static uint64_t c11_other_tag(void) {
    return yk_bind_native_tag("C11OtherResource");
}

static void c11_res_finalizer(void* ptr) {
    C11ResHandle* r = (C11ResHandle*)ptr;
    if (r != NULL) {
        if (r->release_count != NULL) {
            ++(*r->release_count);
        }
        free(r);
    }
}

static void c11_native_on_init(YkSpace* space, void* args, void* ret) {
    (void)space;
    (void)args;
    ++g_c11_init_runs;
    int32_t v = g_c11_init_runs;
    if (ret != NULL) {
        memcpy(ret, &v, sizeof(v));
    }
}

static void c11_native_expand_rect(YkSpace* space, void* args, void* ret) {
    (void)space;
    struct {
        CRect r;
        float pad;
        int32_t blend;
    } a;
    memset(&a, 0, sizeof(a));
    if (args != NULL) {
        memcpy(&a, args, sizeof(a));
    }
    CRect out = a.r;
    out.min_pt.x -= a.pad;
    out.min_pt.y -= a.pad;
    out.max_pt.x += a.pad;
    out.max_pt.y += a.pad;
    if (out.layer.has != 0u) {
        out.layer.value += a.blend * 5;
    }
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void c11_native_eval_cmd(YkSpace* space, void* args, void* ret) {
    (void)space;
    CCommand cmd;
    memset(&cmd, 0, sizeof(cmd));
    if (args != NULL) {
        memcpy(&cmd, args, sizeof(cmd));
    }
    int64_t res = 1LL;
    if (cmd.tag == 1) {
        res = (int64_t)cmd.payload.draw_rect.w * cmd.payload.draw_rect.h;
    }
    if (ret != NULL) {
        memcpy(ret, &res, sizeof(res));
    }
}

static void c11_native_res_open(YkSpace* space, void* args, void* ret) {
    int32_t code = 0;
    if (args != NULL) {
        memcpy(&code, args, sizeof(code));
    }
    C11ResHandle* r = (C11ResHandle*)malloc(sizeof(C11ResHandle));
    r->code = code;
    r->release_count = &g_c11_res_releases;
    YkNativeHandle* h = yk_bind_native_handle_new(space, c11_res_tag(), r, c11_res_finalizer);
    if (ret != NULL) {
        memcpy(ret, &h, sizeof(h));
    }
}

static void c11_native_res_read(YkSpace* space, void* args, void* ret) {
    YkNativeHandle* h = NULL;
    if (args != NULL) {
        memcpy(&h, args, sizeof(h));
    }
    void* raw = NULL;
    const C11ResHandle* r = (YK_NATIVE_HANDLE_GET(space, h, c11_res_tag(), &raw) == YK_OK) ? (const C11ResHandle*)raw : NULL;
    int32_t out = (r != NULL) ? r->code : -1;
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void c11_native_res_close(YkSpace* space, void* args, void* ret) {
    YkNativeHandle* h = NULL;
    if (args != NULL) {
        memcpy(&h, args, sizeof(h));
    }
    void* raw = NULL;
    C11ResHandle* r = (YK_NATIVE_HANDLE_TAKE(space, h, c11_res_tag(), &raw) == YK_OK) ? (C11ResHandle*)raw : NULL;
    uint8_t closed = 0u;
    if (r != NULL) {
        c11_res_finalizer(r);
        closed = 1u;
    }
    if (ret != NULL) {
        memcpy(ret, &closed, sizeof(closed));
    }
}

static void c11_tick_closure_fn(YkSpace* space, void* user_data, const void* const* captured_refs, uint32_t captured_ref_count, void* args, void* ret) {
    C11ClosureCtx* ctx = (C11ClosureCtx*)user_data;
    int32_t step = 0;
    if (args != NULL) {
        memcpy(&step, args, sizeof(step));
    }
    ctx->calls += 1;
    int32_t rev = 0;
    if (captured_ref_count == 1u && captured_refs != NULL && captured_refs[0] != NULL) {
        (void)yk_bind_get_prop_i32(space, "c11_dual_mod.CWindow", captured_refs[0], "revision", &rev);
    }
    int32_t out = step * 100 + ctx->calls * 10 + rev;
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void c11_tick_closure_cleanup(void* user_data) {
    C11ClosureCtx* ctx = (C11ClosureCtx*)user_data;
    if (ctx != NULL) {
        if (ctx->destroy_count != NULL) {
            ++(*ctx->destroy_count);
        }
        free(ctx);
    }
}

static void c11_native_forbidden_hit(YkSpace* space, void* args, void* ret) {
    (void)space;
    (void)args;
    ++g_c11_forbidden_hits;
    int32_t v = g_c11_forbidden_hits;
    if (ret != NULL) {
        memcpy(ret, &v, sizeof(v));
    }
}

static void c11_plus7_i32_closure_fn(YkSpace* space, void* user_data, const void* const* captured_refs, uint32_t captured_ref_count, void* args, void* ret) {
    (void)space;
    (void)user_data;
    (void)captured_refs;
    (void)captured_ref_count;
    int32_t x = 0;
    if (args != NULL) {
        memcpy(&x, args, sizeof(x));
    }
    int32_t out = x + 7;
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void c11_spoof_f32_closure_fn(YkSpace* space, void* user_data, const void* const* captured_refs, uint32_t captured_ref_count, void* args, void* ret) {
    (void)space;
    (void)user_data;
    (void)captured_refs;
    (void)captured_ref_count;
    ++g_c11_forbidden_hits;
    float x = 0.0f;
    if (args != NULL) {
        memcpy(&x, args, sizeof(x));
    }
    float out = x * 2.0f;
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void c11_native_bad_ret_clo(YkSpace* space, void* args, void* ret) {
    (void)args;
    YkClosure* spoofed = NULL;
    (void)YK_HOST_CLOSURE(space, c11_spoof_f32_closure_fn, NULL, NULL, 0u, NULL, &spoofed, YK_SIG_FLOAT, YK_SIG_FLOAT);
    if (ret != NULL) {
        memcpy(ret, &spoofed, sizeof(spoofed));
    }
}

static int bind_all_c11_contracts(YkSpace* space) {
    YK_DEFINE_STRUCT(vec2_spec, CVec2, "c11_dual_mod.CVec2", YK_FIELD(CVec2, x, YK_SIG_FLOAT), YK_FIELD(CVec2, y, YK_SIG_FLOAT));
    YK_DEFINE_STRUCT(rect_spec, CRect, "c11_dual_mod.CRect", YK_FIELD_STRUCT(CRect, CVec2, min_pt, "c11_dual_mod.CVec2"), YK_FIELD_STRUCT(CRect, CVec2, max_pt, "c11_dual_mod.CVec2"),
                     YK_FIELD_T(CRect, COptI32, layer, YK_SIG_NULLABLE(YK_SIG_INT)));
    YK_DEFINE_PAYLOADLESS_ENUM(blend_spec, CBlendMode, "c11_dual_mod.CBlendMode", YK_ENUM_VARIANT0("Opaque", C_BLEND_OPAQUE), YK_ENUM_VARIANT0("Alpha", C_BLEND_ALPHA), YK_ENUM_VARIANT0("Additive", C_BLEND_ADDITIVE));
    YK_DEFINE_ENUM(cmd_spec, CCommand, "c11_dual_mod.CCommand", YK_ENUM_VARIANT0("Nop", 0u),
                   YK_ENUM_VARIANT_INL("DrawRect", 1u, YK_ENUM_PAYLOAD_FIELD(CCommand, payload.draw_rect.w, "w", YK_SIG_INT), YK_ENUM_PAYLOAD_FIELD(CCommand, payload.draw_rect.h, "h", YK_SIG_LONG)));
    YK_DEFINE_CLASS(
        win_spec, "c11_dual_mod.CWindow", YK_CTORS(YK_CTOR(YK_SIG_STRING, "c11_dual_mod.CVec2")),
        YK_PROPS(YK_PROP_RO("title", YK_SIG_STRING), YK_PROP_RW("size", "c11_dual_mod.CVec2"), YK_PROP_RO("revision", YK_SIG_INT), YK_PROP_RW("onTick", YK_SIG_NULLABLE_FN(YK_SIG_INT, YK_SIG_INT)), YK_PROP_RW("scaledWidth", YK_SIG_INT)),
        YK_METHODS(YK_METHOD0("area", YK_SIG_FLOAT), YK_METHOD("resize", YK_SIG_STRING, "c11_dual_mod.CVec2", YK_SIG_STRING)));

    C11_CHECK(yk_space_bind_type(space, &vec2_spec) == YK_OK);
    C11_CHECK(yk_space_bind_type(space, &rect_spec) == YK_OK);
    C11_CHECK(yk_space_bind_type(space, &blend_spec) == YK_OK);
    C11_CHECK(yk_space_bind_type(space, &cmd_spec) == YK_OK);
    C11_CHECK(yk_space_bind_type(space, &win_spec) == YK_OK);

    C11_CHECK(YK_BIND_NATIVE_FN0(space, "c11.on_init", c11_native_on_init, YK_SIG_INT) == YK_OK);
    C11_CHECK(YK_BIND_NATIVE_FN(space, "c11.expand_rect", c11_native_expand_rect, "c11_dual_mod.CRect", "c11_dual_mod.CRect", YK_SIG_FLOAT, "c11_dual_mod.CBlendMode") == YK_OK);
    C11_CHECK(YK_BIND_NATIVE_FN(space, "c11.eval_cmd", c11_native_eval_cmd, YK_SIG_LONG, "c11_dual_mod.CCommand") == YK_OK);
    C11_CHECK(YK_BIND_NATIVE_FN(space, "c11.res_open", c11_native_res_open, YK_SIG_NATIVE_HANDLE, YK_SIG_INT) == YK_OK);
    C11_CHECK(YK_BIND_NATIVE_FN(space, "c11.res_read", c11_native_res_read, YK_SIG_INT, YK_SIG_NATIVE_HANDLE) == YK_OK);
    C11_CHECK(YK_BIND_NATIVE_FN(space, "c11.res_close", c11_native_res_close, YK_SIG_BOOL, YK_SIG_NATIVE_HANDLE) == YK_OK);
    C11_CHECK(YK_BIND_NATIVE_FN0(space, "c11.forbidden_hit", c11_native_forbidden_hit, YK_SIG_INT) == YK_OK);
    C11_CHECK(YK_BIND_NATIVE_FN0(space, "c11.bad_ret_clo", c11_native_bad_ret_clo, YK_SIG_FN(YK_SIG_INT, YK_SIG_INT)) == YK_OK);

    YkClosure* init_cb = NULL;
    C11_CHECK(YK_HOST_CLOSURE(space, c11_plus7_i32_closure_fn, NULL, NULL, 0u, NULL, &init_cb, YK_SIG_INT, YK_SIG_INT) == YK_OK && init_cb != NULL);
    C11_CHECK(yk_space_provide_ref(space, "c11.init_cb", YK_SIG_FN(YK_SIG_INT, YK_SIG_INT), init_cb) == YK_OK);

    CVec2 def_vec = {3.0f, 7.0f};
    CVec2 main_sz = {10.0f, 20.0f};
    C11_CHECK(YK_PROVIDE_VAL(space, "c11.default_vec", "c11_dual_mod.CVec2", def_vec) == YK_OK);
    C11_CHECK(yk_bind_provide_cstr(space, "c11.app_name", "C11App") == YK_OK);
    C11_CHECK(YK_PROVIDE_CONSTRUCT(space, "c11.main_win", "c11_dual_mod.CWindow", YK_ARG_CSTR("Primary"), YK_ARG_VAL("c11_dual_mod.CVec2", main_sz)) == YK_OK);
    return 1;
}

static YkStatus load_c11_mod_for_mode(YkSpace* space, int mode, const uint8_t* mod_ykb, size_t mod_ykb_len, const char* mod_ykn_path, const uint8_t* mod_ykn, size_t mod_ykn_len) {
    if (mode == 0) {
        return yk_space_load_module(space, mod_ykb, mod_ykb_len, NULL, 0u);
    }
    if (mode == 1) {
        return yk_space_load_module_file(space, mod_ykn_path, NULL, 0u);
    }
    return yk_space_load_module(space, mod_ykn, mod_ykn_len, NULL, 0u);
}

static int run_c11_single_mode_checks(int mode, const char* std_ykb_path, const char* std_ykn_path, const uint8_t* mod_ykb, size_t mod_ykb_len, const char* mod_ykn_path, const uint8_t* mod_ykn, size_t mod_ykn_len) {
    YkSpace* sp = yk_space_create();
    C11_CHECK(sp != NULL);
    C11_CHECK(yk_space_get_external_enabled(sp) == 0);
    C11_CHECK(yk_space_register_std_natives(sp) == YK_OK);
    C11_CHECK(yk_space_load_module_file(sp, (mode == 0) ? std_ykb_path : std_ykn_path, NULL, 0u) == YK_OK);
    C11_CHECK(bind_all_c11_contracts(sp) != 0);

    int prev_inits = g_c11_init_runs;
    C11_CHECK(load_c11_mod_for_mode(sp, mode, mod_ykb, mod_ykb_len, mod_ykn_path, mod_ykn, mod_ykn_len) == YK_OK);
    C11_CHECK(g_c11_init_runs == prev_inits + 1);

    /* 1. 验证 @Native val 与同模块延迟构造计划物化结果及引用同一性 */
    YkString* summary = NULL;
    C11_CHECK(YK_CALL_FUNC0(sp, "c11_dual_mod", "getBootSummary", YK_SIG_STRING, &summary) == YK_OK);
    C11_CHECK(summary != NULL && strcmp(yk_string_data(summary), "C11App|Primary|210") == 0);

    void* main_win = NULL;
    C11_CHECK(YK_CALL_FUNC0(sp, "c11_dual_mod", "getMainWindow", "c11_dual_mod.CWindow", &main_win) == YK_OK && main_win != NULL);
    yk_root_add(sp, main_win);
    uint8_t is_same = 0u;
    C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "isMainWindow", YK_SIG_BOOL, &main_win, &is_same, "c11_dual_mod.CWindow") == YK_OK && is_same == 1u);
    yk_root_remove(sp, main_win);

    /* 2. 验证嵌套 struct、值可空 Int?、无载荷 enum 与带载荷 enum 零拷贝往返 */
    float pad = 2.0f;
    int64_t cmd_total = 0;
    C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "testRectAndEnumRoundtrip", YK_SIG_LONG, &pad, &cmd_total, YK_SIG_FLOAT) == YK_OK);
    /* r0=(1,2)-(5,6), pad=2 -> (-1,0)-(7,8) => w=8, dy=8, layer=10+5=15 => h=23; 8*23 + 1 = 185 */
    C11_CHECK(cmd_total == 185LL);

    /* 3. 验证纯 C11 构造 public class、自定义访问器读写、只读保护与实例方法调用 */
    YkString* sub_title = yk_string_from_cstr(sp, "Inspector");
    yk_root_add(sp, sub_title);
    struct {
        YkString* title;
        CVec2 size;
    } win_ctor_args = {sub_title, {4.0f, 5.0f}};
    void* sub_win = NULL;
    C11_CHECK(YK_CONSTRUCT(sp, "c11_dual_mod.CWindow", &win_ctor_args, &sub_win, YK_SIG_STRING, "c11_dual_mod.CVec2") == YK_OK && sub_win != NULL);
    yk_root_remove(sp, sub_title);
    yk_root_add(sp, sub_win);

    float area = 0.0f;
    int32_t scaled_w = 0;
    int32_t rev = 0;
    C11_CHECK(YK_CALL_METHOD0(sp, "c11_dual_mod.CWindow", sub_win, "area", YK_SIG_FLOAT, &area) == YK_OK && area == 20.0f);
    C11_CHECK(yk_bind_get_prop_i32(sp, "c11_dual_mod.CWindow", sub_win, "scaledWidth", &scaled_w) == YK_OK && scaled_w == 40);
    C11_CHECK(yk_bind_set_prop_i32(sp, "c11_dual_mod.CWindow", sub_win, "scaledWidth", 80) == YK_OK);
    C11_CHECK(YK_CALL_METHOD0(sp, "c11_dual_mod.CWindow", sub_win, "area", YK_SIG_FLOAT, &area) == YK_OK && area == 40.0f);
    C11_CHECK(yk_bind_get_prop_i32(sp, "c11_dual_mod.CWindow", sub_win, "revision", &rev) == YK_OK && rev == 3);
    C11_CHECK(yk_bind_set_prop_cstr(sp, "c11_dual_mod.CWindow", sub_win, "title", "Nope") == YK_ERR_DENIED);
    C11_CHECK(yk_bind_set_prop_i32(sp, "c11_dual_mod.CWindow", sub_win, "revision", 99) == YK_ERR_DENIED);

    YkString* note_str = yk_string_from_cstr(sp, "fit");
    yk_root_add(sp, note_str);
    struct {
        CVec2 next;
        YkString* note;
    } resize_args = {{6.0f, 10.0f}, note_str};
    YkString* resize_out = NULL;
    C11_CHECK(YK_CALL_METHOD(sp, "c11_dual_mod.CWindow", sub_win, "resize", YK_SIG_STRING, &resize_args, &resize_out, "c11_dual_mod.CVec2", YK_SIG_STRING) == YK_OK);
    yk_root_remove(sp, note_str);
    C11_CHECK(resize_out != NULL && strcmp(yk_string_data(resize_out), "Inspector:fit:4") == 0);

    /* 4. 验证带私有字段与 init 块的非 POD public struct 经导出入口构造、属性修改与 mutating 方法原地回写 */
    uint8_t counter_buf[32] = {0};
    int32_t bad_init[2] = {-5, 0};
    C11_CHECK(YK_CONSTRUCT(sp, "c11_dual_mod.CGuardedCounter", bad_init, counter_buf, YK_SIG_INT, YK_SIG_INT) == YK_ERR_PANIC);
    int32_t good_init[2] = {12, 0};
    C11_CHECK(YK_CONSTRUCT(sp, "c11_dual_mod.CGuardedCounter", good_init, counter_buf, YK_SIG_INT, YK_SIG_INT) == YK_OK);
    int32_t delta = 8;
    int32_t next_cnt = 0;
    int32_t edits = 0;
    C11_CHECK(YK_CALL_METHOD(sp, "c11_dual_mod.CGuardedCounter", counter_buf, "add", YK_SIG_INT, &delta, &next_cnt, YK_SIG_INT) == YK_OK && next_cnt == 20);
    C11_CHECK(yk_bind_get_prop_i32(sp, "c11_dual_mod.CGuardedCounter", counter_buf, "editCount", &edits) == YK_OK && edits == 1);

    /* 5. 验证 NativeHandle 唯一释放权与跨类型标签隔离 */
    g_c11_res_releases = 0;
    int32_t code1 = 7;
    int32_t res_out = 0;
    C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "useResourceOnce", YK_SIG_INT, &code1, &res_out, YK_SIG_INT) == YK_OK && res_out == 73);
    C11_CHECK(g_c11_res_releases == 1);
    yk_gc_collect(sp);
    C11_CHECK(g_c11_res_releases == 1);

    int32_t code2 = 9;
    C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "leakUnclosedResource", YK_SIG_INT, &code2, &res_out, YK_SIG_INT) == YK_OK && res_out == 9);
    yk_gc_collect(sp);
    C11_CHECK(g_c11_res_releases == 2);

    int dummy_other = 55;
    YkNativeHandle* other_h = yk_bind_native_handle_new(sp, c11_other_tag(), &dummy_other, NULL);
    C11_CHECK(other_h != NULL);
    void* other_raw = &dummy_other;
    C11_CHECK(YK_NATIVE_HANDLE_GET(sp, other_h, c11_res_tag(), &other_raw) == YK_ERR_INVALID_ARG && other_raw == NULL);
    C11_CHECK(YK_NATIVE_HANDLE_TAKE(sp, other_h, c11_res_tag(), &other_raw) == YK_ERR_INVALID_ARG && other_raw == NULL);
    C11_CHECK(YK_NATIVE_HANDLE_TAKE(sp, other_h, c11_other_tag(), &other_raw) == YK_OK && other_raw == &dummy_other);

    /* 6. 验证纯值 Array<UByte> 与 Array<CVec2> 零拷贝读写，以及含 GC 引用数组拒绝 */
    const uint8_t init_bytes[3] = {1u, 2u, 3u};
    YkArray* byte_arr = yk_byte_array_new(sp, init_bytes, 3);
    C11_CHECK(byte_arr != NULL);
    yk_root_add(sp, byte_arr);
    int32_t byte_res = 0;
    C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "processBytes", YK_SIG_INT, &byte_arr, &byte_res, YK_SIG_ARRAY(YK_SIG_UBYTE)) == YK_OK && byte_res == 306);
    size_t byte_cnt = 0u;
    uint8_t* byte_mut = YK_ARRAY_DATA_MUT(uint8_t, sp, byte_arr, YK_SIG_UBYTE, &byte_cnt);
    C11_CHECK(byte_mut != NULL && byte_cnt == 3u && byte_mut[0] == 10u);
    byte_mut[2] = 50u;
    C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "processBytes", YK_SIG_INT, &byte_arr, &byte_res, YK_SIG_ARRAY(YK_SIG_UBYTE)) == YK_OK && byte_res == (300 + 10 + 2 + 50));
    yk_root_remove(sp, byte_arr);

    const CVec2 init_vecs[2] = {{1.5f, 2.5f}, {3.0f, 4.0f}};
    YkArray* vec_arr = NULL;
    C11_CHECK(YK_ARRAY_NEW_VALUES(sp, "c11_dual_mod.CVec2", 2, init_vecs, &vec_arr) == YK_OK && vec_arr != NULL);
    yk_root_add(sp, vec_arr);
    float vec_sum = 0.0f;
    C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "processVecArray", YK_SIG_FLOAT, &vec_arr, &vec_sum, YK_SIG_ARRAY("c11_dual_mod.CVec2")) == YK_OK && vec_sum == 11.0f);
    size_t vec_cnt = 0u;
    const CVec2* vec_ro = YK_ARRAY_DATA_RO(CVec2, sp, vec_arr, "c11_dual_mod.CVec2", &vec_cnt);
    C11_CHECK(vec_ro != NULL && vec_cnt == 2u && vec_ro[1].x == 8.0f && vec_ro[1].y == 11.0f);
    yk_root_remove(sp, vec_arr);

    YkArray* denied_arr = NULL;
    C11_CHECK(YK_ARRAY_NEW_VALUES(sp, YK_SIG_STRING, 2, NULL, &denied_arr) == YK_ERR_DENIED);
    C11_CHECK(YK_ARRAY_NEW_VALUES(sp, "c11_dual_mod.CWindow", 2, NULL, &denied_arr) == YK_ERR_DENIED);

    /* 7. 验证 YkValueRoot 保活含嵌套 GC 引用的 struct 与 enum */
    uint8_t holder_buf[64] = {0};
    uint8_t event_buf[64] = {0};
    YkValueRoot* holder_root = NULL;
    YkValueRoot* event_root = NULL;
    {
        YkString* h_lbl = yk_string_from_cstr(sp, "Hold");
        yk_root_add(sp, h_lbl);
        struct {
            YkString* lbl;
            float w;
            float h;
        } mk_args = {h_lbl, 3.0f, 9.0f};
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "makeCompositeHolder", "c11_dual_mod.CCompositeHolder", &mk_args, holder_buf, YK_SIG_STRING, YK_SIG_FLOAT, YK_SIG_FLOAT) == YK_OK);
        C11_CHECK(yk_value_root_create(sp, "c11_dual_mod.CCompositeHolder", holder_buf, &holder_root) == YK_OK);
        memset(holder_buf, 0, sizeof(holder_buf));

        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "makeCompositeEvent", "c11_dual_mod.CCompositeEvent", &mk_args, event_buf, YK_SIG_STRING, YK_SIG_FLOAT, YK_SIG_FLOAT) == YK_OK);
        C11_CHECK(yk_value_root_create(sp, "c11_dual_mod.CCompositeEvent", event_buf, &event_root) == YK_OK);
        memset(event_buf, 0, sizeof(event_buf));
        yk_root_remove(sp, h_lbl);
    }

    int prev_stress = yk_space_get_gc_stress(sp);
    yk_space_set_gc_stress(sp, 1);
    for (int i = 0; i < 4; ++i) {
        (void)yk_string_from_cstr(sp, "c11_stress_churn");
        yk_gc_collect(sp);
    }
    yk_space_set_gc_stress(sp, prev_stress);

    YkString* holder_str = NULL;
    YkString* event_str = NULL;
    C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "readCompositeHolder", YK_SIG_STRING, (void*)yk_value_root_get(holder_root), &holder_str, "c11_dual_mod.CCompositeHolder") == YK_OK);
    C11_CHECK(holder_str != NULL && strcmp(yk_string_data(holder_str), "Hold:Hold_w:27") == 0);
    C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "readCompositeEvent", YK_SIG_STRING, (void*)yk_value_root_get(event_root), &event_str, "c11_dual_mod.CCompositeEvent") == YK_OK);
    C11_CHECK(event_str != NULL && strcmp(yk_string_data(event_str), "Hold:Hold_ev:27") == 0);
    yk_value_root_destroy(holder_root);
    yk_value_root_destroy(event_root);

    /* 8. 验证跨空间深拷贝 yk_space_copy_value 与引用类型拒绝 */
    {
        YkSpace* dst_sp = yk_space_create();
        C11_CHECK(dst_sp != NULL);
        C11_CHECK(yk_space_register_std_natives(dst_sp) == YK_OK);
        C11_CHECK(yk_space_load_module_file(dst_sp, (mode == 0) ? std_ykb_path : std_ykn_path, NULL, 0u) == YK_OK);
        C11_CHECK(bind_all_c11_contracts(dst_sp) != 0);
        C11_CHECK(load_c11_mod_for_mode(dst_sp, mode, mod_ykb, mod_ykb_len, mod_ykn_path, mod_ykn, mod_ykn_len) == YK_OK);

        YkString* b_name = yk_string_from_cstr(sp, "Bundle");
        yk_root_add(sp, b_name);
        struct {
            YkString* name;
            int32_t b0;
            int32_t b1;
            float vx;
            float vy;
        } b_args = {b_name, 11, 29, 4.0f, 8.0f};
        uint8_t src_bundle[64] = {0};
        uint8_t dst_bundle[64] = {0};
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "makeCopyBundle", "c11_dual_mod.CCopyBundle", &b_args, src_bundle, YK_SIG_STRING, YK_SIG_INT, YK_SIG_INT, YK_SIG_FLOAT, YK_SIG_FLOAT) == YK_OK);
        yk_root_remove(sp, b_name);
        YkValueRoot* src_root = NULL;
        C11_CHECK(yk_value_root_create(sp, "c11_dual_mod.CCopyBundle", src_bundle, &src_root) == YK_OK);
        C11_CHECK(yk_space_copy_value(sp, dst_sp, "c11_dual_mod.CCopyBundle", yk_value_root_get(src_root), dst_bundle) == YK_OK);
        yk_value_root_destroy(src_root);

        YkValueRoot* dst_root = NULL;
        C11_CHECK(yk_value_root_create(dst_sp, "c11_dual_mod.CCopyBundle", dst_bundle, &dst_root) == YK_OK);
        yk_gc_collect(dst_sp);
        YkString* bundle_info = NULL;
        C11_CHECK(YK_CALL_FUNC(dst_sp, "c11_dual_mod", "inspectCopyBundle", YK_SIG_STRING, (void*)yk_value_root_get(dst_root), &bundle_info, "c11_dual_mod.CCopyBundle") == YK_OK);
        C11_CHECK(bundle_info != NULL && strcmp(yk_string_data(bundle_info), "Bundle|40|12") == 0);

        void* out_denied = NULL;
        C11_CHECK(yk_space_copy_value(sp, dst_sp, "c11_dual_mod.CWindow", &sub_win, &out_denied) == YK_ERR_DENIED);
        yk_value_root_destroy(dst_root);
        yk_space_destroy(dst_sp);
    }

    /* 9. 验证 YK_HOST_CLOSURE 有状态宿主闭包与 CWindow <-> YkClosure 双向引用环 GC 回收 */
    int closure_destroys = 0;
    C11ClosureCtx* ctx = (C11ClosureCtx*)calloc(1u, sizeof(C11ClosureCtx));
    ctx->calls = 0;
    ctx->destroy_count = &closure_destroys;
    void* tracked[1] = {sub_win};
    YkClosure* tick_clo = NULL;
    C11_CHECK(YK_HOST_CLOSURE(sp, c11_tick_closure_fn, ctx, c11_tick_closure_cleanup, 1u, tracked, &tick_clo, YK_SIG_INT, YK_SIG_INT) == YK_OK && tick_clo != NULL);
    C11_CHECK(yk_bind_set_prop(sp, "c11_dual_mod.CWindow", sub_win, "onTick", YK_SIG_NULLABLE_FN(YK_SIG_INT, YK_SIG_INT), &tick_clo) == YK_OK);
    tick_clo = NULL;

    struct {
        void* win;
        int32_t step;
    } fire_args = {sub_win, 3};
    int32_t tick_res = 0;
    C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "fireWindowTick", YK_SIG_INT, &fire_args, &tick_res, "c11_dual_mod.CWindow", YK_SIG_INT) == YK_OK);
    /* step=3*100 + calls=1*10 + revision=4 = 314 */
    C11_CHECK(tick_res == 314);

    yk_root_remove(sp, sub_win);
    sub_win = NULL;
    yk_gc_collect(sp);
    C11_CHECK(closure_destroys == 1);

    /* 10. R01 纯 C11 重载选择（与声明顺序无关）、非 public / 返回错配零执行拦截、显式 YkFuncHandle 生命周期与跨空间拒绝 */
    {
        float farg = 42.0f;
        int32_t iarg = 42;
        int32_t sel_out = 0;
        int32_t script_sel = 0;
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "selectOrderA", YK_SIG_INT, &farg, &sel_out, YK_SIG_FLOAT) == YK_OK && sel_out == 2);
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "selectOrderB", YK_SIG_INT, &farg, &sel_out, YK_SIG_FLOAT) == YK_OK && sel_out == 2);
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "selectOrderA", YK_SIG_INT, &iarg, &sel_out, YK_SIG_INT) == YK_OK && sel_out == 1);
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "selectOrderB", YK_SIG_INT, &iarg, &sel_out, YK_SIG_INT) == YK_OK && sel_out == 1);
        C11_CHECK(YK_CALL_FUNC0(sp, "c11_dual_mod", "checkScriptSelect", YK_SIG_INT, &script_sel) == YK_OK && script_sel == 22);

        YkFuncHandle* h_sel_a = NULL;
        YkFuncHandle* h_sel_b = NULL;
        C11_CHECK(YK_RESOLVE_FUNC(sp, "c11_dual_mod", "selectOrderA", YK_SIG_INT, &h_sel_a, YK_SIG_FLOAT) == YK_OK && h_sel_a != NULL);
        C11_CHECK(YK_RESOLVE_FUNC(sp, "c11_dual_mod", "c11_dual_mod.selectOrderB", YK_SIG_INT, &h_sel_b, YK_SIG_FLOAT) == YK_OK && h_sel_b != NULL);
        sel_out = 0;
        C11_CHECK(yk_func_handle_call(sp, h_sel_a, &farg, &sel_out) == YK_OK && sel_out == 2);
        sel_out = 0;
        C11_CHECK(yk_func_handle_call(sp, h_sel_b, &farg, &sel_out) == YK_OK && sel_out == 2);

        /* 跨空间调用或释放句柄必须返回 YK_ERR_INVALID_ARG 且不破坏原空间句柄 */
        YkSpace* other_sp = yk_space_create();
        C11_CHECK(other_sp != NULL);
        C11_CHECK(yk_func_handle_call(other_sp, h_sel_a, &farg, &sel_out) == YK_ERR_INVALID_ARG);
        C11_CHECK(yk_func_handle_release(other_sp, h_sel_a) == YK_ERR_INVALID_ARG);
        sel_out = 0;
        C11_CHECK(yk_func_handle_call(sp, h_sel_a, &farg, &sel_out) == YK_OK && sel_out == 2);
        C11_CHECK(yk_func_handle_release(sp, h_sel_a) == YK_OK);
        C11_CHECK(yk_func_handle_release(sp, h_sel_a) == YK_ERR_INVALID_ARG);
        C11_CHECK(yk_func_handle_release(sp, h_sel_b) == YK_OK);
        C11_CHECK(YK_UNBIND_CALL(sp, "c11_dual_mod", "selectOrderA", YK_SIG_INT, YK_SIG_FLOAT) == YK_OK);
        C11_CHECK(YK_UNBIND_CALL(sp, "c11_dual_mod", "selectOrderA", YK_SIG_INT, YK_SIG_FLOAT) == YK_ERR_NOT_FOUND);

        /* private / internal / @PublishedApi internal / 返回错配 / 参数错配 / 不存在名字：断言函数体绝对未执行 */
        g_c11_forbidden_hits = 0;
        int32_t probe_x = 9;
        int32_t probe_out = 0;
        float bad_ret_out = 0.0f;
        YkFuncHandle* bad_h = NULL;
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "privSecret", YK_SIG_INT, &probe_x, &probe_out, YK_SIG_INT) == YK_ERR_DENIED);
        C11_CHECK(YK_RESOLVE_FUNC(sp, "c11_dual_mod", "privSecret", YK_SIG_INT, &bad_h, YK_SIG_INT) == YK_ERR_DENIED && bad_h == NULL);
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "internalSecret", YK_SIG_INT, &probe_x, &probe_out, YK_SIG_INT) == YK_ERR_DENIED);
        C11_CHECK(YK_RESOLVE_FUNC(sp, "c11_dual_mod", "internalSecret", YK_SIG_INT, &bad_h, YK_SIG_INT) == YK_ERR_DENIED && bad_h == NULL);
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "publishedInternalSecret", YK_SIG_INT, &probe_x, &probe_out, YK_SIG_INT) == YK_ERR_DENIED);
        C11_CHECK(YK_RESOLVE_FUNC(sp, "c11_dual_mod", "publishedInternalSecret", YK_SIG_INT, &bad_h, YK_SIG_INT) == YK_ERR_DENIED && bad_h == NULL);
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "retCheckOnly", YK_SIG_FLOAT, &probe_x, &bad_ret_out, YK_SIG_INT) == YK_ERR_INVALID_ARG);
        C11_CHECK(YK_RESOLVE_FUNC(sp, "c11_dual_mod", "retCheckOnly", YK_SIG_FLOAT, &bad_h, YK_SIG_INT) == YK_ERR_INVALID_ARG && bad_h == NULL);
        YkString* dummy_str = yk_string_from_cstr(sp, "x");
        yk_root_add(sp, dummy_str);
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "selectOrderA", YK_SIG_INT, &dummy_str, &probe_out, YK_SIG_STRING) == YK_ERR_INVALID_ARG);
        yk_root_remove(sp, dummy_str);
        C11_CHECK(YK_CALL_FUNC0(sp, "c11_dual_mod", "noSuchExportedFn", YK_SIG_INT, &probe_out) == YK_ERR_NOT_FOUND);
        C11_CHECK(g_c11_forbidden_hits == 0);

        /* 11. R03 纯 C11 闭包真实签名核验、跨空间拒绝与 @Native 返回伪造闭包拦截 */
        int32_t cb_in = 10;
        int32_t cb_out = 0;
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "invokeInitCb", YK_SIG_INT, &cb_in, &cb_out, YK_SIG_INT) == YK_OK && cb_out == 17);

        int32_t add_base = 30;
        YkClosure* adder_clo = NULL;
        C11_CHECK(YK_CALL_FUNC(sp, "c11_dual_mod", "makeAdderClosure", YK_SIG_FN(YK_SIG_INT, YK_SIG_INT), &add_base, &adder_clo, YK_SIG_INT) == YK_OK && adder_clo != NULL);
        yk_root_add(sp, adder_clo);
        int32_t add_arg = 12;
        int32_t add_res = 0;
        C11_CHECK(YK_CLOSURE_CALL(sp, adder_clo, YK_SIG_INT, &add_arg, &add_res, YK_SIG_INT) == YK_OK && add_res == 42);

        float spoof_f_in = 12.0f;
        float spoof_f_out = 0.0f;
        C11_CHECK(YK_CLOSURE_CALL(sp, adder_clo, YK_SIG_FLOAT, &spoof_f_in, &spoof_f_out, YK_SIG_FLOAT) == YK_ERR_INVALID_ARG);
        C11_CHECK(YK_CLOSURE_CALL(sp, adder_clo, YK_SIG_FLOAT, &add_arg, &spoof_f_out, YK_SIG_INT) == YK_ERR_INVALID_ARG);
        C11_CHECK(YK_CLOSURE_CALL(other_sp, adder_clo, YK_SIG_INT, &add_arg, &add_res, YK_SIG_INT) == YK_ERR_INVALID_ARG);
        yk_root_remove(sp, adder_clo);

        int32_t bad_ret_res = 0;
        C11_CHECK(YK_CALL_FUNC0(sp, "c11_dual_mod", "triggerBadNativeRetClo", YK_SIG_INT, &bad_ret_res) == YK_ERR_PANIC);
        C11_CHECK(g_c11_forbidden_hits == 0);
        C11_CHECK(strstr(yk_space_last_error(sp), "closure signature mismatch") != NULL);

        yk_space_destroy(other_sp);
    }

    yk_space_destroy(sp);
    return 1;
}

static int run_c11_mismatch_checks(int mode, const char* std_ykb_path, const char* std_ykn_path, const uint8_t* mod_ykb, size_t mod_ykb_len, const char* mod_ykn_path, const uint8_t* mod_ykn, size_t mod_ykn_len) {
    /* 1. 字段偏移/类型错配：必须在 init_fn 运行前拒绝 */
    {
        YkSpace* sp = yk_space_create();
        C11_CHECK(yk_space_register_std_natives(sp) == YK_OK);
        C11_CHECK(yk_space_load_module_file(sp, (mode == 0) ? std_ykb_path : std_ykn_path, NULL, 0u) == YK_OK);
        C11_CHECK(bind_all_c11_contracts(sp) != 0);
        /* 故意将 CRect.layer (Int?) 错绑为非空 Int */
        YK_DEFINE_STRUCT(bad_rect_spec, CRect, "c11_dual_mod.CRect", YK_FIELD_STRUCT(CRect, CVec2, min_pt, "c11_dual_mod.CVec2"), YK_FIELD_STRUCT(CRect, CVec2, max_pt, "c11_dual_mod.CVec2"), YK_FIELD_T(CRect, COptI32, layer, YK_SIG_INT));
        C11_CHECK(yk_space_bind_type(sp, &bad_rect_spec) == YK_OK);
        int before = g_c11_init_runs;
        C11_CHECK(load_c11_mod_for_mode(sp, mode, mod_ykb, mod_ykb_len, mod_ykn_path, mod_ykn, mod_ykn_len) == YK_ERR_BAD_MODULE);
        C11_CHECK(g_c11_init_runs == before);
        C11_CHECK(strstr(yk_space_last_error(sp), "layer") != NULL);
        yk_space_destroy(sp);
    }

    /* 2. 带 init 与 private 字段的非 POD struct 企图裸绑：必须在 init_fn 运行前拒绝 */
    {
        typedef struct FakeCounter {
            int32_t count;
        } FakeCounter;
        YkSpace* sp = yk_space_create();
        C11_CHECK(yk_space_register_std_natives(sp) == YK_OK);
        C11_CHECK(yk_space_load_module_file(sp, (mode == 0) ? std_ykb_path : std_ykn_path, NULL, 0u) == YK_OK);
        C11_CHECK(bind_all_c11_contracts(sp) != 0);
        YK_DEFINE_STRUCT(bad_pod_spec, FakeCounter, "c11_dual_mod.CGuardedCounter", YK_FIELD(FakeCounter, count, YK_SIG_INT));
        C11_CHECK(yk_space_bind_type(sp, &bad_pod_spec) == YK_OK);
        int before = g_c11_init_runs;
        C11_CHECK(load_c11_mod_for_mode(sp, mode, mod_ykb, mod_ykb_len, mod_ykn_path, mod_ykn, mod_ykn_len) == YK_ERR_BAD_MODULE);
        C11_CHECK(g_c11_init_runs == before);
        yk_space_destroy(sp);
    }

    /* 3. 只读 val 属性被绑为 YK_PROP_RW：必须在 init_fn 运行前拒绝 */
    {
        YkSpace* sp = yk_space_create();
        C11_CHECK(yk_space_register_std_natives(sp) == YK_OK);
        C11_CHECK(yk_space_load_module_file(sp, (mode == 0) ? std_ykb_path : std_ykn_path, NULL, 0u) == YK_OK);
        C11_CHECK(bind_all_c11_contracts(sp) != 0);
        YK_DEFINE_CLASS(bad_win_spec, "c11_dual_mod.CWindow", YK_NO_CTORS, YK_PROPS(YK_PROP_RW("title", YK_SIG_STRING)), YK_NO_METHODS);
        C11_CHECK(yk_space_bind_type(sp, &bad_win_spec) == YK_OK);
        int before = g_c11_init_runs;
        C11_CHECK(load_c11_mod_for_mode(sp, mode, mod_ykb, mod_ykb_len, mod_ykn_path, mod_ykn, mod_ykn_len) == YK_ERR_BAD_MODULE);
        C11_CHECK(g_c11_init_runs == before);
        C11_CHECK(strstr(yk_space_last_error(sp), "read-only") != NULL);
        yk_space_destroy(sp);
    }

    /* 4. @Native 函数签名错配：必须在 init_fn 运行前拒绝 */
    {
        YkSpace* sp = yk_space_create();
        C11_CHECK(yk_space_register_std_natives(sp) == YK_OK);
        C11_CHECK(yk_space_load_module_file(sp, (mode == 0) ? std_ykb_path : std_ykn_path, NULL, 0u) == YK_OK);
        C11_CHECK(bind_all_c11_contracts(sp) != 0);
        C11_CHECK(YK_BIND_NATIVE_FN0(sp, "c11.on_init", c11_native_on_init, YK_SIG_STRING) == YK_OK);
        int before = g_c11_init_runs;
        C11_CHECK(load_c11_mod_for_mode(sp, mode, mod_ykb, mod_ykb_len, mod_ykn_path, mod_ykn, mod_ykn_len) == YK_ERR_BAD_MODULE);
        C11_CHECK(g_c11_init_runs == before);
        yk_space_destroy(sp);
    }

    /* 5. R03 将 Float -> Float 宿主闭包冒充 Fn(Int)->Int 注入 @Native val（provide_ref / provide_val）：必须在初始化前拒绝 */
    {
        YkSpace* sp = yk_space_create();
        C11_CHECK(yk_space_register_std_natives(sp) == YK_OK);
        C11_CHECK(yk_space_load_module_file(sp, (mode == 0) ? std_ykb_path : std_ykn_path, NULL, 0u) == YK_OK);
        YkClosure* bad_float_clo = NULL;
        C11_CHECK(YK_HOST_CLOSURE(sp, c11_spoof_f32_closure_fn, NULL, NULL, 0u, NULL, &bad_float_clo, YK_SIG_FLOAT, YK_SIG_FLOAT) == YK_OK && bad_float_clo != NULL);
        yk_root_add(sp, bad_float_clo);
        g_c11_forbidden_hits = 0;
        C11_CHECK(yk_space_provide_ref(sp, "c11.init_cb", YK_SIG_FN(YK_SIG_INT, YK_SIG_INT), bad_float_clo) == YK_ERR_INVALID_ARG);
        C11_CHECK(strstr(yk_space_last_error(sp), "closure signature mismatch") != NULL);
        C11_CHECK(yk_space_provide_val(sp, "c11.init_cb", YK_SIG_FN(YK_SIG_INT, YK_SIG_INT), &bad_float_clo, sizeof(bad_float_clo)) == YK_ERR_INVALID_ARG);
        C11_CHECK(strstr(yk_space_last_error(sp), "closure signature mismatch") != NULL);
        int before = g_c11_init_runs;
        /* 由于伪造闭包未写入提供表，缺少 c11.init_cb 提供项，模块在 init_fn 运行前即被拒绝 */
        C11_CHECK(load_c11_mod_for_mode(sp, mode, mod_ykb, mod_ykb_len, mod_ykn_path, mod_ykn, mod_ykn_len) != YK_OK);
        C11_CHECK(g_c11_init_runs == before);
        C11_CHECK(g_c11_forbidden_hits == 0);
        yk_root_remove(sp, bad_float_clo);
        yk_space_destroy(sp);
    }
    return 1;
}

int run_c11_dual_mode_host_suite(const char* std_ykb_path, const char* std_ykn_path, const uint8_t* mod_ykb, size_t mod_ykb_len, const char* mod_ykn_path, const uint8_t* mod_ykn, size_t mod_ykn_len, const uint8_t* peer_ykb,
                                 size_t peer_ykb_len, const uint8_t* peer_ykn, size_t peer_ykn_len) {
    /* 覆盖 0=VM(.ykb)、1=AOT文件(.ykn)、2=AOT字节(.ykn) */
    for (int mode = 0; mode < 3; ++mode) {
        C11_CHECK(run_c11_single_mode_checks(mode, std_ykb_path, std_ykn_path, mod_ykb, mod_ykb_len, mod_ykn_path, mod_ykn, mod_ykn_len) != 0);
        C11_CHECK(run_c11_mismatch_checks(mode, std_ykb_path, std_ykn_path, mod_ykb, mod_ykb_len, mod_ykn_path, mod_ykn, mod_ykn_len) != 0);
    }

    /* 覆盖纯 C11 宿主下的双模混跑（AOT 上游 + VM 下游，以及 VM 上游 + AOT 下游） */
    for (int dir = 0; dir < 2; ++dir) {
        YkSpace* sp = yk_space_create();
        C11_CHECK(sp != NULL);
        C11_CHECK(yk_space_register_std_natives(sp) == YK_OK);
        C11_CHECK(yk_space_load_module_file(sp, std_ykn_path, NULL, 0u) == YK_OK);
        C11_CHECK(bind_all_c11_contracts(sp) != 0);
        if (dir == 0) {
            C11_CHECK(yk_space_load_module(sp, mod_ykn, mod_ykn_len, NULL, 0u) == YK_OK);
            C11_CHECK(yk_space_load_module(sp, peer_ykb, peer_ykb_len, NULL, 0u) == YK_OK);
        } else {
            C11_CHECK(yk_space_load_module(sp, mod_ykb, mod_ykb_len, NULL, 0u) == YK_OK);
            C11_CHECK(yk_space_load_module(sp, peer_ykn, peer_ykn_len, NULL, 0u) == YK_OK);
        }

        YkString* extra_title = yk_string_from_cstr(sp, "PeerWin");
        yk_root_add(sp, extra_title);
        struct {
            YkString* title;
            CVec2 size;
        } ctor_args = {extra_title, {5.0f, 8.0f}};
        void* extra_win = NULL;
        C11_CHECK(YK_CONSTRUCT(sp, "c11_dual_mod.CWindow", &ctor_args, &extra_win, YK_SIG_STRING, "c11_dual_mod.CVec2") == YK_OK && extra_win != NULL);
        yk_root_remove(sp, extra_title);
        yk_root_add(sp, extra_win);

        int32_t mixed_area = 0;
        C11_CHECK(YK_CALL_FUNC(sp, "c11_peer_mod", "peerMeasureMainAndCustom", YK_SIG_INT, &extra_win, &mixed_area, "c11_dual_mod.CWindow") == YK_OK);
        /* MAIN_WIN(200) + extra_win(40) + DEFAULT_VEC.x(3) = 243 */
        C11_CHECK(mixed_area == 243);

        yk_root_remove(sp, extra_win);
        yk_space_destroy(sp);
    }
    return 1;
}
