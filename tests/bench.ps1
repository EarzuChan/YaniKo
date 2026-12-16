$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
Push-Location "$root/build/windows/x64/release/bin"
try {
    $samples = @{}
    function Add-BenchSample($name, $value) {
        $samples[$name] += @([double]$value)
    }
    for ($run = 0; $run -lt 3; $run++) {
        $lines = & .\yk_bench.exe
        if ($LASTEXITCODE) { throw "Benchmark failed" }
        foreach ($line in $lines) {
            $fields = $line.Split(' ')
            if ($fields[0] -in 'compile','exports','scale8','scale32','scale128') {
                $prefix = if ($fields[1] -eq '0') { 'cold' } else { 'warm' }
                if ($fields[0] -ne 'compile') { $prefix = "$($fields[0])-$prefix" }
                $i = 2
                foreach ($stage in 'std','parse','check','inline','lower','bytecode','c11','peak','verify','contract','shared','symbolic','fingerprint','proof','template','comparison','sharedInstances','specializedInstances') {
                    Add-BenchSample "$prefix-$stage" $fields[$i++]
                }
            } else {
                Add-BenchSample $fields[0] $fields[1]
                if ($fields.Length -eq 4) {
                    Add-BenchSample "$($fields[0])-live" $fields[2]
                    Add-BenchSample "$($fields[0])-heap" $fields[3]
                }
            }
        }
        $timer = [Diagnostics.Stopwatch]::StartNew()
        & clang --target=x86_64-pc-windows-msvc -std=c11 -ffreestanding -nostdlibinc -DYK_AOT_IMAGE -fno-stack-protector -funwind-tables -O2 "-I$root/include" -c bench.c -o bench.obj
        if ($LASTEXITCODE) { throw "Clang failed" }
        Add-BenchSample clang $timer.Elapsed.TotalMilliseconds
        $timer.Restart()
        & lld-link /nologo /dll /noentry /nodefaultlib /incremental:no /machine:x64 /out:bench.ykn bench.obj ../lib/ykimage_support_x64.obj
        if ($LASTEXITCODE) { throw "LLD failed" }
        Add-BenchSample lld $timer.Elapsed.TotalMilliseconds
    }
    foreach ($name in ($samples.Keys | Sort-Object)) {
        $values = $samples[$name] | Sort-Object
        "$name $($values[[math]::Floor($values.Count / 2)])"
    }
} finally {
    Pop-Location
}
