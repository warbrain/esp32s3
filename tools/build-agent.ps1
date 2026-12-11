[CmdletBinding()]
param(
    [ValidateSet('All', 'VoiceFirmware', 'VoiceFirmwareQemu', 'Voice')]
    [string]$Target = 'All',

    [ValidateSet('Gcc', 'Clang')]
    [string]$FirmwareToolchain = 'Gcc',

    [string]$FirmwareBuildDirectory,

    [switch]$FirmwareFrameProfile,

    [switch]$FirmwareTaskProfile,
    [switch]$FirmwareWakeWord,
    [switch]$QemuMonitor
)

$ErrorActionPreference = 'Stop'
$usingQemu = $Target -eq 'VoiceFirmwareQemu'
if ($QemuMonitor -and !$usingQemu) {
    throw 'Select -Target VoiceFirmwareQemu to use -QemuMonitor.'
}
$repoRoot = Split-Path -Parent $PSScriptRoot
$firmwareRoot = Join-Path $repoRoot 'firmware\voice\esp32'
$voiceRoot = Join-Path $repoRoot 'voice'
$firmwareProjectName = 'voice-watch'

$idfRoot = 'D:\esp\v6.1.1\esp-idf'
$idfPython = 'C:\Espressif\tools\python\v6.1.1\venv\Scripts\python.exe'
$idfPythonEnv = 'C:\Espressif\tools\python\v6.1.1\venv'
$idfTools = 'C:\Espressif'
$xtensaBin = 'C:\Espressif\tools\xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin'
$clangBin = 'C:\Espressif\tools\esp-clang\esp-21.1.3_20260408\esp-clang\bin'
$clangLibraries = 'C:\Espressif\tools\esp-clang-libs\esp-21.1.3_20260408\esp-clang\lib'
$romElfDir = 'C:\Espressif\tools\esp-rom-elfs\20260528'
$ninjaBin = 'C:\Espressif\tools\ninja\1.12.1'
$cmakeBin = 'C:\Espressif\tools\cmake\4.0.3\bin'
$qemuBin = 'C:\Espressif\tools\qemu-xtensa\esp_develop_9.2.2_20260417\qemu\bin'
$idfScript = Join-Path $idfRoot 'tools\idf.py'

$vsDevCmd = 'D:\Program Files\Microsoft Visual Studio\18\Enterprise\Common7\Tools\VsDevCmd.bat'
$vsCmake = 'D:\Program Files\Microsoft Visual Studio\18\Enterprise\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'

function Assert-Path([string]$Path, [string]$Label) {
    if (-not (Test-Path -LiteralPath $Path)) {
        throw "Pinned $Label was not found: $Path"
    }
}

function Assert-OutputAvailable([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) {
        return
    }

    try {
        $stream = [System.IO.File]::Open(
            $Path,
            [System.IO.FileMode]::Open,
            [System.IO.FileAccess]::ReadWrite,
            [System.IO.FileShare]::None
        )
        $stream.Dispose()
    }
    catch {
        throw "Voice output is locked. Close the program using '$Path', then retry. $($_.Exception.Message)"
    }
}

function Invoke-FirmwareTelemetryTool {
    param(
        [string]$Executable,
        [string[]]$Arguments
    )

    $ErrorActionPreference = 'Continue'
    $PSNativeCommandUseErrorActionPreference = $false
    $output = & $Executable @Arguments 2>$null
    if ($LASTEXITCODE -ne 0) {
        throw "Build measurement command exited with code $LASTEXITCODE."
    }
    return ($output -join [Environment]::NewLine)
}

function Get-FirmwareBuildSdkValue {
    param(
        [string]$Configuration,
        [string]$Name
    )

    $pattern = '(?m)^' + [regex]::Escape($Name) + '=([^\r\n]+)\r?$'
    $match = [regex]::Match($Configuration, $pattern)
    if ($match.Success) {
        return $match.Groups[1].Value.Trim('"')
    }
}

function ConvertTo-FirmwarePartitionBytes {
    param([string]$Size)

    if ($Size -match '^0x([0-9a-f]+)$') {
        return [Convert]::ToInt64($Matches[1], 16)
    }
    if ($Size -match '^(\d+)([KM]?)$') {
        $number = [long]$Matches[1]
        switch ($Matches[2]) {
            'K' { return $number * 1KB }
            'M' { return $number * 1MB }
            default { return $number }
        }
    }
    throw 'Invalid partition size or offset.'
}

function Get-FirmwareAppPartitions {
    param(
        [string]$BuildDirectory,
        [string]$IdfDirectory,
        [string]$PythonExecutable,
        [string]$PartitionTableOffset,
        [long]$ImageBytes
    )

    $tableBinary = Join-Path $BuildDirectory 'partition_table/partition-table.bin'
    $tableTool = Join-Path $IdfDirectory 'components/partition_table/gen_esp32part.py'
    $arguments = @($tableTool, '--quiet')
    if ($PartitionTableOffset) {
        $arguments += @('--offset', $PartitionTableOffset)
    }
    $arguments += $tableBinary
    $table = Invoke-FirmwareTelemetryTool -Executable $PythonExecutable -Arguments $arguments
    $entries = @($table -split '\r?\n' |
        Where-Object { $_ -match '^\s*[^#\s]' } |
        ConvertFrom-Csv -Header 'Name', 'Type', 'Subtype', 'Offset', 'Size', 'Flags' |
        Where-Object { $_.Type -eq 'app' } |
        ForEach-Object {
            [ordered]@{
                name = $_.Name
                subtype = $_.Subtype
                offset_bytes = ConvertTo-FirmwarePartitionBytes $_.Offset
                size_bytes = ConvertTo-FirmwarePartitionBytes $_.Size
            }
        })
    if ($entries.Count -eq 0) {
        throw 'The resolved partition table has no application partitions.'
    }

    $limiting = $entries | Sort-Object -Property { $_.size_bytes } | Select-Object -First 1
    $remaining = $limiting.size_bytes - $ImageBytes
    return [ordered]@{
        source = 'partition_table/partition-table.bin'
        limiting_name = $limiting.name
        capacity_bytes = $limiting.size_bytes
        remaining_bytes = $remaining
        remaining_percent = [math]::Round(100.0 * $remaining / $limiting.size_bytes, 2)
        slots = $entries
    }
}

