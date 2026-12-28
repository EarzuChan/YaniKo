param(
    [Parameter(Mandatory)] [string] $BaselineBin
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'compilers.ps1')
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../..'))
$build = Join-Path $root 'build/windows/x64/release'
$current = Join-Path $build 'bin'
$baseline = (Resolve-Path -LiteralPath $BaselineBin).Path
$work = Join-Path $build ('coroutine-compat-' + [guid]::NewGuid().ToString('N'))
$sync = Join-Path $PSScriptRoot 'bench/sync_calls'
$tasks = Join-Path $PSScriptRoot 'bench/coro_tasks'

function Invoke-CoroutineTool([string] $Path, [string[]] $Arguments) {
    & $Path @Arguments
    if ($LASTEXITCODE) { throw "Failed: $Path $Arguments" }
}

function Assert-CoroutineRejected([string] $Path, [string[]] $Arguments, [string] $Diagnostic) {
    $command = ($Arguments | ForEach-Object { '"' + $_ + '"' }) -join ' '
    $log = Join-Path $work 'rejected.log'
    $proc = Start-Process -FilePath $Path -ArgumentList $command -WindowStyle Hidden -PassThru -Wait -RedirectStandardError $log
    if (!$proc.ExitCode -or !(Select-String -Quiet -Path $log -Pattern $Diagnostic)) {
        throw "Missing expected rejection ($Diagnostic) for $Path $Arguments. $(Get-Content -LiteralPath $log -Raw)"
    }
}

function Test-CoroutineLinkContract([string] $Name, [string] $Expected, [string] $Alternate, [string] $Modifier = 'suspend ') {
    $sample = Join-Path $work $Name
    $utf8 = [Text.UTF8Encoding]::new($false)
    foreach ($dir in 'provider', 'alternate/provider', 'screen') {
        $module = Split-Path -Leaf $dir
        $manifest = "name: $module`n"
        if ($module -eq 'screen') { $manifest += "dependencies:`n    provider: ../provider`n" }
        New-Item -ItemType Directory -Path "$sample/$dir/src" | Out-Null
        [IO.File]::WriteAllText("$sample/$dir/yaniko.module.yaml", $manifest, $utf8)
    }
    $api = "namespace provider`npublic class Holder<T>(val value: T)`npublic ${Modifier}fun app(g: "
    [IO.File]::WriteAllText("$sample/provider/src/Api.yk", $api + $Expected + "): Int = 33`n", $utf8)
    [IO.File]::WriteAllText("$sample/alternate/provider/src/Api.yk", $api + $Alternate + "): Int = 44`n", $utf8)
    [IO.File]::WriteAllText("$sample/screen/src/Call.yk", "import provider.app`npublic ${Modifier}fun hold(): Int = app(null)`nfun main(): Int = 0`n", $utf8)
    foreach ($mode in '--bytecode','--aot') {
        Invoke-CoroutineTool "$work/new/yani.exe" @('build', "$sample/screen", $mode, '--target', 'x64', '--out', "$sample/matched")
        Invoke-CoroutineTool "$work/new/yani.exe" @('build', "$sample/alternate/provider", $mode, '--target', 'x64', '--out', "$sample/mismatch")
    }
    foreach ($consumer in 'ykb','ykn') {
        $std = if ($consumer -eq 'ykb') { 'std.ykb' } else { 'std_x64.ykn' }
        foreach ($provider in 'ykb','ykn') {
            Invoke-CoroutineTool "$current/yani-host.exe" @("$current/$std", "$sample/matched/provider.$provider", "$sample/matched/screen.$consumer")
            Assert-CoroutineRejected "$current/yani-host.exe" @("$current/$std", "$sample/mismatch/provider.$provider", "$sample/matched/screen.$consumer") 'function .*provider::app'
        }
    }
    "Checked matched and mismatched $Name callbacks in four VM/AOT combinations"
}

