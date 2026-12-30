param([string]$Root,[string]$bin,[string]$w)
$ErrorActionPreference = 'Stop'
foreach ($dir in 'app/src','liba/src') { [void](New-Item -ItemType Directory -Path "$w/$dir" -Force) }
$script:failures = 0
function Write-PluginSource($file,$source) {
    [IO.File]::WriteAllText("$w/$file",$source.Replace("`r",""))
}
. "$PSScriptRoot/plugin-check.ps1"
"Sources in $w"
$base = @'
internal class A
internal class B
internal fun pick(x: AnyRef): Int = 3
internal fun pick(x: A): Int = 1
internal fun pick(x: B): Int = 2
'@
$base += "`n"
$cases = [ordered]@{
    funcType = @'
internal fun read(f: () -> A): Int = 1
internal fun read(f: () -> B): Int = 2
internal fun read(f: () -> AnyRef): Int = 3
internal fun <T : AnyRef> route(f: () -> T): Int = read(f)
internal fun main(): Int {
    val a: () -> A = { A() }
    val b: () -> B = { B() }
    return route(a) * 10 + route(b)
}
'@
    funcControl = @'
internal fun read(f: () -> A): Int = 1
internal fun read(f: () -> B): Int = 2
internal fun read(f: () -> AnyRef): Int = 3
internal inline fun <T : AnyRef> route(noinline f: () -> T): Int = read(f)
internal fun main(): Int {
    val a: () -> A = { A() }
    val b: () -> B = { B() }
    return route(a) * 10 + route(b)
}
'@
    compatFunc = @'
internal fun read(f: () -> A): Int = 1
internal fun read(f: () -> B): Int = 2
internal fun read(f: () -> AnyRef): Int = 3
internal class G<T : AnyRef>(internal val x: T) {
    internal fun equals(other: G<T>): Boolean {
        val f: () -> T = { x }
        val g: () -> T = { other.x }
        return read(f) == read(g)
    }
    internal fun hashCode(): Int = 0
}
internal fun main(): Int {
    val a: AnyRef = G(A())
    val b: AnyRef = G(B())
    if (a == b || b == a) return 1
    return 42
}
'@
    initBlock = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal var result: Int = 0
    init {
        result = pick(x)
    }
}
internal fun main(): Int = G(A()).result * 10 + G(B()).result
'@
    setter = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal var result: Int = 0
    internal var value: Int = 0
        set(value) {
            result = pick(x)
            field = value
        }
}
internal fun main(): Int {
    val a = G(A())
    val b = G(B())
    a.value = 1
    b.value = 2
    return a.result * 10 + b.result
}
'@
    compatMutual = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal fun one(n: Int): Int = if (n == 0) pick(x) else two(n - 1)
    internal fun two(n: Int): Int = one(n)
    internal fun equals(other: G<T>): Boolean = other.one(1) == one(1)
    internal fun hashCode(): Int = 0
}
internal fun main(): Int {
    val x: AnyRef = G(A())
    val y: AnyRef = G(B())
    if (x == y || y == x) return 1
    return 42
}
'@
    compatProperty = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal val code: Int get() = pick(x)
    internal fun equals(other: G<T>): Boolean = other.code == code
    internal fun hashCode(): Int = 0
}
internal fun main(): Int {
    val x: AnyRef = G(A())
    val y: AnyRef = G(B())
    if (x == y || y == x) return 1
    return 42
}
'@
    defaultOwner = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal fun value(a: Int = pick(x)): Int = a
}
internal fun main(): Int = G(A()).value() * 10 + G(B()).value()
'@
    explicitOwner = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal fun value(a: Int = pick(this.x)): Int = a
}
internal fun main(): Int = G(A()).value() * 10 + G(B()).value()
'@
    reordered = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal fun same() = x
    internal fun unused(): Int = 99
}
internal fun main(): Int {
    val b = G(B())
    val a = G(A())
    return pick(a.same()) * 10 + pick(b.same())
}
'@
    methodType = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal fun <V> route(v: V): Int = pick(x)
}
internal fun main(): Int = G(A()).route(1) * 10 + G(B()).route(1)
'@
    compatHash = @'
internal class G<T : AnyRef, U : AnyRef>(internal val x: T, internal val y: U) {
    internal fun noise(): Int = pick(y)
    internal fun hashCode(): Int = pick(x)
    internal fun equals(other: G<T,U>): Boolean = true
}
internal fun main(): Int {
    val c: AnyRef = G(B(), A())
    val b: AnyRef = G(A(), B())
    val a: AnyRef = G(A(), A())
    if (a != a || a == c || c == a || b != a || a != b) return 1
    return 42
}
'@
    compat = @'
