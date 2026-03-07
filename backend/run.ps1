# DrawDown backend - install and run (PowerShell)
# Use: .\run.ps1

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
    Write-Host "Node.js/npm not found. Install from https://nodejs.org/ and ensure it is in PATH." -ForegroundColor Yellow
    exit 1
}

Push-Location $PSScriptRoot
try {
    & $npmPath install
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $npmPath start
} finally {
    Pop-Location
}
