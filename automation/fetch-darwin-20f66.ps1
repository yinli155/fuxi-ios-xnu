#Requires -Version 7.2
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$root = Split-Path -Parent $PSScriptRoot
$name = 'iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw'
$final = Join-Path $root "reference\$name"
$prefix = "$final.part"
$partial = "$final.assembling"
$pieces = "$final.ranges"
$url = 'https://updates.cdn-apple.com/2023SpringFCS/fullrestores/032-85130/6AB0D10A-8AF9-4F6C-8CF5-A1B315CABE88/iPhone10%2C3%2CiPhone10%2C6_16.5_20F66_Restore.ipsw'
$sha = 'c1091c401f67e3aa7cdfeb2cc19e6c79be3c957aae4e097a019e9ccea07d52f2'
$etag = '"80a87a22ca426ec5ff628bcec0a7b2a1-736"'
$size = 6165698198L

function Assert-IPSW([string]$path) {
    if ((Get-Item -LiteralPath $path).Length -ne $size -or
        (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant() -cne $sha) {
        throw "Apple CDN size or SHA-256 mismatch: $path"
    }
}

function Test-Range($range) {
    if (-not (Test-Path -LiteralPath $range.File) -or
        -not (Test-Path -LiteralPath $range.Headers) -or
        (Get-Item -LiteralPath $range.File).Length -ne $range.End - $range.Start + 1) { return $false }
    $h = Get-Content -LiteralPath $range.Headers -Raw
    return ($h -match '(?m)^HTTP/\S+ 206\b' -and
            $h -match "(?im)^Content-Range: bytes $($range.Start)-$($range.End)/$size\r?$" -and
            $h -match "(?im)^ETag: $([regex]::Escape($etag))\r?$")
}

if (-not (Test-Path -LiteralPath $final)) {
    $null = New-Item -ItemType Directory -Path $pieces -Force
    # Prevent another downloader from modifying the existing partial prefix.
    $first = if (Test-Path -LiteralPath $prefix) {
        [IO.File]::Open($prefix, 'Open', 'Read', 'Read')
    }
    try {
        $offset = if ($first) { $first.Length } else { 0L }
        if ($offset -gt $size) { throw 'Existing prefix is larger than the Apple CDN archive.' }
        $ranges = @(for ($start = $offset; $start -lt $size; $start += 64MB) {
            $end = [Math]::Min($size - 1, $start + 64MB - 1)
            $file = Join-Path $pieces "$start-$end.bin"
            @{ Start = $start; End = $end; File = $file; Headers = "$file.headers" }
        })
        $pending = @($ranges | Where-Object { -not (Test-Range $_) })
        if ($pending.Count) {
            "Range transfer: prefix=$offset bytes, pending=$($pending.Count)/$($ranges.Count)"
            # Feed curl's config over stdin to stay below the Windows command-line limit.
            $config = for ($i = 0; $i -lt $pending.Count; $i++) {
                $part = $pending[$i]
                if ($i) { 'next' }
                @('fail', 'silent', 'show-error', 'proto = "=https"', 'http1.1',
                    'connect-timeout = 15', 'max-time = 300', 'speed-limit = 4096', 'speed-time = 25',
                    'retry = 2', 'retry-delay = 2')
                'range = "{0}-{1}"' -f $part.Start,$part.End
                'dump-header = "{0}"' -f $part.Headers.Replace('\','\\')
                'output = "{0}"' -f $part.File.Replace('\','\\')
                'url = "{0}"' -f $url
            }
            $config | & curl.exe -q --parallel --parallel-immediate --parallel-max 12 --config -
            foreach ($part in $pending) {
                if (-not (Test-Range $part)) { throw "Incomplete range: $($part.Start)-$($part.End)" }
            }
        }
        $out = [IO.File]::Open($partial, 'Create', 'Write', 'None')
        try {
            if ($first) { $first.CopyTo($out) }
            foreach ($part in $ranges) {
                $inputFile = [IO.File]::OpenRead($part.File)
                try { $inputFile.CopyTo($out) } finally { $inputFile.Dispose() }
            }
        } finally { $out.Dispose() }
    } finally { if ($first) { $first.Dispose() } }
    Assert-IPSW $partial
    Move-Item -LiteralPath $partial -Destination $final
} else { Assert-IPSW $final }
"Verified Apple stock IPSW: $size bytes SHA-256 $sha | $final"