internal class G<T : AnyRef, U : AnyRef>(internal val x: T, internal val y: U) {
    internal fun equals(other: G<T, U>): Boolean = pick(other.x) == pick(x)
    internal fun hashCode(): Int = pick(x)
}
internal fun main(): Int {
    val a: AnyRef = G(A(), A())
    val b: AnyRef = G(A(), B())
    val c: AnyRef = G(B(), A())
    if (a == c || c == a) return 1
    if (a != b || b != a) return 2
    if (a.hashCode() != b.hashCode()) return 3
    return 42
}
'@
    compatInline = @'
internal inline fun <T : AnyRef> nested(x: T): Int = pick(x)
internal class G<T : AnyRef>(internal val x: T) {
    internal fun equals(other: G<T>): Boolean = nested(other.x) == nested(x)
    internal fun hashCode(): Int = 0
}
internal fun main(): Int {
    val a: AnyRef = G(A())
    val b: AnyRef = G(B())
    if (a == b || b == a) return 1
    return 42
}
'@
    controlSame = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal fun same(): T = x
}
internal fun main(): Int = pick(G(A()).same()) * 10 + pick(G(B()).same())
'@
    controlInline = @'
internal inline fun <T : AnyRef> nested(x: T): Int = pick(x)
internal inline fun <T : AnyRef> route(x: T): Int = nested(x)
internal fun main(): Int = route(A()) * 10 + route(B())
'@
    initField = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal val value: Int = pick(x)
}
internal fun main(): Int = G(A()).value * 10 + G(B()).value
'@
    getter = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal val value: Int get() = pick(x)
}
internal fun main(): Int = G(A()).value * 10 + G(B()).value
'@
    lambda = @'
internal fun <T : AnyRef> route(x: T): Int {
    val f: () -> Int = { pick(x) }
    return f()
}
internal fun main(): Int = route(A()) * 10 + route(B())
'@
    defaultarg = @'
internal fun <T : AnyRef> route(x: T, y: Int = pick(x)): Int = y
internal fun main(): Int = route(A()) * 10 + route(B())
'@
    nestedInline = @'
internal inline fun <T : AnyRef> nested(x: T): Int = pick(x)
internal fun <T : AnyRef> route(x: T): Int = nested(x)
internal fun main(): Int = route(A()) * 10 + route(B())
'@
    inferredMember = @'
internal class G<T : AnyRef>(internal val x: T) {
    internal fun same() = x
}
internal fun main(): Int = pick(G(A()).same()) * 10 + pick(G(B()).same())
'@
    boxed = @'
internal class Box<T : AnyRef>(internal val x: T)
internal fun <T : AnyRef> route(x: T): Int = pick(Box(x).x)
internal fun main(): Int = route(A()) * 10 + route(B())
'@
}
foreach ($name in $cases.Keys) {
    Write-PluginSource "$name.yk" ($base + $cases[$name])
    $expected = if ($name -like 'compat*') {42} else {12}
    foreach ($mode in '--bytecode','--aot') {
        Invoke-PluginCase "$name $mode" $expected @('run',$mode,"$w/$name.yk")
    }
}

Write-PluginSource 'order.yk' @'
internal var counter = 0
internal fun inc(): Int {
    counter += 1
    return counter
}
internal fun add(x: Int, y: Int = x + inc(), z: Int = y + inc()): Int = x * 100 + y * 10 + z
internal fun main(): Int = add(x = inc())
'@
foreach ($mode in '--bytecode','--aot') {
    Invoke-PluginCase "default evaluation order $mode" 136 @('run',$mode,"$w/order.yk")
}

