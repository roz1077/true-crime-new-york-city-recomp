param(
    [Parameter(Mandatory = $true)][string]$BuildDir,
    [Parameter(Mandatory = $true)][string]$PalBuildDir,
    [Parameter(Mandatory = $true)][string]$PalEuBuildDir,
    [Parameter(Mandatory = $true)][string]$SdkDir,
    [Parameter(Mandatory = $true)][string]$RuntimeDir,
    [string]$OutputPath
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$root = Split-Path -Parent $PSScriptRoot
$output = if ($OutputPath) {
    $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputPath)
} else { Join-Path $root 'TrueCrimeNYC.zip' }
$temp = Join-Path (Split-Path -Parent $output) ('TrueCrimeNYC-' + [guid]::NewGuid() + '.tmp')

# Fixed archive timestamps make the zip reproducible. SOURCE_DATE_EPOCH (a Unix
# timestamp) overrides the default, which is 2000-01-01T00:00:00Z.
$epoch = 946684800L
if ($env:SOURCE_DATE_EPOCH) {
    try {
        $epoch = [long]$env:SOURCE_DATE_EPOCH
    } catch {
        throw "SOURCE_DATE_EPOCH must be an integer Unix timestamp, not '$env:SOURCE_DATE_EPOCH'."
    }
}
if ($epoch -lt 315532800) {
    throw 'SOURCE_DATE_EPOCH must be 315532800 (1980-01-01) or later; the ZIP format cannot store older dates.'
}
$entryTime = [DateTimeOffset]::FromUnixTimeSeconds($epoch).ToUniversalTime()
$hashLines = New-Object 'System.Collections.Generic.List[string]'

function Add-ReleaseDirectory([string]$Entry) {
    $zipEntry = $zip.CreateEntry($Entry)
    $zipEntry.LastWriteTime = $script:entryTime
}

function Add-ReleaseFile([string]$File, [string]$Entry) {
    if (!(Test-Path -LiteralPath $File -PathType Leaf)) {
        throw "Missing release file: $File"
    }
    $source = (Resolve-Path -LiteralPath $File).Path
    if ([IO.Path]::GetExtension($Entry) -in '.xbe', '.iso' -or
        $Entry -match '(?i)(^|/)(generated|assets-pal(-eu)?)(/|$)') {
        throw "Refusing to package game-derived input: $Entry"
    }
    $zipEntry = $zip.CreateEntry($Entry, [IO.Compression.CompressionLevel]::Optimal)
    $zipEntry.LastWriteTime = $script:entryTime
    $input = [IO.File]::OpenRead($source)
    try {
        $output = $zipEntry.Open()
        try {
            $input.CopyTo($output)
        } finally {
            $output.Dispose()
        }
    } finally {
        $input.Dispose()
    }
    $hash = (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash.ToLowerInvariant()
    $script:hashLines.Add("$hash  $Entry")
}

$exe = Join-Path $BuildDir 'TrueCrimeNYC.exe'
$palExe = Join-Path $PalBuildDir 'TrueCrimeNYCPAL.exe'
$palEuExe = Join-Path $PalEuBuildDir 'TrueCrimeNYCPALEU.exe'
foreach ($hostExe in @($exe, $palExe, $palEuExe)) {
    $hostBuild = Split-Path -Parent $hostExe
    if (!(Test-Path -LiteralPath $hostExe -PathType Leaf)) {
        throw "Release executable not found: $hostExe. Build the release target first."
    }
    # Developer debug tools (src/dev/) must never ship: refuse a build directory
    # configured with them, and an executable that contains the dev build marker.
    $cache = Join-Path $hostBuild 'CMakeCache.txt'
    if ((Test-Path -LiteralPath $cache -PathType Leaf) -and
        (Select-String -LiteralPath $cache -Pattern '^TCNYC_DEV_TOOLS:BOOL=(ON|TRUE|1|YES)$' -Quiet)) {
        throw "$hostBuild was configured with TCNYC_DEV_TOOLS=ON. Reconfigure it with -DTCNYC_DEV_TOOLS=OFF (or use the release preset in a clean directory) before packaging."
    }
    # Only an optimised build ships: Debug and RelWithDebInfo are slower and carry debug data.
    if (Test-Path -LiteralPath $cache -PathType Leaf) {
        $type = Select-String -LiteralPath $cache -Pattern '^CMAKE_BUILD_TYPE:STRING=(.*)$' | Select-Object -First 1
        if ($type -and $type.Matches[0].Groups[1].Value -ne 'Release') {
            throw "$hostBuild is a $($type.Matches[0].Groups[1].Value) build. Package a Release build (the release preset)."
        }
    }
    $marker = [Text.Encoding]::ASCII.GetBytes('TCNYC-DEV-TOOLS-BUILD')
    $exeBytes = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $hostExe).Path)
    $exeText = [Text.Encoding]::GetEncoding(28591).GetString($exeBytes)
    if ($exeText.Contains([Text.Encoding]::GetEncoding(28591).GetString($marker))) {
        throw "$hostExe contains the developer debug tools (TCNYC-DEV-TOOLS-BUILD). Rebuild with TCNYC_DEV_TOOLS=OFF before packaging."
    }
}