function Get-FirmwareOtaReleaseError([System.Collections.IDictionary]$Report) {
    if (!$Report.configuration) {
        return 'Could not verify the firmware release configuration.'
    }
    if ($Report.configuration.board_id -ne 'waveshare_s3_175c' -or !$Report.configuration.signed_binary) {
        return
    }
    if (!$Report.artifact -or !$Report.partition) {
        return 'Could not verify the signed firmware image against both OTA slots.'
    }

    foreach ($subtype in @('ota_0', 'ota_1')) {
        $slot = @($Report.partition.slots | Where-Object { $_.subtype -eq $subtype })
        if ($slot.Count -ne 1) {
            return "The firmware release partition table needs one $subtype slot."
        }
        $overflow = $Report.artifact.size_bytes - $slot[0].size_bytes
        if ($overflow -gt 0) {
            return "The signed firmware image exceeds $subtype by $overflow bytes."
        }
    }
}

function Get-FirmwareLinkedImageUsage {
    param(
        [string]$MapPath,
        [string]$PythonExecutable
    )

    $json = Invoke-FirmwareTelemetryTool -Executable $PythonExecutable -Arguments @('-m', 'esp_idf_size', '--format', 'json2', $MapPath)
    $usage = ConvertFrom-Json -InputObject $json -ErrorAction Stop
    if ($null -eq $usage.total_size -or $null -eq $usage.layout) {
        throw 'The link size report uses an unsupported format.'
    }

    $flashCode = $usage.layout | Where-Object { $_.name -eq 'Flash Code' } | Select-Object -First 1
    $flashData = $usage.layout | Where-Object { $_.name -eq 'Flash Data' } | Select-Object -First 1
    $internalRam = $usage.layout | Where-Object { $_.name -eq 'DIRAM' } | Select-Object -First 1
    # GNU ld can merge all string literals into the first .rodata.str1
    # contribution. Keep this pool visible so that entry is not read as a
    # standalone archive or object cost.
    $map = [IO.File]::ReadAllText($MapPath)
    $mergedStrings = [long]0
    $pattern = '(?m)^ +\.rodata\.(?:[^\s]+\.)?str1\.\d+\r?\n +0x[0-9a-f]+ +0x([0-9a-f]+)[^\r\n]+\r?\n +0x([0-9a-f]+) \(size before relaxing\)'
    foreach ($entry in [regex]::Matches($map, $pattern)) {
        $linkedBytes = [Convert]::ToInt64($entry.Groups[1].Value, 16)
        $inputBytes = [Convert]::ToInt64($entry.Groups[2].Value, 16)
        if ($linkedBytes -gt $inputBytes) { $mergedStrings += $linkedBytes }
    }
    return [ordered]@{
        source = 'esp_idf_size'
        image_bytes = $usage.total_size
        flash_code_bytes = $flashCode.used
        flash_data_bytes = $flashData.used
        flash_rodata_bytes = $flashData.parts.'.rodata'.size
        merged_string_pool_bytes = $mergedStrings
        internal_ram_used_bytes = $internalRam.used
        internal_ram_free_bytes = $internalRam.free
    }
}

function Get-FirmwareLargestFlashEntries {
    param(
        [string]$MapPath,
        [string]$PythonExecutable,
        [ValidateSet('archives', 'files')]
        [string]$Kind
    )

    $arguments = @('-m', 'esp_idf_size', '--format', 'json2', "--$Kind", $MapPath)
    $json = Invoke-FirmwareTelemetryTool -Executable $PythonExecutable -Arguments $arguments
    $entries = ConvertFrom-Json -InputObject $json -ErrorAction Stop
    $entries.PSObject.Properties |
        ForEach-Object {
            $entry = $_.Value
            $code = [long]$entry.memory_types.'Flash Code'.size
            $data = [long]$entry.memory_types.'Flash Data'.size
            $usage = [ordered]@{
                name = [IO.Path]::GetFileName([string]$entry.abbrev_name)
                flash_bytes = $code + $data
                flash_code_bytes = $code
                flash_data_bytes = $data
            }
            if ($Kind -eq 'files') {
                $separator = $_.Name.LastIndexOf(':')
                $usage['archive'] = if ($separator -gt 0) {
                    [IO.Path]::GetFileName($_.Name.Substring(0, $separator))
                } else { $null }
            }
            $usage
        } |
        Where-Object { $_.name -and $_.flash_bytes -gt 0 } |
        Sort-Object -Property { $_.flash_bytes } -Descending |
        Select-Object -First 10
}

