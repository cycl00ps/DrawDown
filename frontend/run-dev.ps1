# DrawDown frontend - install and run dev server (PowerShell)
# Use: .\run-dev.ps1

$ErrorActionPreference = "Stop"

$npmPath = $null
if (Get-Command npm -ErrorAction SilentlyContinue) {
    $npmPath = "npm"
} elseif (Test-Path "$env:ProgramFiles\nodejs\npm.cmd") {
    $npmPath = "$env:ProgramFiles\nodejs\npm.cmd"
} elseif (Test-Path "${env:ProgramFiles(x86)}\nodejs\npm.cmd") {
    $npmPath = "${env:ProgramFiles(x86)}\nodejs\npm.cmd"
} elseif (Test-Path "$env:LOCALAPPDATA\Programs\node\npm.cmd") {
    $npmPath = "$env:LOCALAPPDATA\Programs\node\npm.cmd"
}

if (-not $npmPath) {
    Write-Host "Node.js/npm not found. Please install Node.js LTS from https://nodejs.org/ and ensure it is in your PATH." -ForegroundColor Yellow
    Write-Host "After installing, close and reopen PowerShell, or run:"
    Write-Host '  $env:Path = [System.Environment]::GetEnvironmentVariable("Path","Machine") + ";" + [System.Environment]::GetEnvironmentVariable("Path","User")'
    exit 1
}

Push-Location $PSScriptRoot
try {
    & $npmPath install
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $npmPath run dev
} finally {
    Pop-Location
}
