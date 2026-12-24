function Invoke-PluginCase($label,$expected,[string[]]$arguments,$exe="$bin/yani.exe",$pattern='') {
    $ErrorActionPreference = 'Continue'
    $log = & $exe @arguments 2>&1 | ForEach-Object { $_.ToString() } | Out-String -Width 4096
    $code = $LASTEXITCODE
    $ok = ($code -eq $expected -and $log -match $pattern)
    $result = if ($ok) { 'PASS' } else { $script:failures++; 'FAIL' }
    "[$result] $label expected=$expected actual=$code"
    if (!$ok -and $log.Trim()) { $log.Trim() }
}
