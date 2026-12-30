param(
    [ValidateRange(1, 21)] [int] $Runs = 3,
    [switch] $IncludeCompiler,
    [switch] $StructuredOnly,
    [ValidateRange(64, 1000000)] [ValidateScript({ $_ % 64 -eq 0 })] [int] $RepeatRounds = 4096
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'compilers.ps1')
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../..'))
$bin = Join-Path $root 'build/windows/x64/release/bin'
$bench = Join-Path $bin 'coroutine_bench.exe'
$source = Join-Path $PSScriptRoot 'bench'
$workParent = Join-Path $root 'build/windows/x64/release'
$work = Join-Path $workParent ('coroutine-measure-' + [guid]::NewGuid().ToString('N'))
if (Test-Path Env:YK_GC_STRESS) { throw 'Unset YK_GC_STRESS before taking samples' }
if ($StructuredOnly -and $IncludeCompiler) { throw 'Run the compiler comparison separately from -StructuredOnly' }
if (!(Test-Path -LiteralPath $bench)) { throw 'Build coroutine_bench first' }
$values = @{}

function Add-CoroutineSample([string] $Label, [double] $Value) {
    $script:values[$Label] += @($Value)
}

function New-CoroutineCallChain([int] $Mode) {
    $parent = Join-Path $work "chain-$Mode"
    $project = Join-Path $parent 'call_chain'
    New-Item -ItemType Directory -Path "$project/src" | Out-Null
    $encoding = [Text.UTF8Encoding]::new($false)
    [IO.File]::WriteAllText("$project/yaniko.module.yaml", "name: call_chain`n", $encoding)
    $modifier = if ($Mode) { 'suspend ' } else { '' }
    $body = [Text.StringBuilder]::new("namespace call_chain`n`n")
    if ($Mode -eq 2) { [void] $body.Append('@Native("steps.pause") internal suspend fun pauseNow()' + "`n`n") }
    [void] $body.Append("public ")
    for ($i = 0; $i -lt 50; ++$i) {
        [void] $body.Append("${modifier}fun call$i(x: Int): Int = x + call$($i + 1)(x + 1)`n`n")
    }
    [void] $body.Append("${modifier}fun call50(x: Int): Int {`n")
    if ($Mode -eq 2) { [void] $body.Append("    pauseNow()`n") }
    [void] $body.Append("    return x`n}`n")
    [IO.File]::WriteAllText("$project/src/Chain.yk", $body.ToString(), $encoding)
    return $parent
}

function Build-CoroutineSample([string] $Sdk, [string] $Label, [string] $Module, [string] $Backend, [int] $Run, [string] $ProjectRoot = $source) {
    $dir = Join-Path $work "$Run-$Label-$Backend"
    New-Item -ItemType Directory -Path $dir | Out-Null
    $flag = if ($Backend -eq 'vm') { '--bytecode' } else { '--aot' }
    $ext = if ($Backend -eq 'vm') { 'ykb' } else { 'ykn' }
    $compiler = Join-Path $Sdk 'yani.exe'
    $project = Join-Path $ProjectRoot $Module
    $timer = [Diagnostics.Stopwatch]::StartNew()
    & $compiler build $project $flag --target x64 --out $dir | Out-Null
    $elapsed = $timer.Elapsed.TotalMilliseconds
    if ($LASTEXITCODE) { throw "Build failed for $Label $Backend" }
    $file = Join-Path $dir "$Module.$ext"
    Add-CoroutineSample "$Label.$Backend.build_ms" $elapsed
    Add-CoroutineSample "$Label.$Backend.module_B" (Get-Item -LiteralPath $file).Length
    if ($Backend -eq 'aot') {
        Add-CoroutineSample "$Label.$Backend.source_B" (Get-Item -LiteralPath (Join-Path $dir "$Module.c")).Length
    }
    return $file
}

function Measure-CoroutineScenario([string] $Label, [string] $Std, [string] $Image, [string] $Mode, [int] $Depth) {
    $lines = & $bench $Std $Image $Mode $Depth
    if ($LASTEXITCODE -or !$lines) { throw "Benchmark failed for $Label $Mode $Depth" }
    foreach ($line in $lines) {
        $key, $value = $line.Split(' ')
        Add-CoroutineSample "$Label.$Mode.$Depth.$key" ([double]::Parse($value, [Globalization.CultureInfo]::InvariantCulture))
    }
}