function Get-FirmwareBuildDiagnostics {
    param([string]$LogPath)

    # Match fixed patterns only. Compiler messages can contain expanded macros or credentials.
    $warningKinds = 'format|unknown-warning-option|string-plus-int|missing-braces|inconsistent-missing-override|nan-infinity-disabled'
    $counts = [ordered]@{}
    $rejectedImage = $null
    $terminalColor = [regex]::new([string][char]27 + '\[[0-9;]*m')
    foreach ($rawLine in [IO.File]::ReadLines($LogPath)) {
        $line = $terminalColor.Replace($rawLine, '')
        $kind = if ($line -match ("\[(?:-Werror[,=])?(?:-W)?($warningKinds)\]")) {
            '-W' + $Matches[1].ToLowerInvariant()
        } elseif ($line -match '\berror in backend:|\bLLVM ERROR:') {
            'compiler_backend_error'
        } elseif ($line -match '\bundefined reference\b|\bunresolved external symbol\b') {
            'undefined_reference'
        } elseif ($line -match '^\s*CMake Error\b') {
            'cmake_error'
        } elseif ($line -match '\bfatal error:.*\bfile not found\b') {
            'missing_include'
        } elseif ($line -match '^(?<severity>Error|Warning): (?:app partition is|(?:All |\d+/\d+ )app partitions are) too small for binary (?<file>[^/\\]+) size 0x(?<size>[0-9a-f]+):\s*$') {
            if ($Matches.severity -eq 'Error') {
                $rejectedImage = @{
                    file = $Matches.file
                    size_bytes = [Convert]::ToInt64($Matches.size, 16)
                }
            }
            'app_partition_overflow'
        } elseif ($line -match '\boverflowed by [0-9]+ bytes\b|\bdoes not fit in region\b') {
            'linker_region_overflow'
        } elseif ($line -match '(?:^|\s)(?:fatal )?error:') {
            'compiler_error'
        }
        if ($kind) {
            $counts[$kind] = [int]$counts[$kind] + 1
        }
    }

    return @{
        kinds = @(
            foreach ($entry in $counts.GetEnumerator()) {
                [ordered]@{ kind = $entry.Key; count = $entry.Value }
            }
        )
        rejected_image = $rejectedImage
    }
}

