$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$cache = Join-Path $root 'reference\firmware-deps'
New-Item -ItemType Directory -Force -Path $cache | Out-Null
$sources = @(
    @('Mu_Basecore', 'microsoft/mu_basecore', 'cfb93724a06ff86ff5ba971413368a7809ee42a5'),
    @('Mu_Plus', 'microsoft/mu_plus', 'b8d46c71610318e36a661819e1e3c0b8bdda413a'),
    @('Mu_OEM_Sample', 'microsoft/mu_oem_sample', 'b70b4b7bb02c43bf9db2172dfb3ed0457e2361d6'),
    @('Silicium-ACPI', 'Project-Silicium/Silicium-ACPI', '2d465ad77c25de908f0ec7bdfcb57f865b61233c'),
    @('OpenSSL', 'openssl/openssl', '67b5686b4419b4cb8caa502711c41815f5279751'),
    @('DarwinBoot', 'UniXNU/DarwinBoot', '3c75734014cdab0acd9541e88057b7606ee7ae08'),
    @('brotli', 'google/brotli', 'e230f474b87134e8c6c85b630084c612057f253e'),
    @('libfdt', 'devicetree-org/pylibfdt', 'cfff805481bdea27f900c32698171286542b8d3c'),
    @('mipisyst', 'MIPI-Alliance/public-mipi-sys-t', '370b5944c046bab043dd8b133727b2135af7747a'),
    @('libspdm', 'DMTF/libspdm', 'f55cf6d48ec69b4ac60a63903e9c6a2cb0fd155d'),
    @('oniguruma', 'kkos/oniguruma', '4ef89209a239c1aea328cf13c05a2807e5c146d1')
)
foreach ($entry in $sources) {
    $name, $repo, $rev = $entry
    $path = Join-Path $cache "$name.tar.gz"
    if (-not (Test-Path -LiteralPath $path)) {
        $part = "$path.partial"
        $url = "https://codeload.github.com/$repo/tar.gz/$rev"
        curl.exe -4 --fail --location --retry 2 --connect-timeout 10 --max-time 180 --silent --show-error --output $part $url
        if ($LASTEXITCODE -ne 0) { throw "Download failed: $name at $rev" }
        tar.exe -tf $part | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "Invalid source archive: $name" }
        Move-Item -LiteralPath $part -Destination $path
    }
    $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    Write-Output "$name $rev $hash"
}
