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
$tasks = Join-Path $work 'susp_calls.yk'
$utf8 = [Text.UTF8Encoding]::new($false)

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

function Test-CoroutineImageBuild([string] $Side, [string] $Other, [string] $Module) {
    $dir = Join-Path $work $Side
    $foreign = Join-Path $work $Other
    $src = "$dir/$Module.c"
    $obj = "$dir/$Module.obj"
    $clang = @('--target=x86_64-pc-windows-msvc', '-std=c11', '-ffreestanding', '-nostdlibinc', '-DYK_AOT_IMAGE', '-fno-stack-protector', '-funwind-tables')
    Assert-CoroutineRejected 'clang.exe' ($clang + @('-fsyntax-only', "-I$foreign/include", $src)) 'Runtime image ABI mismatch'
    Invoke-CoroutineTool 'clang.exe' ($clang + @('-c', "-I$dir/include", $src, '-o', $obj))
    <# 头文件匹配但支持对象过期时也必须在链接阶段失败 #>
    Assert-CoroutineRejected 'lld-link.exe' @('/nologo', '/DLL', '/NOENTRY', '/NODEFAULTLIB', '/INCREMENTAL:NO', '/INCLUDE:ykc_image_meta', '/MACHINE:X64',
        "/OUT:$dir/$Module-mismatch.ykn", $obj, "$foreign/ykimage_support_x64.obj") 'undefined symbol: ykc_image_module_desc'
    if ($Side -eq 'new' -and $Module -eq 'susp_calls') {
        <# 各自颠倒一处挂起标记，其余符号和签名哈希均不变 #>
        $original = [IO.File]::ReadAllText($src).Replace("`r`n", "`n")
        function Test-AlteredImage([string] $Before, [string] $After, [string] $Diagnostic) {
            $edited = $original.Replace($Before, $After)
            if ($edited -ceq $original) { throw "Missing $Before in $src" }
            [IO.File]::WriteAllText("$dir/flags.c", $edited, $utf8)
            Invoke-CoroutineTool 'clang.exe' ($clang + @('-c', "-I$dir/include", "$dir/flags.c", '-o', "$dir/flags.obj"))
            Invoke-CoroutineTool 'lld-link.exe' @('/nologo', '/DLL', '/NOENTRY', '/NODEFAULTLIB', '/INCREMENTAL:NO', '/INCLUDE:ykc_image_meta', '/MACHINE:X64',
                "/OUT:$dir/flags.ykn", "$dir/flags.obj", "$dir/ykimage_support_x64.obj")
            Assert-CoroutineRejected "$dir/yani-host.exe" @("$dir/std_x64.ykn", "$dir/flags.ykn") $Diagnostic
        }
        Test-AlteredImage '"susp_calls.step", "step", 1u, 0u, 0u, 1u,' '"susp_calls.step", "step", 1u, 0u, 0u, 0u,' 'inconsistent host export function contract'
        Test-AlteredImage "ykc_main_entry,`n    YK_VAL_INT,`n    0u," "ykc_main_entry,`n    YK_VAL_INT,`n    1u," 'inconsistent main contract'
    }
}