$compiler = Join-Path $BuildDir 'compiler'
if (!(Test-Path -LiteralPath $compiler -PathType Container)) {
    throw "Compiler directory not found: $compiler. Build the release target first."
}
$sdkLicence = Join-Path $SdkDir 'LICENSE'
if (!(Test-Path -LiteralPath $sdkLicence -PathType Leaf)) {
    throw "SDK licence not found: $sdkLicence"
}
$ffxSdk = if ($env:TCNYC_FIDELITYFX_SDK) { $env:TCNYC_FIDELITYFX_SDK } else { Join-Path $root 'tools/FidelityFX' }
# Each signed DLL is looked up on its own: an SDK checkout may hold only the DX12 pair, and the build
# downloads the Vulkan pair into fsr_sdk. Both renderers offer FSR, so a package carries all four or none.
$ffxDirs = @((Join-Path $ffxSdk 'signedbin'), (Join-Path $ffxSdk 'Kits/FidelityFX/signedbin'),
             (Join-Path $BuildDir 'fsr_sdk'))
$ffxPaths = [ordered]@{}
foreach ($name in 'amd_fidelityfx_loader_dx12.dll', 'amd_fidelityfx_upscaler_dx12.dll',
                  'amd_fidelityfx_loader_vk.dll', 'amd_fidelityfx_upscaler_vk.dll') {
    $found = $ffxDirs | ForEach-Object { Join-Path $_ $name } |
        Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    $ffxPaths[$name] = $found
}
$ffxMissing = @($ffxPaths.Keys | Where-Object { !$ffxPaths[$_] })
$bundleFfx = $env:TCNYC_FIDELITYFX_SDK -or $ffxMissing.Count -lt $ffxPaths.Count
if ($bundleFfx -and $ffxMissing.Count) {
    throw "AMD FidelityFX DLLs missing ($($ffxMissing -join ', ')): looked in $($ffxDirs -join '; ')"
}
if ($bundleFfx) {
    $ffxLicence = 'LICENSE.md', 'docs/license.md' | ForEach-Object { Join-Path $ffxSdk $_ } |
        Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    if (!$ffxLicence) { throw "AMD FidelityFX SDK licence not found in $ffxSdk" }
}
$getCachePath = {
    param([string]$dir, [string]$var)
    $c = Join-Path $dir 'CMakeCache.txt'
    if (!(Test-Path -LiteralPath $c -PathType Leaf)) { return '' }
    $m = Select-String -LiteralPath $c -Pattern "^${var}:PATH=(.*)$" | Select-Object -First 1
    if (!$m) { return '' }
    $v = $m.Matches[0].Groups[1].Value.Trim()
    if (!$v) { return '' }
    if ([IO.Path]::IsPathRooted($v)) { $v } else { Join-Path $root $v }
}
$dlssSdk = & $getCachePath $BuildDir 'TCNYC_DLSS_SDK'
$dlssVkSdk = & $getCachePath $BuildDir 'TCNYC_DLSS_VK_SDK'
foreach ($regionDir in @($PalBuildDir, $PalEuBuildDir)) {
    $regionDlss = & $getCachePath $regionDir 'TCNYC_DLSS_SDK'
    $regionDlssVk = & $getCachePath $regionDir 'TCNYC_DLSS_VK_SDK'
    if ($regionDlss -ne $dlssSdk) {
        throw "TCNYC_DLSS_SDK mismatch between $BuildDir ('$dlssSdk') and $regionDir ('$regionDlss'). Rebuild all regions with matching DLSS settings."
    }
    if ($regionDlssVk -ne $dlssVkSdk) {
        throw "TCNYC_DLSS_VK_SDK mismatch between $BuildDir ('$dlssVkSdk') and $regionDir ('$regionDlssVk'). Rebuild all regions with matching DLSS settings."
    }
}
$bundleDlss = $dlssSdk -and (Test-Path -LiteralPath (Join-Path $dlssSdk 'include/nvsdk_ngx.h') -PathType Leaf)