& clang "-I$Root/include" "-DPROPAGATE=0" -std=c11 -O2 -c "$Root/tests/plugins/propagation.c" -o "$w/check.obj"
if ($LASTEXITCODE) { throw 'C11 probe build failed' }
& lld-link /dll /noentry /nodefaultlib "$w/check.obj" "/out:$w/check.dll"
if ($LASTEXITCODE) { throw 'DLL link failed' }
$cases = [ordered]@{
   normal = 'fun routeChecked(): Int = fixed(1)'
   template = 'fun <T> routeChecked(x: T): Int = fixed(1)'
   member = 'class G<T>(val x: T) { fun routeChecked(): Int = fixed(1) }'
   dependent = 'fun <V> echo(v: V): V = v; class G<T>(val x: T) { fun dependentProbe(): T = echo(x) }'
   memberUsed = 'class G<T>(val x: T) { fun routeChecked(): Int = fixed(1) }'
}
foreach($k in $cases.Keys) {
   $main = if($k -eq 'memberUsed') {'G(1).routeChecked()'} else {'7'}
   Write-PluginSource "$k.yk" ("internal fun fixed(x: Int): Int = 7`n" + $cases[$k] + "`ninternal fun main(): Int = $main")
   Invoke-PluginCase "$k plain" 7 @('run','--bytecode',"$w/$k.yk")
   Invoke-PluginCase "$k check" 7 @('run','--bytecode',"--plugin=$w/check.dll","$w/$k.yk")
}
Write-PluginSource 'app/yaniko.module.yaml' (Get-Content "$Root/tests/plugins/app/yaniko.module.yaml" -Raw)
Write-PluginSource 'liba/yaniko.module.yaml' 'name: liba'
Write-PluginSource 'liba/src/Defs.yk' "namespace liba.defs`npublic fun a(): Int = 17`npublic fun b(): Int = 28"
$cases = [ordered]@{

 defaultOrdinary = @('public fun evaluate(v: Int = data()): Int = v','evaluate()')
 defaultInline = @('public inline fun evaluate(v: Int = data()): Int = v','evaluate()')
 defaultGeneric = @('public fun <T> evaluate(x: T, v: Int = data()): Int = v','evaluate(1)')
 defaultMember = @('public class G { public fun evaluate(v: Int = data()): Int = v }','G().evaluate()')
 defaultCtor = @('public class G(public val v: Int = data())','G().v')
 getter = @('public class G<T>(val x: T) { public val y: Int get() = data() }','G(1).y')
 owner = @('public class G<T>(val x: T) { public fun evaluate(): Int = data() }','G(1).evaluate()')
 field = @('public class G<T>(val x: T) { public val y: Int = data() }','G(1).y')
 inlineControl = @('public inline fun evaluate(): Int = data()','evaluate()')
 generic = @('public fun <T> evaluate(v: T): Int = data()','evaluate(1)')
}
foreach ($k in $cases.Keys) {
    Write-PluginSource 'app/src/Main.yk' ("import liba.*`ninternal fun main(): Int = " + $cases[$k][1])
    foreach ($name in 'a','b') {
        Write-PluginSource 'liba/src/Lib.yk' ("namespace liba`nimport liba.defs.$name as data`n" + $cases[$k][0])
        $value = if ($name -eq 'a') { 17 } else { 28 }
        foreach ($format in 'ykb','ykn') {
            $argsBuild = @('build')
            if ($format -eq 'ykb') { $argsBuild += '--bytecode' }
            Invoke-PluginCase "$k build $name $format" 0 ($argsBuild + @("$w/app",'--out',"$w/$k-$name"))
            Invoke-PluginCase "$k matched $name $format" $value @("$bin/std.ykb","$w/$k-$name/liba.$format","$w/$k-$name/app.$format") "$bin/yani-host.exe"
        }
    }
    foreach ($lib in 'ykb','ykn') {
        foreach ($app in 'ykb','ykn') {
            Invoke-PluginCase "$k changed binding $lib $app" 100 @("$bin/std.ykb","$w/$k-b/liba.$lib","$w/$k-a/app.$app") "$bin/yani-host.exe" 'fingerprint mismatch'
        }
    }
}
Write-PluginSource 'liba/src/Lib.yk' "namespace liba`nimport liba.defs.a as data`npublic inline fun evaluate(v: Int = data()): Int = v"
foreach ($caller in 'matched','plain','shadow') {
    $extra = if ($caller -eq 'shadow') { 'fun data(): Int = 99' } elseif ($caller -eq 'matched') { 'import liba.defs.a as data' } else { '' }
    Write-PluginSource 'app/src/Main.yk' "import liba.*`n$extra`ninternal fun main(): Int = evaluate()"
    foreach ($mode in '--bytecode','--aot') {
        Invoke-PluginCase "default $caller $mode" 17 @('run',$mode,"$w/app")
    }
}

Write-PluginSource 'liba/src/Defs.yk' @'
namespace liba.defs
public class Outer {
    public class Inner { public fun ownerProbe(): Int = 1 }
}
'@
Write-PluginSource 'app/src/Main.yk' @'
internal class Outer {
    internal class Inner { internal fun ownerProbe(): Int = 2 }
}
internal fun main(): Int = 7
'@
Write-PluginSource 'liba/src/Lib.yk' 'namespace liba'
Invoke-PluginCase 'nested owners' 7 @('run','--bytecode',"--plugin=$w/check.dll","$w/app")

