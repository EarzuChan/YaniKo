param([string]$bin,[string]$w)
$Root = Split-Path $PSScriptRoot
$ErrorActionPreference = "Stop"
foreach ($dir in 'app/src','liba/src') { [void](New-Item -ItemType Directory -Path "$w/$dir" -Force) }
$script:failures = 0
function Write-PluginSource($file,$source) {
    [IO.File]::WriteAllText("$w/$file",$source.Replace("`r",""))
}
. "$PSScriptRoot/plugin-check.ps1"
"Sources in $w"
$ref = @'
class A
class B
fun pick(x: AnyRef): Int = 3
fun pick(x: A): Int = 1
fun pick(x: B): Int = 2
fun <T : AnyRef> route(x: T): Int {
    val f: (T) -> Int = ::pick
    return f(x)
}
fun main(): Int = route(A()) * 10 + route(B())
'@
$wrap = @'
class A
class B
class Box<V>(val p: V)
fun pick(x: AnyRef): Int = 3
fun pick(x: Box<A>): Int = 1
fun pick(x: Box<B>): Int = 2
fun <T : AnyRef> route(x: T): Int = pick(Box(x))
fun main(): Int = route(A()) * 10 + route(B())
'@
$programs = @{ref=$ref; wrapped=$wrap}
foreach ($k in $programs.Keys) {
    Write-PluginSource "$k.yk" $programs[$k]
    Write-PluginSource "$k-control.yk" ($programs[$k].Replace('fun <T','inline fun <T'))
    foreach ($mode in '--bytecode','--aot') {
        Invoke-PluginCase "$k $mode inline" 12 @('run',$mode,"$w/$k-control.yk")
        Invoke-PluginCase "$k $mode" 12 @('run',$mode,"$w/$k.yk")
    }
}
Write-PluginSource 'app/yaniko.module.yaml' (Get-Content "$Root/tests/plugins/app/yaniko.module.yaml" -Raw)
Write-PluginSource 'liba/yaniko.module.yaml' 'name: liba'
Write-PluginSource 'app/src/Main.yk' "import liba.*`nfun main(): Int = evaluate()"
Write-PluginSource 'liba/src/Defs.yk' "namespace liba.defs`npublic fun Int.a(): Int = 17`npublic fun Int.b(): Int = 28"
foreach ($name in 'a','b') {
    Write-PluginSource 'liba/src/Lib.yk' "namespace liba`nimport liba.defs.$name as data`npublic inline fun evaluate(): Int = (1).data()"
    Invoke-PluginCase "build $name" 0 @('build','--bytecode',"$w/app",'--out',"$w/$name")
    $value = if ($name -eq 'a') { 17 } else { 28 }
    Invoke-PluginCase "matched $name" $value @("$bin/std.ykb","$w/$name/liba.ykb","$w/$name/app.ykb") "$bin/yani-host.exe"
}
Invoke-PluginCase "changed extension binding" 100 @("$bin/std.ykb","$w/b/liba.ykb","$w/a/app.ykb") "$bin/yani-host.exe" 'fingerprint mismatch'
[void](New-Item -ItemType Directory -Path "$w/checks/src")
$test = (Resolve-Path "$Root/test").Path.Replace('\','/')
Write-PluginSource 'checks/yaniko.module.yaml' "name: checks`ndependencies:`n    test: $test"
Write-PluginSource 'checks/src/S.yk' "import test.*`n@Test fun okay() {}"
Invoke-PluginCase 'framework import' 0 @('test',"$w/checks") "$bin/yani.exe" '(?s)VM 1/1 passed.*AOT 1/1 passed'
Write-PluginSource 'checks/src/S.yk' "import test.Test as MyTest`n@MyTest fun okay() {}"
Invoke-PluginCase 'framework alias' 0 @('test',"$w/checks") "$bin/yani.exe" '(?s)VM 1/1 passed.*AOT 1/1 passed'
Write-PluginSource 'checks/src/S.yk' "import test.Test as MyTest`n@MyTest suspend fun blocked() {}"
Invoke-PluginCase 'suspend test alias' 101 @('test',"$w/checks") "$bin/yani.exe" 'a test function cannot suspend'
Write-PluginSource 'checks/src/S.yk' "annotation class Test`n@Test suspend fun ordinary() {}"
Invoke-PluginCase 'unrelated annotation on suspend declaration' 0 @('test',"$w/checks") "$bin/yani.exe" '(?s)VM 0/0 passed.*AOT 0/0 passed'
Write-PluginSource 'checks/src/S.yk' '@Test fun okay() {}'
Invoke-PluginCase 'missing import' 101 @('test',"$w/checks") "$bin/yani.exe" 'unknown annotation'
Write-PluginSource 'checks/src/S.yk' "annotation class Test`n@Test fun ordinary() {}"
Invoke-PluginCase 'unrelated local annotation with dependency' 0 @('test',"$w/checks") "$bin/yani.exe" '(?s)VM 0/0 passed.*AOT 0/0 passed'
$trace = [IO.File]::ReadAllText("$Root/tests/coroutine/coro_trace.yk")
$context = "--plugin=$bin/yk_plugin_context.dll"
foreach ($mode in '--bytecode', '--aot') {
    Invoke-PluginCase "implicit operators and writeback $mode" 42 @('run', $mode, $context, "$Root/tests/plugins/implicit_calls.yk")
    Invoke-PluginCase "concrete and erased object protocols $mode" 42 @('run', $mode, $context, "$Root/tests/plugins/object_protocol.yk")
}
Write-PluginSource 'suspend-component.yk' @"
class Parts {
    suspend fun component1(): Int = 1
    operator fun component2(): Int = 2
}
suspend fun read(): Int {
    val (a, b) = Parts()
    return a + b
}
"@
Invoke-PluginCase 'destructuring cannot suspend' 101 @('build', '--bytecode', "$w/suspend-component.yk", '--out', $w) "$bin/yani.exe" "cannot use suspend function 'component1' for destructuring"
Write-PluginSource 'native-suspend.yk' ($trace.Replace('@Native("steps.pause")', "@Trace`n@Native(`"steps.pause`")"))
Invoke-PluginCase 'hidden parameter cannot alter suspend native ABI' 101 @('build','--bytecode',$context,"$w/native-suspend.yk",'--out',$w) "$bin/yani.exe" 'cannot change native'
$suspendingHook = $trace.Replace('fun enter(', 'suspend fun enter(')
Write-PluginSource 'operator-suspend-hook.yk' $suspendingHook
Invoke-PluginCase 'synchronous operator cannot acquire a suspend entry hook' 101 @('build','--bytecode',$context,"$w/operator-suspend-hook.yk",'--out',$w) "$bin/yani.exe" 'cannot call suspend function'
Write-PluginSource 'entry-suspend.yk' ($suspendingHook -replace '@Trace (?=(?:override )?operator fun)', '')
Invoke-PluginCase 'suspend entry hook in suspend declaration' 0 @('build','--bytecode',$context,"$w/entry-suspend.yk",'--out',$w) "$bin/yani.exe"
Write-PluginSource 'provider.yk' ($trace.Replace('fun context()', 'suspend fun context()'))
Invoke-PluginCase 'hidden provider cannot suspend' 101 @('build','--bytecode',$context,"$w/provider.yk",'--out',$w) "$bin/yani.exe" 'context provider cannot suspend'
Write-PluginSource 'exit.yk' ($trace.Replace('fun leave(', 'suspend fun leave('))
Invoke-PluginCase 'woven exit cannot suspend' 101 @('build','--bytecode',$context,"$w/exit.yk",'--out',$w) "$bin/yani.exe" "inside 'defer'"
Write-PluginSource 'unused-exit.yk' @'
annotation class Trace
fun context(): Int = 1
fun enter(x: Int) {}
suspend fun leave(x: Int) {}
@Trace suspend fun <T> never(x: T): T = x
'@
Invoke-PluginCase 'unused suspend template still checks exit' 101 @('build','--bytecode',$context,"$w/unused-exit.yk",'--out',$w) "$bin/yani.exe" "inside 'defer'"
Write-PluginSource 'mismatch.yk' ($trace.Replace('@Trace suspend fun apply', 'suspend fun apply'))
Invoke-PluginCase 'explicit suspend override must match context' 101 @('build','--bytecode',$context,"$w/mismatch.yk",'--out',$w) "$bin/yani.exe" 'inconsistent interface dispatch context'
Write-PluginSource 'ordinary.yk' ([IO.File]::ReadAllText("$Root/tests/plugins/recursive.yk").Replace('fun enter(', 'suspend fun enter('))
Invoke-PluginCase 'woven entry cannot grant suspension' 101 @('build','--bytecode',$context,"$w/ordinary.yk",'--out',$w) "$bin/yani.exe" 'cannot call suspend function'
Write-PluginSource 'member-extension.yk' @'
annotation class Shortcut
annotation class Trace
var count = 0
fun context(): Int = 2
fun enter(value: Int) { count = value }
fun leave(value: Int) { count += 10 }
class Receiver {
    @Shortcut @Trace
    fun Int.pick(x: Int, y: Int): Int = 0
    fun go(): Int = 1.pick(2, 2)
}
fun main(): Int = Receiver().go() + count
'@
$guard = "--plugin=$bin/yk_plugin_guard.dll"
foreach ($mode in '--bytecode', '--aot') {
    Invoke-PluginCase "member extension source parameters $mode" 42 @('run', $mode, $guard, "$w/member-extension.yk")
    Invoke-PluginCase "member extension hidden context $mode" 54 @('run', $mode, $guard, $context, "$w/member-extension.yk")
}
Write-PluginSource 'infer.yk' @'
class A
fun <T : AnyRef> same(x: T) = x
fun only(x: A): Int = 42
fun main(): Int = only(same(A()))
'@
foreach ($mode in '--bytecode','--aot') { Invoke-PluginCase "infer $mode" 42 @('run',$mode,"$w/infer.yk") }
Write-PluginSource 'dispatch.yk' @'
class A
class B
class C
interface I { fun get(): Int }
fun pick(x: AnyRef): Int = 3
fun pick(x: A): Int = 1
fun pick(x: B): Int = 2
class Router<T : AnyRef>(val x: T) : I {
    override fun get(): Int = pick(x)
}
fun via(i: I): Int = i.get()
fun main(): Int = via(Router(A())) * 10 + via(Router(B()))
'@
foreach ($mode in '--bytecode','--aot') { Invoke-PluginCase "dispatch $mode" 12 @('run',$mode,"$w/dispatch.yk") }
Write-PluginSource 'refslot.yk' @'
class A
class B
class C
interface I { fun get(): Int }
fun pick(x: AnyRef): Int = 3
fun pick(x: A): Int = 1
fun pick(x: B): Int = 2
class Router<T : AnyRef>(val x: T) : I {
    override fun get(): Int {
        val f: (T) -> Int = ::pick
        return f(x)
    }
}
fun via(i: I): Int = i.get()
fun main(): Int = via(Router(A())) * 10 + via(Router(B()))
'@
foreach ($mode in '--bytecode','--aot') { Invoke-PluginCase "refslot $mode" 12 @('run',$mode,"$w/refslot.yk") }
Write-PluginSource 'cast.yk' @'
class A
class B
class C
interface I { fun get(): Int }
fun pick(x: AnyRef): Int = 3
fun pick(x: A): Int = 1
fun pick(x: B): Int = 2
class Router<T : AnyRef>(val x: T) : I {
    override fun get(): Int = pick(x)
}
fun via(i: I): Int = i.get()
fun main() {
    val z: AnyRef = Router(A())
    val y = z as C
}
'@
foreach ($mode in '--bytecode','--aot') { Invoke-PluginCase "cast $mode" 102 @('run',$mode,"$w/cast.yk") "$bin/yani.exe" 'Router<\*>' }
$factory = @'
namespace liba
public class A
public class B
public interface I { fun get(): Int }
public interface J : I
public fun pick(x: AnyRef): Int = 3
public fun pick(x: A): Int = 1
public fun pick(x: B): Int = 2
public class Router<T : AnyRef>(val x: T) : J {
    override fun get(): Int {
        val f: (T) -> Int = ::pick
        return f(x)
    }
}
public fun <T : AnyRef> create(x: T): I = Router(x)
public fun <T : AnyRef> forward(x: T, n: Int): I = if (n == 0) create(x) else forward(x, n - 1)
public fun via(x: I): Int = x.get()
'@
Write-PluginSource 'liba/src/Lib.yk' $factory
Write-PluginSource 'app/src/Main.yk' @'
import liba.*
fun main(): Int {
    val b = forward(B(), 1)
    val a = create(A())
    return via(a) * 10 + via(b)
}
'@
Invoke-PluginCase "factory VM build" 0 @('build','--bytecode',"$w/app",'--out',"$w/vm")
Invoke-PluginCase "factory AOT build" 0 @('build',"$w/app",'--out',"$w/native")
foreach ($lib in 'vm/liba.ykb','native/liba.ykn') {
    foreach ($app in 'vm/app.ykb','native/app.ykn') {
        Invoke-PluginCase "factory $lib $app" 12 @("$bin/std.ykb","$w/$lib","$w/$app") "$bin/yani-host.exe"
    }
}
Write-PluginSource 'equals.yk' @'
class A
class B
fun pick(x: AnyRef): Int = 3
fun pick(x: A): Int = 1
fun pick(x: B): Int = 2
class Sensitive<T : AnyRef>(val x: T) {
    fun equals(other: Sensitive<T>): Boolean = pick(other.x) == pick(x)
    fun hashCode(): Int = pick(x)
}
class Independent<T : AnyRef>(val x: T) {
    fun other(): Int = pick(x)
    fun equals(other: Independent<T>): Boolean = true
    fun hashCode(): Int = 42
}
fun main(): Int {
    val a: AnyRef = Sensitive(A())
    val b: AnyRef = Sensitive(B())
    val c: AnyRef = Sensitive(A())
    val d: AnyRef = Independent(A())
    val e: AnyRef = Independent(B())
    if (a == b || b == a || a != c || a.hashCode() != c.hashCode()) return 1
    if (d != e || e != d || d.hashCode() != e.hashCode()) return 2
    val l: AnyRef = arrayOf(d)
    val r: AnyRef = arrayOf(e)
    if (l != r || l.hashCode() != r.hashCode()) return 3
    return 42
}
'@
foreach ($mode in '--bytecode','--aot') {
    Invoke-PluginCase "equality $mode" 42 @('run',$mode,"$w/equals.yk")
}
$indirect = [IO.File]::ReadAllText("$w/equals.yk").Replace('fun equals(other: Sensitive<T>): Boolean = pick(other.x) == pick(x)', "fun select(v: T): Int = pick(v)`n    fun equals(other: Sensitive<T>): Boolean = select(other.x) == select(x)").Replace('fun hashCode(): Int = pick(x)', 'fun hashCode(): Int = 0')
Write-PluginSource 'indirect.yk' $indirect
foreach ($mode in '--bytecode','--aot') {
    Invoke-PluginCase "indirect equality $mode" 42 @('run',$mode,"$w/indirect.yk")
}
foreach ($v in 'old','changed','unrelated') {
    $value = if ($v -eq 'changed') { 28 } else { 17 }
    $extra = if ($v -eq 'unrelated') { 'import liba.defs.a' } else { '' }
    Write-PluginSource 'liba/src/Lib.yk' "namespace liba`n$extra`npublic inline fun leaf(): Int = $value`npublic inline fun top(): Int = leaf()"
    Write-PluginSource 'app/src/Main.yk' "import liba.*`nfun main(): Int = top()"
    Invoke-PluginCase "transitive build $v" 0 @('build','--bytecode',"$w/app",'--out',"$w/$v")
}
Invoke-PluginCase "transitive change" 100 @("$bin/std.ykb","$w/changed/liba.ykb","$w/old/app.ykb") "$bin/yani-host.exe" 'fingerprint mismatch'
Invoke-PluginCase "unused import" 17 @("$bin/std.ykb","$w/unrelated/liba.ykb","$w/old/app.ykb") "$bin/yani-host.exe"
"Failed checks: $script:failures"
if ($script:failures) { throw "Semantic regression" }
