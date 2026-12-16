param([Parameter(Mandatory=$true)][string]$Bin, [Parameter(Mandatory=$true)][string]$w)
$Root = Split-Path $PSScriptRoot -Parent
$ErrorActionPreference = 'Stop'
$yani = "$bin/yani.exe"
$runner = "$bin/yani-host.exe"

foreach ($dir in 'app/src','liba/src') { [void](New-Item -ItemType Directory -Path "$w/$dir" -Force) }
$script:failed = 0
function Write-ProbeFile([string]$name, [string]$source) {
    [IO.File]::WriteAllText("$w/$name", $source.Replace([string][char]13,''))
}
function Invoke-ReviewCase([string]$label, [int]$expected, [string[]]$arguments, [string]$exe=$yani, [string]$pattern='') {
    $ErrorActionPreference = 'Continue'
    $log = (& $exe @arguments 2>&1 | ForEach-Object { $_.ToString() } | Out-String -Width 4096)
    $code = $LASTEXITCODE
    $ok = ($code -eq $expected -and $log -match $pattern)
    if (!$ok) { $script:failed++ }
    $result = if ($ok) { 'PASS' } else { 'FAIL' }
    Write-Output "[$result] $label  expected=$expected actual=$code"
    if (!$ok -and $log.Trim()) { Write-Output $log.Trim() }
}
Write-Output "Case files in $w"