function Measure-CoroutineCompilerSuite([string] $Label, [string] $BinDir) {
    $project = [IO.Path]::GetFullPath((Join-Path $BinDir '../../../../..'))
    $mirror = Join-Path $work "suite-$Label"
    $release = Join-Path $mirror 'build/windows/x64/release'
    New-Item -ItemType Directory -Path "$mirror/tests", "$release/bin", "$release/lib" | Out-Null
    Copy-Item -LiteralPath "$project/include" -Recurse -Destination $mirror
    Copy-Item -LiteralPath "$project/tests/bench.ps1" -Destination "$mirror/tests"
    Copy-Item -LiteralPath "$BinDir/yk_bench.exe", "$BinDir/std.ykb" -Destination "$release/bin"
    Copy-Item -LiteralPath "$BinDir/../lib/ykimage_support_x64.obj" -Destination "$release/lib"
    $lines = & "$mirror/tests/bench.ps1"
    if ($LASTEXITCODE -or !$lines) { throw "Compiler suite failed for $Label" }
    foreach ($line in $lines) { "$Label.suite.$line" }
    foreach ($name in 'bench.c','bench.ykn','std.ykb','yk_bench.exe') {
        "$Label.suite.$name.bytes $((Get-Item -LiteralPath "$release/bin/$name").Length)"
    }
}

New-Item -ItemType Directory -Path $work | Out-Null
try {
    Initialize-CoroutineCompilers $work $bin ''
    if ($IncludeCompiler) {
        $chains = @(0..2 | ForEach-Object { New-CoroutineCallChain $_ })
    }
    foreach ($run in 1..$Runs) {
        $backends = if ($run % 2) { 'vm','aot' } else { 'aot','vm' }
        foreach ($backend in $backends) {
            $stdName = if ($backend -eq 'vm') { 'std.ykb' } else { 'std_x64.ykn' }
            $std = Join-Path $bin $stdName
            if ($StructuredOnly) {
                $tree = Build-CoroutineSample "$work/new" 'tree' 'task_tree' $backend $run
                foreach ($count in 2000,20000) {
                    foreach ($mode in 'chain','chain-cancel','fanout','fanout-cancel') {
                        Measure-CoroutineScenario "tree.$backend" $std $tree $mode $count
                    }
                }
                Measure-CoroutineScenario "tree.$backend" $std $tree 'repeat' $RepeatRounds
                continue
            }
            $ordinary = Build-CoroutineSample "$work/new" plain sync_calls $backend $run
            Measure-CoroutineScenario "plain.$backend" $std $ordinary sync 0
            if ($IncludeCompiler) {
                $variants = if ($run % 2) { 0,1,2 } else { 2,1,0 }
                foreach ($v in $variants) {
                    $null = Build-CoroutineSample "$work/new" "chain$v" 'call_chain' $backend $run $chains[$v]
                }
            }
            $coro = Build-CoroutineSample "$work/new" 'tasks' 'coro_tasks' $backend $run
            Measure-CoroutineScenario "tasks.$backend" $std $coro 'quick' 0
            foreach ($depth in 0,50) {
                foreach ($mode in 'yield','batch','wait','cancel') {
                    Measure-CoroutineScenario "tasks.$backend" $std $coro $mode $depth
                }
            }
        }
    }
    foreach ($key in ($values.Keys | Sort-Object)) {
        $ordered = $values[$key] | Sort-Object
        if (@($ordered).Count -ne $Runs) { throw "Missing measurement: $key" }
        "$key $(@($ordered)[[math]::Floor($Runs / 2)])"
    }
    if ($IncludeCompiler) {
        Measure-CoroutineCompilerSuite 'plain' $bin
    }
} finally {
    $absolute = (Resolve-Path -LiteralPath $work).Path
    if ((Split-Path $absolute -Parent) -eq $workParent -and $absolute -eq $work) {
        Remove-Item -LiteralPath $absolute -Recurse -Force
    }
}
