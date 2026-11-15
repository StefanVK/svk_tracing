# PostToolUse hook (Write|Edit): run clang-format 22 on the edited C/C++ file, in place, using the repo's
# .clang-format. Finds clang-format via $env:SVKT_CLANG_FORMAT or the Visual Studio installations (vswhere).
# Never fails the tool call: problems are reported as a systemMessage and the hook exits 0.
$ErrorActionPreference = 'Stop'
$RequiredMajor = 22

function Say([string]$msg) { @{ systemMessage = "clang-format hook: $msg" } | ConvertTo-Json -Compress; exit 0 }

try {
    $payload = [Console]::In.ReadToEnd() | ConvertFrom-Json
    $file = $payload.tool_input.file_path
    if (-not $file -and $payload.tool_response) { $file = $payload.tool_response.filePath }
    if (-not $file) { exit 0 }
    if ($file -notmatch '\.(cpp|hpp|h|c|inl)$') { exit 0 }

    $repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path.TrimEnd('\')
    $full = [IO.Path]::GetFullPath($file)
    if (-not $full.StartsWith($repo + '\', [StringComparison]::OrdinalIgnoreCase)) { exit 0 }
    $rel = $full.Substring($repo.Length + 1) -replace '\\', '/'
    if ($rel -match '^(build[^/]*|out|\.vs|\.cache)/' -or $rel -match '/_deps/') { exit 0 }
    if (-not (Test-Path -LiteralPath $full)) { exit 0 }

    $candidates = @()
    if ($env:SVKT_CLANG_FORMAT) { $candidates += $env:SVKT_CLANG_FORMAT }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        foreach ($vs in (& $vswhere -all -prerelease -property installationPath)) {
            $candidates += Join-Path $vs 'VC\Tools\Llvm\x64\bin\clang-format.exe'
        }
    }
    $exe = $null
    foreach ($c in $candidates) {
        if (-not (Test-Path -LiteralPath $c)) { continue }
        if ((& $c --version) -match "clang-format version $RequiredMajor\.") { $exe = $c; break }
    }
    if (-not $exe) { Say "no clang-format $RequiredMajor found (install VS 2026 C++ Clang tools or set SVKT_CLANG_FORMAT); $rel left unformatted" }

    $err = & $exe -i --style=file "$full" 2>&1
    if ($LASTEXITCODE -ne 0) { Say "failed on ${rel}: $err" }
    exit 0
} catch {
    Say "error: $($_.Exception.Message)"
}