foreach ($flag in 0,1) {
    & clang "-I$Root/include" "-DPROPAGATE=$flag" -std=c11 -O2 -c "$PSScriptRoot/plugins/review.c" -o "$w/review$flag.obj"
    if ($LASTEXITCODE) { throw 'C11 probe build failed' }
    & lld-link /dll /noentry /nodefaultlib "$w/review$flag.obj" "/out:$w/review$flag.dll"
    if ($LASTEXITCODE) { throw 'DLL link failed' }
}
$plug = "--plugin=$w/review0.dll"
$ctx = "--plugin=$bin/yk_plugin_context.dll"
$ref = @'
class A
class B
fun pick(x: A): Int = 1
fun pick(x: B): Int = 2
fun <T : AnyRef> route(x: T): Int = pick(x)
fun main(): Int = route(A()) * 10 + route(B())
'@
$fallback = $ref.Replace('class A', "class A" + [char]10 + 'fun pick(x: AnyRef): Int = 3')
Write-ProbeFile 'ref.yk' $ref
$owner = @'
class Router<T : AnyRef>(val x: T) {
    fun evaluate(): Int = pick(x)
}
fun main(): Int = Router(A()).evaluate() * 10 + Router(B()).evaluate()
'@
Write-ProbeFile 'owner.yk' ($fallback.Substring(0,$fallback.IndexOf('fun <T')) + $owner)
Write-ProbeFile 'ownerNoFallback.yk' ($ref.Substring(0,$ref.IndexOf('fun <T')) + $owner.Replace('class Router','public class Router'))
Write-ProbeFile 'fallback.yk' $fallback
$scopes = @{
    whenSubject = '= when (val y = x) { else -> pick(y) }'
    localFunction = "{`n    fun inner(z: T): Int = pick(z)`n    return inner(x)`n}"
    lambdaParam = "{`n    val f: (T) -> Int = { z -> pick(z) }`n    return f(x)`n}"
    loopVariable = "{`n    for (z in arrayOf(x)) return pick(z)`n    return 6`n}"
    genericMethod = "= Router().send(x, 0)`nclass Router {`n    fun <T : AnyRef> send(x: T, n: Int): Int = pick(x) + n`n}"
}
foreach ($name in $scopes.Keys) {
    Write-ProbeFile "$name.yk" ($fallback.Replace('= pick(x)', $scopes[$name]))
}
Write-ProbeFile 'nested.yk' ($fallback.Replace('fun main()', 'fun <T : AnyRef> forward(x: T): Int = route(x)' + [char]10 + 'fun main()').Replace('route(A()) * 10 + route(B())','forward(A()) * 10 + forward(B())'))
Write-ProbeFile 'direct.yk' ($fallback.Replace('route(A()) * 10 + route(B())','pick(A()) * 10 + pick(B())'))
Write-ProbeFile 'capture.yk' @'
var providers: Int = 0
fun context(): Int {
    providers += 1
    return 1
}
fun work(x: Int): Int = x + 1
fun main(): Int {
    val f: (Int) -> Int = ::work
    if (providers != 1) return 91
    val m = f(1) + f(2)
    return providers * 10 + m
}
'@
Write-ProbeFile 'forwarding.yk' @'
var providers: Int = 0
fun context(): Int {
    providers += 1
    return providers
}
fun work(n: Int): Int = if (n == 0) 0 else work(n - 1)
fun main(): Int {
    val f: (Int) -> Int = ::work
    if (providers != 1) return 91
    val result = f(2) + f(0)
    return providers + result
}
'@
Write-ProbeFile 'methods.yk' @'
var providers: Int = 0
fun context(): Int {
    providers += 1
    return 1
}
class Box(val n: Int) {
    fun work(x: Int): Int = x + n
}
fun main(): Int {
    val b = Box(1)
    val bound: (Int) -> Int = b::work
    val unbound: (Box, Int) -> Int = Box::work
    if (providers != 2) return 91
    val m = bound(1) + bound(2) + unbound(b, 1) + unbound(b, 2)
    return providers * 10 + m
}
'@
foreach ($mode in '--bytecode','--aot') {
    foreach ($name in @('direct','fallback','ref','nested','owner','ownerNoFallback') + $scopes.Keys) {
        Invoke-ReviewCase "$mode $name" 12 @('run',$mode,"$w/$name.yk")
    }
    foreach ($flag in 0,1) {
        $count = if ($flag) { 1 } else { 3 }
        Invoke-ReviewCase "$mode reference and recursion propagate=$flag" $count @('run',$mode,"--plugin=$w/review$flag.dll","$w/forwarding.yk")
        Invoke-ReviewCase "$mode method references propagate=$flag" 30 @('run',$mode,"--plugin=$w/review$flag.dll","$w/methods.yk")
        Invoke-ReviewCase "$mode function reference propagate=$flag" 15 @('run',$mode,"--plugin=$w/review$flag.dll","$w/capture.yk")
    }
}
$fixed = @'
fun fixed(x: Int): Int = 7
fun <T> routeChecked(x: T): Int = fixed(1)
fun main(): Int = routeChecked("a")
'@
Write-ProbeFile 'generic.yk' $fixed
Write-ProbeFile 'ordinary.yk' ($fixed.Replace('fun <T> routeChecked(x: T)','fun routeChecked(x: String)'))
Write-ProbeFile 'unused.yk' ($fixed.Replace('routeChecked("a")','7').Replace('fun fixed(x: Int)', 'fun fixed(x: String): Int = 0' + [char]10 + 'fun fixed(x: Int)'))
foreach ($name in 'ordinary','generic','unused') {
    Invoke-ReviewCase "resolved target $name" 7 @('run','--bytecode',$plug,"$w/$name.yk")
}
Write-ProbeFile 'app/yaniko.module.yaml' (Get-Content -LiteralPath "$Root/tests/plugins/app/yaniko.module.yaml" -Raw)
Write-ProbeFile 'liba/yaniko.module.yaml' 'name: liba'
Write-ProbeFile 'app/src/Main.yk' @'
import liba.*
fun main(): Int = evaluate()
'@
$body = @'
namespace liba
public fun callback(n: Int): () -> Int = { n }
public inline fun evaluate(): Int = callback(17)()
'@
foreach ($v in '17','28','control') {
    $src = if ($v -eq 'control') { $body.Replace('callback(17)()', '28') } else { $body.Replace('17',$v) }
    Write-ProbeFile 'liba/src/Lib.yk' $src
    Invoke-ReviewCase "build $v" 0 @('build','--bytecode',"$w/app",'--out',"$w/$v")
    if ($v -ne 'control') {
        Invoke-ReviewCase "matched $v" ([int]$v) @("$bin/std.ykb","$w/$v/liba.ykb","$w/$v/app.ykb") $runner
    }
}
foreach ($v in 'control','28') {
    Invoke-ReviewCase "reject $v library + 17 app" 100 @("$bin/std.ykb","$w/$v/liba.ykb","$w/17/app.ykb") $runner 'fingerprint mismatch'
}
foreach ($kind in 'global','reference') {
    $defs = if ($kind -eq 'global') { "public val a: Int = 17`npublic val b: Int = 28" } else { "public fun a(): Int = 17`npublic fun b(): Int = 28" }
    $body = if ($kind -eq 'global') { '= data' } else { "{`n    val f: () -> Int = ::data`n    return f()`n}" }
    Write-ProbeFile 'liba/src/Defs.yk' "namespace liba.defs`n$defs"
    foreach ($name in 'a','b') {
        $expected = if ($name -eq 'a') { 17 } else { 28 }
        Write-ProbeFile 'liba/src/Lib.yk' "namespace liba`nimport liba.defs.$name as data`npublic inline fun evaluate(): Int $body"
        Invoke-ReviewCase "build $kind $name" 0 @('build','--bytecode',"$w/app",'--out',"$w/$kind-$name")
        Invoke-ReviewCase "matched $kind $name" $expected @("$bin/std.ykb","$w/$kind-$name/liba.ykb","$w/$kind-$name/app.ykb") $runner
    }
    Invoke-ReviewCase "reject changed $kind binding" 100 @("$bin/std.ykb","$w/$kind-b/liba.ykb","$w/$kind-a/app.ykb") $runner 'fingerprint mismatch'
}
Remove-Item -LiteralPath "$w/liba/src/Defs.yk"
$private = @'
namespace liba
public annotation class Trace
public fun context(): Int = 1
private fun enter(value: Int) {}
private fun leave(value: Int) {}
@Trace
public inline fun evaluate(): Int = 13
'@
Write-ProbeFile 'liba/src/Lib.yk' ($private.Replace('= 13',"{ enter(1)" + [char]10 + " return 13 }"))
Invoke-ReviewCase 'reject source private call' 101 @('build','--bytecode',"$w/liba",'--out',"$w/source") $yani 'non-public'
Write-ProbeFile 'liba/src/Lib.yk' $private
Invoke-ReviewCase 'reject woven private call' 101 @('build','--bytecode',$ctx,"$w/app",'--out',"$w/private") $yani "plugin .context.*declaration .evaluate.*non-public"
Write-ProbeFile 'liba/src/Lib.yk' ($private.Replace('private fun', '@PublishedApi internal fun'))
Invoke-ReviewCase 'allow published hooks' 0 @('build','--bytecode',$ctx,"$w/app",'--out',"$w/published")
Invoke-ReviewCase 'run published hooks' 13 @("$bin/std.ykb","$w/published/liba.ykb","$w/published/app.ykb") $runner
Write-ProbeFile 'liba/src/Lib.yk' ($private.Replace('inline fun evaluate()', 'fun <T> evaluate(x: T)'))
Invoke-ReviewCase 'reject private hook in unused template' 101 @('build','--bytecode',$ctx,"$w/liba",'--out',"$w/unused") $yani 'non-public'
Write-ProbeFile 'liba/src/Lib.yk' ("namespace liba" + [char]10 + "public fun enter(value: Int) {}")
Write-ProbeFile 'app/src/Main.yk' ($private.Replace('namespace liba','import liba.*').Replace('private fun enter(value: Int) {}','').Replace('private fun leave','public fun leave'))
Invoke-ReviewCase 'reject private dependency hook' 101 @('build','--bytecode',$ctx,"$w/app",'--out',"$w/privateDep") $yani 'private dependency'
foreach ($v in 'valid','delayed','layer') {
    $function = if ($v -eq 'layer') { 'delayedLayer' } else { 'dormant' }
    Write-ProbeFile 'app/src/Main.yk' ("import liba.*" + [char]10 + "fun main(): Int = $function(1)")
    $expr = if ($v -eq 'valid') { '2' } else { 'missing(x)' }
    Write-ProbeFile 'liba/src/Lib.yk' ("namespace liba" + [char]10 + "public fun <T> $function(x: T): Int = $expr")
    Invoke-ReviewCase "build $v library" 0 @('build','--bytecode',$plug,"$w/liba",'--out',"$w/$v")
    Invoke-ReviewCase "build $v consumer" 0 @('build','--bytecode',$plug,"$w/app",'--out',"$w/$v")
    if (Test-Path "$w/$v/app.ykb") {
        Invoke-ReviewCase "run $v replacement" 42 @("$bin/std.ykb","$w/$v/liba.ykb","$w/$v/app.ykb") $runner
    }
}
Write-ProbeFile 'liba/src/Lib.yk' @'
namespace liba
public fun pick(x: String): Int = 1
public fun pick(x: AnyRef): Int = 2
public fun <T : AnyRef> route(x: T): Int = pick(x)
'@
Write-ProbeFile 'app/src/Main.yk' @'
import liba.*
class Item
fun main(): Int = route("a") * 10 + route(Item())
'@
Invoke-ReviewCase 'build shared and specialized calls' 0 @('build','--bytecode',"$w/app",'--out',"$w/shared")
Invoke-ReviewCase 'link shared and specialized calls' 12 @("$bin/std.ykb","$w/shared/liba.ykb","$w/shared/app.ykb") $runner
Write-ProbeFile 'liba/src/Lib.yk' ("namespace liba.test" + [char]10 + 'public annotation class Test')
Write-ProbeFile 'app/src/Main.yk' ("import liba.test.*" + [char]10 + '@Test fun unrelated() {}')
Invoke-ReviewCase 'ignore foreign test namespace' 0 @('test',"$w/app") $yani '(?s)VM 0/0 passed.*AOT 0/0 passed'
Write-ProbeFile 'unrelated.yk' @'
annotation class Test
@Test
fun ordinary() {}
'@
Invoke-ReviewCase 'ignore unrelated annotation' 0 @('test',"$w/unrelated.yk") $yani '(?s)VM 0/0 passed.*AOT 0/0 passed'
if ($script:failed) { throw "Failed checks: $script:failed" }