function Write-FirmwareBuildTelemetry {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)]
        [string]$BuildDirectory,
        [Parameter(Mandatory)]
        [string]$IdfDirectory,
        [Parameter(Mandatory)]
        [string]$PythonExecutable,
        [Parameter(Mandatory)]
        [ValidateSet('Gcc', 'Clang')]
        [string]$Toolchain,
        [Parameter(Mandatory)]
        [int]$ExitCode,
        [Parameter(Mandatory)]
        [ValidateRange(0, [long]::MaxValue)]
        [long]$ElapsedMilliseconds,
        [Parameter(Mandatory)]
        [datetimeoffset]$FinishedAt,
        [datetimeoffset]$StartedAt = $FinishedAt.AddMilliseconds(-$ElapsedMilliseconds),
        [string]$BuildLogPath,
        [switch]$RequireOtaFit
    )

    $build = (Get-Item -LiteralPath $BuildDirectory -ErrorAction Stop).FullName
    $warnings = [Collections.Generic.List[string]]::new()
    $compiler = [ordered]@{
        requested_toolchain = $Toolchain.ToLowerInvariant()
        toolchain = $null
        id = $null
        version = $null
        sdkconfig_optimization = $null
    }
    $report = [ordered]@{
        schema_version = 1
        project = $firmwareProjectName
        target = $null
        idf_version = $null
        build_directory = [IO.Path]::GetFileName($build)
        started_at_utc = $StartedAt.UtcDateTime.ToString('o')
        finished_at_utc = $FinishedAt.UtcDateTime.ToString('o')
        elapsed_ms = $ElapsedMilliseconds
        status = if ($ExitCode -eq 0) { 'succeeded' } else { 'failed' }
        exit_code = $ExitCode
        idf_exit_code = $ExitCode
        build_log_file = $null
        build_diagnostics = @()
        compiler = $compiler
        configuration = $null
        artifact = $null
        partition = $null
        linked = $null
        largest_flash_archives = @()
        largest_flash_files = @()
    }

    $git = Get-Command git -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($git) {
        try {
            $sourceRevision = Invoke-FirmwareTelemetryTool $git.Path @('--no-optional-locks', '-C', $repoRoot,
                'rev-parse', '--verify', 'HEAD')
            $sourceState = Invoke-FirmwareTelemetryTool $git.Path @('--no-optional-locks', '-C', $repoRoot,
                'status', '--porcelain=v1', '--untracked-files=normal', '--',
                'firmware/voice', 'firmware/common', 'tools/build-agent.ps1')
            $report['source'] = [ordered]@{
                revision = $sourceRevision
                dirty = [bool]$sourceState
                has_untracked = $sourceState -match '(?m)^\?\? '
            }
        }
        catch {
            $warnings.Add('Firmware source revision or worktree state could not be measured.')
        }
    }

    $rejectedImage = $null
    if ($BuildLogPath) {
        $report['build_log_file'] = [IO.Path]::GetFileName($BuildLogPath)
        try {
            $buildLog = Get-Item -LiteralPath $BuildLogPath -ErrorAction Stop
            $diagnostics = Get-FirmwareBuildDiagnostics -LogPath $buildLog.FullName
            $report['build_diagnostics'] = $diagnostics.kinds
            $rejectedImage = $diagnostics.rejected_image
        }
        catch {
            $warnings.Add('Build log diagnostics are unavailable.')
        }
    }

    # CMake metadata and selected sdkconfig fields contain no credentials.
    $description = $null
    $descriptionPath = Join-Path $build 'project_description.json'
    try {
        $description = Get-Content -LiteralPath $descriptionPath -Raw -ErrorAction Stop | ConvertFrom-Json -ErrorAction Stop
        if ($description.project_name -ne $firmwareProjectName -or
            [IO.Path]::GetFullPath([string]$description.build_dir) -ne [IO.Path]::GetFullPath($build)) {
            throw 'Inconsistent project metadata.'
        }
        $report['target'] = $description.target
        $report['idf_version'] = $description.git_revision
    }
    catch {
        $description = $null
        $warnings.Add('Project metadata is unavailable or does not match this build directory.')
    }

    $effectiveConfig = $null
    if ($description.config_file -and (Test-Path -LiteralPath $description.config_file -PathType Leaf)) {
        $effectiveConfig = Get-Content -LiteralPath $description.config_file -Raw -ErrorAction SilentlyContinue
    }
    if ($effectiveConfig) {
        $compiler['toolchain'] = Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_IDF_TOOLCHAIN'
        $compiler['sdkconfig_optimization'] = switch ($true) {
            ($effectiveConfig -match '(?m)^CONFIG_COMPILER_OPTIMIZATION_SIZE=y\r?$') {
                if ($compiler['toolchain'] -eq 'clang') { '-Oz' } else { '-Os' }
                break
            }
            ($effectiveConfig -match '(?m)^CONFIG_COMPILER_OPTIMIZATION_PERF=y\r?$') { '-O2'; break }
            ($effectiveConfig -match '(?m)^CONFIG_COMPILER_OPTIMIZATION_DEBUG=y\r?$') { '-Og'; break }
            ($effectiveConfig -match '(?m)^CONFIG_COMPILER_OPTIMIZATION_NONE=y\r?$') { '-O0'; break }
        }
        $libc = if ((Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_LIBC_PICOLIBC') -eq 'y') {
            'picolibc'
        } elseif ((Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_LIBC_NEWLIB') -eq 'y') {
            'newlib'
        }
        $frameProfile = [bool](Select-String -LiteralPath (Join-Path $build 'CMakeCache.txt') `
            -Pattern '^VOICE_FRAME_PROFILE:BOOL=ON$' -Quiet -ErrorAction SilentlyContinue)
        $switchProfile = [bool](Select-String -LiteralPath (Join-Path $build 'CMakeCache.txt') `
            -Pattern '^VOICE_AUDIO_SWITCH_PROFILE:BOOL=ON$' -Quiet -ErrorAction SilentlyContinue)
        $report['configuration'] = [ordered]@{
            board_id = Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_VOICE_BOARD_ID'
            flash_size = Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_ESPTOOLPY_FLASHSIZE'
            signed_binary = (Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES') -eq 'y'
            voice_frame_profile = $frameProfile
            voice_task_profile = $frameProfile -and
                (Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS') -eq 'y' -and
                (Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER') -eq 'y'
            voice_audio_switch_profile = $switchProfile -and
                (Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_ESP_TRACE_LIB_EXTERNAL') -eq 'y'
            libc = $libc
            spiram_atomic_workaround = (Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND') -eq 'y'
        }
    } else {
        $warnings.Add('Effective sdkconfig is unavailable.')
    }

    $cmakeFiles = Join-Path $build 'CMakeFiles'
    $compilerMetadata = Get-ChildItem -LiteralPath $cmakeFiles -Directory -ErrorAction SilentlyContinue |
        ForEach-Object { Get-Item -LiteralPath (Join-Path $_.FullName 'CMakeCCompiler.cmake') -ErrorAction SilentlyContinue } |
        Sort-Object -Property LastWriteTimeUtc -Descending |
        Select-Object -First 1
    if ($compilerMetadata) {
        $compilerConfig = Get-Content -LiteralPath $compilerMetadata.FullName -Raw -ErrorAction SilentlyContinue
        foreach ($field in @('ID', 'VERSION')) {
            $pattern = '(?m)^set\(CMAKE_C_COMPILER_' + $field + ' "([^"]+)"\)'
            $match = [regex]::Match($compilerConfig, $pattern)
            if ($match.Success) {
                $compiler[$field.ToLowerInvariant()] = $match.Groups[1].Value
            }
        }
    }

    # On failure, only measure an image that the partition checker explicitly
    # rejected. An incremental check can reject a previously linked image.
    $sizeRejected = $ExitCode -ne 0 -and $null -ne $rejectedImage
    if ($description -and ($ExitCode -eq 0 -or $sizeRejected)) {
        $imageName = [IO.Path]::GetFileName([string]$description.app_bin)
        $imagePath = if ($imageName) { Join-Path $build $imageName }
        $image = if ($imagePath) { Get-Item -LiteralPath $imagePath -ErrorAction SilentlyContinue }
        $checkedImage = $sizeRejected -and $imageName -eq $rejectedImage.file -and
                        $image -is [IO.FileInfo] -and $image.Length -eq $rejectedImage.size_bytes
        if ($image -is [IO.FileInfo] -and $image.LastWriteTimeUtc -le $FinishedAt.UtcDateTime -and
            ($ExitCode -eq 0 -or $checkedImage)) {
            $report['artifact'] = [ordered]@{
                file = $imageName
                size_bytes = $image.Length
                sha256 = (Get-FileHash -LiteralPath $image.FullName -Algorithm SHA256 -ErrorAction Stop).Hash.ToLowerInvariant()
                written_at_utc = $image.LastWriteTimeUtc.ToString('o')
                updated_during_build = $image.LastWriteTimeUtc -ge $StartedAt.UtcDateTime
                validation = if ($checkedImage) { 'partition_overflow' } else { 'unknown' }
            }
            try {
                $partitionInputs = @{
                    BuildDirectory = $build
                    IdfDirectory = $IdfDirectory
                    PythonExecutable = $PythonExecutable
                    PartitionTableOffset = Get-FirmwareBuildSdkValue $effectiveConfig 'CONFIG_PARTITION_TABLE_OFFSET'
                    ImageBytes = $image.Length
                }
                $report['partition'] = Get-FirmwareAppPartitions @partitionInputs
                if (!$checkedImage) {
                    $report['artifact'].validation = if ($report['partition'].remaining_bytes -ge 0) {
                        'passed'
                    } elseif ($report['partition'].slots | Where-Object { $_.size_bytes -ge $image.Length }) {
                        'partial_partition_fit'
                    } else {
                        'partition_overflow'
                    }
                }
            }
            catch {
                $warnings.Add('Resolved application partition measurement is unavailable.')
            }
        } else {
            $warnings.Add('The expected application binary is unavailable for this build.')
        }

        $mapItem = Get-Item -LiteralPath (Join-Path $build ([IO.Path]::GetFileNameWithoutExtension([string]$description.app_elf) + '.map')) -ErrorAction SilentlyContinue
        if ($sizeRejected -and (!$mapItem -or $mapItem.LastWriteTimeUtc -lt $StartedAt.UtcDateTime -or
                                             $mapItem.LastWriteTimeUtc -gt $FinishedAt.UtcDateTime)) {
            $mapItem = $null
        }
        try {
            if (!$mapItem) { throw 'Link map unavailable for this build.' }
            $report['linked'] = Get-FirmwareLinkedImageUsage -MapPath $mapItem.FullName -PythonExecutable $PythonExecutable
        }
        catch {
            $warnings.Add('Linked image size could not be measured.')
        }
        foreach ($kind in @('archives', 'files')) {
            if (!$mapItem) { break }
            try {
                $report["largest_flash_$kind"] = @(Get-FirmwareLargestFlashEntries -MapPath $mapItem.FullName -PythonExecutable $PythonExecutable -Kind $kind)
            }
            catch {
                $warnings.Add("Flash size by $kind could not be measured.")
            }
        }
    }

    if ($RequireOtaFit -and $ExitCode -eq 0) {
        $releaseError = Get-FirmwareOtaReleaseError $report
        if ($releaseError) {
            $report['status'] = 'failed'
            $report['exit_code'] = 1
            $report['release_error'] = $releaseError
        }
    }
    $report['measurement_warnings'] = $warnings.ToArray()
    $filename = 'firmware-build-telemetry-{0}.json' -f $FinishedAt.UtcDateTime.ToString('yyyyMMdd-HHmmssfffffff')
    $path = Join-Path $build $filename
    $temporary = Join-Path $build ('.{0}.{1}.tmp' -f $filename, [guid]::NewGuid().ToString('N'))
    $json = $report | ConvertTo-Json -Depth 7 -ErrorAction Stop
    try {
        [IO.File]::WriteAllText($temporary, $json + [Environment]::NewLine, [Text.UTF8Encoding]::new($false))
        [IO.File]::Move($temporary, $path)
    }
    finally {
        [IO.File]::Delete($temporary)
    }
    return @{ path = $path; release_error = $report['release_error'] }
}

function Invoke-FirmwareIdfBuild([string]$BuildDirectory, [string]$Toolchain) {
    $started = Get-Date
    $buildLog = Join-Path $BuildDirectory ('build-' + $started.ToString('yyyyMMdd-HHmmss-fff') + '.log')
    $measure = [Diagnostics.Stopwatch]::StartNew()
    $buildExitCode = 1
    $releaseError = $null
    $profileSetting = if ($FirmwareFrameProfile -or $FirmwareTaskProfile) { 'ON' } else { 'OFF' }
    $switchProfileSetting = if ($FirmwareTaskProfile) { 'ON' } else { 'OFF' }
    $wakeWordSetting = if ($FirmwareWakeWord) { 'ON' } else { 'OFF' }
    $localLock = if ($FirmwareBuildDirectory -or $FirmwareWakeWord) { 'ON' } else { 'OFF' }
    $buildOptions = @('-D', "IDF_TOOLCHAIN=$Toolchain", '-D', "VOICE_FRAME_PROFILE=$profileSetting",
                      '-D', "VOICE_AUDIO_SWITCH_PROFILE=$switchProfileSetting",
                      '-D', "VOICE_WAKE_WORD=$wakeWordSetting", '-D', "VOICE_BUILD_LOCAL_LOCK=$localLock")
    if ($usingQemu) {
        $buildOptions += @('-D', 'VOICE_QEMU=ON', '-D', 'VOICE_LOCAL_OTA=OFF')
    }
    try {
        # Windows PowerShell 5.1 treats redirected native stderr as an error record.
        $global:LASTEXITCODE = 1
        & {
            $ErrorActionPreference = 'Continue'
            $PSNativeCommandUseErrorActionPreference = $false
            & $idfPython $idfScript -C $firmwareRoot -B $BuildDirectory @buildOptions build 2>&1
        } | ForEach-Object { $_.ToString() } | Tee-Object -FilePath $buildLog
        $buildExitCode = $global:LASTEXITCODE
        if ($buildExitCode -ne 0) {
            throw "Voice firmware build failed with exit code $buildExitCode."
        }
    }
    finally {
        $measure.Stop()
        try {
            $report = Write-FirmwareBuildTelemetry -BuildDirectory $BuildDirectory -IdfDirectory $idfRoot `
                -PythonExecutable $idfPython -Toolchain $Toolchain -ExitCode $buildExitCode `
                -ElapsedMilliseconds $measure.ElapsedMilliseconds -StartedAt $started -FinishedAt (Get-Date) `
                -BuildLogPath $buildLog -RequireOtaFit:($profileSetting -eq 'OFF')
            Write-Host "Firmware build telemetry: $($report.path)"
            $releaseError = $report.release_error
        }
        catch {
            Write-Warning "Could not write Firmware build telemetry: $_"
            if ($buildExitCode -eq 0 -and $profileSetting -eq 'OFF') {
                $releaseError = 'Could not verify the firmware release.'
            }
        }
    }
    if ($releaseError) { throw $releaseError }
}

function Invoke-VoiceFirmwareBuild {
    Assert-Path $idfRoot 'ESP-IDF 6.1.1'
    Assert-Path $idfPython 'ESP-IDF Python'
    Assert-Path $idfScript 'idf.py'
    Assert-Path (Join-Path $ninjaBin 'ninja.exe') 'Ninja'
    Assert-Path (Join-Path $cmakeBin 'cmake.exe') 'ESP-IDF CMake'

    $usingClang = $FirmwareToolchain -eq 'Clang'
    $usingProfile = $FirmwareFrameProfile -or $FirmwareTaskProfile
    if ($usingQemu -and ($usingClang -or $usingProfile -or $FirmwareBuildDirectory -or $FirmwareWakeWord)) {
        throw 'VoiceFirmwareQemu uses GCC and its dedicated build-qemu-175c directory.'
    }
    if ($QemuMonitor) {
        Assert-Path (Join-Path $qemuBin 'qemu-system-xtensa.exe') 'Xtensa QEMU'
    }
    $buildName = if ($usingClang) { 'build-clang' } else { 'build' }
    $baselineDirectory = Join-Path $firmwareRoot $buildName
    $buildDirectory = if ($usingQemu) { Join-Path $firmwareRoot 'build-qemu-175c' }
                      elseif ($FirmwareTaskProfile) { "$baselineDirectory-task-profile" }
                      elseif ($FirmwareFrameProfile) { "$baselineDirectory-frame-profile" }
                      else { $baselineDirectory }
    if ($FirmwareWakeWord) { $buildDirectory += '-wake-word' }
    if ($FirmwareBuildDirectory) {
        $candidate = if ([IO.Path]::IsPathRooted($FirmwareBuildDirectory)) { $FirmwareBuildDirectory }
                     else { Join-Path $firmwareRoot $FirmwareBuildDirectory }
        $buildDirectory = [IO.Path]::GetFullPath($candidate).TrimEnd('\', '/')
        $candidateName = [IO.Path]::GetFileName($buildDirectory)
        if ([IO.Path]::GetDirectoryName($buildDirectory) -ne $firmwareRoot -or
            $candidateName -notmatch '^build-[a-z0-9][a-z0-9_-]*$' -or
            $candidateName -match '^build(?:-clang)?(?:-frame-profile|-task-profile)?-wake-word$' -or
            $candidateName -match '^build-(?:clang(?:-frame-profile|-task-profile)?|frame-profile|task-profile|qemu-175c)$') {
            throw 'Choose a separate build-* directory directly under the firmware project.'
        }
    }
    if ($FirmwareBuildDirectory -or $usingQemu -or $FirmwareWakeWord) {
        $candidateItem = Get-Item -LiteralPath $buildDirectory -Force -ErrorAction SilentlyContinue
        if ($candidateItem -and ($candidateItem.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw 'The firmware candidate build directory cannot redirect to another path.'
        }
    }
    $toolchain = $FirmwareToolchain.ToLowerInvariant()
    $compiler = if ($usingClang) { Join-Path $clangBin 'clang.exe' } else {
        Join-Path $xtensaBin 'xtensa-esp32s3-elf-gcc.exe'
    }
    Assert-Path $compiler 'Xtensa compiler'
    $startInfo = [System.Diagnostics.ProcessStartInfo]::new()
    $startInfo.FileName = $compiler
    $startInfo.Arguments = if ($usingClang) { '--target=xtensa-esp-unknown-elf -mcpu=esp32s3 -dumpmachine' } else { '-dumpmachine' }
    $startInfo.UseShellExecute = $false
    $startInfo.CreateNoWindow = $true
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true
    try {
        $process = [System.Diagnostics.Process]::Start($startInfo)
        $probeOutput = $process.StandardOutput.ReadToEnd()
        $probeError = $process.StandardError.ReadToEnd()
        $process.WaitForExit()
    }
    catch {
        throw "Xtensa compiler could not start. Check the Windows tool runtime before building. $($_.Exception.Message)"
    }
    if ($process.ExitCode -ne 0 -or $probeOutput -notmatch '^xtensa') {
        throw "Xtensa compiler preflight failed (exit $($process.ExitCode)): $probeOutput $probeError"
    }

    $buildEnvironment = @{
        IDF_PATH = $idfRoot
        IDF_TOOLS_PATH = $idfTools
        IDF_PYTHON_ENV_PATH = $idfPythonEnv
        ESP_IDF_VERSION = '6.1.1'
        IDF_TARGET = 'esp32s3'
        IDF_TOOLCHAIN = $toolchain
        PYTHONUTF8 = '1'
        PATH = "$xtensaBin;$ninjaBin;$cmakeBin;$env:PATH"
    }
    [void](New-Item -ItemType Directory -Force -Path $buildDirectory)

    if ($usingClang) {
        Assert-Path $clangLibraries 'ESP Clang libraries'
        Assert-Path $romElfDir 'ESP ROM symbol files'
        $buildEnvironment['ESP_CLANG_LIBS_PATH'] = $clangLibraries
        $buildEnvironment['ESP_ROM_ELF_DIR'] = $romElfDir + '\'
        $buildEnvironment['PATH'] = "$clangBin;$($buildEnvironment['PATH'])"
    }
    if ($QemuMonitor) {
        $buildEnvironment['PATH'] = "$qemuBin;$($buildEnvironment['PATH'])"
    }
    if ($usingClang -or $usingProfile -or $FirmwareBuildDirectory -or $usingQemu -or $FirmwareWakeWord) {
        $candidateConfig = Join-Path $buildDirectory 'sdkconfig'
        $baselineConfig = Join-Path $baselineDirectory 'sdkconfig'
        if (($FirmwareBuildDirectory -or $FirmwareWakeWord) -and !$usingClang -and !$usingProfile -and
            !(Test-Path -LiteralPath $candidateConfig)) {
            if ($FirmwareBuildDirectory) { Assert-Path $baselineConfig 'matching firmware baseline configuration' }
            if (Test-Path -LiteralPath $baselineConfig) {
                Copy-Item -LiteralPath $baselineConfig -Destination $candidateConfig
            }
        } elseif ($FirmwareTaskProfile) {
            Assert-Path $baselineConfig 'matching firmware baseline configuration (build without -FirmwareTaskProfile first)'
            $config = @(Get-Content -LiteralPath $baselineConfig | Where-Object {
                $_ -notmatch '^(?:# )?CONFIG_FREERTOS_(?:GENERATE_RUN_TIME_STATS|USE_TRACE_FACILITY|USE_STATS_FORMATTING_FUNCTIONS|RUN_TIME_STATS_USING_\w+|RUN_TIME_COUNTER_TYPE_\w+)(?:=| is not set)' -and
                $_ -notmatch '^(?:# )?CONFIG_ESP_TRACE_(?:LIB_\w+|TRANSPORT_\w+|TS_SOURCE_\w+|ENABLE)(?:=| is not set)'
            })
            $config += 'CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y',
                       'CONFIG_FREERTOS_USE_TRACE_FACILITY=y',
                       'CONFIG_FREERTOS_USE_STATS_FORMATTING_FUNCTIONS=y',
                       'CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER=y',
                       'CONFIG_FREERTOS_RUN_TIME_COUNTER_TYPE_U64=y',
                       'CONFIG_ESP_TRACE_LIB_EXTERNAL=y',
                       'CONFIG_ESP_TRACE_TRANSPORT_NONE=y',
                       'CONFIG_ESP_TRACE_TS_SOURCE_ESP_TIMER=y'
            # The SDK may insert additional comments for inactive options.
            if (!(Test-Path -LiteralPath $candidateConfig) -or
                (Compare-Object ($config | Where-Object { $_ -match '^CONFIG_' }) `
                    (Get-Content -LiteralPath $candidateConfig | Where-Object { $_ -match '^CONFIG_' }))) {
                [IO.File]::WriteAllLines($candidateConfig, [string[]]$config, [Text.UTF8Encoding]::new($false))
            }
        } elseif ($FirmwareFrameProfile -and (Test-Path -LiteralPath $baselineConfig)) {
            if (!(Test-Path -LiteralPath $candidateConfig) -or
                (Get-FileHash -LiteralPath $baselineConfig).Hash -ne (Get-FileHash -LiteralPath $candidateConfig).Hash) {
                Copy-Item -LiteralPath $baselineConfig -Destination $candidateConfig
            }
        }
        if ($usingClang -and !(Test-Path -LiteralPath $candidateConfig)) {
            $baselineConfig = Join-Path $firmwareRoot 'build\sdkconfig'
            $config = if (Test-Path -LiteralPath $baselineConfig) {
                @(Get-Content -LiteralPath $baselineConfig | Where-Object {
                    $_ -notmatch '^(?:# )?CONFIG_COMPILER_OPTIMIZATION_(?:DEBUG|SIZE|PERF|NONE)(?:=| is not set)'
                })
            } else { @() }
            [IO.File]::WriteAllLines($candidateConfig, [string[]](@($config) + 'CONFIG_COMPILER_OPTIMIZATION_SIZE=y'),
                                     [Text.UTF8Encoding]::new($false))
        }
        if ($FirmwareWakeWord) {
            $config = if (Test-Path -LiteralPath $candidateConfig) { Get-Content -LiteralPath $candidateConfig } else { @() }
            if ($config -notcontains 'CONFIG_VOICE_WAKEWORD_ENABLE=y' -or
                $config -notcontains 'CONFIG_COMPILER_OPTIMIZATION_SIZE=y') {
                $enabled = @($config | Where-Object {
                    $_ -notmatch '^(?:# )?CONFIG_(?:VOICE_WAKEWORD_(?:ENABLE|TFLM)|COMPILER_OPTIMIZATION_(?:DEBUG|SIZE|PERF|NONE))(?:=| is not set)'
                }) + 'CONFIG_VOICE_WAKEWORD_ENABLE=y', 'CONFIG_COMPILER_OPTIMIZATION_SIZE=y'
                [IO.File]::WriteAllLines($candidateConfig, [string[]]$enabled, [Text.UTF8Encoding]::new($false))
            }
        }
        $baselineLock = Join-Path $firmwareRoot 'dependencies.lock'
        $toolchainLock = Join-Path $baselineDirectory 'dependencies.lock'
        if ($usingProfile -and (Test-Path -LiteralPath $toolchainLock)) {
            $baselineLock = $toolchainLock
        }
        if (Test-Path -LiteralPath $baselineLock) {
            # Keep CMake's dependency re-resolution from changing the comparison inputs.
            $lockReader = @'
import sys
import yaml
with open(sys.argv[1], encoding='utf-8') as stream:
    dependencies = yaml.safe_load(stream)['dependencies']
print(';'.join(f'{name}=={item["version"]}' for name, item in dependencies.items()
               if item.get('source', {}).get('type') == 'service'))
'@
            $locked = & $idfPython -c $lockReader $baselineLock
            if ($LASTEXITCODE -ne 0) { throw 'Could not read the baseline firmware dependency versions.' }
            $constraintParts = if ($usingProfile) { @($env:IDF_COMPONENT_CONSTRAINTS, $locked) } else {
                @($locked, $env:IDF_COMPONENT_CONSTRAINTS)
            }
            $constraintParts = $constraintParts | Where-Object { $_ }
            $buildEnvironment['IDF_COMPONENT_CONSTRAINTS'] = $constraintParts -join ';'
            $candidateLock = Join-Path $buildDirectory 'dependencies.lock'
            if (!(Test-Path -LiteralPath $candidateLock)) {
                Copy-Item -LiteralPath $baselineLock -Destination $candidateLock
            }
        }
    }
    $originalEnvironment = @{}
    try {
        foreach ($name in $buildEnvironment.Keys) {
            $originalEnvironment[$name] = [Environment]::GetEnvironmentVariable($name)
            [Environment]::SetEnvironmentVariable($name, $buildEnvironment[$name])
        }
        Invoke-FirmwareIdfBuild $buildDirectory $toolchain
        if ($QemuMonitor) {
            & $idfPython $idfScript -C $firmwareRoot -B $buildDirectory qemu --qemu-extra-args '-m 8M -nic none' monitor
            if ($LASTEXITCODE -ne 0) {
                throw "Voice QEMU monitor exited with code $LASTEXITCODE."
            }
        }
    }
    finally {
        foreach ($name in $originalEnvironment.Keys) {
            if ($null -eq $originalEnvironment[$name]) {
                Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue
            } else {
                [Environment]::SetEnvironmentVariable($name, $originalEnvironment[$name])
            }
        }
    }
}

function Invoke-VoiceBuild {
    Assert-Path $vsDevCmd 'Visual Studio 2026 x64 environment'
    Assert-Path $vsCmake 'Visual Studio CMake'
    $voiceBuildDirectory = Join-Path $voiceRoot 'build'
    $voiceBuildCache = Join-Path $voiceBuildDirectory 'CMakeCache.txt'
    Assert-Path $voiceBuildCache 'Voice build configuration'

    if (Get-Process -Name voice -ErrorAction SilentlyContinue) {
        throw 'voice.exe is running and may lock the output. Close Voice, then run the build agent again.'
    }

    $multiConfig = Select-String -LiteralPath $voiceBuildCache -Pattern '^CMAKE_CONFIGURATION_TYPES:[^=]+=\S' -Quiet
    $voiceOutput = if ($multiConfig) { 'bin\Release\voice.exe' } else { 'bin\voice.exe' }
    Assert-OutputAvailable (Join-Path $voiceBuildDirectory $voiceOutput)

    $buildCommand = "call `"$vsDevCmd`" -arch=x64 -host_arch=x64 && `"$vsCmake`" --build `"$voiceBuildDirectory`" --config Release --target voice"
    & $env:ComSpec /d /s /c $buildCommand
    if ($LASTEXITCODE -ne 0) {
        throw "Voice build failed with exit code $LASTEXITCODE."
    }
}

$failures = [System.Collections.Generic.List[string]]::new()
if ($Target -in @('All', 'VoiceFirmware', 'VoiceFirmwareQemu')) {
    try {
        Invoke-VoiceFirmwareBuild
        Write-Host 'Voice firmware build succeeded.'
    }
    catch {
        Write-Host "Voice firmware build failed: $_" -ForegroundColor Red
        $failures.Add("Voice firmware: $_")
    }
}

if ($Target -in @('All', 'Voice')) {
    try {
        Invoke-VoiceBuild
        Write-Host 'Voice build succeeded.'
    }
    catch {
        Write-Host "Voice build failed: $_" -ForegroundColor Red
        $failures.Add("Voice: $_")
    }
}

if ($failures.Count -gt 0) {
    Write-Host ($failures -join [Environment]::NewLine) -ForegroundColor Red
    exit 1
}

exit 0
