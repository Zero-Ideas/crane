$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot
python build.py
if ($LASTEXITCODE) { throw "Crane build failed" }
