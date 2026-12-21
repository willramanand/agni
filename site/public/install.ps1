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

    function Assert-LocalEntry {
        param([string]$Path, [bool]$Directory)
        if (![IO.Directory]::Exists($Path) -and ![IO.File]::Exists($Path)) { return }
        $attributes = [IO.File]::GetAttributes($Path)
        if (($attributes -band [IO.FileAttributes]::ReparsePoint) -or
            [bool]($attributes -band [IO.FileAttributes]::Directory) -ne $Directory) {
            throw "Unexpected file type or linked destination at $Path."
        }
    }

    function Get-AgniVersion {
        param([string]$Tool)
        $versionText = & $Tool --version
        if ($LASTEXITCODE -ne 0 -or !$versionText) { throw 'Installed agni --version failed.' }
        return $versionText
    }

    function Set-AgniPayload {
        param([string]$Payload, [string]$Prefix)
        $units = @('share\agni\stdlib', 'share\agni\debug', 'share\licenses\agni', 'lib\agni\vendor', 'bin\agni.exe')
        foreach ($root in @($Payload, $Prefix)) {
            Assert-LocalEntry $root $true
            foreach ($dir in @('bin', 'share', 'share\agni', 'share\licenses', 'lib', 'lib\agni')) {
                Assert-LocalEntry (Join-Path $root $dir) $true
            }
            foreach ($item in $units) {
                Assert-LocalEntry (Join-Path $root $item) ($item -ne 'bin\agni.exe')
            }
        }
        $binaries = @(Get-ChildItem -LiteralPath (Join-Path $Payload 'bin') -Force)
        if ($binaries.Count -ne 1 -or $binaries[0].Name -cne 'agni.exe' -or !$binaries[0].Length -or
            (Test-Path -LiteralPath (Join-Path $Payload 'stdlib'))) {
            throw 'Expected a single Agni executable and no legacy stdlib directory.'
        }
        foreach ($name in @('share\agni\stdlib\std\math.agni', 'share\licenses\agni\LICENSE-LLVM.txt',
                            'share\agni\debug\agni.natvis', 'lib\agni\vendor\zlib-ng\ARCHIVES')) {
            $file = Join-Path $Payload $name
            if (![IO.File]::Exists($file) -or !(Get-Item -LiteralPath $file).Length) {
                throw "Missing $name in Agni release."
            }
        }
        $current = Join-Path $Prefix 'bin\agni.exe'
        $prior = Join-Path $Prefix 'bin\agnic.exe'
        $legacy = $false
        $managed = $false
        if ([IO.File]::Exists($current)) {
            Assert-LocalEntry (Join-Path $Prefix 'share\agni\stdlib\std') $true
            $math = Join-Path $Prefix 'share\agni\stdlib\std\math.agni'
            Assert-LocalEntry $math $false
            $managed = [IO.File]::Exists($math)
            if (!$managed -and [IO.File]::Exists($prior)) {
                Assert-LocalEntry $prior $false
                Assert-LocalEntry (Join-Path $Prefix 'stdlib') $true
                Assert-LocalEntry (Join-Path $Prefix 'stdlib\std') $true
                $oldMath = Join-Path $Prefix 'stdlib\std\math.agni'
                Assert-LocalEntry $oldMath $false
                $legacy = [IO.File]::Exists($oldMath)
                $managed = $legacy
            }
        }
        foreach ($item in $units) {
            if (!$managed -and (Test-Path -LiteralPath (Join-Path $Prefix $item))) {
                throw "Unrecognized installation. Preserving $item."
            }
        }
        $retired = @()
        if ($legacy) {
            foreach ($name in @('agnic', 'fmt-cx', 'crux', 'cruxc')) {
                $item = "bin\$name.exe"
                $file = Join-Path $Prefix $item
                if (![IO.File]::Exists($file)) { continue }
                if ([IO.File]::GetAttributes($file) -band [IO.FileAttributes]::ReparsePoint) { continue }
                if ($name -in @('crux', 'cruxc')) {
                    $origin = if ($name -eq 'crux') { $current } else { $prior }
                    if ((Get-FileHash -LiteralPath $file).Hash -ne (Get-FileHash -LiteralPath $origin).Hash) {
                        continue
                    }
                }
                $retired += $item
            }
        }

        $recovery = Join-Path $Prefix ('.agni-recovery.' + [Guid]::NewGuid().ToString('N'))
        $incoming = Join-Path $recovery 'new'
        $backup = Join-Path $recovery 'old'
        foreach ($item in $units) {
            $src = Join-Path $Payload $item
            $next = Join-Path $incoming $item
            [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($next))
            [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName((Join-Path $Prefix $item)))
            Copy-Item -LiteralPath $src -Destination $next -Recurse -Force
        }
        $pending = @()
        try {
            foreach ($item in $retired + $units) {
                $target = Join-Path $Prefix $item
                $next = Join-Path $incoming $item
                $old = Join-Path $backup $item
                $pending = @($item) + $pending
                if (Test-Path -LiteralPath $target) {
                    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($old))
                    Move-Item -LiteralPath $target -Destination $old
                }
                if ($item -in $units) { Move-Item -LiteralPath $next -Destination $target }
            }
            $versionText = Get-AgniVersion $current
        } catch {
            $failure = $_
            Write-Warning "Restoring prior installation. Recovery directory is $recovery."
            foreach ($item in $pending) {
                $target = Join-Path $Prefix $item
                $next = Join-Path $incoming $item
                $old = Join-Path $backup $item
                try {
                    if ($item -in $units -and !(Test-Path -LiteralPath $next) -and (Test-Path -LiteralPath $target)) {
                        Move-Item -LiteralPath $target -Destination $next
                    }
                    if ((Test-Path -LiteralPath $old) -and !(Test-Path -LiteralPath $target)) {
                        Move-Item -LiteralPath $old -Destination $target
                    }
                } catch {
                    Write-Warning "Restore $item manually from $recovery."
                }
            }
            throw $failure
        }
        foreach ($empty in @('share\agni', 'share\licenses', 'share', 'lib\agni', 'lib', 'bin')) {
            [IO.Directory]::Delete((Join-Path $incoming $empty))
        }
        [IO.Directory]::Delete($incoming)
        if ([IO.Directory]::Exists($backup)) {
            Write-Host "Previous files saved in $backup."
        } else {
            [IO.Directory]::Delete($recovery)
        }
        return $versionText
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

        $installDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($installDir)
        if ($installDir -eq [IO.Path]::GetPathRoot($installDir)) { throw 'Invalid install prefix.' }
        $installedVersion = Set-AgniPayload $extractDir $installDir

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
