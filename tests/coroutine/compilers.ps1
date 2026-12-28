function Initialize-CoroutineCompilers([string] $Work, [string] $CurrentBin, [string] $BaselineBin) {
    $std = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../../std'))
    Copy-Item -LiteralPath $std -Destination (Join-Path $Work 'std') -Recurse
    $branches = @{ new = $CurrentBin }
    if ($BaselineBin) { $branches.old = $BaselineBin }
    foreach ($side in $branches.Keys) {
        $dir = Join-Path $Work $side
        New-Item -ItemType Directory -Path $dir | Out-Null
        $bin = $branches[$side]
        $project = [IO.Path]::GetFullPath((Join-Path $bin '../../../../..'))
        Copy-Item -LiteralPath "$project/include" -Destination $dir -Recurse
        Copy-Item -LiteralPath "$bin/yani.exe", "$bin/../lib/ykimage_support_x64.obj" -Destination $dir
    }
}