# The package must run on a plain Windows install. A build made with a MinGW-target clang (for
# example llvm-mingw from winget, when it is first on PATH) links the game against libc++.dll and
# libunwind.dll, and bundles a clang.exe launcher that needs clang-<version>.exe and libLLVM beside
# it. Refuse both: every DLL the executables import must be a Windows system DLL or one this
# package ships, and the bundled compiler must start from a folder of its own.
function Get-PeImports([string]$Path) {
    $bytes = [IO.File]::ReadAllBytes($Path)
    $pe = [BitConverter]::ToInt32($bytes, 0x3C)
    $sections = [BitConverter]::ToUInt16($bytes, $pe + 6)
    $optional = $pe + 24
    $optionalSize = [BitConverter]::ToUInt16($bytes, $pe + 20)
    $dirs = if ([BitConverter]::ToUInt16($bytes, $optional) -eq 0x20B) { $optional + 112 } else { $optional + 96 }
    $importRva = [BitConverter]::ToUInt32($bytes, $dirs + 8)
    $table = $optional + $optionalSize
    $toOffset = {
        param([uint32]$rva)
        for ($i = 0; $i -lt $sections; $i++) {
            $s = $table + $i * 40
            $va = [BitConverter]::ToUInt32($bytes, $s + 12)
            $size = [Math]::Max([BitConverter]::ToUInt32($bytes, $s + 8), [BitConverter]::ToUInt32($bytes, $s + 16))
            if ($rva -ge $va -and $rva -lt $va + $size) { return $rva - $va + [BitConverter]::ToUInt32($bytes, $s + 20) }
        }
        throw "${Path}: import RVA $rva is outside every section"
    }
    $names = @()
    if (!$importRva) { return $names }
    for ($d = & $toOffset $importRva; [BitConverter]::ToUInt32($bytes, $d + 12); $d += 20) {
        $n = & $toOffset ([BitConverter]::ToUInt32($bytes, $d + 12))
        $end = [Array]::IndexOf($bytes, [byte]0, [int]$n)
        $names += [Text.Encoding]::ASCII.GetString($bytes, $n, $end - $n)
    }
    return $names
}
$system32 = Join-Path $env:SystemRoot 'System32'
# The Visual C++ runtime the executables import. msvcp140_atomic_wait.dll carries std::atomic::wait and the
# std::binary_semaphore the Vulkan renderer's draw worker uses.
$shipped = @('msvcp140.dll', 'msvcp140_atomic_wait.dll', 'vcruntime140.dll', 'vcruntime140_1.dll')
# The Windows DLLs the game and its bundled tools may import. Any other DLL, even one that happens
# to be in this machine's System32 (a driver's or another program's), would be missing elsewhere.
$windows = @('kernel32.dll', 'ntdll.dll', 'user32.dll', 'gdi32.dll', 'advapi32.dll', 'shell32.dll', 'ole32.dll',
    'oleaut32.dll', 'comdlg32.dll', 'imm32.dll', 'setupapi.dll', 'version.dll', 'winmm.dll', 'ws2_32.dll',
    'dwmapi.dll', 'dbghelp.dll', 'windowscodecs.dll', 'd3d12.dll', 'dxgi.dll', 'd3dcompiler_47.dll',
    'shlwapi.dll', 'uxtheme.dll', 'hid.dll', 'cfgmgr32.dll', 'bcrypt.dll', 'crypt32.dll', 'psapi.dll',
    'userenv.dll', 'rpcrt4.dll', 'xinput1_4.dll', 'iphlpapi.dll', 'secur32.dll', 'combase.dll')