function Test-StructuredDeployment {
    $source = Join-Path $work 'scope_api.yk'
    $sample = @'
namespace scope_api

import std.coroutines.*

public suspend fun <T> transfer(value: T): Deferred<T> = coroutineScope {
    async {
        yield()
        value
    }
}

internal suspend fun main(): Int = coroutineScope {
    val answer = async {
        delay(1L)
        40
    }
    val extra = transfer(2)
    answer.await() + extra.await() - 42
}
'@
    [IO.File]::WriteAllText($source, $sample + "`n", $utf8)
    $dir = Join-Path $work 'entry'
    Invoke-CoroutineTool "$current/yani.exe" @('run', $source)
    Invoke-CoroutineTool "$current/yani.exe" @('run', $source, '--aot')
    foreach ($mode in 'bytecode','aot') {
        Invoke-CoroutineTool "$current/yani.exe" @('build', $source, "--$mode", '--target', 'x64', '--out', $dir)
    }
    Invoke-CoroutineTool "$current/yani.exe" @('pack', $source, '--target', 'x64', '--out', "$dir/scope_api.yklib")
    Invoke-CoroutineTool "$current/yani.exe" @('pack', $source, '--bytecode-only', '--out', "$dir/portable.yklib")
    foreach ($ext in 'ykb','ykn') {
        $name = "$dir/scope_api.$ext"
        foreach ($std in 'std.ykb','std_x64.ykn') {
            Invoke-CoroutineTool "$current/yani-host.exe" @("$current/$std", $name)
        }
        Assert-CoroutineRejected "$baseline/yani-host.exe" @("$baseline/std.ykb", $name) '(version|ABI).*rebuild'
    }
    foreach ($archive in 'scope_api','portable') {
        Invoke-CoroutineTool "$current/yani-host.exe" @("$current/std_x64.ykn", "$dir/$archive.yklib")
        Assert-CoroutineRejected "$baseline/yani-host.exe" @("$baseline/std_x64.ykn", "$dir/$archive.yklib") 'ABI.*repack'
    }
    Remove-Item -LiteralPath $source
    $app = Join-Path $dir 'consumer'
    New-Item -ItemType Directory -Path "$app/src" | Out-Null
    [IO.File]::WriteAllText("$app/yaniko.module.yaml", "name: consumer`ndependencies:`n    scope_api: ../scope_api.yklib`n", $utf8)
    [IO.File]::WriteAllText("$app/src/Use.yk", "import scope_api.transfer`npublic suspend fun main(): Int = transfer(`"packed`").await().length - 6`n", $utf8)
    Invoke-CoroutineTool "$current/yani.exe" @('run', $app)
    Invoke-CoroutineTool "$current/yani.exe" @('run', $app, '--aot')
    'Checked suspend main, mixed deployments and sourceless generic Deferred'
}

function Test-CoroutineLinkContract([string] $Name, [string] $Expected, [string] $Alternate, [string] $Modifier = 'suspend ', [string] $ArgumentList = 'null') {
    $sample = Join-Path $work $Name
    foreach ($dir in 'provider', 'alternate/provider', 'screen') {
        $module = Split-Path -Leaf $dir
        $manifest = "name: $module`n"
        if ($module -eq 'screen') { $manifest += "dependencies:`n    provider: ../provider`n" }
        New-Item -ItemType Directory -Path "$sample/$dir/src" | Out-Null
        [IO.File]::WriteAllText("$sample/$dir/yaniko.module.yaml", $manifest, $utf8)
    }
    $api = "namespace provider`npublic class Holder<T>(val value: T)`npublic ${Modifier}fun app("
    [IO.File]::WriteAllText("$sample/provider/src/Api.yk", $api + $Expected + "): Int = 33`n", $utf8)
    [IO.File]::WriteAllText("$sample/alternate/provider/src/Api.yk", $api + $Alternate + "): Int = 44`n", $utf8)
    [IO.File]::WriteAllText("$sample/screen/src/Call.yk", "import provider.app`npublic ${Modifier}fun hold(): Int = app($ArgumentList)`ninternal fun main(): Int = 0`n", $utf8)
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
    "Checked matched and mismatched $Name parameters in four VM/AOT combinations"
}

New-Item -ItemType Directory -Path $work | Out-Null
try {
    Initialize-CoroutineCompilers $work $current $baseline
    foreach ($side in 'new','old') {
        $sdk = if ($side -eq 'new') { $current } else { $baseline }
        Copy-Item -LiteralPath "$sdk/yani-host.exe", "$sdk/std.ykb", "$sdk/std_x64.ykn" -Destination "$work/$side"
    }
    Copy-Item -LiteralPath "$current/artifact_compat.exe" -Destination "$work/new"
    $current = Join-Path $work 'new'
    $baseline = Join-Path $work 'old'
    [IO.File]::WriteAllText($tasks, "namespace susp_calls`npublic suspend fun step(): Int = 41`npublic suspend fun run(): Int = step() + 1`ninternal fun main(): Int = 0`n", $utf8)
    Test-StructuredDeployment
    Test-CoroutineLinkContract 'plain' 'g: (() -> Int)?' 'g: () -> Int?' ''
    Test-CoroutineLinkContract 'nested-null' 'g: Holder<(() -> Int)?>?' 'g: Holder<() -> Int?>?' ''
    Test-CoroutineLinkContract 'receiver' 'g: Holder<String.() -> Int>?' 'g: Holder<(String) -> Int>?' ''
    Test-CoroutineLinkContract 'nullable' 'g: (() -> Int)?' 'g: () -> Int?'
    Test-CoroutineLinkContract 'generic' 'g: Holder<Array<suspend () -> Int>?>?' 'g: Holder<Array<() -> Int>?>?'
    Test-CoroutineLinkContract 'packed' 'vararg xs: Int' 'xs: List<Int>' -ArgumentList '1, 2, 3'
    foreach ($side in 'new','old') {
        $sdk = if ($side -eq 'new') { $current } else { $baseline }
        $other = if ($side -eq 'new') { $baseline } else { $current }
        $opposite = if ($side -eq 'new') { 'old' } else { 'new' }
        $dir = Join-Path $work $side
        foreach ($mode in 'bytecode','aot') {
            $ext = if ($mode -eq 'bytecode') { 'ykb' } else { 'ykn' }
            $std = if ($mode -eq 'bytecode') { 'std.ykb' } else { 'std_x64.ykn' }
            foreach ($module in 'sync_calls','susp_calls') {
                $source = if ($module -eq 'sync_calls') { $sync } else { $tasks }
                Invoke-CoroutineTool "$dir/yani.exe" @('build', $source, "--$mode", '--target', 'x64', '--out', $dir)
                Invoke-CoroutineTool "$sdk/yani-host.exe" @("$sdk/$std", "$dir/$module.$ext")
                Assert-CoroutineRejected "$other/yani-host.exe" @("$other/$std", "$dir/$module.$ext") '(version|ABI).*rebuild'
                if ($mode -eq 'aot') { Test-CoroutineImageBuild $side $opposite $module }
            }
        }
        Invoke-CoroutineTool "$dir/yani.exe" @('pack', $sync, '--target', 'x64', '--out', "$dir/sync_calls.yklib")
        Assert-CoroutineRejected "$other/yani-host.exe" @("$other/std_x64.ykn", "$dir/sync_calls.yklib") 'ABI.*repack'
    }
    <# 同版两次独立生成必须能交替替换。跨代入口契约不同，不能混装 #>
    Invoke-CoroutineTool "$work/new/yani.exe" @('build', $sync, '--bytecode', '--out', "$work/repeated")
    Invoke-CoroutineTool "$current/artifact_compat.exe" @("$work/new/sync_calls.ykb", "$work/repeated/sync_calls.ykb", "$sync/src/Sync.yk", "$current/std.ykb", "$current/std.ykb")
    foreach ($side in 'old','new') {
        $other = if ($side -eq 'old') { 'new' } else { 'old' }
        $consumer = Join-Path $work "consumer-$side"
        New-Item -ItemType Directory -Path "$consumer/src" | Out-Null
        [IO.File]::WriteAllText("$consumer/yaniko.module.yaml", "name: downstream`ndependencies:`n  sync_calls: ../$other/sync_calls.yklib`n", $utf8)
        [IO.File]::WriteAllText("$consumer/src/Call.yk", "import sync_calls.calls`ninternal fun main(): Int = calls(1) - 5`n", $utf8)
        foreach ($mode in 'bytecode','aot') {
            Assert-CoroutineRejected "$work/$side/yani.exe" @('build', $consumer, "--$mode", '--target', 'x64', '--out', "$consumer/out") 'ABI.*repack'
        }
    }
    Invoke-CoroutineTool "$work/new/yani.exe" @('pack', $tasks, '--target', 'x64', '--out', "$work/susp_calls.yklib")
    Invoke-CoroutineTool "$current/yani-host.exe" @("$current/std_x64.ykn", "$work/susp_calls.yklib")
    Assert-CoroutineRejected "$baseline/yani-host.exe" @("$baseline/std_x64.ykn", "$work/susp_calls.yklib") 'ABI.*repack'
    'Passed unified bytecode 16.0 / ABI 33 migration, archive v1, C headers and image support object checks'
} finally {
    $absolute = (Resolve-Path -LiteralPath $work).Path
    if ((Split-Path $absolute -Parent) -eq $build -and $absolute -eq $work) {
        Remove-Item -LiteralPath $absolute -Recurse -Force
    }
}
