param(
    [string]$Bash = 'C:\msys64\usr\bin\bash.exe',
    [string]$KailleraDll,
    [string]$PcsxCore,
    [string]$Saida
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$repoDrive = (Get-Item -LiteralPath $repo).PSDrive.Name.ToLowerInvariant()
$repoPosix = '/' + $repoDrive + '/' + $repo.Substring(3).Replace('\', '/')
$bashPath = (Resolve-Path -LiteralPath $Bash).Path
$msysRoot = Split-Path (Split-Path (Split-Path $bashPath -Parent) -Parent) -Parent

if (-not $KailleraDll) {
    $KailleraDll = Join-Path (Split-Path $repo -Parent) 'kaillera-client\x64\Release\kailleraclient.dll'
}
if (-not $PcsxCore) {
    $PcsxCore = Join-Path (Split-Path $repo -Parent) 'pcsx_rearmed\pcsx_rearmed_libretro.dll'
}
if (-not $Saida) {
    $stamp = Get-Date -Format 'yyyyMMdd-HHmm'
    $Saida = Join-Path $repo "dist\WE-Camp-Broadcaster-$stamp.zip"
}

$required = @(
    (Join-Path $repo 'Makefile'),
    (Join-Path $repo 'start-broadcast.cmd'),
    (Join-Path $repo 'ffmpeg-jogo.cmd'),
    (Join-Path $PSScriptRoot 'retroarch-worker.cfg'),
    (Join-Path $PSScriptRoot 'INSTALAR.md'),
    $KailleraDll,
    $PcsxCore,
    (Join-Path $msysRoot 'mingw64\bin\mingw32-make.exe'),
    (Join-Path $msysRoot 'mingw64\bin\gcc.exe'),
    (Join-Path $msysRoot 'mingw64\bin\libwinpthread-1.dll'),
    (Join-Path $msysRoot 'mingw64\bin\libstdc++-6.dll'),
    (Join-Path $msysRoot 'mingw64\bin\libgcc_s_seh-1.dll')
)
foreach ($path in $required) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        throw "Arquivo obrigatório não encontrado: $path"
    }
}

$bashRepo = $repoPosix.Replace("'", "'\''")
$jobs = [Math]::Min(8, [Environment]::ProcessorCount)
$buildCommand = "export PATH=/mingw64/bin:/usr/bin:`$PATH; cd '$bashRepo' && make OUTDIR=out -j$jobs"
Write-Host 'Compilando RetroArch para Windows (MINGW64)...'
& $bashPath -lc $buildCommand
if ($LASTEXITCODE -ne 0) { throw "A compilação falhou (código $LASTEXITCODE)." }

$exe = Join-Path $repo 'out\retroarch.exe'
$sdl = Join-Path $repo 'out\SDL2.dll'
foreach ($path in @($exe, $sdl)) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "Saída do build ausente: $path" }
}

$Saida = [IO.Path]::GetFullPath($Saida)
$zipParent = Split-Path $Saida -Parent
New-Item -ItemType Directory -Force -Path $zipParent | Out-Null
if (Test-Path -LiteralPath $Saida) { throw "O ZIP já existe: $Saida (remova-o ou escolha -Saida diferente)." }
$stage = Join-Path ([IO.Path]::GetTempPath()) ('wecamp-broadcaster-' + [guid]::NewGuid().ToString('N'))
try {
    New-Item -ItemType Directory -Force -Path $stage | Out-Null
    foreach ($dir in @('build', 'assets', 'cores', 'config\PCSX-ReARMed', 'system', 'games', 'logs', 'out', 'playlists', 'saves', 'states')) {
        New-Item -ItemType Directory -Force -Path (Join-Path $stage $dir) | Out-Null
    }

    Copy-Item -LiteralPath $exe -Destination (Join-Path $stage 'retroarch.exe')
    Copy-Item -LiteralPath $sdl -Destination (Join-Path $stage 'SDL2.dll')
    Copy-Item -LiteralPath $KailleraDll -Destination (Join-Path $stage 'kailleraclient.dll')
    Copy-Item -LiteralPath $PcsxCore -Destination (Join-Path $stage 'cores\pcsx_rearmed_libretro.dll')
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'retroarch-worker.cfg') -Destination (Join-Path $stage 'retroarch.cfg')
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'INSTALAR.md') -Destination (Join-Path $stage 'INSTALAR.md')
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'empacotar.ps1') -Destination (Join-Path $stage 'build\empacotar.ps1')
    Copy-Item -LiteralPath (Join-Path $repo 'start-broadcast.cmd') -Destination $stage
    Copy-Item -LiteralPath (Join-Path $repo 'ffmpeg-jogo.cmd') -Destination $stage
    Copy-Item -LiteralPath (Join-Path $repo 'pkg\tieres\comum\config\PCSX-ReARMed\PCSX-ReARMed.opt') -Destination (Join-Path $stage 'config\PCSX-ReARMed')
    foreach ($dll in @('libwinpthread-1.dll', 'libstdc++-6.dll', 'libgcc_s_seh-1.dll')) {
        Copy-Item -LiteralPath (Join-Path $msysRoot "mingw64\bin\$dll") -Destination $stage
    }

    $manifest = @(
        "Branch RetroArch: $((git -C $repo rev-parse --abbrev-ref HEAD 2>$null) -join '')",
        "Commit RetroArch: $((git -C $repo rev-parse HEAD 2>$null) -join '')",
        "Gerado em: $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss zzz')",
        'Vídeo: 960x720, 4000k, x264 ultrafast (padrões do start-broadcast.cmd; o agente usa stream_size).',
        'Jogos, BIOS, FFmpeg e segredos de serviço não fazem parte deste pacote.'
    )
    $manifest | Set-Content -LiteralPath (Join-Path $stage 'BUILD.txt') -Encoding UTF8

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    Add-Type -AssemblyName System.IO.Compression
    $archive = [IO.Compression.ZipFile]::Open($Saida, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($dir in Get-ChildItem -LiteralPath $stage -Directory -Recurse | Sort-Object FullName) {
            $entryName = $dir.FullName.Substring($stage.Length + 1).Replace('\', '/') + '/'
            [void]$archive.CreateEntry($entryName)
        }
        foreach ($file in Get-ChildItem -LiteralPath $stage -File -Recurse | Sort-Object FullName) {
            $entryName = $file.FullName.Substring($stage.Length + 1).Replace('\', '/')
            [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $archive, $file.FullName, $entryName, [IO.Compression.CompressionLevel]::Optimal)
        }
    } finally {
        $archive.Dispose()
    }
    Write-Host "Pacote criado: $Saida"
} finally {
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
}