$executables = @($exe, $palExe, $palEuExe) + @('clang.exe', 'lld-link.exe', 'xbe_recomp.exe' | ForEach-Object { Join-Path $compiler $_ })
foreach ($binary in $executables) {
    foreach ($dll in Get-PeImports $binary) {
        $name = $dll.ToLowerInvariant()
        if ($name -like 'api-ms-win-*' -or $name -like 'ext-ms-*' -or $shipped -contains $name) { continue }
        if ($windows -notcontains $name -or !(Test-Path -LiteralPath (Join-Path $system32 $dll) -PathType Leaf)) {
            throw "$binary needs $dll, which is neither a Windows DLL nor in the package. Build the release with the MSVC-target clang (build.bat puts Visual Studio's or C:\Program Files\LLVM's first on PATH), not a MinGW toolchain."
        }
    }
}
$isolated = Join-Path ([IO.Path]::GetTempPath()) ('tcnyc-compiler-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $isolated | Out-Null
try {
    foreach ($name in 'clang.exe', 'lld-link.exe', 'xbe_recomp.exe') { Copy-Item -LiteralPath (Join-Path $compiler $name) -Destination $isolated }
    foreach ($name in $shipped) { Copy-Item -LiteralPath (Join-Path $RuntimeDir $name) -Destination $isolated }
    $savedPath = $env:PATH
    $env:PATH = "$isolated;$system32;$env:SystemRoot"
    try {
        foreach ($name in 'clang.exe', 'lld-link.exe') {
            $tool = Join-Path $isolated $name
            $out = & $tool --version 2>&1 | Out-String
            if ($LASTEXITCODE -ne 0 -or $out -notmatch 'LLVM|clang') {
                throw "The bundled compiler/$name does not run on its own (exit $LASTEXITCODE): $($out.Trim()). Build the release with the MSVC-target clang, not a MinGW toolchain."
            }
        }
        # xbe_recomp has no --version: started with a missing input it reports that and exits. Only
        # a loader failure (0xC0000135, a DLL not found) means it cannot run from the package.
        # its error text on stderr is expected here; under 'Stop' PowerShell 5.1 would throw on it
        $ErrorActionPreference = 'Continue'
        try {
            $out = & (Join-Path $isolated 'xbe_recomp.exe') (Join-Path $isolated 'missing.xbe') 2>&1 | Out-String
        } finally {
            $ErrorActionPreference = 'Stop'
        }
        if ($LASTEXITCODE -eq -1073741515 -or !$out.Trim()) {
            throw "The bundled compiler/xbe_recomp.exe does not start on its own (exit $LASTEXITCODE). Rebuild it with the MSVC-target clang."
        }
    } finally {
        $env:PATH = $savedPath
    }
} finally {
    Remove-Item -LiteralPath $isolated -Recurse -Force -ErrorAction SilentlyContinue
}

# Compute provenance before the temporary archive exists in the repository, so
# packaging itself cannot make the tree look dirty.
$version = (Get-Content -Raw -LiteralPath (Join-Path $root 'launcher/VERSION')).Trim()
if (!$version) { throw 'launcher/VERSION is empty.' }
# A release package must come from the tag it names: UPDATE-PROTOCOL carries
# VERSION and the updater refuses an archive whose release tag disagrees.
if ($env:TCNYC_ALLOW_UNTAGGED -ne '1') {
    $releaseTag = "v$version"
    $headTag = (git -C $root describe --tags --exact-match HEAD 2>$null | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or $headTag -ne $releaseTag) {
        if (!$headTag) { $headTag = 'untagged' }
        throw "HEAD is $headTag, expected the release tag $releaseTag. Tag the release commit, or set TCNYC_ALLOW_UNTAGGED=1 for a local test package."
    }
}
try { $git = (git -C $root rev-parse --short HEAD 2>$null) } catch { $git = $null }
if (!$git) { $git = 'unknown' }
else {
    $dirty = git -C $root status --porcelain 2>$null
    if ($dirty) { $git = "$git-dirty" }
}

try {
    $zip = [IO.Compression.ZipFile]::Open($temp, 'Create')
    try {
        Add-ReleaseDirectory 'assets/'
        Add-ReleaseDirectory 'LICENSES/'
        Add-ReleaseDirectory 'music/'  # the default custom music folder, empty
        Add-ReleaseFile $exe 'TrueCrimeNYC.exe'
        # The PAL game executables sit in regions/; TrueCrimeNYC.exe starts the one that matches the disc.
        Add-ReleaseDirectory 'regions/'
        Add-ReleaseFile $palExe 'regions/TrueCrimeNYCPAL.exe'
        Add-ReleaseFile $palEuExe 'regions/TrueCrimeNYCPALEU.exe'
        Add-ReleaseFile (Join-Path $root 'README.md') 'README.md'
        Add-ReleaseFile (Join-Path $root 'README-LINUX.md') 'README-LINUX.md'
        Add-ReleaseFile (Join-Path $root 'CHANGELOG.md') 'CHANGELOG.md'
        Add-ReleaseFile (Join-Path $root 'recomplauncher.json') 'recomplauncher.json'
        Add-ReleaseFile (Join-Path $SdkDir 'THIRD_PARTY.txt') 'THIRD_PARTY.txt'
        Add-ReleaseFile $sdkLicence 'LICENSES/XboxXBE-Recomp-LICENSE.txt'
        Add-ReleaseFile (Join-Path $root 'LICENSE') 'LICENSES/Project-LICENSE.txt'
        if ($bundleFfx) {
            foreach ($name in $ffxPaths.Keys) { Add-ReleaseFile $ffxPaths[$name] $name }
            Add-ReleaseFile $ffxLicence 'LICENSES/AMD-FidelityFX-SDK.md'
        }
        if ($bundleDlss) {
            Add-ReleaseFile (Join-Path $dlssSdk 'lib/Windows_x86_64/rel/nvngx_dlss.dll') 'nvngx_dlss.dll'
            Add-ReleaseFile (Join-Path $dlssSdk 'LICENSE.txt') 'LICENSES/NVIDIA-RTX-SDK.txt'
        }

        $compiler = (Resolve-Path -LiteralPath $compiler).Path
        foreach ($name in 'clang.exe', 'lld-link.exe', 'xbe_recomp.exe', 'TrueCrimeNYC.lib', 'LLVM-LICENSE.txt') {
            Add-ReleaseFile (Join-Path $compiler $name) "compiler/$name"
        }
        Add-ReleaseFile (Join-Path $PalBuildDir 'compiler/TrueCrimeNYCPAL.lib') 'compiler/TrueCrimeNYCPAL.lib'
        Add-ReleaseFile (Join-Path $PalEuBuildDir 'compiler/TrueCrimeNYCPALEU.lib') 'compiler/TrueCrimeNYCPALEU.lib'
        foreach ($directory in 'config', 'include', 'xdk') {
            $path = Join-Path $compiler $directory
            if (!(Test-Path -LiteralPath $path -PathType Container)) {
                throw "Missing compiler directory: $path"
            }
            Get-ChildItem -LiteralPath $path -Recurse -File | Sort-Object -Property FullName | ForEach-Object {
                $relative = $_.FullName.Substring($compiler.Length + 1).Replace('\', '/')
                Add-ReleaseFile $_.FullName "compiler/$relative"
            }
        }
        foreach ($name in $shipped) {
            $runtime = Join-Path $RuntimeDir $name
            Add-ReleaseFile $runtime $name
            Add-ReleaseFile $runtime "compiler/$name"
            Add-ReleaseFile $runtime "regions/$name"  # Windows loads these from the executable's own folder
        }

        $buildText = "NYC REEDux - Windows build`nVersion: $version`nGit: $git`nBuilt: $($entryTime.ToString('yyyy-MM-ddTHH:mm:ssZ'))`n"
        $buildEntry = $zip.CreateEntry('BUILD.txt')
        $buildEntry.LastWriteTime = $entryTime
        $buildEncoding = New-Object System.Text.UTF8Encoding($false)
        $buildWriter = New-Object System.IO.StreamWriter($buildEntry.Open(), $buildEncoding)
        try { $buildWriter.Write($buildText) } finally { $buildWriter.Dispose() }
        $buildBytes = $buildEncoding.GetBytes($buildText)
        $sha = [Security.Cryptography.SHA256]::Create()
        try { $buildHash = -join ($sha.ComputeHash($buildBytes) | ForEach-Object { $_.ToString('x2') }) }
        finally { $sha.Dispose() }
        $hashLines.Add("$buildHash  BUILD.txt")

        $protocol = [Text.Encoding]::ASCII.GetBytes("tcnyc-update-1`n$version`n")
        $entry = $zip.CreateEntry('UPDATE-PROTOCOL')
        $entry.LastWriteTime = $entryTime
        $stream = $entry.Open()
        try { $stream.Write($protocol, 0, $protocol.Length) } finally { $stream.Dispose() }
        $protocolSha = [Security.Cryptography.SHA256]::Create()
        try {
            $protocolHash = [BitConverter]::ToString($protocolSha.ComputeHash($protocol)).Replace('-', '').ToLowerInvariant()
        } finally { $protocolSha.Dispose() }
        $hashLines.Add("$protocolHash  UPDATE-PROTOCOL")

        # Checksums of the files above, stored inside the archive. The checksum
        # file itself is not listed.
        $sumEntry = $zip.CreateEntry('SHA256SUMS')
        $sumEntry.LastWriteTime = $entryTime
        $encoding = New-Object System.Text.UTF8Encoding($false)
        $writer = New-Object System.IO.StreamWriter($sumEntry.Open(), $encoding)
        try {
            foreach ($line in $hashLines) {
                $writer.Write($line + "`n")
            }
        } finally {
            $writer.Dispose()
        }
    } finally {
        $zip.Dispose()
    }
    Move-Item -LiteralPath $temp -Destination $output -Force
    $zipHash = (Get-FileHash -LiteralPath $output -Algorithm SHA256).Hash.ToLowerInvariant()
    Set-Content -LiteralPath "$output.sha256" -Value "$zipHash  $(Split-Path -Leaf $output)" -Encoding Ascii
    Write-Output "Created $output"
    Write-Output "SHA256 $zipHash"
} finally {
    if (Test-Path -LiteralPath $temp) { Remove-Item -LiteralPath $temp -Force }
}
