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

function Test-CoroutineLinkContract([string] $Name, [string] $Expected, [string] $Alternate) {
    $sample = Join-Path $work $Name
    $utf8 = [Text.UTF8Encoding]::new($false)
    foreach ($dir in 'provider', 'alternate/provider', 'screen') {
        $module = Split-Path -Leaf $dir
        $manifest = "name: $module`n"
        if ($module -eq 'screen') { $manifest += "dependencies:`n    provider: ../provider`n" }
        New-Item -ItemType Directory -Path "$sample/$dir/src" | Out-Null
        [IO.File]::WriteAllText("$sample/$dir/yaniko.module.yaml", $manifest, $utf8)
    }
    $api = "namespace provider`npublic class Holder<T>(val value: T)`npublic suspend fun app(g: "
    [IO.File]::WriteAllText("$sample/provider/src/Api.yk", $api + $Expected + "): Int = 33`n", $utf8)
    [IO.File]::WriteAllText("$sample/alternate/provider/src/Api.yk", $api + $Alternate + "): Int = 44`n", $utf8)
    [IO.File]::WriteAllText("$sample/screen/src/Call.yk", "import provider.app`npublic suspend fun hold(): Int = app(null)`nfun main(): Int = 0`n", $utf8)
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
            Invoke-CoroutineTool "$other/yani-host.exe" @("$sdk/$std", "$dir/sync_calls.$ext")
            Invoke-CoroutineTool "$other/yani-host.exe" @("$other/$std", "$dir/sync_calls.$ext")
            if ($side -eq 'new') {
                Invoke-CoroutineTool "$work/new/yani.exe" @('build', $tasks, "--$mode", '--target', 'x64', '--out', $dir)
                Invoke-CoroutineTool "$current/yani-host.exe" @("$current/$std", "$dir/coro_tasks.$ext")
                Assert-CoroutineRejected "$baseline/yani-host.exe" @("$baseline/$std", "$dir/coro_tasks.$ext") 'version|ABI|format'
            }
        }
        Invoke-CoroutineTool "$dir/yani.exe" @('pack', $sync, '--target', 'x64', '--out', "$dir/sync_calls.yklib")
        Invoke-CoroutineTool "$other/yani-host.exe" @("$other/std_x64.ykn", "$dir/sync_calls.yklib")
    }
    Invoke-CoroutineTool "$current/artifact_compat.exe" @("$work/old/sync_calls.ykb", "$work/new/sync_calls.ykb", "$sync/src/Sync.yk", "$baseline/std.ykb", "$current/std.ykb")
    $utf8 = [Text.UTF8Encoding]::new($false)
    foreach ($side in 'old','new') {
        $other = if ($side -eq 'old') { 'new' } else { 'old' }
        $consumer = Join-Path $work "consumer-$side"
        New-Item -ItemType Directory -Path "$consumer/src" | Out-Null
        [IO.File]::WriteAllText("$consumer/yaniko.module.yaml", "name: downstream`ndependencies:`n  sync_calls: ../$other/sync_calls.yklib`n", $utf8)
        [IO.File]::WriteAllText("$consumer/src/Call.yk", "import sync_calls.calls`nfun main(): Int = calls(1) - 5`n", $utf8)
        foreach ($mode in 'bytecode','aot') {
            $ext = if ($mode -eq 'bytecode') { 'ykb' } else { 'ykn' }
            Invoke-CoroutineTool "$work/$side/yani.exe" @('build', $consumer, "--$mode", '--target', 'x64', '--out', "$consumer/out")
            foreach ($sdk in $baseline,$current) {
                $std = if ($mode -eq 'bytecode') { 'std.ykb' } else { 'std_x64.ykn' }
                foreach ($library in 'old','new') {
                    & "$sdk/yani-host.exe" "$sdk/$std" "$work/$library/sync_calls.$ext" "$consumer/out/downstream.$ext"
                    if ($LASTEXITCODE -ne 33) { throw "Cross-version consumer failed: $side $library $sdk $ext ($LASTEXITCODE)" }
                }
            }
        }
    }
    Assert-CoroutineRejected "$work/new/yani.exe" @('pack', $tasks, '--bytecode-only', '--out', "$work/coro_tasks.yklib") 'experimental suspend contracts'
    if (Test-Path -LiteralPath "$work/coro_tasks.yklib") { throw 'Found an invalid experimental archive' }

    $foreign = "#include `"yaniko/detail/coroutine.h`"`n#undef YK_CORO_ABI_VERSION`n#define YK_CORO_ABI_VERSION 0u`n"
    [IO.File]::WriteAllText("$work/foreign.h", $foreign, $utf8)
    Assert-CoroutineRejected 'clang.exe' @('--target=x86_64-pc-windows-msvc', '-std=c11', '-ffreestanding', '-nostdlibinc', '-DYK_AOT_IMAGE', '-fsyntax-only',
        '-include', "$work/foreign.h", "-I$root/include", "$work/new/coro_tasks.c") 'Coroutine image ABI mismatch'

    Invoke-CoroutineTool 'clang.exe' @('--target=x86_64-pc-windows-msvc', '-std=c11', '-ffreestanding', '-nostdlibinc', '-DYK_AOT_IMAGE', '-fno-stack-protector', '-funwind-tables', '-Wall', '-Wextra', '-Werror', '-O2',
        "-I$root/include", '-c', "$work/old/sync_calls.c", '-o', "$work/old.obj")
    Invoke-CoroutineTool 'lld-link.exe' @('/nologo', '/dll', '/noentry', '/nodefaultlib', '/incremental:no', '/include:ykc_image_meta', '/machine:x64', "/out:$work/relinked.ykn", "$work/old.obj", "$build/lib/ykimage_support_x64.obj")
    foreach ($sdk in $baseline,$current) {
        Invoke-CoroutineTool "$sdk/yani-host.exe" @("$sdk/std_x64.ykn", "$work/relinked.ykn")
    }
    'Passed ordinary ABI 29 / bytecode 12.0 / archive v1 interchange, relinking and experimental isolation'
} finally {
    $absolute = (Resolve-Path -LiteralPath $work).Path
    if ((Split-Path $absolute -Parent) -eq $build -and $absolute -eq $work) {
        Remove-Item -LiteralPath $absolute -Recurse -Force
    }
}
