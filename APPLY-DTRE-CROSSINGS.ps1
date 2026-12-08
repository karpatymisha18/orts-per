param(
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $Root

Write-Host "=== OPENRTS v0.65.0 + DTRE CROSSINGS ===" -ForegroundColor Cyan

# This source kit already contains the integrated simulation module. Do not
# download or apply the upstream patch a second time.
if ((Test-Path ".\\include\\openrts\\simulation\\crossings.hpp") -and
    (Test-Path ".\\simulation\\src\\crossings.cpp") -and
    (Select-String -Path ".\\viewer\\src\\crossing_view.cpp" -Pattern "crossings_sim_" -Quiet)) {
    Write-Host "DTRE CROSSINGS ВЖЕ ІНТЕГРОВАНО. Повторне застосування patch не потрібне." -ForegroundColor Green
    exit 0
}

$version = Select-String -Path ".\CMakeLists.txt" -Pattern 'VERSION\s+0\.65\.0'
if (-not $version) {
    throw "Цей комплект призначений саме для OpenRTS v0.65.0. Версію не підтверджено."
}

if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    throw "Git for Windows не знайдено. Встановіть Git for Windows і відкрийте новий PowerShell."
}

$patchUrl = "https://github.com/davydov-dt/DTRE/commit/4a93ba524caab5d84819469a73b4aaec390f2148.patch"
$patchFile = Join-Path $Root "DTRE-crossings.patch"

Write-Host "[1/5] Завантаження перевіреного DTRE patch..."
Invoke-WebRequest -Uri $patchUrl -OutFile $patchFile
$patchText = Get-Content $patchFile -Raw
if ($patchText -notmatch "4a93ba524caab5d84819469a73b4aaec390f2148") {
    throw "Завантажений файл не схожий на очікуваний DTRE commit."
}

$required = @(
    "viewer/src/crossing_view.cpp",
    "viewer/src/crossing_view.hpp",
    "viewer/src/road_traffic.cpp",
    "viewer/src/viewer_scene.cpp",
    "include/openrts/simulation/crossings.hpp",
    "simulation/src/crossings.cpp"
)
foreach ($file in $required) {
    if (-not (Test-Path (Join-Path $Root $file))) {
        if ($file -notin @("include/openrts/simulation/crossings.hpp","simulation/src/crossings.cpp")) {
            throw "Не знайдено файл рушія: $file"
        }
    }
}

# A fresh source archive is required. Never stack the patch on an already patched tree.
if ((Select-String -Path ".\viewer\src\crossing_view.cpp" -Pattern "crossings_sim_" -Quiet) -or
    (Test-Path ".\include\openrts\simulation\crossings.hpp")) {
    throw "Схоже, DTRE уже застосовано. Розпакуйте чистий архів в іншу папку й запустіть скрипт там."
}

Write-Host "[2/5] Перевірка сумісності (CMake буде адаптовано окремо)..."
git apply --check --verbose --exclude=simulation/CMakeLists.txt $patchFile

Write-Host "[3/5] Резервна копія файлів..."
$backup = Join-Path $Root ("BACKUP-BEFORE-DTRE-" + (Get-Date -Format "yyyyMMdd-HHmmss"))
New-Item -ItemType Directory -Path $backup | Out-Null
$changed = @(
    "docs/ru/world-objects.md",
    "docs/world-objects.md",
    "viewer/src/crossing_view.cpp",
    "viewer/src/crossing_view.hpp",
    "viewer/src/road_traffic.cpp",
    "viewer/src/viewer_scene.cpp",
    "simulation/CMakeLists.txt"
)
foreach ($file in $changed) {
    $dest = Join-Path $backup $file
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dest) | Out-Null
    Copy-Item (Join-Path $Root $file) $dest
}

Write-Host "[4/5] Застосування коду DTRE..."
git apply --exclude=simulation/CMakeLists.txt $patchFile

$cmakeFile = Join-Path $Root "simulation\CMakeLists.txt"
$cmake = Get-Content $cmakeFile -Raw
if ($cmake -notmatch 'src/crossings\.cpp') {
    if ($cmake -notmatch '(?m)^\s*src/signals\.cpp\s*$') {
        throw "Не знайдено src/signals.cpp у simulation/CMakeLists.txt; CMake не змінено автоматично."
    }
    $cmake = [regex]::Replace($cmake, '(?m)^(\s*src/signals\.cpp\s*)$', "`$1`r`n    src/crossings.cpp", 1)
    Set-Content -Path $cmakeFile -Value $cmake -Encoding UTF8
}

if (-not (Select-String -Path $cmakeFile -Pattern 'src/crossings\.cpp' -Quiet)) {
    throw "Не вдалося додати crossings.cpp до CMake."
}

Write-Host "[5/5] Перевірка результату..."
# A release ZIP has no .git directory. If the user runs this inside a Git
# worktree, also run Git's whitespace check; otherwise rely on apply --check.
if (Test-Path ".git") {
    git diff --check
    if ($LASTEXITCODE -ne 0) { throw "git diff --check завершився з помилкою." }
}

$mustExist = @(
    ".\include\openrts\simulation\crossings.hpp",
    ".\simulation\src\crossings.cpp"
)
foreach ($file in $mustExist) {
    if (-not (Test-Path $file)) { throw "Не створено файл $file" }
}

Write-Host ""
Write-Host "DTRE CROSSINGS ІНТЕГРОВАНО В ДЕРЕВО ВИХІДНОГО КОДУ." -ForegroundColor Green
Write-Host "Резервна копія: $backup"
Write-Host "Це ще НЕ скомпільований exe. Для збірки виконайте BUILD-OPENRTS.ps1."
Write-Host "Зміни стосуються лише цієї розпакованої папки, не інсталяції RTS/OpenRTS."

if (-not $SkipBuild) {
    Write-Host ""
    Write-Host "Збірка пропущена навмисно: спочатку налаштуйте wgpu-native SDK за INSTALL_EN.md."
}
