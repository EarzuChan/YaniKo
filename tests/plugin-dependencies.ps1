param([string]$Root,[string]$bin,[string]$w,[string[]]$Only=@())
$ErrorActionPreference = 'Stop'
[void](New-Item -ItemType Directory -Path $w -Force)
$Only = @($Only | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$script:failures = 0
function Write-DepSource($file,$source) {
    $path = "$w/$file"
    [void](New-Item -ItemType Directory -Path (Split-Path $path) -Force)
    [IO.File]::WriteAllText($path,$source.Replace("`r",""))
}
. "$PSScriptRoot/plugin-check.ps1"
"Sources in $w"
$variants = [ordered]@{
    check = @()
    context = @('-DCONTEXT')
    relay = @('-DCONTEXT', '-DPROPAGATE=1')
    depcheck = @('-DDEPENDENCY=1')
    depcontext = @('-DCONTEXT', '-DDEPENDENCY=1')
    enter = @('-DENTER')
    slots = @('-DSLOTS')
}
foreach ($name in $variants.Keys) {
    & clang "-I$Root/include" @($variants[$name]) -std=c11 -O2 -c "$Root/tests/plugins/hook.c" -o "$w/$name.obj"
    if ($LASTEXITCODE) { throw 'C11 hook probe build failed' }
    & lld-link /dll /noentry /nodefaultlib "$w/$name.obj" "/out:$w/$name.dll"
    if ($LASTEXITCODE) { throw 'hook probe link failed' }
}
Write-DepSource 'app/yaniko.module.yaml' (Get-Content "$Root/tests/plugins/app/yaniko.module.yaml" -Raw)
Write-DepSource 'liba/yaniko.module.yaml' 'name: liba'

function New-DepCase($lib, $app, $mix, $plugins = @(), $libB = $null, $a = 17, $b = 28) {
    @{ lib = $lib; app = $app; mix = $mix; plugins = $plugins; libB = $libB; a = $a; b = $b }
}
$slotLib = @'
public fun hook(): Int = 2
public interface I {
    public fun edit(x: Int = 17, y: Int = 4): Int
}
public class C : I {
    public override fun edit(x: Int, y: Int): Int = x + y
}
'@
$slotApp = "internal fun main(): Int {`n    val i: I = C()`n    return "
$typedLib = @'
public fun <T> identity(x: T): T = x
public interface I<T> {
    public fun f(x: T, y: T = identity<T>(x)): Int
}
public class C : I<Int> {
    public override fun f(x: Int, y: Int): Int = y + 17
}
'@
$typedApp = "internal fun main(): Int {`n    val i: I<Int> = C()`n    return i.f(0)`n}"
$refLib = @'
public class A
public fun <T> identity(x: T): T = x
public interface I<T> {
    public fun f(x: T, y: T = identity<T>(x)): Int
}
public class C : I<A> {
    public override fun f(x: A, y: A): Int = if (x == y) 17 else 3
}
'@
$traceHooks = @'
public annotation class Trace
public fun context(): Int = 1
public fun enter(n: Int) {}
public fun leave(n: Int) {}
'@
$traceLib = $traceHooks + [char]10 + 'public class Stamp(public var item: Int) {'
$dispatchLib = $traceHooks + [char]10 + @'
public interface Step {
    @Trace public suspend operator fun invoke(vararg xs: Int): Int
}
public interface Derived : Step
internal class Real : Derived {
    @Trace public override suspend fun invoke(vararg xs: Int): Int = xs.size
}
public fun make(): Derived = Real()
'@
$dispatchApp = @'
public suspend fun evaluate(): Int = make()(1, 2, 3)
internal fun main(): Int = 17
'@
$genericInvokeLib = $traceLib.Replace('Stamp(public var item: Int)', 'Stamp<T : AnyRef>(public var item: T)') + @'

    @Trace public inline suspend operator fun invoke(read: suspend () -> Int): Int = read() + 17
    @Trace public inline suspend fun <U : AnyRef> through(x: U): U = x
    @Trace public inline operator fun get(i: Int): Int = 39 + i
}
'@
$genericInvokeApp = @'
public suspend fun evaluate(read: suspend () -> Int): Int {
    val stamp = Stamp("ok")
    val text = stamp.through("tag")
    return if (text == "tag") stamp(read) else -1
}
internal fun main(): Int = Stamp("ok")[3]
'@
$indexLib = $traceLib + @'

    @Trace public inline operator fun get(i: Int): Int = item + i
    @Trace public inline operator fun set(i: Int, v: Int) { item = i + v + 17 }
}
'@
$indexApp = @'
public suspend fun store(read: suspend () -> Int): Int {
    val stamp = Stamp(0)
    stamp[0] = read()
    return stamp.item
}
internal fun main(): Int = 17
'@
$referenceLib = @'
public class Ref(public var n: Int)
'@ + [char]10 + $traceLib.Replace('item: Int', 'item: Ref') + @'

    @Trace public operator fun get(i: Int): Ref = item
    @Trace public inline operator fun set(i: Int, value: Ref) { item = Ref(value.n + i + 17) }
}
'@
$referenceApp = @'
internal suspend fun store(stamp: Stamp, read: suspend () -> Int) {
    stamp[0].n = read()
}
internal fun main(): Int {
    val stamp = Stamp(Ref(0))
    stamp[0].n = 42
    return stamp.item.n
}
'@
$componentLib = $traceLib + @'

    @Trace public inline operator fun component1(): Int = item + 17
    public operator fun component2(): Int = item
}
'@
$componentApp = @'
internal fun main(): Int {
    val (a, b) = Stamp(0)
    return a + b
}
'@
$hashLib = $traceLib + @'

    @Trace public inline fun hashCode(): Int = item + 17
}
'@
$hashApp = 'inlineArrayOf(Stamp(0)).hashCode() - 31'
$cases = [ordered]@{
    <# 调用方只看到派生接口，没有具体实现的导入槽。混装应在调用前拒绝，main 不触发错配分派 #>
    hiddenDispatch = New-DepCase ($dispatchLib.Replace('@Trace ', '')) $dispatchApp 100 @('yk_plugin_context') $dispatchLib 17 17
    <# 只经挂起函数的下标写回引用内联 setter，未读取的 getter 变更应允许混搭 #>
    genericInlineInvoke = New-DepCase $genericInvokeLib $genericInvokeApp 100 @('yk_plugin_context') $null 42 42
    implicitSet = New-DepCase $indexLib $indexApp 100 @('yk_plugin_context') $null 17 17
    unusedGet = New-DepCase $indexLib $indexApp 17 @('yk_plugin_context') ($indexLib.Replace('item + i', 'item + i + 1')) 17 17
    <# 写入的是 getter 取得的引用对象，修改没有写回的外层 setter 也应允许 #>
    unusedSet = New-DepCase $referenceLib $referenceApp 42 @('yk_plugin_context') $null 42 42
    implicitComponent = New-DepCase $componentLib $componentApp 100 @('yk_plugin_context')
    implicitHash = New-DepCase $hashLib $hashApp 100 @('yk_plugin_context')
    plainHash = New-DepCase $hashLib $hashApp 100
    typedInterfaceDefault = New-DepCase $typedLib $typedApp 28
    inferredInterfaceDefault = New-DepCase ($typedLib.Replace('identity<T>(x)', 'identity(x)')) $typedApp 28
    sharedInterfaceDefault = New-DepCase $refLib ($typedApp.Replace('I<Int>', 'I<A>').Replace('i.f(0)', 'i.f(A())')) 28
    hiddenFirst = New-DepCase $slotLib ($slotApp + "i.edit(y = 0)`n}") 100 @('slots')
    hiddenSecond = New-DepCase ($slotLib.Replace('= 17', '= 9').Replace('= 4', '= 17')) ($slotApp + "i.edit(x = 0)`n}") 100 @('slots')
    hiddenUnused = New-DepCase ($slotLib.Replace('= 17', '= 9').Replace('= 4', '= 17')) ($slotApp + "i.edit(y = 8)`n}") 17 @('slots') $null 17 17
    hiddenExplicit = New-DepCase $slotLib ($slotApp + "i.edit(17, 0)`n}") 17 @('slots') $null 17 17
    buildInline = New-DepCase "public inline fun hook(): Int = 17`npublic inline fun edit(): Int = 9" 'edit()' 100 @('check')
    buildGeneric = New-DepCase "public inline fun hook(): Int = 17`npublic fun <T> edit(x: T): Int = 9" 'edit(1)' 100 @('check')
    buildTransitive = New-DepCase "public inline fun leaf(): Int = 17`npublic inline fun hook(): Int = leaf()`npublic inline fun edit(): Int = 9" 'edit()' 100 @('check')
    buildEager = New-DepCase "public inline fun hook(): Int = 17`npublic inline fun edit(): Int = 9" 'hook() + edit() - hook()' 100 @('check')
    buildLate = New-DepCase "public inline fun hook(): Int = 17`npublic inline fun edit(): Int = 9" 'edit() + hook() - hook()' 100 @('check')
    buildRegular = New-DepCase "public inline fun hook(): Int = 17`npublic fun edit(): Int = 9" 'edit()' 28 @('check')
    buildOrdinaryHook = New-DepCase "public fun hook(): Int = 17`npublic inline fun edit(): Int = 9" 'edit()' 28 @('check')
    contextInline = New-DepCase "public inline fun hook(): Int = 17`npublic inline fun edit(): Int = 9" 'edit()' 100 @('context')
    contextRegular = New-DepCase "public inline fun hook(): Int = 17`npublic fun edit(): Int = 9" 'edit()' 100 @('context')
    contextGeneric = New-DepCase "public inline fun hook(): Int = 17`npublic fun <T> edit(x: T): Int = 9" 'edit(1)' 100 @('context')
    contextReference = New-DepCase "public inline fun hook(): Int = 17`npublic fun edit(): Int = 9" "internal fun main(): Int {`n    val f = ::edit`n    return f()`n}" 100 @('context')
    contextOrdinary = New-DepCase "public fun hook(): Int = 17`npublic inline fun edit(): Int = 9" 'edit()' 28 @('context')
    contextRelay = New-DepCase "public inline fun hook(): Int = 17`npublic inline fun edit(): Int = 9`npublic fun relay(): Int = edit()" 'relay()' 28 @('relay')
    appBuild = New-DepCase 'public inline fun hook(): Int = 17' "internal fun edit(): Int = 9`ninternal fun main(): Int = edit()" 100 @('depcheck')
    appBuildOrdinary = New-DepCase 'public fun hook(): Int = 17' "internal fun edit(): Int = 9`ninternal fun main(): Int = edit()" 28 @('depcheck')
    appContext = New-DepCase 'public inline fun hook(): Int = 17' "internal fun edit(): Int = 9`ninternal fun main(): Int = edit()" 100 @('depcontext')
    enterInline = New-DepCase "public var hits: Int = 0`npublic inline fun touch() {`n    hits = hits + 17`n}`npublic inline fun edit(): Int = hits" 'edit()' 100 @('enter')
    combined = New-DepCase "public inline fun hook(): Int = 17`npublic inline fun edit(): Int = 9" 'edit()' 100 @('context', 'check')
    genericSingle = New-DepCase "public inline fun leaf(x: Int): Int = 17`npublic fun <T> evaluate(v: T): Int = leaf(v)" 'evaluate(1)' 100
    genericOverload = New-DepCase "public class A`npublic inline fun leaf(x: A): Int = 17`npublic inline fun leaf(x: AnyRef): Int = 3`npublic fun <T : AnyRef> evaluate(v: T): Int = leaf(v)" 'evaluate(A())' 100
    genericFixed = New-DepCase "public inline fun leaf(x: Int): Int = 17`npublic fun <T> evaluate(v: T): Int = leaf(1)" 'evaluate(1)' 100
    genericThenDirect = New-DepCase "public inline fun leaf(x: Int): Int = 17`npublic fun <T> evaluate(v: T): Int = leaf(v)" 'evaluate(1) + leaf(1) - leaf(1)' 100
    genericTransitive = New-DepCase "public inline fun inner(): Int = 17`npublic inline fun leaf(x: Int): Int = inner()`npublic fun <T> evaluate(v: T): Int = leaf(v)" 'evaluate(1)' 100
    genericMember = New-DepCase "public inline fun leaf(x: Int): Int = 17`npublic class Box<T>(internal val x: T) {`n    public fun value(): Int = leaf(1)`n}" 'Box(1).value()' 100
    genericInline = New-DepCase "public inline fun leaf(x: Int): Int = 17`npublic inline fun <T> evaluate(v: T): Int = leaf(v)" 'evaluate(1)' 100
    genericShadow = New-DepCase "public class T(public val n: Int)`npublic inline fun leaf(): Int = T(17).n`npublic fun <T> evaluate(v: T): Int = leaf()" 'evaluate(1)' 100
    genericOrdinaryLeaf = New-DepCase "public fun leaf(x: Int): Int = 17`npublic fun <T> evaluate(v: T): Int = leaf(v)" 'evaluate(1)' 28
    definerOrder = New-DepCase "public inline fun leaf(x: Int): Int = 17`npublic fun <T> evaluate(v: T): Int = leaf(v)`ninternal val warm: Int = evaluate(2)" 'leaf(1)' 100
    userOrder = New-DepCase "public inline fun leaf(x: Int): Int = 17`npublic fun <T> evaluate(v: T): Int = leaf(v)" "internal val warm: Int = evaluate(1)`ninternal fun main(): Int = warm + leaf(1) - leaf(1)" 100
    plainCtorUsed = New-DepCase 'public class X(public val n: Int = 17)' 'X().n' 100
    plainCtorUnused = New-DepCase 'public class X(public val n: Int = 17)' 'X(17).n' 17 @() $null 17 17
    interfaceUsed = New-DepCase "public interface I {`n    public fun f(n: Int = 17): Int`n}`npublic class C : I {`n    public override fun f(n: Int): Int = n`n}" "internal fun main(): Int {`n    val i: I = C()`n    return i.f()`n}" 100
    interfaceUnused = New-DepCase "public interface I {`n    public fun f(n: Int = 17): Int`n}`npublic class C : I {`n    public override fun f(n: Int): Int = n`n}" "internal fun main(): Int {`n    val i: I = C()`n    return i.f(17)`n}" 17 @() $null 17 17
    genericInterfaceUsed = New-DepCase "public interface I<T> {`n    public fun f(x: T, n: Int = 17): Int`n}`npublic class C : I<Int> {`n    public override fun f(x: Int, n: Int): Int = n`n}" "internal fun main(): Int {`n    val i: I<Int> = C()`n    return i.f(1)`n}" 100
    memberInline = New-DepCase "public class G {`n    public inline fun value(): Int = 17`n}" 'G().value()' 100
    inlineUnused = New-DepCase 'public inline fun evaluate(v: Int = 17): Int = v' 'evaluate(17)' 17 @() $null 17 17
    inlineUsed = New-DepCase 'public inline fun evaluate(v: Int = 17): Int = v' 'evaluate()' 100
    inlineBody = New-DepCase 'public inline fun evaluate(v: Int = 5): Int = 17' 'evaluate(1)' 100
    genericUnused = New-DepCase 'public fun <T> evaluate(v: T, n: Int = 17): Int = n' 'evaluate(1, 17)' 17 @() $null 17 17
    genericUsed = New-DepCase 'public fun <T> evaluate(v: T, n: Int = 17): Int = n' 'evaluate(1)' 100
    extensionUnused = New-DepCase 'public fun <T> T.evaluate(n: Int = 17): Int = n' '1.evaluate(17)' 17 @() $null 17 17
    extensionUsed = New-DepCase 'public fun <T> T.evaluate(n: Int = 17): Int = n' '1.evaluate()' 100
    ctorUnused = New-DepCase 'public class G<T>(val x: T, public val n: Int = 17)' 'G(1, 17).n' 17 @() $null 17 17
    ctorUsed = New-DepCase 'public class G<T>(val x: T, public val n: Int = 17)' 'G(1).n' 100
    methodUnused = New-DepCase "public class G<T>(internal val x: T) {`n    public fun value(n: Int = 17): Int = n`n}" 'G(1).value(17)' 17 @() $null 17 17
    methodUsed = New-DepCase "public class G<T>(internal val x: T) {`n    public fun value(n: Int = 17): Int = n`n}" 'G(1).value()' 100
    memberGenericUnused = New-DepCase "public class H {`n    public fun <T> value(x: T, n: Int = 17): Int = n`n}" 'H().value(1, 17)' 17 @() $null 17 17
    memberGenericUsed = New-DepCase "public class H {`n    public fun <T> value(x: T, n: Int = 17): Int = n`n}" 'H().value(1)' 100
    indirectUsed = New-DepCase "public fun leaf(x: Int = 17): Int = x`npublic inline fun evaluate(): Int = leaf()" 'evaluate()' 100
    indirectExplicit = New-DepCase "public fun leaf(x: Int = 17): Int = x`npublic inline fun evaluate(): Int = leaf(17)" 'evaluate()' 17 @() "public fun leaf(x: Int = 28): Int = x`npublic inline fun evaluate(): Int = leaf(17)" 17 17
    indirectOrdinary = New-DepCase "public fun leaf(x: Int = 17): Int = x`npublic fun evaluate(): Int = leaf()" 'evaluate()' 28
    recursiveUsed = New-DepCase "public fun leaf(x: Int = 17): Int = x`npublic inline fun mid(v: Int = leaf()): Int = v`npublic inline fun evaluate(): Int = mid()" 'evaluate()' 100
    recursiveExplicit = New-DepCase "public fun leaf(x: Int = 17): Int = x`npublic inline fun mid(v: Int = leaf()): Int = v`npublic inline fun evaluate(): Int = mid(17)" 'evaluate()' 17 @() "public fun leaf(x: Int = 28): Int = x`npublic inline fun mid(v: Int = leaf()): Int = v`npublic inline fun evaluate(): Int = mid(17)" 17 17
    genericIndirect = New-DepCase "public fun <T> inner(x: T, n: Int = 17): Int = n`npublic fun <T> evaluate(v: T): Int = inner(v)" 'evaluate(1)' 100
    genericIndirectExplicit = New-DepCase "public fun <T> inner(x: T, n: Int = 17): Int = n`npublic fun <T> evaluate(v: T): Int = inner(v, 17)" 'evaluate(1)' 17 @() "public fun <T> inner(x: T, n: Int = 28): Int = n`npublic fun <T> evaluate(v: T): Int = inner(v, 17)" 17 17
}
foreach ($name in $Only) {
    if (!$cases.Contains($name)) { throw "Unknown dependency case: $name" }
}
foreach ($k in $cases.Keys) {
    if ($Only.Count -and $Only -notcontains $k) { continue }
    $c = $cases[$k]
    $main = if ($c.app.Contains('fun ')) { $c.app } else { "internal fun main(): Int = " + $c.app }
    Write-DepSource 'app/src/Main.yk' ("import liba.*`n" + $main)
    foreach ($name in 'a', 'b') {
        $src = if ($name -eq 'a') { $c.lib } elseif ($c.libB) { $c.libB } else { $c.lib.Replace('17', '28') }
        Write-DepSource 'liba/src/Lib.yk' ("namespace liba`n" + $src)
        $value = if ($name -eq 'a') { $c.a } else { $c.b }
        foreach ($format in 'ykb', 'ykn') {
            $argsBuild = @('build')
            foreach ($p in $c.plugins) {
                $pluginDir = if ($variants.Contains($p)) { $w } else { $bin }
                $argsBuild += "--plugin=$pluginDir/$p.dll"
            }
            if ($format -eq 'ykb') { $argsBuild += '--bytecode' }
            Invoke-PluginCase "$k build $name $format" 0 ($argsBuild + @("$w/app", '--out', "$w/$k-$name"))
            Invoke-PluginCase "$k matched $name $format" $value @("$bin/std.ykb", "$w/$k-$name/liba.$format", "$w/$k-$name/app.$format") "$bin/yani-host.exe"
        }
    }
    $pattern = if ($c.mix -eq 100) { 'fingerprint mismatch' } else { '' }
    foreach ($lib in 'ykb', 'ykn') {
        foreach ($app in 'ykb', 'ykn') {
            Invoke-PluginCase "$k mix $lib $app" $c.mix @("$bin/std.ykb", "$w/$k-b/liba.$lib", "$w/$k-a/app.$app") "$bin/yani-host.exe" $pattern
        }
    }
}
"Failed checks: $script:failures"
if ($script:failures) { throw 'dependency regression' }
