# Agni toolchain installer for Windows x64
# Usage: irm https://agnilang.org/install.ps1 | iex
# Optional environment variables:
#   AGNI_VERSION     - specific version (e.g. 0.5.0 or v0.5.0); defaults to latest
#   AGNI_INSTALL_DIR - install directory; defaults to %LOCALAPPDATA%\agni
#   AGNI_REPO        - GitHub repo owner/name; defaults to willramanand/agni

& {
    $ErrorActionPreference = 'Stop'

    # Ensure TLS 1.2+ on Windows PowerShell 5.1
    try {
        [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    } catch {
        # Ignore on PowerShell 7+
    }

    $repo = if ($env:AGNI_REPO) { $env:AGNI_REPO.Trim() } else { 'willramanand/agni' }
    $installDir = if ($env:AGNI_INSTALL_DIR) { $env:AGNI_INSTALL_DIR.Trim() } else { Join-Path $env:LOCALAPPDATA 'agni' }

    function Get-LatestTag {
        param([string]$RepoSlug)
        $apiUrl = "https://api.github.com/repos/$RepoSlug/releases/latest"
        try {
            $resp = Invoke-RestMethod -Uri $apiUrl -Headers @{ 'User-Agent' = 'agni-installer'; 'Accept' = 'application/vnd.github+json' } -UseBasicParsing
            if ($resp.tag_name) {
                return [string]$resp.tag_name
            }
        } catch {
            # Fall back to GitHub /releases/latest redirect when API is rate-limited
        }

        $latestUrl = "https://github.com/$RepoSlug/releases/latest"
        $req = [System.Net.HttpWebRequest]::Create($latestUrl)
        $req.Method = 'HEAD'
        $req.AllowAutoRedirect = $false
        $req.UserAgent = 'agni-installer'
        $res = $req.GetResponse()
        try {
            $location = $res.Headers['Location']
            if ($location -and $location -match '/tag/([^/]+)$') {
                return $Matches[1]
            }
        } finally {
            $res.Close()
        }
        throw "Could not determine latest Agni release tag from $RepoSlug. Set `$env:AGNI_VERSION and retry."
    }

    $rawVersion = if ($env:AGNI_VERSION) { $env:AGNI_VERSION.Trim() } else { Get-LatestTag -RepoSlug $repo }
    $version = $rawVersion.TrimStart('v')
    if (-not $version) {
        throw 'Resolved Agni version is empty.'
    }
    $tag = "v$version"

    $arch = $env:PROCESSOR_ARCHITECTURE
    if ($env:PROCESSOR_ARCHITEW6432) { $arch = $env:PROCESSOR_ARCHITEW6432 }
    if ($arch -ne 'AMD64') {
        Write-Warning "Detected architecture '$arch'; Windows releases currently ship windows-x64."
    }

    $assetName = "agni-$version-windows-x64.zip"
    $baseUrl = "https://github.com/$repo/releases/download/$tag"
    $assetUrl = "$baseUrl/$assetName"
    $sumsUrl = "$baseUrl/SHA256SUMS.txt"

    $tempDir = Join-Path ([System.IO.Path]::GetTempPath()) ("agni-install-" + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $tempDir | Out-Null

    try {
        $archivePath = Join-Path $tempDir $assetName
        $sumsPath = Join-Path $tempDir 'SHA256SUMS.txt'

        Write-Host "Downloading Agni $tag ($assetName)..." -ForegroundColor Cyan
        Invoke-WebRequest -Uri $assetUrl -OutFile $archivePath -UseBasicParsing
        Invoke-WebRequest -Uri $sumsUrl -OutFile $sumsPath -UseBasicParsing

        Write-Host 'Verifying SHA-256 checksum...' -ForegroundColor Cyan
        $expectedHash = $null
        foreach ($line in Get-Content -LiteralPath $sumsPath -Encoding UTF8) {
            if ($line -match '^\s*([0-9a-fA-F]{64})\s+\*?(.+?)\s*$') {
                if ($Matches[2].Trim() -eq $assetName) {
                    $expectedHash = $Matches[1].ToLowerInvariant()
                    break
                }
            }
        }
        if (-not $expectedHash) {
            throw "SHA256SUMS.txt does not contain an entry for $assetName."
        }

        $actualHash = (Get-FileHash -LiteralPath $archivePath -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($actualHash -ne $expectedHash) {
            throw "SHA-256 mismatch for $assetName! Expected $expectedHash, got $actualHash."
        }

        $extractDir = Join-Path $tempDir 'extracted'
        Write-Host "Extracting to $installDir..." -ForegroundColor Cyan
        Expand-Archive -LiteralPath $archivePath -DestinationPath $extractDir -Force

        $stagedBin = Join-Path $extractDir 'bin'
        if (!(Test-Path -LiteralPath (Join-Path $stagedBin 'agni.exe'))) {
            throw "Archive layout error: bin\agni.exe not found in $assetName."
        }

        New-Item -ItemType Directory -Force -Path $installDir | Out-Null
        foreach ($subdir in @('bin', 'stdlib', 'lib', 'share')) {
            $srcSub = Join-Path $extractDir $subdir
            $dstSub = Join-Path $installDir $subdir
            if (Test-Path -LiteralPath $srcSub) {
                if (Test-Path -LiteralPath $dstSub) {
                    Remove-Item -LiteralPath $dstSub -Recurse -Force
                }
                Copy-Item -LiteralPath $srcSub -Destination $dstSub -Recurse -Force
            }
        }

        $binDir = Join-Path $installDir 'bin'
        $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
        $entries = if ($userPath) { $userPath -split ';' | Where-Object { $_ -and $_.Trim() -ne '' } } else { @() }
        $normalizedTarget = $binDir.TrimEnd('\').ToLowerInvariant()
        $alreadyInPath = $false
        foreach ($entry in $entries) {
            if ($entry.Trim().TrimEnd('\').ToLowerInvariant() -eq $normalizedTarget) {
                $alreadyInPath = $true
                break
            }
        }

        if (-not $alreadyInPath) {
            $newUserPath = (@($entries) + $binDir) -join ';'
            [Environment]::SetEnvironmentVariable('Path', $newUserPath, 'User')
            Write-Host "Added $binDir to User PATH." -ForegroundColor Green
        }

        if (-not (($env:Path -split ';') | Where-Object { $_.Trim().TrimEnd('\').ToLowerInvariant() -eq $normalizedTarget })) {
            $env:Path = "$binDir;$env:Path"
        }

        $agniExe = Join-Path $binDir 'agni.exe'
        $installedVersion = & $agniExe --version
        Write-Host ""
        Write-Host "Agni installed successfully!" -ForegroundColor Green
        Write-Host "  Version : $installedVersion"
        Write-Host "  Location: $installDir"
        Write-Host ""
        Write-Host "Next steps:" -ForegroundColor Yellow
        Write-Host "  agni new hello && cd hello && agni run"
        Write-Host "  agni upgrade    # update to newer releases anytime"
        if (-not $alreadyInPath) {
            Write-Host "  (Restart other open terminals to pick up the updated User PATH.)"
        }
    } finally {
        if (Test-Path -LiteralPath $tempDir) {
            Remove-Item -LiteralPath $tempDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}