Write-PluginSource 'liba/src/Lib.yk' @'
namespace liba
public class A
public class B
public fun pick(v: AnyRef): Int = 3
public fun pick(v: A): Int = 1
public fun pick(v: B): Int = 2
public inline fun <T : AnyRef> select(v: T): Int = pick(v)
public class G<T : AnyRef,U : AnyRef>(internal val x: T, internal val y: U) {
    public fun equals(other: G<T,U>): Boolean = select(x) == select(other.x)
    public fun hashCode(): Int = 0
    public fun noise(): Int = pick(y)
}
public fun make(): AnyRef = G(A(),A())
'@
Write-PluginSource 'app/src/Main.yk' @'
import liba.*
internal fun main(): Int {
    val c: AnyRef = G(B(),A())
    val b: AnyRef = G(A(),B())
    val d: AnyRef = G(A(),A())
    val a = make()
    if (a != b || b != a || a != d || d != a || a == c || c == a) return 1
    return 42
}
'@
foreach ($format in 'ykb','ykn') {
    $argsBuild = @('build')
    if ($format -eq 'ykb') { $argsBuild += '--bytecode' }
    Invoke-PluginCase "equality build $format" 0 ($argsBuild + @("$w/app",'--out',"$w/eq"))
}
foreach ($lib in 'ykb','ykn') {
    foreach ($app in 'ykb','ykn') {
        Invoke-PluginCase "equality $lib $app" 42 @("$bin/std.ykb","$w/eq/liba.$lib","$w/eq/app.$app") "$bin/yani-host.exe"
    }
}
Write-PluginSource 'liba/src/Defs.yk' "namespace liba.defs`npublic class A`npublic class B"
$cross = [ordered]@{
 methodTest = @("public class G { public fun <T> test(v: AnyRef, m: T): Int = if (v is Data) 17 else 28 }`npublic inline fun evaluate(v: AnyRef): Int = G().test(v, 1)",'evaluate(A())',100)
 fieldTest = @("public class G<T>(internal val x: T, internal val v: AnyRef) { public val result: Int = if (v is Data) 17 else 28 }`npublic inline fun evaluate(v: AnyRef): Int = G(1, v).result",'evaluate(A())',100)
 aliasTest = @("public typealias Alias = Data`npublic inline fun evaluate(v: AnyRef): Int = if (v !is Alias) 28 else 17",'evaluate(A())',100)
 supplied = @("public fun draw(v: AnyRef, x: Int = if (v is Data) 17 else 28): Int = x`npublic inline fun evaluate(v: AnyRef): Int = draw(v, 17)",'evaluate(A())',17)
 omitted = @("public fun draw(v: AnyRef, x: Int = if (v is Data) 17 else 28): Int = x`npublic inline fun evaluate(v: AnyRef): Int = draw(v)",'evaluate(A())',100)
 whenIs = @("public inline fun evaluate(v: AnyRef): Int = when (v) { is Data -> 17`n else -> 28 }",'evaluate(A())',100)
 test = @("public inline fun evaluate(v: AnyRef): Int = if (v is Data) 17 else 28",'evaluate(A())',100)
 cast = @("public inline fun evaluate(v: AnyRef): Int = if ((v as? Data) != null) 17 else 28",'evaluate(A())',100)
 defaultType = @("public fun evaluate(v: AnyRef, n: Int = if (v is Data) 17 else 28): Int = n",'evaluate(A())',100)
 genericTest = @("public fun <T> evaluate(v: AnyRef, marker: T): Int = if (v is Data) 17 else 28",'evaluate(A(), 0)',100)
}
foreach ($k in $cross.Keys) {
    Write-PluginSource 'app/src/Main.yk' ("import liba.*`nimport liba.defs.A`ninternal fun main(): Int = " + $cross[$k][1])
    foreach ($name in 'A','B') {
        Write-PluginSource 'liba/src/Lib.yk' ("namespace liba`nimport liba.defs.$name as Data`n" + $cross[$k][0])
        $value = if ($name -eq 'a' -or $cross[$k][2] -eq 17) { 17 } else { 28 }
        foreach ($format in 'ykb','ykn') {
           $argsBuild = @('build')
           if ($format -eq 'ykb') { $argsBuild += '--bytecode' }
           Invoke-PluginCase "$k build $name $format" 0 ($argsBuild + @("$w/app",'--out',"$w/$k-$name"))
           if ($LASTEXITCODE -ne 0) { throw "Build $k failed" }
           Invoke-PluginCase "$k matched $name $format" $value @("$bin/std.ykb","$w/$k-$name/liba.$format","$w/$k-$name/app.$format") "$bin/yani-host.exe"
        }
    }
    foreach ($lib in 'ykb','ykn') {
        foreach ($app in 'ykb','ykn') {
            $pattern = if ($cross[$k][2] -eq 100) { "fingerprint mismatch" } else { "" }
            Invoke-PluginCase "$k mix $lib $app" $cross[$k][2] @("$bin/std.ykb","$w/$k-B/liba.$lib","$w/$k-A/app.$app") "$bin/yani-host.exe" $pattern
        }
    }
}
Write-PluginSource 'nested.yk' @"
internal class Outer<T> {
    internal class Mid {
        internal class Inner<T>(internal val x: T, internal val y: T = x) {
            internal val copy: T = y
            internal fun duplicate(): Inner<T> = Inner(x)
            internal fun <T> id(v: T): T = v
        }
    }
}
internal class Other { internal class Inner<T>(internal val x: T) }
internal class Unused { internal class Inner<T>(internal val x: T) }
internal fun main(): Int {
    val v: Outer.Mid.Inner<Int> = Outer.Mid.Inner(17)
    return v.id(Other.Inner<Int>(25).x) + v.duplicate().copy
}
"@
foreach ($mode in '--bytecode','--aot') {
    Invoke-PluginCase "nested templates $mode" 42 @('run',$mode,"$w/nested.yk")
}
Write-PluginSource 'app/src/Main.yk' "import liba.*`nimport liba.defs.A`ninternal fun main(): Int = evaluate(A(), 0)"
foreach ($alias in 'Data','Renamed') {
    $extra = if ($alias -eq 'Renamed') { "import liba.defs.B`nprivate fun noise(): Int = 99" } else { '' }
    Write-PluginSource 'liba/src/Lib.yk' "namespace liba`nimport liba.defs.A as $alias`n$extra`npublic fun <T> evaluate(v: $alias, marker: T): Int = if (v !is $alias) 28 else 17"
    Invoke-PluginCase "alias $alias" 0 @('build','--bytecode',"$w/app",'--out',"$w/$alias")
}
Invoke-PluginCase 'same declaration via renamed alias' 17 @("$bin/std.ykb","$w/Renamed/liba.ykb","$w/Data/app.ykb") "$bin/yani-host.exe"
Write-PluginSource 'app/src/Main.yk' "import liba.*`ninternal fun main(): Int = evaluate()"
foreach ($form in 'expression','block') {
    $body = if ($form -eq 'expression') { '= 17' } else { '{ return 28 }' }
    Write-PluginSource 'liba/src/Lib.yk' "namespace liba`npublic fun get(): Int $body`npublic inline fun evaluate(): Int = get()"
    foreach ($format in 'ykb','ykn') {
        $argsBuild = @('build')
        if ($format -eq 'ykb') { $argsBuild += '--bytecode' }
        Invoke-PluginCase "ordinary callee $form $format" 0 ($argsBuild + @("$w/app",'--out',"$w/$form"))
    }
}
foreach ($lib in 'ykb','ykn') {
    foreach ($app in 'ykb','ykn') {
        Invoke-PluginCase "ordinary callee body change $lib $app" 28 @("$bin/std.ykb","$w/block/liba.$lib","$w/expression/app.$app") "$bin/yani-host.exe"
    }
}
$outer = 'class Outer<T> { public class Inner<T>(public val x: T) { public fun <U> id(u: U): U = u } }'
Write-PluginSource 'liba/src/Lib.yk' "namespace liba`npublic $outer"
foreach ($q in 'liba.*','liba.Outer','liba.Outer as O') {
    $o = if ($q.EndsWith(' O')) { 'O' } else { 'Outer' }
    Write-PluginSource 'app/src/Main.yk' "import $q`ninternal fun main(): Int = $o.Inner(1).id(42)"
    foreach ($mode in '--bytecode','--aot') {
        Invoke-PluginCase "nested import $q $mode" 42 @('run',$mode,"$w/app")
    }
}
Write-PluginSource 'liba/src/Lib.yk' "namespace liba`ninternal $outer"
Invoke-PluginCase 'hidden outer' 101 @('run','--bytecode',"$w/app") "$bin/yani.exe" 'unresolved identifier'
"Failed checks: $script:failures"
if ($script:failures) { throw 'binding regression' }
