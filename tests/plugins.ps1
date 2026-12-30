param([Parameter(Mandatory=$true)][string]$Bin)
$ErrorActionPreference = 'Stop'
$Bin = (Resolve-Path -LiteralPath $Bin).Path
$yani = Join-Path $Bin 'yani.exe'
$runner = Join-Path $Bin 'yani-host.exe'
$context = "--plugin=$Bin/yk_plugin_context.dll"
$guard = "--plugin=$Bin/yk_plugin_guard.dll"
$probe = "--plugin=$Bin/yk_plugin_probe.dll"
$root = Join-Path $PSScriptRoot 'plugins'
$work = Join-Path ([IO.Path]::GetTempPath()) ("yk_plugins_" + [Guid]::NewGuid())
[void](New-Item -ItemType Directory -Path $work)
function Invoke-YkCheck([int]$expected, [string[]]$arguments, [string[]]$patterns = @(), [string]$exe = $yani) {
    $ErrorActionPreference = 'Continue'
    $log = (& $exe @arguments 2>&1 | ForEach-Object { $_.ToString() } | Out-String -Width 4096)
    $code = $LASTEXITCODE
    if ($code -ne $expected) { throw "Expected $expected, got $code from $exe $arguments`n$log" }
    Write-Output "[PASS] $exe $arguments expected=$expected actual=$code"
    foreach ($pattern in $patterns) {
        if ($log -notmatch $pattern) { throw "Missing $pattern in $log" }
    }
}
try {
    foreach ($mode in '--bytecode', '--aot') {
        Invoke-YkCheck 54 @('run', $mode, $context, $guard, "$root/order.yk")
        Invoke-YkCheck 64 @('run', $mode, $guard, $context, "$root/order.yk")
        Invoke-YkCheck 32 @('run', $mode, $context, "$root/order.yk")
        Invoke-YkCheck 42 @('run', $mode, $guard, "$root/order.yk")
        Invoke-YkCheck 37 @('run', $mode, $context, "$root/recursive.yk")
        Invoke-YkCheck 54 @('run', $mode, $context, "$root/refs.yk")
        Invoke-YkCheck 42 @('run', $mode, $context, "$root/suspend.yk")
        Invoke-YkCheck 0 @('build', $mode, $context, "$root/app", '--out', $work)
    }
    foreach ($lib in 'ykb','ykn') {
        foreach ($app in 'ykb','ykn') {
            Invoke-YkCheck 19 @("$Bin/std.ykb", "$work/liba.$lib", "$work/app.$app") @() $runner
        }
    }
    Invoke-YkCheck 0 @('build', '--bytecode', "$root/liba", '--out', "$work/old")
    Invoke-YkCheck 100 @("$Bin/std.ykb","$work/old/liba.ykb","$work/app.ykb") @('mismatch') $runner
    Invoke-YkCheck 101 @('run', "--plugin=$Bin/yk_plugin_invalid.dll", $guard, "$root/order.yk") @("plugin 'invalid', pass 'bad-type', declaration 'main': expected Unit, got Int")
    Invoke-YkCheck 101 @('run', "--plugin=$Bin/yk_plugin_mismatch.dll", "$root/order.yk") @('ABI version mismatch')
    Invoke-YkCheck 101 @('run', "--plugin=$work/missing.dll", "$root/order.yk") @('cannot load plugin')
    [IO.File]::WriteAllText("$work/probe.yk", "internal fun probe(): Int = 7`ninternal fun main(): Int = probe()")
    Invoke-YkCheck 9 @($probe,'run',$probe,"$work/probe.yk")
    $broken = [IO.File]::ReadAllText("$root/refs.yk").Replace("    @Trace`n    internal fun add", "    internal fun add")
    [IO.File]::WriteAllText("$work/broken.yk", $broken)
    Invoke-YkCheck 101 @('run', $context,"$work/broken.yk") @('inconsistent interface dispatch')
    $recursive = [IO.File]::ReadAllText("$root/recursive.yk")
    [IO.File]::WriteAllText("$work/missing.yk", $recursive.Replace('fun context()', 'fun absent()'))
    Invoke-YkCheck 101 @('run', $context, "$work/missing.yk") @("declaration 'descend': missing context")
    $native = $recursive.Substring(0, $recursive.IndexOf('@Trace')) + "@Trace`n@Native(`"test`")`ninternal fun outside(x: Int): Int`ninternal fun main(): Int = 0"
    [IO.File]::WriteAllText("$work/native.yk", $native)
    Invoke-YkCheck 101 @('run', $context, "$work/native.yk") @("declaration 'outside': cannot change native")
    $suspend = [IO.File]::ReadAllText("$root/suspend.yk")
    [IO.File]::WriteAllText("$work/hidden.yk", $suspend.Replace('internal suspend fun main', "@Trace`ninternal suspend fun main"))
    Invoke-YkCheck 101 @('run', $context, "$work/hidden.yk") @("declaration 'main': invalid context provider, entry point")
    [void](New-Item -ItemType Directory -Path "$work/invalid/src" -Force)
    $test = (Resolve-Path -LiteralPath "$PSScriptRoot/../test").Path.Replace('\', '/')
    [IO.File]::WriteAllText("$work/invalid/yaniko.module.yaml", "name: invalid`ndependencies:`n    test: $test`n")
    [IO.File]::WriteAllText("$work/invalid/src/Test.yk", "import test.*`n@Test`ninternal suspend fun example() {}`n")
    Invoke-YkCheck 101 @('test', "$work/invalid") @("declaration 'example': a test function cannot suspend")
    Invoke-YkCheck 1 @('test', "$root/suite") @('(?s)PASS. VM first.*FAIL. VM fails.*PASS. VM last.*VM 2/3 passed.*PASS. AOT first.*FAIL. AOT fails.*PASS. AOT last.*AOT 2/3 passed')
    & "$PSScriptRoot/plugin-propagation.ps1" -Bin $Bin -w "$work/propagation"
    & "$PSScriptRoot/plugin-semantic.ps1" -bin $Bin -w "$work/semantic"
    & "$PSScriptRoot/plugin-bindings.ps1" -Root (Split-Path $PSScriptRoot) -bin $Bin -w "$work/bindings"
    & "$PSScriptRoot/plugin-dependencies.ps1" -Root (Split-Path $PSScriptRoot) -bin $Bin -w "$work/dependencies"
    Write-Output 'plugin matrix passed'
} finally {
    if ((Resolve-Path -LiteralPath $work).Path -eq $work -and (Split-Path $work -Leaf) -match '^yk_plugins_[a-f0-9-]{36}$') {
        Remove-Item -LiteralPath $work -Recurse -Force
    }
}
