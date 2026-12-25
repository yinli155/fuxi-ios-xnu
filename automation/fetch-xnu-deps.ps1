$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$cache = Join-Path $root 'reference\xnu-deps'
New-Item -ItemType Directory -Force -Path $cache | Out-Null
$env:GIT_TERMINAL_PROMPT = '0'

$sources = @(
    @('AvailabilityVersions', 'https://github.com/apple-oss-distributions/AvailabilityVersions.git', '5d9baee345b3bc72b26c71adc65f94f2d5e9ced2'),
    @('libdispatch', 'https://github.com/apple-oss-distributions/libdispatch.git', 'a641558f447659d90ad002ef0ee6f0212273fbfc'),
    @('libpthread', 'https://github.com/apple-oss-distributions/libpthread.git', 'a6c70ca0e544347a0377babf748f831577ec24f9'),
    @('mm_bootstrap_cmds', 'https://github.com/markmentovai/bootstrap_cmds', 'f337e600741638896fb6056ce87c6479f74b89a3'),
    @('tcsh', 'https://github.com/tcsh-org/tcsh.git', 'b7db07931546178c4cb2542b5fc850c483628ed5'),
    @('unifdef', 'https://github.com/fanf2/unifdef.git', '08d12cd3059fe072929ea001ad9833f5487fd355')
)
foreach ($source in $sources) {
    $name, $url, $rev = $source
    $target = (Join-Path $cache "$name.git").Replace('\', '/')
    if (-not (Test-Path -LiteralPath "$target/HEAD")) {
        git init --bare -q $target
        if ($LASTEXITCODE -ne 0) { throw "Cannot initialize $target" }
    }
    git -c "safe.directory=$target" -C $target cat-file -e "${rev}^{commit}" 2>$null
    if ($LASTEXITCODE -ne 0) {
        git -c "safe.directory=$target" -C $target fetch -q --depth 1 $url "${rev}:refs/heads/pinned"
        if ($LASTEXITCODE -ne 0) { throw "Cannot fetch $name $rev" }
        git -c "safe.directory=$target" -C $target symbolic-ref HEAD refs/heads/pinned
        if ($LASTEXITCODE -ne 0) { throw "Cannot update $name HEAD" }
    }
    Write-Output "$name $rev"
}
