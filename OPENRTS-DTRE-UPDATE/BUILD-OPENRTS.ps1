param(
    [Parameter(Mandatory=$true)]
    [string]$WgpuRoot,
    [string]$Configuration = "Release"
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $Root

if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    throw "CMake не знайдено. Потрібен CMake 3.24 або новіший."
}
if (-not (Test-Path $WgpuRoot)) {
    throw "Не знайдено wgpu-native SDK: $WgpuRoot"
}

Write-Host "=== CONFIGURE OPENRTS ===" -ForegroundColor Cyan
cmake -S . -B build -DOPENRTS_ENABLE_WGPU=ON "-DOPENRTS_WGPU_ROOT=$WgpuRoot"
if ($LASTEXITCODE -ne 0) { throw "CMake configure завершився з помилкою." }

Write-Host "=== BUILD OPENRTS ===" -ForegroundColor Cyan
cmake --build build --config $Configuration --parallel
if ($LASTEXITCODE -ne 0) { throw "Компіляція завершилася з помилкою." }

Write-Host "=== TESTS ===" -ForegroundColor Cyan
ctest --test-dir build -C $Configuration --output-on-failure
if ($LASTEXITCODE -ne 0) { throw "Один або кілька тестів не пройшли." }

Write-Host "Збірка завершена. Перевірте результати в папці build." -ForegroundColor Green
