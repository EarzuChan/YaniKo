# 在独立副本中串行重建两套工具，原型产物不能混入正式 SDK
param(
    [ValidateRange(1, 21)][int]$Rounds = 3,
    [ValidateSet('base', 'node')][string[]]$Variants = @('base', 'node'),
    [switch]$SkipBuild
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/../..").Path
$work = "$root/build/m6ex2"
$bin = 'build/windows/x64/release/bin'
$utf8 = [Text.UTF8Encoding]::new($false)

function Assert-Headroom {
    $os = Get-CimInstance Win32_OperatingSystem
    if ($os.FreeVirtualMemory -lt 2200000 -or $os.FreePhysicalMemory -lt 1500000) {
        throw 'Insufficient free memory for the next build. Close other applications and retry.'
    }
}

function Build-Tools([string]$variant) {
    $dest = "$work/$variant"
    New-Item -ItemType Directory -Force $dest | Out-Null
    Copy-Item "$root/xmake.lua" $dest
    foreach ($dir in 'include','cli','ykc','ykrt','ykdev','std','tests') {
        robocopy "$root/$dir" "$dest/$dir" /E /XD .yani_cache build /XF *.obj *.exe *.lib /NJH /NJS /NFL /NDL /NP | Out-Null
        if ($LASTEXITCODE -ge 8) { throw "Cannot copy $dir" }
    }
    Push-Location $dest
    try {
        Assert-Headroom
        $enabled = if ($variant -eq 'base') { 'n' } else { 'y' }
        xmake f -P . -a x64 -m release "--m6ex2=$enabled"
        if ($LASTEXITCODE -ne 0 -or !(Test-Path .xmake/windows/x64/xmake.conf)) { throw "Cannot configure $variant" }
        foreach ($target in 'yani','m6ex2_driver','m6ex2_core','c_aot_image_header_check') {
            Assert-Headroom
            xmake build -P . -j 1 $target
            if ($LASTEXITCODE -ne 0) { throw "Cannot build $variant $target" }
        }
    } finally { Pop-Location }
}

function Write-Samples([string]$variant) {
    $dir = "$work/$variant"
    $src = "$dir/sample"
    New-Item -ItemType Directory -Force "$src/maker/src","$src/check/src","$dir/out","$dir/patch" | Out-Null
    Copy-Item "$PSScriptRoot/maker/yaniko.module.yaml" "$src/maker/"
    Copy-Item "$PSScriptRoot/maker/src/Maker.yk" "$src/maker/src/"
    Copy-Item "$PSScriptRoot/check/yaniko.module.yaml" "$src/check/"
    Copy-Item "$PSScriptRoot/check/src/Common.yk" "$src/check/src/"
    if ($variant -eq 'base') {
        if (Test-Path "$src/check/src/Check.yk") { throw 'Unexpected prototype source in baseline' }
    } else {
        Copy-Item "$PSScriptRoot/check/src/Check.yk" "$src/check/src/"
    }
    $source = [IO.File]::ReadAllText("$src/maker/src/Maker.yk")
    foreach ($tag in 'v2','bad') {
        $patch = if ($tag -eq 'v2') {
            $source.Replace('revision(): Int = 1','revision(): Int = 2')
        } else {
            $source.Replace('val n: Int','val n: Long') + "`nfun fail(): Int = panic(`"must not run`")`nval boom: Int = fail()`n"
        }
        New-Item -ItemType Directory -Force "$src/$tag/src" | Out-Null
        Copy-Item "$src/maker/yaniko.module.yaml" "$src/$tag/"
        [IO.File]::WriteAllText("$src/$tag/src/Maker.yk", $patch, $utf8)
        & "$dir/$bin/yani.exe" build "$src/$tag" --bytecode -o "$dir/patch"
        if ($LASTEXITCODE -ne 0) { throw "Cannot build $tag" }
        Copy-Item "$dir/patch/maker.ykb" "$dir/out/maker_$tag.ykb"
    }
}

function Measure-Module([string]$variant, [string]$module, [string]$backend, [int]$round) {
    Assert-Headroom
    $dir = "$work/$variant"
    $src = if ($module -eq 'std') { "$dir/std" } else { "$dir/sample/$module" }
    $ext = if ($backend -eq 'bytecode') { 'ykb' } else { 'ykn' }
    $file = "$dir/out/$module.$ext"
    $out = if ($module -eq 'std') { $file } else { "$dir/out" }
    $timer = [Diagnostics.Stopwatch]::StartNew()
    & "$dir/$bin/yani.exe" build $src "--$backend" -o $out
    $timer.Stop()
    if ($LASTEXITCODE -ne 0) { throw "Cannot compile $variant $module $backend" }
    $size = (Get-Item $file).Length
    $c = if ($backend -eq 'aot') { (Get-Item "$dir/out/$module.c").Length } else { 0 }
    $ms = $timer.Elapsed.TotalMilliseconds.ToString('F3', [Globalization.CultureInfo]::InvariantCulture)
    Add-Content "$work/compile.csv" "$round,$variant,$module,$backend,$ms,$size,$c"
}

function Test-Samples([string]$variant, [int]$round) {
    $dir = "$work/$variant"
    if ($round -eq 1) {
        # 确认生成的 C 只有一个工厂实现，另查优化后的 IR 是否仍保留直接调用
        $source = [IO.File]::ReadAllText("$dir/out/maker.c")
        $bodies = [regex]::Matches($source, '(?m)^static inline [^\r\n]*? (yk_\w*fresh\w*)\([^\r\n]*\) \{')
        if ($bodies.Count -ne 1) { throw "Unexpected AOT factory count for $variant" }
        $factory = $bodies[0].Groups[1].Value
        if ([regex]::Matches($source, " = $factory\(").Count -ne 32) { throw 'Unexpected AOT factory call sites' }
        if ($variant -eq 'node' -and ($source.Contains('ykc_intern_type_name') -or !$source.Contains('yk_type_context('))) { throw 'Unexpected AOT context representation' }
        clang --target=x86_64-pc-windows-msvc -std=c11 -ffreestanding -nostdlibinc -DYK_AOT_IMAGE -fno-stack-protector -funwind-tables -Wall -Wextra -Werror -O2 "-I$dir/include" -S -emit-llvm "$dir/out/maker.c" -o "$dir/out/maker.ll"
        if ($LASTEXITCODE -ne 0) { throw "Cannot inspect optimized IR for $variant" }
        $ir = [IO.File]::ReadAllText("$dir/out/maker.ll")
        $defs = [regex]::Matches($ir, "(?m)^define [^\r\n]*@$factory\(").Count
        $calls = [regex]::Matches($ir, "(?m)^ [^\r\n]*call [^\r\n]*@$factory\(").Count
        if ($variant -eq 'node' -and ($defs -ne 1 -or $calls -lt 1)) { throw 'Expected a shared factory in optimized IR' }
        Set-Content "$dir/sharing.log" "factory=$factory cDefinitions=1 cCalls=32 irDefinitions=$defs irCalls=$calls"
        & "$dir/$bin/m6ex2_core.exe" "$dir/out" 32 32 2 > "$dir/core.log"
        if ($LASTEXITCODE -ne 0) { throw "Core-only test failed for $variant" }
        $env:YK_GC_STRESS = '1'
        & "$dir/$bin/m6ex2_driver.exe" "$dir/out" 32 32 2 > "$dir/stress.log"
        if ($LASTEXITCODE -ne 0) { throw "GC stress test failed for $variant" }
        $env:YK_GC_STRESS = '0'
    }
    & "$dir/$bin/m6ex2_driver.exe" "$dir/out" > "$dir/run-$round.log"
    if ($LASTEXITCODE -ne 0) { throw "Test failed for $variant round $round" }
}

function Test-Isolation {
    # 擦除工具必须真正拒绝完整样本，两套工具也不能混用产物
    Assert-Headroom
    & "$work/base/$bin/yani.exe" build "$PSScriptRoot/check" --bytecode -o "$work/negative" *> "$work/negative.log"
    if ($LASTEXITCODE -eq 0 -or !(Select-String -Quiet -SimpleMatch 'cannot check for instance of erased generic type' "$work/negative.log")) {
        throw 'Expected the baseline compiler to reject erased generic checks'
    }
    foreach ($v in 'base', 'node') {
        $other = if ($v -eq 'base') { 'node' } else { 'base' }
        foreach ($target in 'driver', 'core') {
            $log = "$work/$v/reject-$target.log"
            & "$work/$v/$bin/m6ex2_$target.exe" "$work/$other/out" 32 32 2 *> $log
            if ($LASTEXITCODE -ne 1 -or !(Select-String -Quiet -SimpleMatch 'rebuild the' $log)) {
                throw "Expected a version mismatch for $v $target"
            }
        }
    }
}

$oldStress = $env:YK_GC_STRESS
try {
    $PSNativeCommandUseErrorActionPreference = $false
    $env:YK_GC_STRESS = '0'
    foreach ($v in $Variants) {
        if (!$SkipBuild) { Build-Tools $v }
        Write-Samples $v
    }
    Set-Content "$work/compile.csv" 'round,variant,module,backend,ms,bytes,cBytes'
    for ($i = 1; $i -le $Rounds; ++$i) {
        $order = $Variants.Clone()
        if ($i % 2 -eq 0) { [array]::Reverse($order) }
        foreach ($module in 'std','maker','check') {
            foreach ($backend in 'bytecode','aot') {
                foreach ($v in $order) { Measure-Module $v $module $backend $i }
            }
        }
        foreach ($v in $order) { Test-Samples $v $i }
    }
    if ($Variants -contains 'base' -and $Variants -contains 'node') { Test-Isolation }
    Write-Host "Passed. Logs and measurements in $work"
} finally { $env:YK_GC_STRESS = $oldStress }