New-Item -ItemType Directory -Path $work | Out-Null
try {
    Initialize-CoroutineCompilers $work $current $baseline
    Test-CoroutineLinkContract 'plain' '(() -> Int)?' '() -> Int?' ''
    Test-CoroutineLinkContract 'nested-null' 'Holder<(() -> Int)?>?' 'Holder<() -> Int?>?' ''
    Test-CoroutineLinkContract 'receiver' 'Holder<String.() -> Int>?' 'Holder<(String) -> Int>?' ''
    Test-CoroutineLinkContract 'nullable' '(() -> Int)?' '() -> Int?'
    Test-CoroutineLinkContract 'generic' 'Holder<Array<suspend () -> Int>?>?' 'Holder<Array<() -> Int>?>?'
    foreach ($side in 'new','old') {
        $sdk = if ($side -eq 'new') { $current } else { $baseline }
        $other = if ($side -eq 'new') { $baseline } else { $current }
        $dir = Join-Path $work $side
        foreach ($mode in 'bytecode','aot') {
            $ext = if ($mode -eq 'bytecode') { 'ykb' } else { 'ykn' }
            $std = if ($mode -eq 'bytecode') { 'std.ykb' } else { 'std_x64.ykn' }
            Invoke-CoroutineTool "$dir/yani.exe" @('build', $sync, "--$mode", '--target', 'x64', '--out', $dir)
            Invoke-CoroutineTool "$sdk/yani-host.exe" @("$sdk/$std", "$dir/sync_calls.$ext")
            Assert-CoroutineRejected "$other/yani-host.exe" @("$other/$std", "$dir/sync_calls.$ext") 'version|ABI|format'
            if ($side -eq 'new') {
                Invoke-CoroutineTool "$work/new/yani.exe" @('build', $tasks, "--$mode", '--target', 'x64', '--out', $dir)
                Invoke-CoroutineTool "$current/yani-host.exe" @("$current/$std", "$dir/coro_tasks.$ext")
                Assert-CoroutineRejected "$baseline/yani-host.exe" @("$baseline/$std", "$dir/coro_tasks.$ext") 'revision|ABI'
            }
        }
        Invoke-CoroutineTool "$dir/yani.exe" @('pack', $sync, '--target', 'x64', '--out', "$dir/sync_calls.yklib")
        Assert-CoroutineRejected "$other/yani-host.exe" @("$other/std_x64.ykn", "$dir/sync_calls.yklib") 'version|ABI|format'
    }
    # 同版两次独立生成必须能交替替换。跨代没有构造证据，不能再混装
    Invoke-CoroutineTool "$work/new/yani.exe" @('build', $sync, '--bytecode', '--out', "$work/repeated")
    Invoke-CoroutineTool "$current/artifact_compat.exe" @("$work/new/sync_calls.ykb", "$work/repeated/sync_calls.ykb", "$sync/src/Sync.yk", "$current/std.ykb", "$current/std.ykb")
    $utf8 = [Text.UTF8Encoding]::new($false)
    foreach ($side in 'old','new') {
        $other = if ($side -eq 'old') { 'new' } else { 'old' }
        $consumer = Join-Path $work "consumer-$side"
        New-Item -ItemType Directory -Path "$consumer/src" | Out-Null
        [IO.File]::WriteAllText("$consumer/yaniko.module.yaml", "name: downstream`ndependencies:`n  sync_calls: ../$other/sync_calls.yklib`n", $utf8)
        [IO.File]::WriteAllText("$consumer/src/Call.yk", "import sync_calls.calls`nfun main(): Int = calls(1) - 5`n", $utf8)
        foreach ($mode in 'bytecode','aot') {
            Assert-CoroutineRejected "$work/$side/yani.exe" @('build', $consumer, "--$mode", '--target', 'x64', '--out', "$consumer/out") 'version|ABI|format'
        }
    }
    Assert-CoroutineRejected "$work/new/yani.exe" @('pack', $tasks, '--bytecode-only', '--out', "$work/coro_tasks.yklib") 'experimental suspend contracts'
    if (Test-Path -LiteralPath "$work/coro_tasks.yklib") { throw 'Found an invalid experimental archive' }

    $foreign = "#include `"yaniko/detail/coroutine.h`"`n#undef YK_CORO_ABI_VERSION`n#define YK_CORO_ABI_VERSION 0u`n"
    [IO.File]::WriteAllText("$work/foreign.h", $foreign, $utf8)
    Assert-CoroutineRejected 'clang.exe' @('--target=x86_64-pc-windows-msvc', '-std=c11', '-ffreestanding', '-nostdlibinc', '-DYK_AOT_IMAGE', '-fsyntax-only',
        '-include', "$work/foreign.h", "-I$root/include", "$work/new/coro_tasks.c") 'Coroutine image ABI mismatch'

    [IO.File]::WriteAllText("$work/foreign.h", "#include `"yaniko/runtime.h`"`n#undef YK_RUNTIME_ABI_VERSION`n#define YK_RUNTIME_ABI_VERSION 29u`n", $utf8)
    Assert-CoroutineRejected 'clang.exe' @('--target=x86_64-pc-windows-msvc', '-std=c11', '-ffreestanding', '-nostdlibinc', '-DYK_AOT_IMAGE', '-fsyntax-only',
        '-include', "$work/foreign.h", "-I$root/include", "$work/new/sync_calls.c") 'Runtime image ABI mismatch'
    'Passed ordinary ABI 30 / bytecode 13.0 migration, archive v1 rejection and experimental isolation'
} finally {
    $absolute = (Resolve-Path -LiteralPath $work).Path
    if ((Split-Path $absolute -Parent) -eq $build -and $absolute -eq $work) {
        Remove-Item -LiteralPath $absolute -Recurse -Force
    }
}
